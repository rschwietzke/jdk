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
#include "compiler/oopMap.hpp"
#include "gc/liny/linyHeap.inline.hpp"
#include "gc/shared/ageTable.inline.hpp"
#include "gc/shared/collectedHeap.inline.hpp"
#include "gc/shared/continuationGCSupport.inline.hpp"
#include "gc/shared/gcId.hpp"
#include "gc/shared/gcLocker.hpp"
#include "gc/shared/gcTraceTime.inline.hpp"
#include "gc/shared/gcVMOperations.hpp"
#include "gc/shared/isGCActiveMark.hpp"
#include "gc/shared/oopStorageSet.inline.hpp"
#include "gc/shared/oopStorageSetParState.inline.hpp"
#include "gc/shared/partialArraySplitter.inline.hpp"
#include "gc/shared/partialArrayState.hpp"
#include "gc/shared/referenceProcessorPhaseTimes.hpp"
#include "gc/shared/scavengableNMethods.hpp"
#include "gc/shared/taskTerminator.hpp"
#include "gc/shared/taskqueue.inline.hpp"
#include "gc/shared/weakProcessor.inline.hpp"
#include "gc/shared/workerThread.hpp"
#include "logging/log.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/resourceArea.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/compressedKlass.inline.hpp"
#include "oops/compressedOops.inline.hpp"
#include "oops/objArrayKlass.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/atomic.hpp"
#include "runtime/prefetch.inline.hpp"
#include "runtime/threads.hpp"
#include "services/memoryManager.hpp"
#include "services/memoryService.hpp"
#include "utilities/checkedCast.hpp"
#include "utilities/copy.hpp"
#include "utilities/stack.inline.hpp"

class LinyYoungGC {
public:
  static inline void scan_evacuated_objs(LinyHeap* heap) {
    heap->scan_evacuated_objs();
  }

  static inline oop copy_obj(LinyHeap* heap, oop obj, bool& dst_is_young) {
    return heap->copy_to_survivor_or_old(obj, dst_is_young);
  }

  template <typename T, typename Func>
  static inline void try_scavenge(LinyHeap* heap, T* p, Func&& on_young_target) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(heap_oop)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(heap_oop);
    uint8_t attr = heap->fast_attr_for(obj);

    if (attr == LinyHeap::AttrNotInCSet) {
      return;
    }

    if (attr == LinyHeap::AttrInCSet) {
      bool dst_is_young;
      oop new_obj;
      if (obj->is_forwarded()) {
        new_obj = obj->forwardee();
        uint8_t dst_attr = heap->fast_attr_for(new_obj);
        dst_is_young = (dst_attr == LinyHeap::AttrToSurvivor || dst_attr == LinyHeap::AttrInCSet);
      } else {
        new_obj = heap->copy_to_survivor_or_old(obj, dst_is_young);
      }
      RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
      if (dst_is_young) {
        on_young_target(new_obj);
      }
      return;
    }

    if (attr == LinyHeap::AttrToSurvivor) {
      on_young_target(obj);
      return;
    }

    // AttrYoungHumongous
    LinyRegion* r = heap->region_for(obj);
    LinyRegion* sr = heap->region_at(r->humongous_start());
    if (!sr->young_humongous_alive()) {
      sr->set_young_humongous_alive(true);
      if (sr->is_objarray_humongous()) {
        heap->enqueue_young_humongous_objarray(sr->index());
      }
    }
    on_young_target(obj);
  }
};

class LinyRootScanClosure : public OopClosure {
  LinyHeap* _heap;

  template <typename T>
  void do_oop_work(T* p) {
    LinyYoungGC::try_scavenge(_heap, p, [](oop) {});
  }

public:
  explicit LinyRootScanClosure(LinyHeap* heap) : _heap(heap) {}
  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

class LinyCLDScanClosure : public CLDClosure {
  class CLDOopClosure : public OopClosure {
    LinyHeap* _heap;
  public:
    bool _has_oops_into_young;

    explicit CLDOopClosure(LinyHeap* heap)
      : _heap(heap), _has_oops_into_young(false) {}

    void do_oop(oop* p) override {
      LinyYoungGC::try_scavenge(_heap, p, [&](oop) {
        _has_oops_into_young = true;
      });
    }
    void do_oop(narrowOop* p) override { ShouldNotReachHere(); }
  };

  LinyHeap* _heap;
public:
  explicit LinyCLDScanClosure(LinyHeap* heap) : _heap(heap) {}

  void do_cld(ClassLoaderData* cld) override {
    if (!cld->has_modified_oops()) {
      return;
    }
    CLDOopClosure oop_cl(_heap);
    cld->oops_do(&oop_cl, ClassLoaderData::_claim_none, true /* clear_modified */);
    if (oop_cl._has_oops_into_young) {
      cld->record_modified_oops();
    }
  }
};

class LinyOldGenScanClosure : public BasicOopIterateClosure {
  LinyHeap*      _heap;
  LinyCardTable* _ct;

  template <typename T>
  void do_oop_work(T* p) {
    LinyYoungGC::try_scavenge(_heap, p, [&](oop) {
      _ct->inline_write_ref_field_gc(p);
    });
  }

public:
  LinyOldGenScanClosure(LinyHeap* heap, ReferenceProcessor* rp)
    : BasicOopIterateClosure(rp), _heap(heap), _ct(heap->card_table()) {}

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

template <bool TrackCards>
class LinyEvacScanClosure : public BasicOopIterateClosure {
  LinyHeap*      _heap;
  LinyCardTable* _ct;

  static constexpr uint RING_SIZE = 8;
  static constexpr uint RING_MASK = RING_SIZE - 1;
  struct Slot {
    narrowOop* p;
    oop        obj;
  };
  Slot _ring[RING_SIZE];
  uint _head;
  uint _count;

  inline void process_slot(narrowOop* p, oop obj) {
    bool dst_is_young;
    oop new_obj;
    if (obj->is_forwarded()) {
      new_obj = obj->forwardee();
      if (TrackCards) {
        uint8_t dst_attr = _heap->fast_attr_for(new_obj);
        dst_is_young = (dst_attr == LinyHeap::AttrToSurvivor || dst_attr == LinyHeap::AttrInCSet);
      } else {
        dst_is_young = false;
      }
    } else {
      new_obj = LinyYoungGC::copy_obj(_heap, obj, dst_is_young);
    }
    RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
    if (TrackCards && dst_is_young) {
      _ct->inline_write_ref_field_gc(p);
    }
  }

