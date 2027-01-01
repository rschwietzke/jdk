/*
 * Copyright (c) 2026, Oracle and/or its affiliates. All rights reserved.
 * DO NOT ALTER OR REMOVE COPYRIGHT NOTICES OR THIS FILE HEADER.
 *
 * This code is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License version 2 only, as
 * published by the Free Software Foundation.
 *
 * This code is distributed in the hope that it will be useful, but WITHOUT
 * ANY WARRANTY; without even the implied warranty of MERCHANTABILITY or
 * FITNESS FOR A PARTICULAR PURPOSE.  See the GNU General Public License
 * version 2 for more details (a copy is included in the LICENSE file that
 * accompanied this code).
 *
 * You should have received a copy of the GNU General Public License version
 * 2 along with this work; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301 USA.
 *
 * Please contact Oracle, 500 Oracle Parkway, Redwood Shores, CA 94065 USA
 * or visit www.oracle.com if you need additional information or have any
 * questions.
 *
 */

#include "classfile/classLoaderData.inline.hpp"
#include "classfile/classLoaderDataGraph.hpp"
#include "code/codeCache.hpp"
#include "compiler/oopMap.hpp"
#include "gc/lowmem/lowmemBlockOffsetTable.hpp"
#include "gc/lowmem/lowmemCardTable.hpp"
#include "gc/lowmem/lowmemHeap.inline.hpp"
#include "gc/lowmem/lowmemYoungCollector.hpp"
#include "gc/shared/collectedHeap.inline.hpp"
#include "gc/shared/continuationGCSupport.inline.hpp"
#include "gc/shared/gc_globals.hpp"
#include "gc/shared/gcId.hpp"
#include "gc/shared/gcTraceTime.inline.hpp"
#include "gc/shared/isGCActiveMark.hpp"
#include "gc/shared/oopStorageSet.inline.hpp"
#include "gc/shared/oopStorageSetParState.inline.hpp"
#include "gc/shared/partialArraySplitter.inline.hpp"
#include "gc/shared/partialArrayState.hpp"
#include "gc/shared/referenceProcessor.hpp"
#include "gc/shared/referenceProcessorPhaseTimes.hpp"
#include "gc/shared/scavengableNMethods.hpp"
#include "gc/shared/taskqueue.inline.hpp"
#include "gc/shared/taskTerminator.hpp"
#include "gc/shared/weakProcessor.inline.hpp"
#include "gc/shared/workerUtils.hpp"
#include "logging/log.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/resourceArea.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/compressedOops.inline.hpp"
#include "oops/objArrayOop.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/atomic.hpp"
#include "runtime/mutex.hpp"
#include "runtime/os.hpp"
#include "runtime/prefetch.inline.hpp"
#include "runtime/threads.hpp"
#include "services/memoryService.hpp"
#include "utilities/align.hpp"
#include "utilities/copy.hpp"

using LowmemYoungTaskQueue    = OverflowTaskQueue<ScannerTask, mtGC>;
using LowmemYoungTaskQueueSet = GenericTaskQueueSet<LowmemYoungTaskQueue, mtGC>;

class LowmemYoungEvacState;

// 8-slot PREFETCHW ring buffer closure for narrowOop* (from TinyGC) +
// templated card-marking for Old/YoungLarge objects.
template <bool MarkCard>
class LowmemYoungScanClosure : public BasicOopIterateClosure {
  static constexpr uint RingSize = 8;
  static constexpr uint RingMask = RingSize - 1;

  LowmemYoungEvacState* _state;
  narrowOop* _ring[RingSize];
  uint       _ring_head;
  uint       _ring_tail;

public:
  LowmemYoungScanClosure(LowmemYoungEvacState* state, ReferenceDiscoverer* rd) :
      BasicOopIterateClosure(rd),
      _state(state),
      _ring_head(0),
      _ring_tail(0) {}

  void set_ref_discoverer(ReferenceDiscoverer* rd) {
    set_ref_discoverer_internal(rd);
  }

  inline void flush_ring();

  template <typename T> inline void do_oop_work(T* p);
  void do_oop(oop* p) override;
  void do_oop(narrowOop* p) override;
};

class LowmemYoungRootClosure : public OopClosure {
  LowmemYoungEvacState* _state;

public:
  explicit LowmemYoungRootClosure(LowmemYoungEvacState* state) : _state(state) {}

  template <typename T> inline void do_oop_work(T* p);
  void do_oop(oop* p) override;
  void do_oop(narrowOop* p) override;
};

// Per-worker Minor GC evacuation state.
class LowmemYoungEvacState : public CHeapObj<mtGC> {
  LowmemHeap*             _heap;
  LowmemRegionManager*    _rm;
  LowmemCardTable*        _card_table;
  LowmemBlockOffsetTable* _bot;
  Mutex*                  _alloc_lock;
  uint                    _worker_id;
  uint                    _num_workers;
  uint                    _tenuring_threshold;

  LowmemYoungTaskQueue    _task_queue;
  PartialArraySplitter    _partial_array_splitter;

  LowmemYoungScanClosure<false> _scan_to_young;
  LowmemYoungScanClosure<true>  _scan_from_old;
  LowmemYoungRootClosure        _root_closure;

  LowmemRegionDesc* _to_small;
  LowmemRegionDesc* _old_small;
  LowmemRegionDesc* _old_medium;

  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> _new_to_regions;
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> _new_old_regions;

  size_t _survived_young_bytes;
  size_t _promoted_old_bytes;

  LowmemRegionDesc* get_to_small() {
    MutexLocker ml(_alloc_lock, Mutex::_no_safepoint_check_flag);
    LowmemRegionDesc* r = _rm->allocate_small_region(LowmemRegionDesc::Young);
    guarantee(r != nullptr, "LowmemGC Minor GC: out of To-Small regions");
    _rm->set_region_fast_attr(r, LowmemAttrToSurvivor);
    _new_to_regions.append(r);
    return r;
  }

