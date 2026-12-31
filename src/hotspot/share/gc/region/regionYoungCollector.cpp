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
#include "gc/region/regionBlockOffsetTable.hpp"
#include "gc/region/regionCardTable.hpp"
#include "gc/region/regionHeap.inline.hpp"
#include "gc/region/regionYoungCollector.hpp"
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
#include "runtime/threads.hpp"
#include "services/memoryService.hpp"
#include "utilities/align.hpp"
#include "utilities/copy.hpp"

using RegionYoungTaskQueue    = OverflowTaskQueue<ScannerTask, mtGC>;
using RegionYoungTaskQueueSet = GenericTaskQueueSet<RegionYoungTaskQueue, mtGC>;

class RegionYoungEvacState;

// Closure for scanning object fields during Minor GC.
// When MarkCard is true (scanning Old objects), any pointer ending in a
// Young (To-Survivor) region dirties its card.
template <bool MarkCard>
class RegionYoungScanClosure : public BasicOopIterateClosure {
  RegionYoungEvacState* _state;

public:
  RegionYoungScanClosure(RegionYoungEvacState* state, ReferenceDiscoverer* rd) :
      BasicOopIterateClosure(rd),
      _state(state) {}

  void set_ref_discoverer(ReferenceDiscoverer* rd) {
    set_ref_discoverer_internal(rd);
  }

  template <typename T> inline void do_oop_work(T* p);
  void do_oop(oop* p) override;
  void do_oop(narrowOop* p) override;
};

// Closure for off-heap roots (threads, OopStorages, ScavengableNMethods).
class RegionYoungRootClosure : public OopClosure {
  RegionYoungEvacState* _state;

public:
  explicit RegionYoungRootClosure(RegionYoungEvacState* state) : _state(state) {}

  template <typename T> inline void do_oop_work(T* p);
  void do_oop(oop* p) override;
  void do_oop(narrowOop* p) override;
};

// Per-worker Minor GC evacuation state: exclusive destination regions,
// work-stealing task queue, partial array splitter, and card/BOT updates.
class RegionYoungEvacState : public CHeapObj<mtGC> {
  RegionHeap*             _heap;
  RegionManager*          _rm;
  RegionCardTable*        _card_table;
  RegionBlockOffsetTable* _bot;
  Mutex*                  _alloc_lock;
  uint                    _worker_id;
  uint                    _num_workers;

  RegionYoungTaskQueue    _task_queue;
  PartialArraySplitter    _partial_array_splitter;

  RegionYoungScanClosure<false> _scan_to_young;
  RegionYoungScanClosure<true>  _scan_from_old;
  RegionYoungRootClosure        _root_closure;

  // Worker-exclusive destination regions (zero lock contention on bump-pointer).
  RegionDesc* _to_small;
  RegionDesc* _old_small;
  RegionDesc* _old_medium;

  GrowableArrayCHeap<RegionDesc*, mtGC> _used_to_small;
  GrowableArrayCHeap<RegionDesc*, mtGC> _used_old_small;
  GrowableArrayCHeap<RegionDesc*, mtGC> _used_old_medium;

  size_t _survived_young_bytes;
  size_t _promoted_old_bytes;

  RegionDesc* acquire_to_small() {
    MutexLocker ml(_alloc_lock, Mutex::_no_safepoint_check_flag);
    RegionDesc* r = _rm->allocate_small_region(RegionDesc::Young);
    guarantee(r != nullptr, "RegionGC Minor GC: failed to allocate To-Survivor Small region");
    _used_to_small.append(r);
    return r;
  }

  RegionDesc* acquire_old_small(size_t min_words) {
    MutexLocker ml(_alloc_lock, Mutex::_no_safepoint_check_flag);
    GrowableArrayCHeap<RegionDesc*, mtGC>* reusable = _heap->reusable_old_small();
    RegionDesc* r = nullptr;
    for (int i = reusable->length() - 1; i >= 0; i--) {
      RegionDesc* cand = reusable->at(i);
      if (cand->free_words() >= min_words) {
        r = cand;
        int last = reusable->length() - 1;
        if (i != last) {
          reusable->at_put(i, reusable->at(last));
        }
        reusable->pop();
        break;
      }
    }
    if (r == nullptr) {
      r = _rm->allocate_small_region(RegionDesc::Old);
      guarantee(r != nullptr, "RegionGC Minor GC: failed to allocate Old Small promotion region");
    }
    _used_old_small.append(r);
    return r;
  }

  RegionDesc* acquire_old_medium(size_t min_words) {
    MutexLocker ml(_alloc_lock, Mutex::_no_safepoint_check_flag);
    GrowableArrayCHeap<RegionDesc*, mtGC>* reusable = _heap->reusable_old_medium();
    RegionDesc* r = nullptr;
    for (int i = reusable->length() - 1; i >= 0; i--) {
      RegionDesc* cand = reusable->at(i);
      if (cand->free_words() >= min_words) {
        r = cand;
        int last = reusable->length() - 1;
        if (i != last) {
          reusable->at_put(i, reusable->at(last));
        }
        reusable->pop();
        break;
      }
    }
    if (r == nullptr) {
      r = _rm->allocate_medium_region(RegionDesc::Old);
      guarantee(r != nullptr, "RegionGC Minor GC: failed to allocate Old Medium promotion region");
    }
    _used_old_medium.append(r);
    return r;
  }