  inline void do_narrow_oop_ring(narrowOop* p) {
    narrowOop heap_oop = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(heap_oop)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(heap_oop);
    uint8_t attr = _heap->fast_attr_for(obj);
    if (attr == LinyHeap::AttrNotInCSet) {
      return;
    }
    if (attr == LinyHeap::AttrInCSet) {
      Prefetch::write(cast_from_oop<void*>(obj), 0);
      if (_count == RING_SIZE) {
        Slot& s = _ring[_head];
        process_slot(s.p, s.obj);
        s.p = p;
        s.obj = obj;
        _head = (_head + 1) & RING_MASK;
      } else {
        uint tail = (_head + _count) & RING_MASK;
        _ring[tail].p = p;
        _ring[tail].obj = obj;
        _count++;
      }
      return;
    }
    if (attr == LinyHeap::AttrToSurvivor) {
      if (TrackCards) {
        _ct->inline_write_ref_field_gc(p);
      }
      return;
    }
    // AttrYoungHumongous
    LinyRegion* r = _heap->region_for(obj);
    LinyRegion* sr = _heap->region_at(r->humongous_start());
    if (!sr->young_humongous_alive()) {
      sr->set_young_humongous_alive(true);
      if (sr->is_objarray_humongous()) {
        _heap->enqueue_young_humongous_objarray(sr->index());
      }
    }
    if (TrackCards) {
      _ct->inline_write_ref_field_gc(p);
    }
  }

public:
  LinyEvacScanClosure(LinyHeap* heap, ReferenceProcessor* rp)
    : BasicOopIterateClosure(rp), _heap(heap), _ct(heap->card_table()), _head(0), _count(0) {}

  ~LinyEvacScanClosure() {
    assert(_count == 0, "LinyEvacScanClosure ring must be flushed before destruction");
  }

  inline void flush() {
    while (_count > 0) {
      Slot& s = _ring[_head];
      _head = (_head + 1) & RING_MASK;
      _count--;
      process_slot(s.p, s.obj);
    }
  }

  void do_oop(narrowOop* p) override { do_narrow_oop_ring(p); }
  void do_oop(oop* p) override {
    LinyYoungGC::try_scavenge(_heap, p, [&](oop) {
      if (TrackCards) {
        _ct->inline_write_ref_field_gc(p);
      }
    });
  }
};

class LinyPromoFailureClosure : public BasicOopIterateClosure {
  LinyHeap* _heap;

  template <typename T>
  void do_oop_work(T* p) {
    LinyYoungGC::try_scavenge(_heap, p, [](oop) {});
  }

public:
  LinyPromoFailureClosure(LinyHeap* heap, ReferenceProcessor* rp)
    : BasicOopIterateClosure(rp), _heap(heap) {}

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

class LinyYoungIsAliveClosure : public BoolObjectClosure {
  LinyHeap* _heap;
public:
  explicit LinyYoungIsAliveClosure(LinyHeap* heap) : _heap(heap) {}

  bool do_object_b(oop p) override {
    LinyRegion* r = _heap->region_for(p);
    if (r->in_cset()) {
      return p->is_forwarded();
    }
    if (r->is_humongous()) {
      LinyRegion* sr = _heap->region_at(r->humongous_start());
      if (_heap->is_young_humongous(sr)) {
        return sr->young_humongous_alive();
      }
    }
    return true;
  }
};

class LinyYoungKeepAliveClosure : public OopClosure {
  LinyHeap*      _heap;
  LinyCardTable* _ct;

  template <typename T>
  void do_oop_work(T* p) {
    LinyYoungGC::try_scavenge(_heap, p, [&](oop) {
      if (_heap->is_in_reserved(p) && !_heap->region_for(p)->is_young_small()) {
        _ct->inline_write_ref_field_gc(p);
      }
    });
  }

public:
  explicit LinyYoungKeepAliveClosure(LinyHeap* heap)
    : _heap(heap), _ct(heap->card_table()) {}

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

class LinyAdjustWeakRootClosure : public OopClosure {
  LinyHeap* _heap;

  template <typename T>
  void do_oop_work(T* p) {
    oop obj = RawAccess<IS_NOT_NULL>::oop_load(p);
    LinyRegion* r = _heap->region_for(obj);
    if (r->in_cset()) {
      assert(obj->is_forwarded(), "weak root must be forwarded");
      RawAccess<IS_NOT_NULL>::oop_store(p, obj->forwardee());
    }
  }

public:
  explicit LinyAdjustWeakRootClosure(LinyHeap* heap) : _heap(heap) {}
  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { ShouldNotReachHere(); }
};

class LinyYoungEvacFollowersClosure : public VoidClosure {
  LinyHeap* _heap;
public:
  explicit LinyYoungEvacFollowersClosure(LinyHeap* heap) : _heap(heap) {}
  void do_void() override {
    LinyYoungGC::scan_evacuated_objs(_heap);
  }
};

class LinyRefProcProxyTask : public RefProcProxyTask {
  BoolObjectClosure& _is_alive;
  OopClosure&        _keep_alive;
  VoidClosure&       _complete_gc;

public:
  LinyRefProcProxyTask(BoolObjectClosure& is_alive,
                       OopClosure& keep_alive,
                       VoidClosure& complete_gc)
    : RefProcProxyTask("LinyRefProcProxyTask", 1),
      _is_alive(is_alive),
      _keep_alive(keep_alive),
      _complete_gc(complete_gc) {}