  LowmemRegionDesc* get_old_small() {
    MutexLocker ml(_alloc_lock, Mutex::_no_safepoint_check_flag);
    GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* pool = _heap->reusable_old_small();
    if (!pool->is_empty()) {
      return pool->pop();
    }
    LowmemRegionDesc* r = _rm->allocate_small_region(LowmemRegionDesc::Old);
    guarantee(r != nullptr, "LowmemGC Minor GC: out of Old-Small regions");
    _new_old_regions.append(r);
    return r;
  }

  LowmemRegionDesc* get_old_medium() {
    MutexLocker ml(_alloc_lock, Mutex::_no_safepoint_check_flag);
    GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* pool = _heap->reusable_old_medium();
    if (!pool->is_empty()) {
      return pool->pop();
    }
    LowmemRegionDesc* r = _rm->allocate_medium_region(LowmemRegionDesc::Old);
    guarantee(r != nullptr, "LowmemGC Minor GC: out of Old-Medium regions");
    _new_old_regions.append(r);
    return r;
  }

  inline HeapWord* allocate_dest(bool is_small_obj,
                                 bool promote_to_old,
                                 size_t word_sz,
                                 LowmemRegionDesc** out_region) {
    if (!promote_to_old) {
      assert(is_small_obj, "only Small objects copy to To-Survivor");
      if (_to_small != nullptr) {
        HeapWord* res = _to_small->allocate_stw(word_sz);
        if (res != nullptr) {
          *out_region = _to_small;
          return res;
        }
      }
      _to_small = get_to_small();
      HeapWord* res = _to_small->allocate_stw(word_sz);
      guarantee(res != nullptr, "LowmemGC Minor GC: fresh To-Small cannot fit %zu words", word_sz);
      *out_region = _to_small;
      return res;
    }

    if (is_small_obj) {
      if (_old_small != nullptr) {
        HeapWord* res = _old_small->allocate_stw(word_sz);
        if (res != nullptr) {
          *out_region = _old_small;
          return res;
        }
      }
      _old_small = get_old_small();
      HeapWord* res = _old_small->allocate_stw(word_sz);
      guarantee(res != nullptr, "LowmemGC Minor GC: fresh Old-Small cannot fit %zu words", word_sz);
      *out_region = _old_small;
      return res;
    } else {
      if (_old_medium != nullptr) {
        HeapWord* res = _old_medium->allocate_stw(word_sz);
        if (res != nullptr) {
          *out_region = _old_medium;
          return res;
        }
      }
      _old_medium = get_old_medium();
      HeapWord* res = _old_medium->allocate_stw(word_sz);
      guarantee(res != nullptr, "LowmemGC Minor GC: fresh Old-Medium cannot fit %zu words", word_sz);
      *out_region = _old_medium;
      return res;
    }
  }

  inline void undo_dest(LowmemRegionDesc* dst_region, HeapWord* dst, size_t word_sz) {
    dst_region->undo_allocate_stw(dst, word_sz);
  }

  inline void scan_object_fields(oop obj) {
    LowmemRegionDesc* r = _rm->head_region_for(obj);
    if (r->is_old() || r->is_large()) {
      obj->oop_iterate(&_scan_from_old);
      _scan_from_old.flush_ring();
    } else {
      obj->oop_iterate(&_scan_to_young);
      _scan_to_young.flush_ring();
    }
  }

  inline void process_array_chunk(objArrayOop arr, size_t start, size_t end) {
    LowmemRegionDesc* r = _rm->head_region_for(arr);
    if (r->is_old() || r->is_large()) {
      arr->oop_iterate_elements_range(&_scan_from_old,
                                      checked_cast<int>(start),
                                      checked_cast<int>(end));
      _scan_from_old.flush_ring();
    } else {
      arr->oop_iterate_elements_range(&_scan_to_young,
                                      checked_cast<int>(start),
                                      checked_cast<int>(end));
      _scan_to_young.flush_ring();
    }
  }

  inline void do_partial_array(PartialArrayState* state, bool stolen) {
    PartialArraySplitter::Claim claim = _partial_array_splitter.claim(state, &_task_queue, stolen);
    process_array_chunk(claim._array, claim._start, claim._end);
  }

  inline void process_task(ScannerTask task, bool stolen) {
    if (task.is_partial_array_state()) {
      do_partial_array(task.to_partial_array_state(), stolen);
      return;
    }
    oop obj = task.to_oop();
    if (obj->is_objArray()) {
      objArrayOop arr = objArrayOop(obj);
      const int len = arr->length();
      if (len > 0) {
        const size_t stride = clamp<size_t>((len + _num_workers - 1) / _num_workers,
                                            ArrayMarkingMinStride,
                                            ObjArrayMarkingStride);
        PartialArraySplitter::Claim chunk =
            _partial_array_splitter.start(&_task_queue, arr, len, stride);
        process_array_chunk(chunk._array, chunk._start, chunk._end);
      }
      return;
    }
    scan_object_fields(obj);
  }

public:
  LowmemYoungEvacState(LowmemHeap* heap,
                       Mutex* alloc_lock,
                       uint worker_id,
                       uint num_workers,
                       uint tenuring_threshold) :
      _heap(heap),
      _rm(heap->region_manager()),
      _card_table(heap->card_table()),
      _bot(heap->bot()),
      _alloc_lock(alloc_lock),
      _worker_id(worker_id),
      _num_workers(num_workers),
      _tenuring_threshold(tenuring_threshold),
      _task_queue(),
      _partial_array_splitter(num_workers),
      _scan_to_young(this, heap->young_ref_processor()),
      _scan_from_old(this, heap->young_ref_processor()),
      _root_closure(this),
      _to_small(nullptr),
      _old_small(nullptr),
      _old_medium(nullptr),
      _new_to_regions(8),
      _new_old_regions(8),
      _survived_young_bytes(0),
      _promoted_old_bytes(0) {}

  LowmemHeap* heap() const { return _heap; }
  LowmemRegionManager* rm() const { return _rm; }
  LowmemCardTable* card_table() const { return _card_table; }
  LowmemYoungTaskQueue* task_queue() { return &_task_queue; }
  LowmemYoungScanClosure<true>* scan_from_old() { return &_scan_from_old; }
  LowmemYoungRootClosure* root_closure() { return &_root_closure; }