  inline HeapWord* allocate_dest(bool is_small_obj, bool promote_to_old,
                                 size_t word_sz, RegionDesc** out_region) {
    RegionDesc*& target = (!promote_to_old)
                          ? _to_small
                          : (is_small_obj ? _old_small : _old_medium);
    HeapWord* dst = (target != nullptr) ? target->allocate_stw(word_sz) : nullptr;
    if (dst == nullptr) {
      if (!promote_to_old) {
        target = acquire_to_small();
      } else if (is_small_obj) {
        target = acquire_old_small(word_sz);
      } else {
        target = acquire_old_medium(word_sz);
      }
      dst = target->allocate_stw(word_sz);
      guarantee(dst != nullptr, "Fresh destination region must satisfy word_sz=%zu", word_sz);
    }
    *out_region = target;
    return dst;
  }

  inline void undo_dest(RegionDesc* dst_region, HeapWord* dst, size_t word_sz) {
    assert(dst_region->top() == dst + word_sz, "undo must revert last allocation");
    dst_region->set_top(dst);
  }

  inline void process_array_chunk(objArrayOop arr, size_t start, size_t end) {
    bool from_old = _rm->head_region_for(arr)->is_old();
    if (from_old) {
      arr->oop_iterate_elements_range(&_scan_from_old,
                                      checked_cast<int>(start),
                                      checked_cast<int>(end));
    } else {
      arr->oop_iterate_elements_range(&_scan_to_young,
                                      checked_cast<int>(start),
                                      checked_cast<int>(end));
    }
  }

  void start_partial_array_processing(objArrayOop arr) {
    const int len = arr->length();
    if (len == 0) {
      return;
    }
    const size_t stride = clamp<size_t>((len + _num_workers - 1) / _num_workers,
                                        ArrayMarkingMinStride,
                                        ObjArrayMarkingStride);
    PartialArraySplitter::Claim chunk =
        _partial_array_splitter.start(&_task_queue, arr, len, stride);
    process_array_chunk(chunk._array, chunk._start, chunk._end);
  }

  void process_partial_array(PartialArrayState* state, bool stolen) {
    PartialArraySplitter::Claim claim =
        _partial_array_splitter.claim(state, &_task_queue, stolen);
    process_array_chunk(claim._array, claim._start, claim._end);
  }

  inline void dispatch_task(const ScannerTask& task, bool stolen) {
    if (task.is_partial_array_state()) {
      process_partial_array(task.to_partial_array_state(), stolen);
    } else {
      oop obj = task.to_oop();
      if (obj->is_array_with_oops()) {
        start_partial_array_processing((objArrayOop)obj);
      } else {
        bool from_old = _rm->head_region_for(obj)->is_old();
        if (from_old) {
          obj->oop_iterate(&_scan_from_old);
        } else {
          obj->oop_iterate(&_scan_to_young);
        }
      }
    }
  }

  inline void publish_and_drain_tasks() {
    ScannerTask task;
    while (_task_queue.pop_overflow(task)) {
      if (!_task_queue.try_push_to_taskqueue(task)) {
        dispatch_task(task, false);
      }
    }
    while (_task_queue.pop_local(task)) {
      dispatch_task(task, false);
    }
  }

public:
  RegionYoungEvacState(RegionHeap* heap, Mutex* alloc_lock, uint worker_id, uint num_workers) :
      _heap(heap),
      _rm(heap->region_manager()),
      _card_table(heap->card_table()),
      _bot(heap->bot()),
      _alloc_lock(alloc_lock),
      _worker_id(worker_id),
      _num_workers(num_workers),
      _task_queue(),
      _partial_array_splitter(num_workers),
      _scan_to_young(this, heap->young_ref_processor()),
      _scan_from_old(this, heap->young_ref_processor()),
      _root_closure(this),
      _to_small(nullptr),
      _old_small(nullptr),
      _old_medium(nullptr),
      _used_to_small(),
      _used_old_small(),
      _used_old_medium(),
      _survived_young_bytes(0),
      _promoted_old_bytes(0) {}

  RegionHeap* heap() const                     { return _heap; }
  RegionManager* rm() const                    { return _rm; }
  RegionCardTable* card_table() const          { return _card_table; }
  RegionYoungTaskQueue* task_queue()           { return &_task_queue; }
  RegionYoungRootClosure* root_closure()       { return &_root_closure; }
  RegionYoungScanClosure<true>* old_closure()  { return &_scan_from_old; }

  size_t survived_young_bytes() const          { return _survived_young_bytes; }
  size_t promoted_old_bytes() const            { return _promoted_old_bytes; }