  void work(uint worker_id) override {
    assert(worker_id < _max_workers, "sanity");
    BarrierEnqueueDiscoveredFieldClosure enqueue;
    _rp_task->rp_work(worker_id, &_is_alive, &_keep_alive, &enqueue, &_complete_gc);
  }
};

template <typename OopClosureType>
static void scan_dirty_cards_in_old_region_impl(LinyHeap* heap,
                                                LinyRegion* r,
                                                HeapWord* scan_end,
                                                OopClosureType* cl) {
  if (scan_end <= r->bottom()) {
    return;
  }

  LinyCardTable* const card_table = heap->card_table();
  LinyBlockOffsetTable* const bot = heap->bot();
  MemRegion mr(r->bottom(), scan_end);

  struct {
    HeapWord* start_addr;
    HeapWord* end_addr;
  } cached_obj { nullptr, mr.start() };

  auto object_start = [&](const HeapWord* addr) -> HeapWord* {
    if (addr < cached_obj.end_addr) {
      return cached_obj.start_addr;
    }
    HeapWord* cur = bot->block_start_reaching_into_card(addr);
    HeapWord* last = cur;
    while (cur <= addr) {
      last = cur;
      cur += cast_to_oop(cur)->size();
    }
    cached_obj.start_addr = last;
    cached_obj.end_addr = last + cast_to_oop(last)->size();
    return last;
  };

  using CardValue = CardTable::CardValue;
  CardValue* const start_card = card_table->byte_for(mr.start());
  CardValue* const end_card   = card_table->byte_for(mr.last()) + 1;

  CardValue* const clear_limit = CardTable::is_card_aligned(mr.end())
                                 ? end_card
                                 : (end_card - 1);

  for (CardValue* cur_card = start_card; cur_card < end_card; ) {
    CardValue* dirty_l = LinyCardTable::find_first_dirty_card(cur_card, end_card);
    if (dirty_l == end_card) {
      break;
    }

    HeapWord* addr_l = card_table->addr_for(dirty_l);
    HeapWord* obj_addr = object_start(addr_l);

    CardValue* dirty_r = dirty_l + 1;
    while (dirty_r < end_card) {
      if (LinyCardTable::is_dirty(dirty_r)) {
        dirty_r++;
        continue;
      }
      HeapWord* addr = card_table->addr_for(dirty_r);
      HeapWord* os = object_start(addr);
      if (os == addr) {
        break;
      }
      oop obj = cast_to_oop(os);
      if (obj->is_objArray()) {
        break;
      }
      CardValue* obj_final = card_table->byte_for(os + obj->size() - 1);
      if (LinyCardTable::is_clean(obj_final)) {
        dirty_r = obj_final;
        break;
      }
      dirty_r = obj_final + 1;
    }

    HeapWord* addr_r = (dirty_r == end_card) ? mr.end() : card_table->addr_for(dirty_r);

    CardValue* cl_l = MIN2(dirty_l, clear_limit);
    CardValue* cl_r = MIN2(dirty_r, clear_limit);
    if (cl_l < cl_r) {
      memset(cl_l, CardTable::clean_card_val(), pointer_delta(cl_r, cl_l, sizeof(CardValue)));
    }

    while (obj_addr < addr_r) {
      oop obj = cast_to_oop(obj_addr);
      HeapWord* obj_end = obj_addr + obj->size();
      if (!obj->is_typeArray()) {
        if (obj->is_objArray()) {
          obj->oop_iterate(cl, MemRegion(addr_l, addr_r));
        } else {
          obj->oop_iterate(cl, MemRegion(addr_l, obj_end));
        }
      }
      if (obj_end >= addr_r) {
        break;
      }
      obj_addr = obj_end;
    }

    cur_card = (dirty_r < end_card) ? (dirty_r + 1) : end_card;
  }
}

template <typename OopClosureType>
static void scan_dirty_cards_in_objarray_humongous_impl(LinyHeap* heap,
                                                        LinyRegion* r,
                                                        OopClosureType* cl) {
  oop obj = cast_to_oop(r->bottom());
  Klass* klass = obj->klass();
  if (klass->is_typeArray_klass()) {
    return;
  }

  LinyCardTable* const card_table = heap->card_table();
  MemRegion mr(r->bottom(), r->top());

  if (r->fresh_humongous()) {
    card_table->clear_range(mr.start(), mr.end());
    r->set_fresh_humongous(false);
    ContinuationGCSupport::transform_stack_chunk(obj, klass);
    obj->oop_iterate(cl);
    return;
  }

  using CardValue = CardTable::CardValue;
  CardValue* start_card = card_table->byte_for(mr.start());
  CardValue* end_card   = card_table->byte_for(mr.last()) + 1;

  if (!klass->is_objArray_klass()) {
    if (LinyCardTable::find_first_dirty_card(start_card, end_card) != end_card) {
      memset(start_card, CardTable::clean_card_val(), pointer_delta(end_card, start_card, sizeof(CardValue)));
      ContinuationGCSupport::transform_stack_chunk(obj, klass);
      obj->oop_iterate(cl);
    }
    return;
  }

  for (CardValue* cur_card = start_card; cur_card < end_card; ) {
    CardValue* dirty_l = LinyCardTable::find_first_dirty_card(cur_card, end_card);
    if (dirty_l == end_card) {
      break;
    }
    CardValue* dirty_r = dirty_l + 1;
    while (dirty_r < end_card && LinyCardTable::is_dirty(dirty_r)) {
      dirty_r++;
    }

    memset(dirty_l, CardTable::clean_card_val(), pointer_delta(dirty_r, dirty_l, sizeof(CardValue)));

    HeapWord* addr_l = MAX2(mr.start(), card_table->addr_for(dirty_l));
    HeapWord* addr_r = (dirty_r == end_card) ? mr.end() : MIN2(mr.end(), card_table->addr_for(dirty_r));
    if (addr_l < addr_r) {
      obj->oop_iterate(cl, MemRegion(addr_l, addr_r));
    }
    cur_card = (dirty_r < end_card) ? (dirty_r + 1) : end_card;
  }
}

void LinyHeap::scan_dirty_cards_in_old_region(LinyRegion* r, HeapWord* scan_end) {
  LinyOldGenScanClosure cl(this, _young_ref_processor);
  scan_dirty_cards_in_old_region_impl(this, r, scan_end, &cl);
}

void LinyHeap::scan_dirty_cards_in_objarray_humongous(LinyRegion* r) {
  LinyOldGenScanClosure cl(this, _young_ref_processor);
  scan_dirty_cards_in_objarray_humongous_impl(this, r, &cl);
}

void LinyHeap::scan_dirty_old_and_humongous_cards() {
  int pre_old_count = _old_regions.length();
  for (int i = 0; i < pre_old_count; i++) {
    LinyRegion* r = &_regions[_old_regions.at(i)];
    scan_dirty_cards_in_old_region(r, r->saved_top());
  }

  for (int i = 0; i < _humongous_regions.length(); i++) {
    LinyRegion* r = &_regions[_humongous_regions.at(i)];
    if (r->is_objarray_humongous() && !is_young_humongous(r)) {
      scan_dirty_cards_in_objarray_humongous(r);
    }
  }
}

void LinyHeap::scan_evacuated_objs() {
  LinyEvacScanClosure<false> young_cl(this, _young_ref_processor);
  LinyEvacScanClosure<true>  old_cl(this, _young_ref_processor);
  const intx interval = PrefetchScanIntervalInBytes;

  auto scan_region = [&](LinyRegion* r, auto& cl) -> bool {
    HeapWord* p = r->saved_top();
    HeapWord* t = r->top();
    if (p >= t) {
      return false;
    }
    do {
      while (p < t) {
        Prefetch::write(p, interval);
        p += cast_to_oop(p)->oop_iterate_size(&cl);
      }
      cl.flush();
      t = r->top();
    } while (p < t);
    r->set_saved_top(t);
    return true;
  };

  bool progress;
  do {
    progress = false;

    while (_young_surv_scan_idx < _to_survivor_regions.length()) {
      LinyRegion* r = &_regions[_to_survivor_regions.at(_young_surv_scan_idx)];
      if (scan_region(r, young_cl)) {
        progress = true;
      }
      if (r == _current_survivor_alloc) {
        break;
      }
      _young_surv_scan_idx++;
    }

    if (_young_pre_old_alloc != nullptr) {
      if (scan_region(_young_pre_old_alloc, old_cl)) {
        progress = true;
      }
      if (_young_pre_old_alloc != _current_old_alloc) {
        _young_pre_old_alloc = nullptr;
      }
    }

    while (_young_old_scan_idx < _old_regions.length()) {
      LinyRegion* r = &_regions[_old_regions.at(_young_old_scan_idx)];
      if (scan_region(r, old_cl)) {
        progress = true;
      }
      if (r == _current_old_alloc) {
        break;
      }
      _young_old_scan_idx++;
    }

    while (_young_hum_objarr_scan_idx < _young_hum_objarr_queue.length()) {
      progress = true;
      LinyRegion* sr = &_regions[_young_hum_objarr_queue.at(_young_hum_objarr_scan_idx++)];
      assert(sr->is_starts_humongous() && sr->is_objarray_humongous(), "sanity");
      _card_table->clear_range(sr->bottom(), sr->top());
      oop hum_obj = cast_to_oop(sr->bottom());
      ContinuationGCSupport::transform_stack_chunk(hum_obj);
      hum_obj->oop_iterate(&old_cl);
      old_cl.flush();
    }
  } while (progress);

  assert(_promo_failure_scan_stack.is_empty(), "promo failure stack must be drained");
}

void LinyHeap::handle_promotion_failure(oop old_obj) {
  _promotion_failed.store_relaxed(true);
  ContinuationGCSupport::transform_stack_chunk(old_obj);
  old_obj->forward_to_self();
  _promo_failure_scan_stack.push(old_obj);

  if (!_promo_failure_drain_in_progress) {
    _promo_failure_drain_in_progress = true;
    drain_promo_failure_scan_stack();
    _promo_failure_drain_in_progress = false;
  }
}

void LinyHeap::drain_promo_failure_scan_stack() {
  LinyPromoFailureClosure cl(this, _young_ref_processor);
  while (!_promo_failure_scan_stack.is_empty()) {
    oop obj = _promo_failure_scan_stack.pop();
    obj->oop_iterate(&cl);
  }
}

oop LinyHeap::copy_to_survivor_or_old(oop old_obj, bool& dst_is_young) {
  Klass* klass = old_obj->klass();
  size_t s = old_obj->size_given_klass(klass);
  HeapWord* dst = nullptr;
  bool tenured = false;

  if (_tenuring_threshold > 0 && old_obj->age() < _tenuring_threshold) {
    dst = allocate_in_to_survivor(s);
  }

  if (dst == nullptr) {
    dst = allocate_in_old(s);
    if (dst == nullptr) {
      handle_promotion_failure(old_obj);
      dst_is_young = true;
      return old_obj;
    }
    tenured = true;
  }

  Prefetch::write(dst, PrefetchCopyIntervalInBytes);
  Copy::aligned_disjoint_words(cast_from_oop<HeapWord*>(old_obj), dst, s);

  oop new_obj = cast_to_oop(dst);
  ContinuationGCSupport::transform_stack_chunk(new_obj, klass);

  if (!tenured) {
    new_obj->incr_age();
    _age_table.add(new_obj, s);
    dst_is_young = true;
  } else {
    _young_promoted_words += s;
    dst_is_young = false;
  }

  old_obj->forward_to(new_obj);
  return new_obj;
}

void LinyHeap::remove_young_forwarding_pointers() {
  auto reset_region = [](LinyRegion* r) {
    HeapWord* p = r->bottom();
    HeapWord* t = r->top();
    while (p < t) {
      oop obj = cast_to_oop(p);
      if (obj->is_self_forwarded()) {
        obj->unset_self_forwarded();
      } else if (obj->is_forwarded()) {
        obj->set_mark(obj->forwardee()->prototype_mark());
      }
      p += obj->size();
    }
    r->set_in_cset(false);
  };

  for (int i = 0; i < _eden_regions.length(); i++) {
    reset_region(&_regions[_eden_regions.at(i)]);
  }
  for (int i = 0; i < _survivor_regions.length(); i++) {
    reset_region(&_regions[_survivor_regions.at(i)]);
  }
}

// ---------------------------------------------------------------------------
// Parallel Young GC Evacuation (per-worker exclusive regions + CAS forwarding)
// ---------------------------------------------------------------------------

class LinyParYoungWorkerState : public CHeapObj<mtGC> {
  LinyHeap*             _heap;
  LinyCardTable*        _ct;
  LinyBlockOffsetTable* _bot;
  uint                  _worker_id;
  uint                  _n_workers;
  uint                  _tenuring_threshold;
  LinyRegion*           _surv_reg;
  LinyRegion*           _old_reg;
  AgeTable              _age_table;
  size_t                _promoted_words;
  LinyMarkTaskQueue*    _queue;
  PartialArraySplitter* _splitter;