  size_t survived_young_bytes() const { return _survived_young_bytes; }
  size_t promoted_old_bytes()   const { return _promoted_old_bytes; }

  LowmemRegionDesc* current_old_small()  const { return _old_small; }
  LowmemRegionDesc* current_old_medium() const { return _old_medium; }
  const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>& new_to_regions()  const { return _new_to_regions; }
  const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>& new_old_regions() const { return _new_old_regions; }

  void set_ref_discoverer(ReferenceDiscoverer* rd) {
    _scan_to_young.set_ref_discoverer(rd);
    _scan_from_old.set_ref_discoverer(rd);
  }

  // Copy a Young CSet object to To-Survivor (Small) or Old (Small/Medium).
  // Compact Object Headers safe: extracts Klass* from snapshot old_mark before CAS.
  inline oop copy_to_survivor_or_old(oop old) {
    markWord old_mark = old->mark();
    if (old_mark.is_forwarded()) {
      return old->forwardee(old_mark);
    }

    Klass* klass = UseCompactObjectHeaders ? old_mark.klass() : old->klass();
    const size_t word_sz = old->size_given_klass(klass);
    uint age = old_mark.age();

    LowmemRegionDesc* src_region = _rm->head_region_for(old);
    const bool is_small_obj = src_region->is_small();
    const bool promote_to_old = !is_small_obj || (age >= _tenuring_threshold);

    LowmemRegionDesc* dst_region = nullptr;
    HeapWord* dst = allocate_dest(is_small_obj, promote_to_old, word_sz, &dst_region);
    Prefetch::write(dst, PrefetchCopyIntervalInBytes);
    Copy::aligned_disjoint_words(cast_from_oop<HeapWord*>(old), dst, word_sz);
    oop new_obj = cast_to_oop(dst);

    oop forward_ptr = old->forward_to_atomic(new_obj, old_mark, memory_order_relaxed);
    if (forward_ptr != nullptr) {
      undo_dest(dst_region, dst, word_sz);
      return forward_ptr;
    }

    size_t bytes = word_sz * HeapWordSize;
    dst_region->add_live_bytes(bytes);

    if (!promote_to_old) {
      if (age < markWord::max_age) {
        new_obj->incr_age();
      }
      _survived_young_bytes += bytes;
    } else {
      _bot->update_for_block(dst, dst + word_sz);
      _promoted_old_bytes += bytes;
    }

    if (!klass->is_typeArray_klass()) {
      if (!klass->is_array_klass()) {
        ContinuationGCSupport::transform_stack_chunk(new_obj, klass);
      }
      _task_queue.push(ScannerTask(new_obj));
    }
    return new_obj;
  }

  // Handle a reference into a YoungLarge span (zero-copy eager reclaim!).
  inline void mark_young_large(oop obj) {
    LowmemRegionDesc* r = _rm->head_region_for(obj);
    if (r->try_mark_young_large()) {
      if (r->is_large_pointer_bearing()) {
        // Clear any dirty cards before scanning with _scan_from_old so only
        // live Young references inside this objArray/StackChunk get re-dirtied.
        _card_table->clear_range(r->bottom(), r->end());
        if (!obj->is_array()) {
          ContinuationGCSupport::transform_stack_chunk(obj, obj->klass());
        }
        _task_queue.push(ScannerTask(obj));
      }
    }
  }

  template <typename T, bool MarkCard>
  inline void do_oop_evac(T* p) {
    T raw = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(raw)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(raw);
    LowmemFastAttr attr = _rm->fast_attr_for(obj);
    if (attr == LowmemAttrNotInCSet) {
      return;
    }
    if (attr == LowmemAttrInCSet) {
      oop new_obj = copy_to_survivor_or_old(obj);
      RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
      if (MarkCard && _rm->fast_attr_for(new_obj) == LowmemAttrToSurvivor) {
        _card_table->inline_write_ref_field_gc(p);
      }
      return;
    }
    if (attr == LowmemAttrYoungLarge) {
      mark_young_large(obj);
      if (MarkCard) {
        _card_table->inline_write_ref_field_gc(p);
      }
      return;
    }
    // LowmemAttrToSurvivor
    if (MarkCard) {
      _card_table->inline_write_ref_field_gc(p);
    }
  }

  void drain_local() {
    ScannerTask task;
    while (_task_queue.pop_overflow(task) || _task_queue.pop_local(task)) {
      process_task(task, false);
    }
  }

  void complete_evacuation(LowmemYoungTaskQueueSet* queues, TaskTerminator* terminator) {
    uint seed = _worker_id + 17;
    for (;;) {
      drain_local();
      if (_num_workers <= 1 || terminator == nullptr) {
        break;
      }
      ScannerTask stolen;
      if (queues->steal(_worker_id, stolen)) {
        process_task(stolen, true);
        continue;
      }
      if (terminator->offer_termination()) {
        break;
      }
      (void)seed;
    }
  }
};

template <bool MarkCard>
inline void LowmemYoungScanClosure<MarkCard>::flush_ring() {
  while (_ring_tail != _ring_head) {
    narrowOop* slot = _ring[_ring_tail & RingMask];
    _ring_tail++;
    _state->do_oop_evac<narrowOop, MarkCard>(slot);
  }
}

template <bool MarkCard>
template <typename T>
inline void LowmemYoungScanClosure<MarkCard>::do_oop_work(T* p) {
  _state->do_oop_evac<T, MarkCard>(p);
}

template <bool MarkCard>
void LowmemYoungScanClosure<MarkCard>::do_oop(oop* p) {
  do_oop_work(p);
}