  GrowableArrayCHeap<RegionDesc*, mtGC>* used_to_small()    { return &_used_to_small; }
  GrowableArrayCHeap<RegionDesc*, mtGC>* used_old_small()   { return &_used_old_small; }
  GrowableArrayCHeap<RegionDesc*, mtGC>* used_old_medium()  { return &_used_old_medium; }

  void set_ref_discoverer(ReferenceDiscoverer* rd) {
    _scan_to_young.set_ref_discoverer(rd);
    _scan_from_old.set_ref_discoverer(rd);
  }

  // Copy a From-Young object to To-Survivor (Small) or Old (Small/Medium),
  // safe under both UseCompactObjectHeaders and classic headers.
  inline oop copy_to_survivor_or_old(oop old) {
    markWord old_mark = old->mark();
    if (old_mark.is_forwarded()) {
      return old->forwardee(old_mark);
    }

    // With UseCompactObjectHeaders, Klass* lives in the markWord and must be
    // loaded from the snapshot `old_mark` before any concurrent CAS installs a
    // forwarding pointer.
    Klass* klass = UseCompactObjectHeaders ? old_mark.klass() : old->klass();
    const size_t word_sz = old->size_given_klass(klass);
    uint age = old_mark.age();

    RegionDesc* src_region = _rm->head_region_for(old);
    const bool is_small_obj = src_region->is_small();
    // Promote surviving Young Medium objects directly to Old Medium to keep
    // To-Survivor compact and bounded; promote Small objects at tenuring threshold.
    const bool promote_to_old = !is_small_obj || (age >= RegionGCTenuringThreshold);

    RegionDesc* dst_region = nullptr;
    HeapWord* dst = allocate_dest(is_small_obj, promote_to_old, word_sz, &dst_region);
    Copy::aligned_disjoint_words(cast_from_oop<HeapWord*>(old), dst, word_sz);
    oop new_obj = cast_to_oop(dst);

    oop forward_ptr = old->forward_to_atomic(new_obj, old_mark, memory_order_relaxed);
    if (forward_ptr != nullptr) {
      undo_dest(dst_region, dst, word_sz);
      return forward_ptr;
    }

    // Won the forwarding race.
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

  template <typename T, bool MarkCard>
  inline void do_oop_evac(T* p) {
    T raw = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(raw)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(raw);
    RegionDesc* r = _rm->head_region_for(obj);
    if (r->is_in_young_cset()) {
      obj = copy_to_survivor_or_old(obj);
      RawAccess<IS_NOT_NULL>::oop_store(p, obj);
      if (MarkCard && _rm->head_region_for(obj)->is_young()) {
        _card_table->mark_card_dirty(p);
      }
    } else if (MarkCard && r->is_young()) {
      // Field already points into a Young (To-Survivor) region.
      _card_table->mark_card_dirty(p);
    }
  }

  void drain_local() {
    do {
      publish_and_drain_tasks();
    } while (!_task_queue.is_empty());
  }

  void complete_evacuation(RegionYoungTaskQueueSet* queues, TaskTerminator* terminator) {
    if (terminator == nullptr) {
      drain_local();
      return;
    }
    do {
      drain_local();
      ScannerTask stolen;
      if (queues->steal(_worker_id, stolen)) {
        dispatch_task(stolen, true);
      }
    } while (!_task_queue.is_empty() || !terminator->offer_termination());
  }

  // Scan dirty cards of an Old region within [bottom, saved_top).
  void scan_old_region_cards(RegionDesc* r) {
    using CardValue = CardTable::CardValue;

    HeapWord* const bottom = r->bottom();
    HeapWord* const limit  = r->saved_top();
    if (bottom >= limit) {
      return;
    }

    CardValue* const start_card = _card_table->byte_for(bottom);
    CardValue* const end_card   = _card_table->byte_for(limit - 1) + 1;

    if (r->is_large()) {
      oop obj = cast_to_oop(bottom);
      if (obj->is_typeArray()) {
        RegionCardTable::clear_cards(start_card, end_card);
        return;
      }
      if (!obj->is_objArray()) {
        CardValue* dirty = RegionCardTable::find_first_dirty_card(start_card, end_card);
        if (dirty < end_card) {
          RegionCardTable::clear_cards(start_card, end_card);
          obj->oop_iterate(&_scan_from_old);
        }
        return;
      }
      // Large objArray: cards are precisely marked.
      for (CardValue* cur = start_card; cur < end_card; ) {
        CardValue* dirty_l = RegionCardTable::find_first_dirty_card(cur, end_card);
        if (dirty_l == end_card) {
          break;
        }
        CardValue* dirty_r = dirty_l + 1;
        while (dirty_r < end_card && RegionCardTable::is_dirty(dirty_r)) {
          dirty_r++;
        }
        RegionCardTable::clear_cards(dirty_l, dirty_r);
        HeapWord* addr_l = _card_table->addr_for(dirty_l);
        HeapWord* addr_r = (dirty_r == end_card) ? limit : _card_table->addr_for(dirty_r);
        obj->oop_iterate(&_scan_from_old, MemRegion(addr_l, addr_r));
        cur = dirty_r;
      }
      return;
    }

    // Old Small/Medium region: use BOT to find object starts across dirty card runs.
    struct {
      HeapWord* start_addr;
      HeapWord* end_addr;
    } cached_obj { nullptr, bottom };

    auto object_start = [&](const HeapWord* addr) -> HeapWord* {
      if (addr < cached_obj.end_addr) {
        assert(cached_obj.start_addr != nullptr, "inv");
        return cached_obj.start_addr;
      }
      HeapWord* res = _bot->block_start(addr);
      cached_obj.start_addr = res;
      cached_obj.end_addr = res + cast_to_oop(res)->size();
      return res;
    };

    auto find_first_clean_card = [&](CardValue* first, CardValue* end) -> CardValue* {
      for (CardValue* cur = first; cur < end; ) {
        if (RegionCardTable::is_dirty(cur)) {
          cur++;
          continue;
        }
        HeapWord* addr = _card_table->addr_for(cur);
        HeapWord* obj_start = object_start(addr);
        if (obj_start == addr) {
          return cur;
        }
        oop obj = cast_to_oop(obj_start);
        if (obj->is_objArray()) {
          return cur;
        }
        CardValue* obj_final_card = _card_table->byte_for(obj_start + obj->size() - 1);
        if (RegionCardTable::is_clean(obj_final_card)) {
          return obj_final_card;
        }
        cur = obj_final_card + 1;
      }
      return end;
    };

    for (CardValue* current_card = start_card; current_card < end_card; ) {
      CardValue* const dirty_l = RegionCardTable::find_first_dirty_card(current_card, end_card);
      if (dirty_l == end_card) {
        return;
      }

      HeapWord* const addr_l = _card_table->addr_for(dirty_l);
      HeapWord* obj_addr = object_start(addr_l);

      CardValue* const dirty_r = find_first_clean_card(dirty_l + 1, end_card);
      assert(dirty_l < dirty_r, "inv");
      HeapWord* const addr_r = (dirty_r == end_card) ? limit : _card_table->addr_for(dirty_r);

      RegionCardTable::clear_cards(dirty_l, dirty_r);

      while (true) {
        assert(obj_addr < addr_r, "inv");
        oop obj = cast_to_oop(obj_addr);
        const bool is_obj_array = obj->is_objArray();
        HeapWord* const obj_end = obj_addr + obj->size();

        if (!obj->is_typeArray()) {
          if (is_obj_array) {
            obj->oop_iterate(&_scan_from_old, MemRegion(addr_l, addr_r));
          } else {
            obj->oop_iterate(&_scan_from_old, MemRegion(addr_l, obj_end));
          }
        }

        if (obj_end >= addr_r) {
          current_card = dirty_r + 1;
          break;
        }
        obj_addr = obj_end;
      }
    }
  }
};

template <bool MarkCard>
template <typename T>
inline void RegionYoungScanClosure<MarkCard>::do_oop_work(T* p) {
  _state->do_oop_evac<T, MarkCard>(p);
}

template <bool MarkCard>
void RegionYoungScanClosure<MarkCard>::do_oop(oop* p) {
  do_oop_work(p);
}

template <bool MarkCard>
void RegionYoungScanClosure<MarkCard>::do_oop(narrowOop* p) {
  do_oop_work(p);
}

template <typename T>
inline void RegionYoungRootClosure::do_oop_work(T* p) {
  _state->do_oop_evac<T, false>(p);
}

void RegionYoungRootClosure::do_oop(oop* p)       { do_oop_work(p); }
void RegionYoungRootClosure::do_oop(narrowOop* p) { do_oop_work(p); }

// CLD scanning closure for Minor GC: only visits CLDs with modified oops and
// preserves the modified flag if any oop still points into Young (To-Survivor).
class RegionYoungCLDClosure : public CLDClosure {
  class CLDOopClosure : public OopClosure {
    RegionYoungEvacState* _state;
    bool                  _has_young;