  static inline size_t calc_array_stride(size_t array_len, uint n_workers) {
    const size_t stride = (array_len + n_workers - 1) / n_workers;
    return clamp(stride, (size_t)ArrayMarkingMinStride, (size_t)ObjArrayMarkingStride);
  }

  inline HeapWord* alloc_local_survivor(size_t s) {
    if (_surv_reg != nullptr) {
      HeapWord* res = _surv_reg->allocate(s);
      if (res != nullptr) {
        return res;
      }
    }
    LinyRegion* r = _heap->par_allocate_to_survivor_region();
    if (r == nullptr) {
      return nullptr;
    }
    _surv_reg = r;
    return r->allocate(s);
  }

  inline HeapWord* alloc_local_old(size_t s) {
    if (_old_reg != nullptr) {
      HeapWord* res = _old_reg->allocate(s);
      if (res != nullptr) {
        return res;
      }
    }
    LinyRegion* r = _heap->par_allocate_old_region();
    if (r == nullptr) {
      return nullptr;
    }
    _old_reg = r;
    return r->allocate(s);
  }

public:
  LinyParYoungWorkerState(LinyHeap* heap, uint worker_id, uint n_workers)
    : _heap(heap),
      _ct(heap->card_table()),
      _bot(heap->bot()),
      _worker_id(worker_id),
      _n_workers(n_workers),
      _tenuring_threshold(heap->tenuring_threshold()),
      _surv_reg(nullptr),
      _old_reg(nullptr),
      _age_table(false /* global */),
      _promoted_words(0),
      _queue(heap->worker_mark_queue(worker_id)),
      _splitter(heap->worker_splitter(worker_id)) {}

  LinyHeap*          heap() const           { return _heap; }
  LinyCardTable*     card_table() const     { return _ct; }
  LinyRegion*        old_reg() const        { return _old_reg; }
  AgeTable*          age_table()            { return &_age_table; }
  size_t             promoted_words() const { return _promoted_words; }
  LinyMarkTaskQueue* queue() const          { return _queue; }