template <bool MarkCard>
void LowmemYoungScanClosure<MarkCard>::do_oop(narrowOop* p) {
  narrowOop raw = RawAccess<>::oop_load(p);
  if (CompressedOops::is_null(raw)) {
    return;
  }
  oop obj = CompressedOops::decode_not_null(raw);
  LowmemFastAttr attr = _state->rm()->fast_attr_for(obj);
  if (attr == LowmemAttrNotInCSet) {
    return;
  }
  if (attr == LowmemAttrInCSet) {
    Prefetch::write(cast_from_oop<void*>(obj), 0);
    _ring[_ring_head & RingMask] = p;
    _ring_head++;
    if (_ring_head - _ring_tail == RingSize) {
      narrowOop* slot = _ring[_ring_tail & RingMask];
      _ring_tail++;
      _state->do_oop_evac<narrowOop, MarkCard>(slot);
    }
    return;
  }
  if (attr == LowmemAttrYoungLarge) {
    _state->mark_young_large(obj);
    if (MarkCard) {
      _state->card_table()->inline_write_ref_field_gc(p);
    }
    return;
  }
  if (MarkCard) {
    _state->card_table()->inline_write_ref_field_gc(p);
  }
}

template <typename T>
inline void LowmemYoungRootClosure::do_oop_work(T* p) {
  _state->do_oop_evac<T, false>(p);
}

void LowmemYoungRootClosure::do_oop(oop* p)       { do_oop_work(p); }
void LowmemYoungRootClosure::do_oop(narrowOop* p) { do_oop_work(p); }

// ---------------------------------------------------------------------------
// Dirty card scanning of Old regions using 32-byte unrolled XOR scanner
// ---------------------------------------------------------------------------

static void scan_old_region_cards(LowmemRegionDesc* r,
                                  LowmemCardTable* ct,
                                  LowmemBlockOffsetTable* bot,
                                  LowmemYoungEvacState* state) {
  HeapWord* bottom = r->bottom();
  HeapWord* limit  = r->saved_top();
  if (bottom >= limit) {
    return;
  }

  // Large Old regions: primitive typeArrays are skipped with ZERO card reads!
  if (r->is_large()) {
    if (!r->is_large_pointer_bearing()) {
      return;
    }
    oop obj = cast_to_oop(bottom);
    CardTable::CardValue* start_card = ct->byte_for(bottom);
    CardTable::CardValue* end_card   = ct->byte_after(limit - 1);
    CardTable::CardValue* first_dirty = LowmemCardTable::find_first_dirty_card(start_card, end_card);
    if (first_dirty >= end_card) {
      return;
    }

    if (!obj->is_objArray()) {
      ct->clear_range(bottom, limit);
      obj->oop_iterate(state->scan_from_old());
      state->scan_from_old()->flush_ring();
      return;
    }

    // Precise dirty-card run scanning for objArray Large regions.
    CardTable::CardValue* cur = first_dirty;
    while (cur < end_card) {
      CardTable::CardValue* run_end = LowmemCardTable::find_first_clean_card(cur, end_card);
      HeapWord* addr_l = MAX2(bottom, ct->addr_for(cur));
      HeapWord* addr_r = MIN2(limit, ct->addr_for(run_end));
      memset(cur, CardTable::clean_card_val(), pointer_delta(run_end, cur, sizeof(CardTable::CardValue)));
      obj->oop_iterate(state->scan_from_old(), MemRegion(addr_l, addr_r));
      state->scan_from_old()->flush_ring();
      cur = LowmemCardTable::find_first_dirty_card(run_end, end_card);
    }
    return;
  }

  // Small / Medium Old regions: 32-byte unrolled dirty card scan + BOT + 1-entry cache.
  CardTable::CardValue* start_card = ct->byte_for(bottom);
  CardTable::CardValue* end_card   = ct->byte_after(limit - 1);
  CardTable::CardValue* cur = LowmemCardTable::find_first_dirty_card(start_card, end_card);
  if (cur >= end_card) {
    return;
  }

  HeapWord* cached_obj_start = nullptr;
  HeapWord* cached_obj_end   = nullptr;

  while (cur < end_card) {
    CardTable::CardValue* run_end = LowmemCardTable::find_first_clean_card(cur, end_card);
    HeapWord* addr_l = MAX2(bottom, ct->addr_for(cur));
    HeapWord* addr_r = MIN2(limit, ct->addr_for(run_end));

    memset(cur, CardTable::clean_card_val(), pointer_delta(run_end, cur, sizeof(CardTable::CardValue)));

    HeapWord* p;
    if (cached_obj_start != nullptr && addr_l < cached_obj_end) {
      p = cached_obj_start;
    } else {
      p = bot->block_start(addr_l);
    }

    while (p < addr_r) {
      oop obj = cast_to_oop(p);
      size_t sz = obj->size();
      HeapWord* p_end = p + sz;
      if (!obj->is_typeArray()) {
        if (obj->is_objArray()) {
          HeapWord* slice_l = MAX2(p, addr_l);
          HeapWord* slice_r = MIN2(p_end, addr_r);
          obj->oop_iterate(state->scan_from_old(), MemRegion(slice_l, slice_r));
        } else {
          // Non-objArray cards can be marked imprecisely on object header: scan whole object.
          obj->oop_iterate(state->scan_from_old());
        }
        state->scan_from_old()->flush_ring();
      }
      cached_obj_start = p;
      cached_obj_end   = p_end;
      p = p_end;
    }

    // If last object extended past addr_r, advance past clean/scanned cards it covered.
    CardTable::CardValue* next_start = run_end;
    if (p > addr_r && p < limit) {
      CardTable::CardValue* covered = ct->byte_for(p);
      if (covered > next_start && !cast_to_oop(cached_obj_start)->is_objArray()) {
        // Clear any remaining dirty cards strictly inside the already fully-scanned non-objArray.
        CardTable::CardValue* clear_to = MIN2(covered, end_card);
        if (clear_to > run_end) {
          // Only clear cards that do not also contain the start of the next object.
          CardTable::CardValue* safe_to = (ct->addr_for(clear_to) == p) ? clear_to : (clear_to - 1);
          if (safe_to > run_end) {
            memset(run_end, CardTable::clean_card_val(),
                   pointer_delta(safe_to, run_end, sizeof(CardTable::CardValue)));
            next_start = safe_to;
          }
        }
      }
    }

    cur = LowmemCardTable::find_first_dirty_card(next_start, end_card);
  }
}