  public:
    explicit CLDOopClosure(RegionYoungEvacState* state) :
        _state(state), _has_young(false) {}

    bool has_young() const { return _has_young; }

    void do_oop(oop* p) override {
      oop obj = RawAccess<>::oop_load(p);
      if (obj == nullptr) {
        return;
      }
      RegionManager* rm = _state->rm();
      RegionDesc* r = rm->head_region_for(obj);
      if (r->is_in_young_cset()) {
        obj = _state->copy_to_survivor_or_old(obj);
        RawAccess<IS_NOT_NULL>::oop_store(p, obj);
        if (rm->head_region_for(obj)->is_young()) {
          _has_young = true;
        }
      } else if (r->is_young()) {
        _has_young = true;
      }
    }

    void do_oop(narrowOop* p) override { ShouldNotReachHere(); }
  };

  RegionYoungEvacState* _state;

public:
  explicit RegionYoungCLDClosure(RegionYoungEvacState* state) : _state(state) {}

  void do_cld(ClassLoaderData* cld) override {
    if (!cld->has_modified_oops()) {
      return;
    }
    CLDOopClosure oop_cl(_state);
    cld->oops_do(&oop_cl, ClassLoaderData::_claim_none, true /* clear_modified */);
    if (oop_cl.has_young()) {
      cld->record_modified_oops();
    }
  }
};

// Parallel Minor GC root scanning & evacuation task.
class RegionYoungEvacTask : public WorkerTask {
  enum SubTask {
    CLDG_Roots = 0,
    CodeCache_Roots = 1,
    NumSubTasks = 2
  };