  inline oop copy_or_forward(oop old_obj, bool& dst_is_young) {
    markWord m = old_obj->mark_acquire();
    if (m.is_forwarded()) {
      oop new_obj = old_obj->forwardee(m);
      uint8_t dst_attr = _heap->fast_attr_for(new_obj);
      dst_is_young = (dst_attr == LinyHeap::AttrToSurvivor || dst_attr == LinyHeap::AttrInCSet);
      return new_obj;
    }

    Klass* klass = UseCompactObjectHeaders
                   ? CompressedKlassPointers::decode_not_null(m.narrow_klass())
                   : old_obj->klass();
    size_t s = old_obj->size_given_klass(klass);

    HeapWord* dst = nullptr;
    bool tenured = false;
    if (_tenuring_threshold > 0 && m.age() < _tenuring_threshold) {
      dst = alloc_local_survivor(s);
    }
    if (dst == nullptr) {
      dst = alloc_local_old(s);
      if (dst == nullptr) {
        oop prev = old_obj->forward_to_self_atomic(m, memory_order_release);
        if (prev == nullptr) {
          _heap->set_promotion_failed();
          if (klass->is_stack_chunk_instance_klass()) [[unlikely]] {
            ContinuationGCSupport::transform_stack_chunk(old_obj, klass);
          }
          if (!klass->is_typeArray_klass()) {
            _queue->push(ScannerTask(old_obj));
          }
          dst_is_young = true;
          return old_obj;
        }
        uint8_t dst_attr = _heap->fast_attr_for(prev);
        dst_is_young = (dst_attr == LinyHeap::AttrToSurvivor || dst_attr == LinyHeap::AttrInCSet);
        return prev;
      }
      tenured = true;
    }

    Prefetch::write(dst, PrefetchCopyIntervalInBytes);
    Copy::aligned_disjoint_words(cast_from_oop<HeapWord*>(old_obj), dst, s);

    oop new_obj = cast_to_oop(dst);
    new_obj->set_mark(tenured ? m : m.incr_age());
    if (klass->is_stack_chunk_instance_klass()) [[unlikely]] {
      ContinuationGCSupport::transform_stack_chunk(new_obj, klass);
    }

    oop prev = old_obj->forward_to_atomic(new_obj, m, memory_order_release);
    if (prev != nullptr) {
      // Lost forwarding race: undo private bump allocation (zero waste, BOT untouched).
      (tenured ? _old_reg : _surv_reg)->set_top(dst);
      uint8_t dst_attr = _heap->fast_attr_for(prev);
      dst_is_young = (dst_attr == LinyHeap::AttrToSurvivor || dst_attr == LinyHeap::AttrInCSet);
      return prev;
    }

    if (tenured) {
      _bot->update_for_block(dst, dst + s);
      _promoted_words += s;
      dst_is_young = false;
    } else {
      _age_table.add(new_obj, s);
      dst_is_young = true;
    }

    if (!klass->is_typeArray_klass()) {
      _queue->push(ScannerTask(new_obj));
    }
    return new_obj;
  }

  template <typename T, typename Func>
  inline void try_scavenge(T* p, Func&& on_young_target) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(heap_oop)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(heap_oop);
    uint8_t attr = _heap->fast_attr_for(obj);

    if (attr == LinyHeap::AttrNotInCSet) {
      return;
    }

    if (attr == LinyHeap::AttrInCSet) {
      bool dst_is_young;
      oop new_obj = copy_or_forward(obj, dst_is_young);
      RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
      if (dst_is_young) {
        on_young_target(new_obj);
      }
      return;
    }

    if (attr == LinyHeap::AttrToSurvivor) {
      on_young_target(obj);
      return;
    }

    // AttrYoungHumongous
    LinyRegion* r = _heap->region_for(obj);
    LinyRegion* sr = _heap->region_at(r->humongous_start());
    if (sr->par_claim_young_humongous_alive() && sr->is_objarray_humongous()) {
      _ct->clear_range(sr->bottom(), sr->top());
      oop hum_obj = cast_to_oop(sr->bottom());
      Klass* k = hum_obj->klass();
      if (k->is_stack_chunk_instance_klass()) [[unlikely]] {
        ContinuationGCSupport::transform_stack_chunk(hum_obj, k);
      }
      _queue->push(ScannerTask(hum_obj));
    }
    on_young_target(obj);
  }

  template <typename YoungCl, typename OldCl>
  inline void dispatch_task(const ScannerTask& task, bool stolen, YoungCl& young_cl, OldCl& old_cl) {
    if (task.is_partial_array_state()) {
      PartialArraySplitter::Claim claim =
        _splitter->claim(task.to_partial_array_state(), _queue, stolen);
      if (claim._start < claim._end) {
        uint8_t attr = _heap->fast_attr_for(claim._array);
        if (attr == LinyHeap::AttrToSurvivor || attr == LinyHeap::AttrInCSet) {
          claim._array->oop_iterate_elements_range(&young_cl,
                                                   checked_cast<int>(claim._start),
                                                   checked_cast<int>(claim._end));
        } else {
          claim._array->oop_iterate_elements_range(&old_cl,
                                                   checked_cast<int>(claim._start),
                                                   checked_cast<int>(claim._end));
        }
      }
      return;
    }

    oop obj = task.to_oop();
    uint8_t attr = _heap->fast_attr_for(obj);
    const bool is_young = (attr == LinyHeap::AttrToSurvivor || attr == LinyHeap::AttrInCSet);

    if (obj->is_array_with_oops()) {
      objArrayOop arr = (objArrayOop)obj;
      const int len = arr->length();
      if (len <= 0) {
        return;
      }
      if (len <= (int)ObjArrayMarkingStride) {
        if (is_young) {
          arr->oop_iterate_elements_range(&young_cl, 0, len);
        } else {
          arr->oop_iterate_elements_range(&old_cl, 0, len);
        }
      } else {
        const size_t stride = calc_array_stride((size_t)len, _n_workers);
        PartialArraySplitter::Claim chunk = _splitter->start(_queue, arr, (size_t)len, stride);
        if (chunk._start < chunk._end) {
          if (is_young) {
            chunk._array->oop_iterate_elements_range(&young_cl,
                                                     checked_cast<int>(chunk._start),
                                                     checked_cast<int>(chunk._end));
          } else {
            chunk._array->oop_iterate_elements_range(&old_cl,
                                                     checked_cast<int>(chunk._start),
                                                     checked_cast<int>(chunk._end));
          }
        }
      }
    } else {
      if (is_young) {
        obj->oop_iterate(&young_cl);
      } else {
        obj->oop_iterate(&old_cl);
      }
    }
  }

  template <typename YoungCl, typename OldCl>
  void drain_local(YoungCl& young_cl, OldCl& old_cl) {
    do {
      ScannerTask task;
      while (_queue->pop_overflow(task)) {
        if (!_queue->try_push_to_taskqueue(task)) {
          dispatch_task(task, false, young_cl, old_cl);
        }
      }
      while (_queue->pop_local(task)) {
        dispatch_task(task, false, young_cl, old_cl);
      }
    } while (!_queue->is_empty());
  }
};

template <bool TrackCards>
class LinyParYoungEvacClosure : public BasicOopIterateClosure {
  LinyParYoungWorkerState* _state;
  LinyCardTable*           _ct;

  template <typename T>
  inline void do_oop_work(T* p) {
    _state->try_scavenge(p, [&](oop) {
      if (TrackCards) {
        _ct->inline_write_ref_field_gc(p);
      }
    });
  }

public:
  LinyParYoungEvacClosure(LinyParYoungWorkerState* state, ReferenceProcessor* rp)
    : BasicOopIterateClosure(rp), _state(state), _ct(state->card_table()) {}

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

class LinyParCLDScanClosure : public CLDClosure {
  class CLDOopClosure : public OopClosure {
    LinyParYoungWorkerState* _state;
  public:
    bool _has_oops_into_young;
    explicit CLDOopClosure(LinyParYoungWorkerState* state)
      : _state(state), _has_oops_into_young(false) {}

    void do_oop(oop* p) override {
      _state->try_scavenge(p, [&](oop) {
        _has_oops_into_young = true;
      });
    }
    void do_oop(narrowOop* p) override { ShouldNotReachHere(); }
  };

  LinyParYoungWorkerState* _state;
public:
  explicit LinyParCLDScanClosure(LinyParYoungWorkerState* state) : _state(state) {}