// ---------------------------------------------------------------------------
// CLD scanning closure for Minor GC (only modified CLDs)
// ---------------------------------------------------------------------------

class LowmemYoungCLDOopClosure : public OopClosure {
  LowmemYoungEvacState* _state;
  bool                  _has_young_ref;

  template <typename T>
  inline void do_oop_work(T* p) {
    T raw = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(raw)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(raw);
    LowmemFastAttr attr = _state->rm()->fast_attr_for(obj);
    if (attr == LowmemAttrInCSet) {
      obj = _state->copy_to_survivor_or_old(obj);
      RawAccess<IS_NOT_NULL>::oop_store(p, obj);
      if (_state->rm()->fast_attr_for(obj) == LowmemAttrToSurvivor) {
        _has_young_ref = true;
      }
    } else if (attr == LowmemAttrYoungLarge) {
      _state->mark_young_large(obj);
      _has_young_ref = true;
    } else if (attr == LowmemAttrToSurvivor) {
      _has_young_ref = true;
    }
  }

public:
  explicit LowmemYoungCLDOopClosure(LowmemYoungEvacState* state) :
      _state(state), _has_young_ref(false) {}

  void reset() { _has_young_ref = false; }
  bool has_young_ref() const { return _has_young_ref; }

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

class LowmemYoungCLDClosure : public CLDClosure {
  LowmemYoungCLDOopClosure _oop_cl;

public:
  explicit LowmemYoungCLDClosure(LowmemYoungEvacState* state) : _oop_cl(state) {}

  void do_cld(ClassLoaderData* cld) override {
    if (!cld->has_modified_oops()) {
      return;
    }
    _oop_cl.reset();
    cld->oops_do(&_oop_cl, ClassLoaderData::_claim_none, true /* clear_modified */);
    if (_oop_cl.has_young_ref()) {
      cld->record_modified_oops();
    }
  }
};

// ---------------------------------------------------------------------------
// Parallel Minor GC root + dirty-card evacuation task
// ---------------------------------------------------------------------------

class LowmemYoungEvacTask : public WorkerTask {
  LowmemHeap*                                        _heap;
  LowmemYoungEvacState**                             _states;
  LowmemYoungTaskQueueSet*                           _queues;
  const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* _old_regions;
  Atomic<int>                                        _next_old;
  Atomic<bool>                                       _cld_claimed;
  Atomic<bool>                                       _nmethods_claimed;
  OopStorageSetStrongParState<false, false>          _strong_oop_storage_par_state;
  TaskTerminator                                     _terminator;

public:
  LowmemYoungEvacTask(LowmemHeap* heap,
                      LowmemYoungEvacState** states,
                      LowmemYoungTaskQueueSet* queues,
                      const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* old_regions,
                      uint num_workers) :
      WorkerTask("LowmemGC Minor Evac"),
      _heap(heap),
      _states(states),
      _queues(queues),
      _old_regions(old_regions),
      _next_old(0),
      _cld_claimed(false),
      _nmethods_claimed(false),
      _strong_oop_storage_par_state(),
      _terminator(num_workers, queues) {}

  void work(uint worker_id) override {
    LowmemYoungEvacState* state = _states[worker_id];
    LowmemYoungRootClosure* root_cl = state->root_closure();
    NMethodToOopClosure nmethod_cl(root_cl, NMethodToOopClosure::FixRelocations);

    // 1. Thread stacks (parallel).
    Threads::possibly_parallel_oops_do(true, root_cl, nullptr);

    // 2. Strong OopStorages (parallel).
    _strong_oop_storage_par_state.oops_do(root_cl);

    // 3. Modified CLDs (single-claimed).
    if (!_cld_claimed.load_relaxed() &&
        _cld_claimed.compare_set(false, true, memory_order_relaxed)) {
      LowmemYoungCLDClosure cld_cl(state);
      ClassLoaderDataGraph::cld_do(&cld_cl);
    }

    // 4. Scavengable nmethods (single-claimed).
    if (!_nmethods_claimed.load_relaxed() &&
        _nmethods_claimed.compare_set(false, true, memory_order_relaxed)) {
      ScavengableNMethods::nmethods_do(&nmethod_cl);
    }

    // 5. Dirty cards in pre-existing Old regions (dynamically claimed).
    LowmemCardTable* ct = _heap->card_table();
    LowmemBlockOffsetTable* bot = _heap->bot();
    int total_old = _old_regions->length();
    for (;;) {
      int idx = _next_old.fetch_then_add(1, memory_order_relaxed);
      if (idx >= total_old) {
        break;
      }
      scan_old_region_cards(_old_regions->at(idx), ct, bot, state);
      state->drain_local();
    }

    // 6. Work-stealing transitive evacuation completion.
    state->complete_evacuation(_queues, &_terminator);
  }
};

// ---------------------------------------------------------------------------
// Parallel ReferenceProcessor proxy task for Minor GC
// ---------------------------------------------------------------------------

class LowmemYoungRefProcProxyTask : public RefProcProxyTask {
  LowmemHeap*              _heap;
  LowmemYoungEvacState**   _states;
  LowmemYoungTaskQueueSet* _queues;
  TaskTerminator           _terminator;

  class KeepAliveClosure : public OopClosure {
    LowmemYoungEvacState* _state;

    template <typename T>
    inline void do_oop_work(T* p) {
      T raw = RawAccess<>::oop_load(p);
      if (CompressedOops::is_null(raw)) {
        return;
      }
      oop obj = CompressedOops::decode_not_null(raw);
      LowmemHeap* heap = _state->heap();
      LowmemRegionManager* rm = _state->rm();
      LowmemFastAttr attr = rm->fast_attr_for(obj);
      if (attr == LowmemAttrInCSet) {
        obj = _state->copy_to_survivor_or_old(obj);
        RawAccess<IS_NOT_NULL>::oop_store(p, obj);
      } else if (attr == LowmemAttrYoungLarge) {
        _state->mark_young_large(obj);
      }
      if (heap->is_in_reserved(p) &&
          rm->head_region_for(p)->is_old() &&
          rm->head_region_for(obj)->is_young()) {
        _state->card_table()->inline_write_ref_field_gc(p);
      }
    }