  RegionYoungEvacState**                 _states;
  RegionYoungTaskQueueSet*               _queues;
  GrowableArrayCHeap<RegionDesc*, mtGC>* _old_regions;
  uint                                   _num_workers;
  SubTasksDone                           _subtasks;
  OopStorageSetStrongParState<false, false> _oop_storage_state;
  Atomic<int>                            _next_old;
  TaskTerminator                         _terminator;

public:
  RegionYoungEvacTask(RegionYoungEvacState** states,
                      RegionYoungTaskQueueSet* queues,
                      GrowableArrayCHeap<RegionDesc*, mtGC>* old_regions,
                      uint num_workers) :
      WorkerTask("RegionGC Minor Evacuate"),
      _states(states),
      _queues(queues),
      _old_regions(old_regions),
      _num_workers(num_workers),
      _subtasks(NumSubTasks),
      _oop_storage_state(),
      _next_old(0),
      _terminator(num_workers, queues) {
    Threads::change_thread_claim_token();
  }

  void work(uint worker_id) override {
    ResourceMark rm;
    RegionYoungEvacState* state = _states[worker_id];

    // 1. Parallel Old->Young dirty card scanning across Old regions.
    int old_len = _old_regions->length();
    while (true) {
      int idx = _next_old.fetch_then_add(1);
      if (idx >= old_len) {
        break;
      }
      state->scan_old_region_cards(_old_regions->at(idx));
      // Trim local queue periodically to bound overflow stack growth.
      if (!state->task_queue()->overflow_empty()) {
        state->drain_local();
      }
    }

    // 2. Java thread stacks (parallel).
    Threads::possibly_parallel_oops_do(_num_workers > 1, state->root_closure(), nullptr);

    // 3. VM strong OopStorages (parallel).
    _oop_storage_state.oops_do(state->root_closure());

    // 4. Modified ClassLoaderData roots.
    if (_subtasks.try_claim_task(CLDG_Roots)) {
      RegionYoungCLDClosure cld_cl(state);
      ClassLoaderDataGraph::cld_do(&cld_cl);
    }

    // 5. Scavengable nmethods (only nmethods with oops into Young).
    if (_subtasks.try_claim_task(CodeCache_Roots)) {
      NMethodToOopClosure code_cl(state->root_closure(), NMethodToOopClosure::FixRelocations);
      ScavengableNMethods::nmethods_do(&code_cl);
    }
    _subtasks.all_tasks_claimed();

    // 6. Complete transitive evacuation with work stealing.
    state->complete_evacuation(_queues, &_terminator);
  }
};

// Parallel ReferenceProcessor proxy task for Minor GC.
class RegionYoungRefProcProxyTask : public RefProcProxyTask {
  RegionHeap*              _heap;
  RegionYoungEvacState**   _states;
  RegionYoungTaskQueueSet* _queues;
  TaskTerminator           _terminator;

  class KeepAliveClosure : public OopClosure {
    RegionYoungEvacState* _state;

    template <typename T>
    inline void do_oop_work(T* p) {
      T raw = RawAccess<>::oop_load(p);
      if (CompressedOops::is_null(raw)) {
        return;
      }
      oop obj = CompressedOops::decode_not_null(raw);
      RegionHeap* heap = _state->heap();
      RegionManager* rm = _state->rm();
      RegionDesc* r = rm->head_region_for(obj);
      if (r->is_in_young_cset()) {
        obj = _state->copy_to_survivor_or_old(obj);
        RawAccess<IS_NOT_NULL>::oop_store(p, obj);
      }
      // If the Reference field itself lives in an Old region and now points
      // into Young (To-Survivor), dirty its card.
      if (heap->is_in_reserved(p) &&
          rm->head_region_for(p)->is_old() &&
          rm->head_region_for(obj)->is_young()) {
        _state->card_table()->mark_card_dirty(p);
      }
    }

  public:
    explicit KeepAliveClosure(RegionYoungEvacState* state) : _state(state) {}
    void do_oop(oop* p) override       { do_oop_work(p); }
    void do_oop(narrowOop* p) override { do_oop_work(p); }
  };

  class EnqueueDiscoveredClosure : public EnqueueDiscoveredFieldClosure {
    RegionHeap* _heap;

  public:
    explicit EnqueueDiscoveredClosure(RegionHeap* heap) : _heap(heap) {}