  void do_cld(ClassLoaderData* cld) override {
    if (!cld->has_modified_oops()) {
      return;
    }
    CLDOopClosure oop_cl(_state);
    cld->oops_do(&oop_cl, ClassLoaderData::_claim_none, true /* clear_modified */);
    if (oop_cl._has_oops_into_young) {
      cld->record_modified_oops();
    }
  }
};

class LinyParallelYoungTask : public WorkerTask {
  LinyHeap*                                 _heap;
  LinyParYoungWorkerState**                 _states;
  int                                       _pre_old_count;
  OopStorageSetStrongParState<false, false> _strong_roots_par_state;
  Atomic<bool>                              _clds_claimed;
  Atomic<bool>                              _nmethods_claimed;
  Atomic<int>                               _old_reg_claim_idx;
  Atomic<int>                               _hum_reg_claim_idx;
  TaskTerminator                            _terminator;

public:
  LinyParallelYoungTask(LinyHeap* heap,
                        uint n_workers,
                        LinyParYoungWorkerState** states,
                        int pre_old_count)
    : WorkerTask("Liny Parallel Young"),
      _heap(heap),
      _states(states),
      _pre_old_count(pre_old_count),
      _strong_roots_par_state(),
      _clds_claimed(false),
      _nmethods_claimed(false),
      _old_reg_claim_idx(0),
      _hum_reg_claim_idx(0),
      _terminator(n_workers, heap->mark_task_queues()) {}

  void work(uint worker_id) override {
    ResourceMark rm;
    LinyParYoungWorkerState* state = _states[worker_id];
    LinyParYoungEvacClosure<false> young_cl(state, _heap->young_ref_processor());
    LinyParYoungEvacClosure<true>  old_cl(state, _heap->young_ref_processor());

    // 1. Parallel Java thread stacks (ThreadsClaimTokenScope active in caller).
    Threads::possibly_parallel_oops_do(true, &young_cl, nullptr);

    // 2. One-shot strong CLD roots and scavengable nmethods.
    if (!_clds_claimed.load_relaxed() && !_clds_claimed.compare_exchange(false, true)) {
      LinyParCLDScanClosure cld_cl(state);
      ClassLoaderDataGraph::cld_do(&cld_cl);
    }
    if (!_nmethods_claimed.load_relaxed() && !_nmethods_claimed.compare_exchange(false, true)) {
      NMethodToOopClosure nm_cl(&young_cl, NMethodToOopClosure::FixRelocations);
      ScavengableNMethods::nmethods_do(&nm_cl);
    }

    // 3. Parallel VM strong OopStorage roots.
    _strong_roots_par_state.oops_do(&young_cl);

    // 4. Parallel dirty-card scanning of pre-existing Old regions (batched by 4).
    const GrowableArrayCHeap<uint32_t, mtGC>& old_regs = _heap->old_regions();
    while (true) {
      int start = _old_reg_claim_idx.fetch_then_add(4);
      if (start >= _pre_old_count) {
        break;
      }
      int end = MIN2(start + 4, _pre_old_count);
      for (int i = start; i < end; i++) {
        LinyRegion* r = _heap->region_at(old_regs.at(i));
        scan_dirty_cards_in_old_region_impl(_heap, r, r->saved_top(), &old_cl);
      }
    }

    // 5. Parallel dirty-card scanning of Old objArray/StackChunk humongous spans.
    const GrowableArrayCHeap<uint32_t, mtGC>& hum_regs = _heap->humongous_regions();
    const int hum_count = hum_regs.length();
    while (true) {
      int idx = _hum_reg_claim_idx.fetch_then_add(1);
      if (idx >= hum_count) {
        break;
      }
      LinyRegion* r = _heap->region_at(hum_regs.at(idx));
      if (r->is_objarray_humongous() && !_heap->is_young_humongous(r)) {
        scan_dirty_cards_in_objarray_humongous_impl(_heap, r, &old_cl);
      }
    }

    // 6. Parallel work-stealing evacuation drain until global termination.
    LinyMarkTaskQueueSet* qset = _heap->mark_task_queues();
    while (true) {
      state->drain_local(young_cl, old_cl);
      ScannerTask stolen;
      if (qset->steal(worker_id, stolen)) {
        state->dispatch_task(stolen, true, young_cl, old_cl);
        continue;
      }
      if (_terminator.offer_termination()) {
        break;
      }
    }
  }
};

class LinyParallelYoungRefProcProxyTask : public RefProcProxyTask {
  LinyHeap*                 _heap;
  LinyParYoungWorkerState** _states;
  LinyYoungIsAliveClosure&  _is_alive;

  class ParKeepAliveClosure : public OopClosure {
    LinyParYoungWorkerState* _state;
    LinyHeap*                _heap;
    LinyCardTable*           _ct;

    template <typename T>
    void do_oop_work(T* p) {
      _state->try_scavenge(p, [&](oop) {
        if (_heap->is_in_reserved(p) && !_heap->region_for(p)->is_young_small()) {
          _ct->inline_write_ref_field_gc(p);
        }
      });
    }

  public:
    explicit ParKeepAliveClosure(LinyParYoungWorkerState* state)
      : _state(state), _heap(state->heap()), _ct(state->card_table()) {}
    void do_oop(oop* p) override       { do_oop_work(p); }
    void do_oop(narrowOop* p) override { do_oop_work(p); }
  };

  class ParCompleteGCClosure : public VoidClosure {
    LinyParYoungWorkerState*        _state;
    LinyParYoungEvacClosure<false>& _young_cl;
    LinyParYoungEvacClosure<true>&  _old_cl;
  public:
    ParCompleteGCClosure(LinyParYoungWorkerState* state,
                         LinyParYoungEvacClosure<false>& young_cl,
                         LinyParYoungEvacClosure<true>& old_cl)
      : _state(state), _young_cl(young_cl), _old_cl(old_cl) {}
    void do_void() override {
      _state->drain_local(_young_cl, _old_cl);
    }
  };

public:
  LinyParallelYoungRefProcProxyTask(LinyHeap* heap,
                                    LinyParYoungWorkerState** states,
                                    LinyYoungIsAliveClosure& is_alive,
                                    uint max_workers)
    : RefProcProxyTask("LinyParallelYoungRefProcProxyTask", max_workers),
      _heap(heap),
      _states(states),
      _is_alive(is_alive) {}