  public:
    explicit KeepAliveClosure(LowmemYoungEvacState* state) : _state(state) {}
    void do_oop(oop* p) override       { do_oop_work(p); }
    void do_oop(narrowOop* p) override { do_oop_work(p); }
  };

  class EnqueueDiscoveredClosure : public EnqueueDiscoveredFieldClosure {
    LowmemHeap* _heap;

  public:
    explicit EnqueueDiscoveredClosure(LowmemHeap* heap) : _heap(heap) {}

    void enqueue(HeapWord* discovered_field_addr, oop value) override {
      RawAccess<>::oop_store(discovered_field_addr, value);
      if (value != nullptr &&
          _heap->is_in_reserved(discovered_field_addr) &&
          _heap->region_manager()->head_region_for(discovered_field_addr)->is_old() &&
          _heap->is_in_young(value)) {
        _heap->card_table()->inline_write_ref_field_gc(discovered_field_addr);
      }
    }
  };

  class CompleteGCClosure : public VoidClosure {
    LowmemYoungEvacState*    _state;
    LowmemYoungTaskQueueSet* _queues;
    TaskTerminator*          _terminator;

  public:
    CompleteGCClosure(LowmemYoungEvacState* state,
                      LowmemYoungTaskQueueSet* queues,
                      TaskTerminator* terminator) :
        _state(state), _queues(queues), _terminator(terminator) {}

    void do_void() override {
      _state->complete_evacuation(_queues, _terminator);
    }
  };

public:
  LowmemYoungRefProcProxyTask(LowmemHeap* heap,
                              LowmemYoungEvacState** states,
                              LowmemYoungTaskQueueSet* queues,
                              uint max_workers) :
      RefProcProxyTask("LowmemGC Minor RefProc", max_workers),
      _heap(heap),
      _states(states),
      _queues(queues),
      _terminator(max_workers, queues) {}

  void prepare_run_task_hook() override {
    _terminator.reset_for_reuse(_queue_count);
  }

  void work(uint worker_id) override {
    uint idx = (_tm == RefProcThreadModel::Single) ? 0 : worker_id;
    LowmemYoungEvacState* state = _states[idx];
    state->set_ref_discoverer(nullptr);

    LowmemYoungIsAliveClosure is_alive;
    KeepAliveClosure keep_alive(state);
    EnqueueDiscoveredClosure enqueue(_heap);
    CompleteGCClosure complete_gc(state, _queues,
                                  (_tm == RefProcThreadModel::Single) ? nullptr : &_terminator);
    _rp_task->rp_work(worker_id, &is_alive, &keep_alive, &enqueue, &complete_gc);
  }
};

class LowmemYoungAdjustWeakRootClosure : public OopClosure {
  LowmemRegionManager* _rm;