    void enqueue(HeapWord* discovered_field_addr, oop value) override {
      RawAccess<>::oop_store(discovered_field_addr, value);
      if (value != nullptr &&
          _heap->is_in_reserved(discovered_field_addr) &&
          _heap->region_manager()->head_region_for(discovered_field_addr)->is_old() &&
          _heap->is_in_young(value)) {
        _heap->card_table()->mark_card_dirty(discovered_field_addr);
      }
    }
  };

  class CompleteGCClosure : public VoidClosure {
    RegionYoungEvacState*    _state;
    RegionYoungTaskQueueSet* _queues;
    TaskTerminator*          _terminator;

  public:
    CompleteGCClosure(RegionYoungEvacState* state,
                      RegionYoungTaskQueueSet* queues,
                      TaskTerminator* terminator) :
        _state(state), _queues(queues), _terminator(terminator) {}

    void do_void() override {
      _state->complete_evacuation(_queues, _terminator);
    }
  };

public:
  RegionYoungRefProcProxyTask(RegionHeap* heap,
                              RegionYoungEvacState** states,
                              RegionYoungTaskQueueSet* queues,
                              uint max_workers) :
      RefProcProxyTask("RegionGC Minor RefProc", max_workers),
      _heap(heap),
      _states(states),
      _queues(queues),
      _terminator(max_workers, queues) {}

  void prepare_run_task_hook() override {
    _terminator.reset_for_reuse(_queue_count);
  }

  void work(uint worker_id) override {
    uint idx = (_tm == RefProcThreadModel::Single) ? 0 : worker_id;
    RegionYoungEvacState* state = _states[idx];
    state->set_ref_discoverer(nullptr);

    RegionYoungIsAliveClosure is_alive;
    KeepAliveClosure keep_alive(state);
    EnqueueDiscoveredClosure enqueue(_heap);
    CompleteGCClosure complete_gc(state, _queues,
                                  (_tm == RefProcThreadModel::Single) ? nullptr : &_terminator);
    _rp_task->rp_work(worker_id, &is_alive, &keep_alive, &enqueue, &complete_gc);
  }
};

// Weak root pointer adjuster for WeakProcessor during Minor GC.
class RegionYoungAdjustWeakRootClosure : public OopClosure {
  RegionManager* _rm;