  void work(uint worker_id) override {
    ResourceMark rm;
    LinyParYoungWorkerState* state = _states[worker_id];
    LinyParYoungEvacClosure<false> young_cl(state, _heap->young_ref_processor());
    LinyParYoungEvacClosure<true>  old_cl(state, _heap->young_ref_processor());
    ParKeepAliveClosure keep_alive(state);
    ParCompleteGCClosure complete_gc(state, young_cl, old_cl);
    BarrierEnqueueDiscoveredFieldClosure enqueue;
    _rp_task->rp_work(worker_id, &_is_alive, &keep_alive, &enqueue, &complete_gc);
  }
};

void LinyHeap::do_young_evacuation_parallel(uint n_workers, int pre_old_count) {
  LinyParYoungWorkerState** states = NEW_C_HEAP_ARRAY(LinyParYoungWorkerState*, n_workers, mtGC);
  for (uint i = 0; i < n_workers; i++) {
    states[i] = new LinyParYoungWorkerState(this, i, n_workers);
  }

  LinyYoungIsAliveClosure is_alive(this);
  ReferenceProcessorIsAliveMutator is_alive_mutator(_young_ref_processor, &is_alive);

  {
    ThreadsClaimTokenScope threads_claim_scope;
    LinyParallelYoungTask young_task(this, n_workers, states, pre_old_count);
    _workers->run_task(&young_task, n_workers);
  }

  {
    ReferenceProcessorPhaseTimes pt(_young_timer, _young_ref_processor->max_num_queues());
    LinyParallelYoungRefProcProxyTask ref_task(this, states, is_alive, n_workers);
    _young_ref_processor->process_discovered_references(ref_task, _workers, pt);
  }

  {
    LinyAdjustWeakRootClosure weak_cl(this);
    WeakProcessor::weak_oops_do(_workers, &is_alive, &weak_cl, 1);
  }

  LinyRegion* best_old = nullptr;
  size_t best_free = 0;
  for (uint i = 0; i < n_workers; i++) {
    _age_table.merge(states[i]->age_table());
    _young_promoted_words += states[i]->promoted_words();
    LinyRegion* old_r = states[i]->old_reg();
    if (old_r != nullptr && old_r->free_words() > best_free) {
      best_old = old_r;
      best_free = old_r->free_words();
    }
    _worker_splitters[i].reset();
    assert(_worker_mark_queues[i]->is_empty(), "young worker queue must be empty");
    delete states[i];
  }
  FREE_C_HEAP_ARRAY(states);
  _current_old_alloc = best_old;
}

bool LinyHeap::do_young_collection(bool clear_soft_refs) {
  IsSTWGCActiveMark gc_active_mark;
  SvcGCMarker sgcm(SvcGCMarker::MINOR);
  GCIdMark gc_id_mark;
  GCTraceTime(Info, gc) tm("Pause Young (Liny)", nullptr, gc_cause(), true);
  TraceMemoryManagerStats tmms(_young_manager, gc_cause(), "end of minor GC");

  print_before_gc();
  size_t used_before = used();
  size_t cap_before = capacity();
  jlong gc_start_ns = os::javaTimeNanos();
  increment_total_collections(false);
  const bool should_verify = total_collections() >= VerifyGCStartAt;
  if (should_verify && VerifyBeforeGC) {
    prepare_for_verify();
    Universe::verify("Before GC");
  }

  gc_prologue();
  COMPILER2_PRESENT(DerivedPointerTable::clear());

  _young_timer->register_gc_start();

  const bool use_parallel = (_workers != nullptr &&
                             _workers->active_workers() > 1 &&
                             (_eden_regions.length() + _survivor_regions.length() >= 8 ||
                              _old_regions.length() >= 64));

  _young_ref_processor->set_mt_discovery(use_parallel);
  _young_ref_processor->start_discovery(clear_soft_refs);

  _promotion_failed.store_relaxed(false);
  _promo_failure_drain_in_progress = false;
  _age_table.clear();
  _current_survivor_alloc = nullptr;
  _to_survivor_regions.clear();
  _young_promoted_words = 0;

  const int pre_old_count = _old_regions.length();
  _young_surv_scan_idx = 0;
  _young_old_scan_idx  = pre_old_count;
  _young_pre_old_alloc = _current_old_alloc;
  _young_hum_objarr_scan_idx = 0;
  _young_hum_objarr_queue.clear();

  _to_survivor_region_limit = MAX2((uint32_t)2, (uint32_t)(_eden_regions.length() / 4));

  size_t collected_young_words = 0;
  for (int i = 0; i < _eden_regions.length(); i++) {
    uint32_t idx = _eden_regions.at(i);
    LinyRegion* r = &_regions[idx];
    r->set_in_cset(true);
    _fast_attr[idx] = AttrInCSet;
    collected_young_words += r->used_words();
  }
  for (int i = 0; i < _survivor_regions.length(); i++) {
    uint32_t idx = _survivor_regions.at(i);
    LinyRegion* r = &_regions[idx];
    r->set_in_cset(true);
    _fast_attr[idx] = AttrInCSet;
    collected_young_words += r->used_words();
  }

  for (int i = 0; i < _humongous_regions.length(); i++) {
    uint32_t idx = _humongous_regions.at(i);
    LinyRegion* sr = &_regions[idx];
    sr->set_young_humongous_alive(false);
    if (sr->fresh_humongous()) {
      oop obj = cast_to_oop(sr->bottom());
      sr->set_objarray_humongous(!obj->is_typeArray());
    }
    if (is_young_humongous(sr)) {
      uint32_t span = sr->humongous_span();
      memset(&_fast_attr[idx], AttrYoungHumongous, span);
    }
  }

  for (int i = 0; i < pre_old_count; i++) {
    LinyRegion* r = &_regions[_old_regions.at(i)];
    r->set_saved_top(r->top());
  }

  if (use_parallel) {
    // Give each worker exclusive fresh Old destination regions so no worker
    // ever collides with dirty-card scanning on pre-existing Old regions.
    _current_old_alloc = nullptr;
    do_young_evacuation_parallel(_workers->active_workers(), pre_old_count);
  } else {
    LinyYoungIsAliveClosure is_alive(this);
    ReferenceProcessorIsAliveMutator is_alive_mutator(_young_ref_processor, &is_alive);

    jlong t_cards_start = os::javaTimeNanos();
    {
      scan_dirty_old_and_humongous_cards();
    }
    jlong t_roots_start = os::javaTimeNanos();
    {
      LinyRootScanClosure root_cl(this);
      LinyCLDScanClosure cld_cl(this);
      NMethodToOopClosure nm_cl(&root_cl, NMethodToOopClosure::FixRelocations);

      ClassLoaderDataGraph::cld_do(&cld_cl);
      Threads::oops_do(&root_cl, nullptr);
      ScavengableNMethods::nmethods_do(&nm_cl);
      OopStorageSet::strong_oops_do(&root_cl);
    }

    jlong t_evac_start = os::javaTimeNanos();
    scan_evacuated_objs();

    jlong t_ref_start = os::javaTimeNanos();
    {
      LinyYoungKeepAliveClosure keep_alive(this);
      LinyYoungEvacFollowersClosure complete_gc(this);
      ReferenceProcessorPhaseTimes pt(_young_timer, _young_ref_processor->max_num_queues());
      LinyRefProcProxyTask task(is_alive, keep_alive, complete_gc);
      _young_ref_processor->process_discovered_references(task, nullptr, pt);
    }

    jlong t_weak_start = os::javaTimeNanos();
    {
      LinyAdjustWeakRootClosure weak_cl(this);
      WeakProcessor::weak_oops_do(&is_alive, &weak_cl);
    }
    jlong t_weak_end = os::javaTimeNanos();

    log_debug(gc, phases)("Liny Young phases: prep=%.2fms cards=%.2fms roots=%.2fms evac=%.2fms ref=%.2fms weak=%.2fms (eden=%d surv=%d old=%d promo=%zuK)",
                          (t_cards_start - gc_start_ns) / 1e6,
                          (t_roots_start - t_cards_start) / 1e6,
                          (t_evac_start - t_roots_start) / 1e6,
                          (t_ref_start - t_evac_start) / 1e6,
                          (t_weak_start - t_ref_start) / 1e6,
                          (t_weak_end - t_weak_start) / 1e6,
                          _eden_regions.length(), _survivor_regions.length(),
                          _old_regions.length(),
                          (_young_promoted_words * HeapWordSize) / K);
  }

  for (int i = 0; i < _eden_regions.length(); i++) {
    _fast_attr[_eden_regions.at(i)] = AttrNotInCSet;
  }
  for (int i = 0; i < _survivor_regions.length(); i++) {
    _fast_attr[_survivor_regions.at(i)] = AttrNotInCSet;
  }
  for (int i = 0; i < _to_survivor_regions.length(); i++) {
    _fast_attr[_to_survivor_regions.at(i)] = AttrNotInCSet;
  }
  for (int i = 0; i < _humongous_regions.length(); i++) {
    uint32_t idx = _humongous_regions.at(i);
    if (_fast_attr[idx] != AttrNotInCSet) {
      memset(&_fast_attr[idx], AttrNotInCSet, _regions[idx].humongous_span());
    }
  }

  uint32_t eager_reclaimed_humongous = 0;

  if (!promotion_failed()) {
    for (int i = 0; i < _eden_regions.length(); i++) {
      free_region(&_regions[_eden_regions.at(i)]);
    }
    _eden_regions.clear();
    _eden_bytes = 0;

    for (int i = 0; i < _survivor_regions.length(); i++) {
      free_region(&_regions[_survivor_regions.at(i)]);
    }
    _survivor_regions.clear();

    size_t surv_used = 0;
    size_t to_surv_used_words = 0;
    const bool survivor_overflowed =
        ((uint32_t)_to_survivor_regions.length() >= _to_survivor_region_limit &&
         _young_promoted_words > 0);
    for (int i = 0; i < _to_survivor_regions.length(); i++) {
      uint32_t idx = _to_survivor_regions.at(i);
      LinyRegion* r = &_regions[idx];
      if (r->is_empty()) {
        free_region(r);
        continue;
      }
      r->set_state(LinyRegion::Survivor);
      _survivor_regions.append(idx);
      surv_used += r->capacity_bytes();
      to_surv_used_words += r->used_words();
    }
    _to_survivor_regions.clear();
    _survivor_bytes = surv_used;

    int write_pos = 0;
    size_t new_hum_bytes = 0;
    size_t new_yhum_bytes = 0;
    for (int i = 0; i < _humongous_regions.length(); i++) {
      uint32_t idx = _humongous_regions.at(i);
      LinyRegion* sr = &_regions[idx];
      size_t span_bytes = (size_t)sr->humongous_span() * _region_bytes;
      if (is_young_humongous(sr)) {
        if (!sr->young_humongous_alive()) {
          free_humongous_span(sr);
          eager_reclaimed_humongous++;
          continue;
        }
        sr->set_fresh_humongous(false);
        if (sr->is_objarray_humongous()) {
          sr->set_age(LinyHumongousTenuringThreshold);
        } else {
          sr->incr_age();
          if (sr->age() < LinyHumongousTenuringThreshold) {
            new_yhum_bytes += span_bytes;
          }
        }
      }
      _humongous_regions.at_put(write_pos++, idx);
      new_hum_bytes += span_bytes;
    }
    _humongous_regions.trunc_to(write_pos);
    _humongous_bytes = new_hum_bytes;
    _young_humongous_bytes = new_yhum_bytes;
    _young_hum_objarr_queue.clear();

    const size_t total_survived_words = to_surv_used_words + _young_promoted_words;
    const bool high_survival = (collected_young_words >= 4 * _region_words) &&
                               (total_survived_words * 100 >= collected_young_words * 60);
    const bool low_survival  = (collected_young_words == 0) ||
                               (total_survived_words * 100 < collected_young_words * 50);

    if (high_survival) {
      _tenuring_threshold = 0;
    } else if (_tenuring_threshold == 0) {
      if (low_survival) {
        _tenuring_threshold = MIN2((uint)2, (uint)LinyMaxTenuringThreshold);
      }
    } else {
      size_t desired_surv_words = MAX2(_region_words,
                                       ((size_t)_to_survivor_region_limit * _region_words) / 2);
      uint next_thresh = MIN2(_age_table.compute_tenuring_threshold(desired_surv_words),
                              LinyMaxTenuringThreshold);
      if (survivor_overflowed && next_thresh > 1) {
        next_thresh = 1;
      }
      _tenuring_threshold = next_thresh;
    }

    if (collected_young_words >= 4 * _region_words) {
      double surv_pct = (100.0 * (double)total_survived_words) / (double)collected_young_words;
      if (surv_pct > _young_surv_pct_ewma) {
        _young_surv_pct_ewma = surv_pct;
      } else {
        _young_surv_pct_ewma = 0.80 * _young_surv_pct_ewma + 0.20 * surv_pct;
      }
    }

    ScavengableNMethods::prune_nmethods_not_into_young();

    jlong gc_end_ns = os::javaTimeNanos();
    update_gc_cpu_pacing(gc_start_ns, gc_end_ns);
    recompute_pacing();

    return_free_regions_to_os(false /* eager_all */, false /* drain_cushions */);
    update_capacity_and_used_at_gc();

    _last_gc_activity_ns.store_relaxed(gc_end_ns);
    _idle_gc_done.store_relaxed(false);
  } else {
    _young_surv_pct_ewma = 35.0;
    _promo_failure_scan_stack.clear(true);
    _young_hum_objarr_queue.clear();
    remove_young_forwarding_pointers();
    for (int i = 0; i < _to_survivor_regions.length(); i++) {
      uint32_t idx = _to_survivor_regions.at(i);
      LinyRegion* r = &_regions[idx];
      if (r->is_empty()) {
        free_region(r);
        continue;
      }
      r->set_state(LinyRegion::Survivor);
      _survivor_regions.append(idx);
      _survivor_bytes += _region_bytes;
    }
    _to_survivor_regions.clear();
    log_info(gc, promotion)("LinyGC promotion failed; escalating to Old/Full GC");
  }

  _young_timer->register_gc_end();
  COMPILER2_PRESENT(DerivedPointerTable::update_pointers());

  log_info(gc, heap)("Liny Young: %zuK->%zuK(%zuK->%zuK) old=%zuK hum=%zuK(reclaimed=%u) os_ret=%zu",
                     used_before / K, used() / K, cap_before / K, capacity() / K,
                     _old_bytes / K, _humongous_bytes / K, eager_reclaimed_humongous,
                     _os_returned_regions.load_relaxed() + _pending_os_return_regions.load_relaxed());

  gc_epilogue();
  print_after_gc();
  if (!promotion_failed() && should_verify && VerifyAfterGC) {
    Universe::verify("After GC");
  }
  return !promotion_failed();
}