  template <typename T>
  inline void do_oop_work(T* p) {
    T raw = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(raw)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(raw);
    if (_rm->fast_attr_for(obj) == LowmemAttrInCSet) {
      assert(obj->is_forwarded(), "live weak root in young cset must be forwarded");
      oop new_obj = obj->forwardee();
      RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
    }
  }

public:
  explicit LowmemYoungAdjustWeakRootClosure(LowmemRegionManager* rm) : _rm(rm) {}
  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

// Pad a partially-filled Old promotion region to a card boundary for safe reuse
// in subsequent Minor GCs (from RegionGC).
static bool prepare_old_region_for_reuse(LowmemRegionDesc* r, LowmemBlockOffsetTable* bot) {
  if (r == nullptr || r->free_bytes() < r->capacity_bytes() / 4) {
    return false;
  }
  HeapWord* top = r->top();
  HeapWord* card_aligned = align_up(top, CardTable::card_size());
  if (card_aligned > r->end()) {
    return false;
  }
  if (card_aligned > top) {
    size_t pad_words = pointer_delta(card_aligned, top);
    if (pad_words < CollectedHeap::min_fill_size()) {
      card_aligned += CardTable::card_size_in_words();
      if (card_aligned > r->end()) {
        return false;
      }
      pad_words = pointer_delta(card_aligned, top);
    }
    CollectedHeap::fill_with_objects(top, pad_words);
    HeapWord* cur = top;
    while (cur < card_aligned) {
      size_t sz = cast_to_oop(cur)->size();
      bot->update_for_block(cur, cur + sz);
      cur += sz;
    }
    r->set_top(card_aligned);
  }
  return r->free_bytes() >= r->capacity_bytes() / 4;
}

// ---------------------------------------------------------------------------
// LowmemYoungCollector::collect()
// ---------------------------------------------------------------------------

LowmemYoungCollector::LowmemYoungCollector(LowmemHeap* heap) :
    _heap(heap),
    _from_young_regions(32),
    _young_large_regions(16),
    _old_regions(64) {}

bool LowmemYoungCollector::collect() {
  LowmemRegionManager* rm = _heap->region_manager();
  LowmemBlockOffsetTable* bot = _heap->bot();
  LowmemCardTable* ct = _heap->card_table();
  WorkerThreads* workers = _heap->workers();
  const uint num_workers = workers->active_workers();

  // Reclaim any non-in-flight queued pending-disclaim granules so pre-check sees all free runs.
  rm->reclaim_queued_pending_at_safepoint();

  // Pre-check: count unpinned Young Small & Medium regions and Young Large regions.
  uint32_t young_small_count = 0;
  uint32_t young_medium_count = 0;
  uint32_t young_large_count = 0;
  size_t young_small_bytes = 0;

  auto count_young = [&](LowmemRegionDesc* r) {
    if (!r->is_young()) {
      return;
    }
    if (r->is_large()) {
      young_large_count++;
      return;
    }
    if (!r->is_pinned()) {
      if (r->is_small()) {
        young_small_count++;
        young_small_bytes += r->used_bytes();
      } else if (r->is_medium()) {
        young_medium_count++;
        young_small_bytes += r->used_bytes();
      }
    }
  };
  rm->regions_do(count_young);

  if (young_small_count == 0 && young_medium_count == 0 && young_large_count == 0) {
    return false;
  }

  // Exact contiguous-run worst-case guarantee (fixes RegionGC Bug #2 & #3!):
  // Only reserve destination runs for size classes actually present in Young,
  // using exact worst-case packing bounds + per-worker exclusive destination slack.
  uint32_t small_needed = (young_small_count > 0)
      ? (young_small_count + (young_small_count + 1) / 2 + 2 * num_workers + 2)
      : 0;
  size_t med_min_fill = rm->medium_bytes() - LowmemMediumObjectLimit;
  uint32_t medium_needed = (young_medium_count > 0)
      ? (uint32_t)(((size_t)young_medium_count * rm->medium_bytes() + med_min_fill - 1) / med_min_fill)
        + num_workers + 1
      : 0;
  uint32_t total_low_granules_needed =
      small_needed * rm->small_granules() + medium_needed * rm->medium_granules();

  uint32_t avail_small_runs  = rm->count_contiguous_low_runs(rm->small_granules());
  uint32_t avail_medium_runs = rm->count_contiguous_low_runs(rm->medium_granules());

  if ((young_small_count > 0 && avail_small_runs < small_needed) ||
      (young_medium_count > 0 && avail_medium_runs < medium_needed) ||
      (avail_small_runs * rm->small_granules() < total_low_granules_needed)) {
    log_debug(gc, ergo)("LowmemGC Minor GC deferred to Full GC: need %u small + %u medium runs "
                        "(avail small=%u, medium=%u)",
                        small_needed, medium_needed, avail_small_runs, avail_medium_runs);
    return false;
  }

  // Minor GC committed!
  jlong pause_start_ns = os::javaTimeNanos();
  GCIdMark gc_id_mark;
  IsSTWGCActiveMark active_mark;
  SvcGCMarker svcm(SvcGCMarker::MINOR);
  TraceMemoryManagerStats tms(_heap->young_memory_manager(), _heap->gc_cause(), "end of minor GC");
  GCTraceTime(Info, gc) tm("Pause Young", nullptr, _heap->gc_cause(), true);

  STWGCTimer* timer = _heap->gc_timer();
  timer->register_gc_start();
  _heap->young_gc_tracer()->report_gc_start(_heap->gc_cause(), timer->gc_start());
  _heap->increment_total_collections(false /* full */);

  size_t used_before = _heap->used();
  size_t cap_before  = _heap->capacity();

  _heap->ensure_parsability(true /* retire_tlabs */);
  _heap->clear_active_alloc_regions();
  if (VerifyBeforeGC) {
    Universe::verify("Before GC");
  }

  // Partition regions into From-Young, YoungLarge, and Old.
  auto partition = [&](LowmemRegionDesc* r) {
    if (r->is_young()) {
      if (r->is_large()) {
        // Classify fresh Large object once on its first Minor GC (from TinyGC).
        if (r->is_fresh_large()) {
          oop obj = cast_to_oop(r->bottom());
          r->set_large_pointer_bearing(!obj->is_typeArray());
          r->set_fresh_large(false);
        }
        uint tenure_limit = r->is_large_pointer_bearing() ? 1u : LowmemLargeTenuringThreshold;
        if (r->is_pinned() || r->age() >= tenure_limit) {
          // Promote Large region to Old in-place.
          r->set_generation(LowmemRegionDesc::Old);
          r->set_saved_top(r->top());
          if (r->is_large_pointer_bearing()) {
            ct->dirty_range(r->bottom(), r->top());
            _old_regions.append(r);
          }
          // Primitive Old Large regions keep card pages untouched (0 B RSS).
        } else {
          // Eligible for zero-copy eager YoungLarge reclaim!
          r->clear_large_marked();
          rm->set_region_fast_attr(r, LowmemAttrYoungLarge);
          _young_large_regions.append(r);
        }
      } else if (r->is_pinned()) {
        // JNI-pinned Young region: promote in-place to Old, transforming any
        // Loom StackChunks inside (fixes RegionGC Bug #5!).
        r->set_generation(LowmemRegionDesc::Old);
        HeapWord* cur = r->parse_start();
        HeapWord* lim = r->top();
        while (cur < lim) {
          oop obj = cast_to_oop(cur);
          Klass* k = obj->klass();
          if (!k->is_array_klass()) {
            ContinuationGCSupport::transform_stack_chunk(obj, k);
          }
          cur += obj->size_given_klass(k);
        }
        bot->rebuild_for_region(r);
        ct->dirty_range(r->bottom(), r->top());
        r->set_saved_top(r->top());
        _old_regions.append(r);
      } else {
        r->set_in_cset(true);
        rm->set_region_fast_attr(r, LowmemAttrInCSet);
        _from_young_regions.append(r);
      }
    } else {
      r->set_saved_top(r->top());
      _old_regions.append(r);
    }
  };
  rm->regions_do(partition);

  // Prepare per-worker evacuation states and ReferenceProcessor.
  Mutex alloc_lock(Mutex::nosafepoint, "LowmemGC_MinorAlloc_lock");
  LowmemYoungTaskQueueSet queues(num_workers);
  LowmemYoungEvacState** states = NEW_C_HEAP_ARRAY(LowmemYoungEvacState*, num_workers, mtGC);
  uint tenuring_threshold = _heap->effective_tenuring_threshold();
  for (uint i = 0; i < num_workers; i++) {
    states[i] = new LowmemYoungEvacState(_heap, &alloc_lock, i, num_workers, tenuring_threshold);
    queues.register_queue(i, states[i]->task_queue());
  }

  ReferenceProcessor* rp = _heap->young_ref_processor();
  rp->start_discovery(false);

  COMPILER2_PRESENT(DerivedPointerTable::clear());

  // Phase 1: Parallel roots + dirty-card scan + transitive evacuation.
  {
    GCTraceTime(Debug, gc, phases) t1("Evacuate Young", _heap->gc_timer());
    ThreadsClaimTokenScope claim_scope;
    LowmemYoungEvacTask evac_task(_heap, states, &queues, &_old_regions, num_workers);
    workers->run_task(&evac_task, num_workers);
  }

  // Phase 2: Parallel Reference Processing.
  {
    GCTraceTime(Debug, gc, phases) t2("Reference Processing", _heap->gc_timer());
    ReferenceProcessorPhaseTimes pt(_heap->gc_timer(), rp->max_num_queues());
    LowmemYoungRefProcProxyTask ref_proxy(_heap, states, &queues, rp->max_num_queues());
    const ReferenceProcessorStats& stats = rp->process_discovered_references(ref_proxy, workers, pt);
    _heap->young_gc_tracer()->report_gc_reference_stats(stats);
    pt.print_all_references();
  }

  // Phase 3: Parallel Weak Root Cleanup.
  {
    GCTraceTime(Debug, gc, phases) t3("Weak Processing", _heap->gc_timer());
    LowmemYoungIsAliveClosure is_alive;
    LowmemYoungAdjustWeakRootClosure adjust_weak(rm);
    WeakProcessor::weak_oops_do(workers, &is_alive, &adjust_weak, 1);
  }

  COMPILER2_PRESENT(DerivedPointerTable::update_pointers());
  ScavengableNMethods::prune_nmethods_not_into_young();

  // Aggregate evacuation stats, clear _fast_attr on To-Survivor regions, and
  // recycle card-aligned Old promotion targets.
  size_t survived_young_small = 0;
  size_t promoted_old = 0;

  for (uint i = 0; i < num_workers; i++) {
    survived_young_small += states[i]->survived_young_bytes();
    promoted_old         += states[i]->promoted_old_bytes();

    const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>& to_regs = states[i]->new_to_regions();
    for (int j = 0; j < to_regs.length(); j++) {
      rm->clear_region_fast_attr(to_regs.at(j));
    }

    LowmemRegionDesc* cur_os = states[i]->current_old_small();
    LowmemRegionDesc* cur_om = states[i]->current_old_medium();
    bool kept_os = prepare_old_region_for_reuse(cur_os, bot);
    bool kept_om = prepare_old_region_for_reuse(cur_om, bot);
    if (kept_os) {
      _heap->reusable_old_small()->append(cur_os);
    }
    if (kept_om) {
      _heap->reusable_old_medium()->append(cur_om);
    }

    const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>& old_regs = states[i]->new_old_regions();
    for (int j = 0; j < old_regs.length(); j++) {
      LowmemRegionDesc* r = old_regs.at(j);
      if ((kept_os && r == cur_os) || (kept_om && r == cur_om)) {
        continue;
      }
      rm->disclaim_tail_pages(r);
    }
  }

  // Zero-copy eager YoungLarge reclaim: free unmarked YoungLarge spans, age survivors!
  GrowableArray<LowmemRegionDesc*> to_free(_from_young_regions.length() + _young_large_regions.length());
  for (int i = 0; i < _from_young_regions.length(); i++) {
    to_free.append(_from_young_regions.at(i));
  }

  size_t survived_young_large = 0;
  uint32_t eager_reclaimed_large = 0;
  for (int i = 0; i < _young_large_regions.length(); i++) {
    LowmemRegionDesc* r = _young_large_regions.at(i);
    rm->clear_region_fast_attr(r);
    if (!r->is_large_marked()) {
      to_free.append(r);
      eager_reclaimed_large++;
    } else {
      r->inc_age();
      if (r->is_large_pointer_bearing()) {
        // objArray / StackChunk Large promotes to Old after surviving 1 Minor GC.
        r->set_generation(LowmemRegionDesc::Old);
        promoted_old += r->used_bytes();
      } else {
        survived_young_large += r->used_bytes();
      }
    }
  }

  // Phase 4: Batch-free dead From-Young & YoungLarge regions with budget-matched
  // warm hysteresis and post-safepoint coalesced MADV_DONTNEED.
  {
    GCTraceTime(Debug, gc, phases) t4("Reclaim Regions", _heap->gc_timer());
    rm->free_regions_batched(to_free,
                             _heap->warm_low_granules_budget(false /* is_full_gc */),
                             _heap->warm_high_granules_budget(false /* is_full_gc */),
                             true /* queue_post_safepoint */);
  }

  // Compute exact Old used bytes across all remaining Old regions (consistent accounting!).
  size_t total_old_used = 0;
  auto sum_old = [&](LowmemRegionDesc* r) {
    if (r->is_old()) {
      total_old_used += r->used_bytes();
    }
  };
  rm->regions_do(sum_old);

  for (uint i = 0; i < num_workers; i++) {
    delete states[i];
  }
  FREE_C_HEAP_ARRAY(states);

  jlong pause_ns = os::javaTimeNanos() - pause_start_ns;
  _heap->update_after_minor_gc(survived_young_small,
                               survived_young_large,
                               young_small_bytes,
                               promoted_old,
                               total_old_used,
                               pause_ns);
  _heap->resize_all_tlabs();
  if (VerifyAfterGC) {
    Universe::verify("After GC");
  }

  size_t used_after = _heap->used();
  size_t cap_after  = _heap->capacity();
  log_info(gc)("Pause Young %zuM->%zuM(%zuM) [surv=%zuK promo=%zuK eagerLarge=%u]",
               used_before / M, used_after / M, cap_after / M,
               (survived_young_small + survived_young_large) / K,
               promoted_old / K, eager_reclaimed_large);

  timer->register_gc_end();
  _heap->young_gc_tracer()->report_tenuring_threshold(tenuring_threshold);
  _heap->young_gc_tracer()->report_gc_end(timer->gc_end(), timer->time_partitions());
  (void)cap_before;
  return true;
}