  template <typename T>
  inline void do_oop_work(T* p) {
    T raw = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(raw)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(raw);
    if (_rm->head_region_for(obj)->is_in_young_cset()) {
      assert(obj->is_forwarded(), "live weak root in young cset must be forwarded");
      RawAccess<IS_NOT_NULL>::oop_store(p, obj->forwardee());
    }
  }

public:
  explicit RegionYoungAdjustWeakRootClosure(RegionManager* rm) : _rm(rm) {}
  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

// Pad an Old target region's top up to a card boundary (if feasible) so it can
// be safely reused as a promotion target on the next Minor GC without sharing
// a boundary card with Old->Young card scanning.
static bool prepare_old_region_for_reuse(RegionDesc* r, RegionBlockOffsetTable* bot) {
  // Only bother reusing if at least 25% of the region is still free.
  if (r->free_bytes() < r->byte_size() / 4) {
    return false;
  }
  HeapWord* top = r->top();
  if (!is_aligned(top, CardTable::card_size())) {
    HeapWord* next_card = align_up(top, CardTable::card_size());
    size_t pad_words = pointer_delta(next_card, top);
    if (pad_words < CollectedHeap::min_fill_size()) {
      next_card += CardTable::card_size_in_words();
      if (next_card > r->end()) {
        return false;
      }
      pad_words = pointer_delta(next_card, top);
    }
    if (next_card > r->end()) {
      return false;
    }
    CollectedHeap::fill_with_objects(top, pad_words);
    HeapWord* cur = top;
    while (cur < next_card) {
      size_t sz = cast_to_oop(cur)->size();
      bot->update_for_block(cur, cur + sz);
      cur += sz;
    }
    assert(cur == next_card, "pad fill mismatch");
    r->set_top(next_card);
  }
  return r->free_bytes() >= CardTable::card_size();
}

RegionYoungCollector::RegionYoungCollector(RegionHeap* heap) :
    _heap(heap),
    _from_young_regions(),
    _old_regions() {
}

bool RegionYoungCollector::collect() {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");
  assert(RegionGCGenerational, "Minor GC requires RegionGCGenerational");

  RegionManager* rm = _heap->region_manager();
  RegionCardTable* ct = _heap->card_table();
  RegionBlockOffsetTable* bot = _heap->bot();

  // First inspect active regions to check if there are Young regions to collect
  // and whether we have sufficient free granules for guaranteed worst-case evacuation.
  uint32_t young_small_count = 0;
  uint32_t young_medium_count = 0;
  uint32_t young_granules = 0;

  auto count_young = [&](RegionDesc* r) {
    if (r->is_young() && !r->is_pinned()) {
      young_granules += r->num_granules();
      if (r->is_small()) young_small_count++;
      else if (r->is_medium()) young_medium_count++;
    }
  };
  rm->active_regions_do(count_young);

  if (young_granules == 0) {
    return false;
  }

  uint num_workers = _heap->workers()->active_workers();
  if (num_workers == 0) {
    num_workers = 1;
  }

  // Worst-case destination granules needed if 100% of Young survives with
  // per-worker partial regions (To-Small + Old-Small + Old-Medium) plus packing margin.
  uint32_t worker_slack =
      (young_small_count > 0 ? num_workers * rm->small_granules() * 2 : 0) +
      (young_medium_count > 0 ? num_workers * rm->medium_granules() : 0);
  uint32_t needed_granules = young_granules + (young_granules / 4) + worker_slack;
  if (rm->available_granules() < needed_granules) {
    log_debug(gc, ergo)("RegionGC skipping Minor GC (avail=%u < needed=%u granules); falling back to Full GC",
                        rm->available_granules(), needed_granules);
    return false;
  }

  IsSTWGCActiveMark gc_active_mark;
  SvcGCMarker sgcm(SvcGCMarker::MINOR);
  GCIdMark gc_id_mark;
  GCTraceCPUTime tcpu(_heap->young_gc_tracer());
  GCTraceTime(Info, gc) tm("Pause Young", nullptr, _heap->gc_cause(), true);
  TraceMemoryManagerStats tmms(_heap->gc_memory_manager(), _heap->gc_cause(), "end of RegionGC Minor");

  _heap->increment_total_collections(false /* full */);

  size_t used_before = _heap->used();
  size_t cap_before  = _heap->capacity();

  const bool should_verify = _heap->total_collections() >= VerifyGCStartAt;
  if (should_verify && VerifyBeforeGC) {
    _heap->prepare_for_verify();
    Universe::verify("Before Minor GC");
  }

  // Retire TLABs (inserts filler objects so all regions are 100% parsable)
  // and detach active mutator allocation regions.
  _heap->ensure_parsability(true);
  _heap->clear_active_alloc_regions();

  COMPILER2_PRESENT(DerivedPointerTable::clear());

  STWGCTimer* timer = _heap->gc_timer();
  timer->register_gc_start();
  _heap->young_gc_tracer()->report_gc_start(_heap->gc_cause(), timer->gc_start());

  // Partition active regions:
  // - Pinned Young regions -> promote in-place to Old (rebuild BOT + dirty cards).
  // - Unpinned Young regions -> From-Young CSet (evacuate & free).
  // - Existing Old regions -> snapshot saved_top for Old->Young card scanning.
  size_t pinned_promoted_bytes = 0;
  auto classify_region = [&](RegionDesc* r) {
    r->set_in_young_cset(false);
    if (r->is_young()) {
      if (r->is_pinned()) {
        r->set_generation(RegionDesc::Old);
        r->set_saved_top(r->top());
        r->set_live_bytes(r->used_bytes());
        if (r->is_small() || r->is_medium()) {
          bot->rebuild_for_region(r);
        }
        ct->dirty_region(r->bottom(), r->top());
        pinned_promoted_bytes += r->used_bytes();
        _old_regions.append(r);
      } else {
        r->set_in_young_cset(true);
        _from_young_regions.append(r);
      }
    } else {
      r->set_saved_top(r->top());
      _old_regions.append(r);
    }
  };
  rm->active_regions_do(classify_region);

  assert(!_from_young_regions.is_empty(), "must have collectible young regions");

  // Start discovery on the Minor GC ReferenceProcessor.
  ReferenceProcessor* rp = _heap->young_ref_processor();
  rp->start_discovery(false /* always_clear */);

  Mutex alloc_lock(Mutex::nosafepoint, "RegionGC_MinorAlloc_lock");
  RegionYoungTaskQueueSet queues(num_workers);
  RegionYoungEvacState** states = NEW_C_HEAP_ARRAY(RegionYoungEvacState*, num_workers, mtGC);
  for (uint i = 0; i < num_workers; i++) {
    states[i] = new RegionYoungEvacState(_heap, &alloc_lock, i, num_workers);
    queues.register_queue(i, states[i]->task_queue());
  }

  // Phase 1: Parallel Old card scanning + root scanning + evacuating copy.
  {
    GCTraceTime(Debug, gc, phases) tm_evac("Minor: Evacuate", timer);
    RegionYoungEvacTask evac_task(states, &queues, &_old_regions, num_workers);
    _heap->workers()->run_task(&evac_task, num_workers);
  }

  // Phase 2: Parallel Reference processing.
  {
    GCTraceTime(Debug, gc, phases) tm_rp("Minor: Reference Processing", timer);
    ReferenceProcessorPhaseTimes pt(timer, rp->max_num_queues());
    RegionYoungRefProcProxyTask rp_task(_heap, states, &queues, rp->max_num_queues());
    const ReferenceProcessorStats& stats = rp->process_discovered_references(rp_task, _heap->workers(), pt);
    _heap->young_gc_tracer()->report_gc_reference_stats(stats);
    pt.print_all_references();
  }

  // Phase 3: Parallel Weak root cleanup (StringTable, JNIWeak, etc.).
  {
    GCTraceTime(Debug, gc, phases) tm_wp("Minor: Weak Processing", timer);
    RegionYoungIsAliveClosure is_alive;
    RegionYoungAdjustWeakRootClosure adjust_weak(rm);
    WeakProcessor::weak_oops_do(_heap->workers(), &is_alive, &adjust_weak, 1);
  }

  // Collect stats and finalize worker destination regions.
  size_t survived_young_bytes = 0;
  size_t promoted_old_bytes = pinned_promoted_bytes;
  uint32_t freed_young_small = 0;
  uint32_t freed_young_medium = 0;

  for (uint i = 0; i < num_workers; i++) {
    RegionYoungEvacState* st = states[i];
    survived_young_bytes += st->survived_young_bytes();
    promoted_old_bytes   += st->promoted_old_bytes();

    // Free empty To-Survivor regions (from CAS-loss undo) or disclaim trailing 4KB pages.
    GrowableArrayCHeap<RegionDesc*, mtGC>* to_s = st->used_to_small();
    for (int j = 0; j < to_s->length(); j++) {
      RegionDesc* r = to_s->at(j);
      if (r->is_empty()) {
        rm->free_region(r);
      } else {
        rm->disclaim_tail_pages(r);
      }
    }

    // Return partially-filled Old target regions to reusable pools (card-aligned)
    // and only disclaim trailing 4KB pages for regions that will not be reused.
    GrowableArrayCHeap<RegionDesc*, mtGC>* old_s = st->used_old_small();
    for (int j = 0; j < old_s->length(); j++) {
      RegionDesc* r = old_s->at(j);
      if (r->is_empty()) {
        rm->free_region(r);
      } else if (prepare_old_region_for_reuse(r, bot)) {
        _heap->reusable_old_small()->append(r);
      } else {
        rm->disclaim_tail_pages(r);
      }
    }

    GrowableArrayCHeap<RegionDesc*, mtGC>* old_m = st->used_old_medium();
    for (int j = 0; j < old_m->length(); j++) {
      RegionDesc* r = old_m->at(j);
      if (r->is_empty()) {
        rm->free_region(r);
      } else if (prepare_old_region_for_reuse(r, bot)) {
        _heap->reusable_old_medium()->append(r);
      } else {
        rm->disclaim_tail_pages(r);
      }
    }

    delete st;
  }
  FREE_C_HEAP_ARRAY(states);

  // Phase 4: Free all Eden + From-Survivor regions. Keep up to 1x current Young
  // budget warm for zero-page-fault reuse across active Minor GCs (reclaimed
  // automatically after 10s idle via WatcherThread PeriodicTask), and immediately
  // MADV_DONTNEED all excess granules!
  {
    GCTraceTime(Debug, gc, phases) tm_rec("Minor: Reclaim & Disclaim", timer);
    for (int i = 0; i < _from_young_regions.length(); i++) {
      RegionDesc* r = _from_young_regions.at(i);
      if (r->is_small()) freed_young_small++;
      else if (r->is_medium()) freed_young_medium++;
      r->set_in_young_cset(false);
    }
    if (!_from_young_regions.is_empty()) {
      uint32_t keep_warm = _heap->warm_young_granules_budget();
      rm->free_regions_batched(_from_young_regions.adr_at(0),
                               _from_young_regions.length(),
                               keep_warm);
    }
    rm->shrink_committed_tail();
  }

  COMPILER2_PRESENT(DerivedPointerTable::update_pointers());

  // Recompute total Old bytes across active Old regions.
  size_t total_old_bytes = 0;
  auto sum_old = [&](RegionDesc* r) {
    if (r->is_old()) {
      total_old_bytes += r->used_bytes();
    }
  };
  rm->active_regions_do(sum_old);

  _heap->update_after_minor_gc(survived_young_bytes, promoted_old_bytes, total_old_bytes);
  _heap->resize_all_tlabs();
  MemoryService::track_memory_usage();

  timer->register_gc_end();
  _heap->young_gc_tracer()->report_tenuring_threshold(RegionGCTenuringThreshold);
  _heap->young_gc_tracer()->report_gc_end(timer->gc_end(), timer->time_partitions());

  size_t used_after = survived_young_bytes + total_old_bytes;
  size_t cap_after  = _heap->capacity();
  log_info(gc)("Heap %zuM->%zuM(%zuM) (was %zuM cap) [young freed S:%u M:%u, survived:%zuK, promoted:%zuK]",
               used_before / M,
               used_after / M,
               cap_after / M,
               cap_before / M,
               freed_young_small,
               freed_young_medium,
               survived_young_bytes / K,
               promoted_old_bytes / K);

  if (should_verify && VerifyAfterGC) {
    Universe::verify("After Minor GC");
  }
  return true;
}
