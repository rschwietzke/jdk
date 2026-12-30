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
 */

#include "classfile/classLoaderData.inline.hpp"
#include "classfile/classLoaderDataGraph.hpp"
#include "classfile/systemDictionary.hpp"
#include "code/codeCache.hpp"
#include "compiler/oopMap.hpp"
#include "gc/lean/leanBlockOffsetTable.hpp"
#include "gc/lean/leanCardTable.hpp"
#include "gc/lean/leanFullGC.hpp"
#include "gc/lean/leanHeap.hpp"
#include "gc/shared/classUnloadingContext.hpp"
#include "gc/shared/collectedHeap.inline.hpp"
#include "gc/shared/continuationGCSupport.inline.hpp"
#include "gc/shared/fullGCForwarding.inline.hpp"
#include "gc/shared/gc_globals.hpp"
#include "gc/shared/gcTimer.hpp"
#include "gc/shared/gcTrace.hpp"
#include "gc/shared/gcTraceTime.inline.hpp"
#include "gc/shared/oopStorageSet.inline.hpp"
#include "gc/shared/preservedMarks.inline.hpp"
#include "gc/shared/referenceProcessorPhaseTimes.hpp"
#include "gc/shared/space.hpp"
#include "gc/shared/weakProcessor.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/metaspaceUtils.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/compressedOops.inline.hpp"
#include "oops/markWord.hpp"
#include "oops/objArrayKlass.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/prefetch.inline.hpp"
#include "runtime/threads.hpp"
#include "utilities/copy.hpp"
#include "utilities/stack.inline.hpp"

Stack<oop, mtGC>          LeanFullGC::_marking_stack;
Stack<ObjArrayTask, mtGC> LeanFullGC::_objarray_stack;
PreservedMarksSet         LeanFullGC::_preserved_marks_set(false /* in_c_heap */);
size_t                    LeanFullGC::_live_words = 0;

AlwaysTrueClosure         LeanFullGC::_always_true_closure;
ReferenceProcessor*       LeanFullGC::_ref_processor = nullptr;
STWGCTimer*               LeanFullGC::_gc_timer = nullptr;
SerialOldTracer*          LeanFullGC::_gc_tracer = nullptr;

LeanFullGC::FollowRootClosure  LeanFullGC::follow_root_closure;
LeanFullGC::FollowStackClosure LeanFullGC::follow_stack_closure;
LeanFullGC::IsAliveClosure     LeanFullGC::is_alive;
LeanFullGC::KeepAliveClosure   LeanFullGC::keep_alive;

LeanMarkAndPushClosure   LeanFullGC::mark_and_push_closure(ClassLoaderData::_claim_stw_fullgc_mark);
CLDToOopClosure          LeanFullGC::follow_cld_closure(&mark_and_push_closure, ClassLoaderData::_claim_stw_fullgc_mark);
LeanAdjustPointerClosure LeanFullGC::adjust_pointer_closure;
CLDToOopClosure          LeanFullGC::adjust_cld_closure(&adjust_pointer_closure, ClassLoaderData::_claim_stw_fullgc_adjust);

class LeanRefProcProxyTask : public RefProcProxyTask {
  BoolObjectClosure& _is_alive;
  OopClosure&        _keep_alive;
  VoidClosure&       _complete_gc;
public:
  LeanRefProcProxyTask(BoolObjectClosure& is_alive, OopClosure& keep_alive, VoidClosure& complete_gc)
    : RefProcProxyTask("LeanRefProcProxyTask", 1),
      _is_alive(is_alive),
      _keep_alive(keep_alive),
      _complete_gc(complete_gc) {}

  void work(uint worker_id) override {
    BarrierEnqueueDiscoveredFieldClosure enqueue;
    _rp_task->rp_work(worker_id, &_is_alive, &_keep_alive, &enqueue, &_complete_gc);
  }
};

class LeanCompacter {
  static constexpr uint num_spaces = 3;

  struct CompactionSpace {
    ContiguousSpace* _space;
    HeapWord*        _compaction_top;
    HeapWord*        _first_dead;

    void init(ContiguousSpace* space) {
      _space = space;
      _compaction_top = space->bottom();
      _first_dead = nullptr;
    }
  };

  CompactionSpace       _spaces[num_spaces];
  uint                  _index;
  LeanBlockOffsetTable* _old_bot;
  size_t                _allowed_dead_prefix_words;
  bool                  _dense_prefix_active;

  HeapWord* alloc(size_t words) {
    while (true) {
      if (words <= pointer_delta(_spaces[_index]._space->end(),
                                 _spaces[_index]._compaction_top)) {
        HeapWord* result = _spaces[_index]._compaction_top;
        _spaces[_index]._compaction_top += words;
        if (_index == 0) {
          _old_bot->update_for_block(result, result + words);
        }
        return result;
      }
      _index++;
      assert(_index < num_spaces, "compaction overflow");
    }
  }

  static void forward_obj(oop obj, HeapWord* new_addr) {
    if (cast_from_oop<HeapWord*>(obj) != new_addr) {
      FullGCForwarding::forward_to(obj, cast_to_oop(new_addr));
    } else {
      assert(obj->is_gc_marked(), "inv");
      obj->init_mark();
    }
  }

  static HeapWord* find_next_live_addr(HeapWord* start, HeapWord* end) {
    for (HeapWord* p = start; p < end; ) {
      oop obj = cast_to_oop(p);
      if (obj->is_gc_marked()) {
        return p;
      }
      p += obj->size();
    }
    return end;
  }

  static size_t relocate(HeapWord* addr) {
    oop obj = cast_to_oop(addr);
    oop new_obj = FullGCForwarding::forwardee(obj);
    HeapWord* new_addr = cast_from_oop<HeapWord*>(new_obj);
    assert(addr != new_addr, "inv");
    size_t obj_size = obj->size();
    Copy::aligned_conjoint_words(addr, new_addr, obj_size);
    new_obj->init_mark();
    return obj_size;
  }

  bool try_insert_deadspace(uint space_idx, HeapWord* dead_start, HeapWord* dead_end) {
    if (space_idx != 0 || !_dense_prefix_active) {
      return false;
    }
    size_t dead_len = pointer_delta(dead_end, dead_start);
    if (dead_len <= _allowed_dead_prefix_words &&
        dead_len <= CollectedHeap::filler_array_max_size()) {
      _allowed_dead_prefix_words -= dead_len;
      CollectedHeap::fill_with_object(dead_start, dead_len);
      HeapWord* p = dead_start;
      while (p < dead_end) {
        size_t sz = cast_to_oop(p)->size();
        alloc(sz);
        p += sz;
      }
      return true;
    }
    _dense_prefix_active = false;
    return false;
  }

public:
  LeanCompacter(LeanHeap* heap, size_t live_words, bool force_full_compact) :
    _index(0),
    _old_bot(heap->old_bot()),
    _allowed_dead_prefix_words(0),
    _dense_prefix_active(false) {
    _spaces[0].init(heap->old_space());
    _spaces[1].init(heap->eden_space());
    _spaces[2].init(heap->from_space());

    if (!force_full_compact && LeanDensePrefixPercent > 0) {
      size_t old_cap_words = heap->old_space()->capacity() / HeapWordSize;
      if (old_cap_words > live_words) {
        size_t free_after_live = old_cap_words - live_words;
        size_t pct_budget = (live_words * LeanDensePrefixPercent) / 100;
        _allowed_dead_prefix_words = MIN2(free_after_live, pct_budget);
        _dense_prefix_active = (_allowed_dead_prefix_words > 0);
      }
    }
  }

  void phase2_calculate_new_addr() {
    for (uint i = 0; i < num_spaces; ++i) {
      ContiguousSpace* space = _spaces[i]._space;
      HeapWord* cur_addr = space->bottom();
      HeapWord* top = space->top();
      bool record_first_dead_done = false;

      while (cur_addr < top) {
        oop obj = cast_to_oop(cur_addr);
        size_t obj_size = obj->size();
        if (obj->is_gc_marked()) {
          HeapWord* new_addr = alloc(obj_size);
          forward_obj(obj, new_addr);
          cur_addr += obj_size;
        } else {
          HeapWord* next_live_addr = find_next_live_addr(cur_addr + obj_size, top);
          if (!try_insert_deadspace(i, cur_addr, next_live_addr)) {
            if (!record_first_dead_done) {
              _spaces[i]._first_dead = cur_addr;
              record_first_dead_done = true;
            }
            *(HeapWord**)cur_addr = next_live_addr;
          }
          cur_addr = next_live_addr;
        }
      }

      if (!record_first_dead_done) {
        _spaces[i]._first_dead = top;
      }
    }
  }

  void phase3_adjust_pointers() {
    for (uint i = 0; i < num_spaces; ++i) {
      ContiguousSpace* space = _spaces[i]._space;
      HeapWord* cur_addr = space->bottom();
      HeapWord* const top = space->top();
      HeapWord* const first_dead = _spaces[i]._first_dead;

      while (cur_addr < top) {
        if (cur_addr < first_dead || cast_to_oop(cur_addr)->is_gc_marked()) {
          size_t size = cast_to_oop(cur_addr)->oop_iterate_size(&LeanFullGC::adjust_pointer_closure);
          cur_addr += size;
        } else {
          assert(*(HeapWord**)cur_addr > cur_addr, "forward progress");
          cur_addr = *(HeapWord**)cur_addr;
        }
      }
    }
  }

  void phase4_compact() {
    for (uint i = 0; i < num_spaces; ++i) {
      ContiguousSpace* space = _spaces[i]._space;
      HeapWord* cur_addr = space->bottom();
      HeapWord* top = space->top();

      if (cur_addr < top) {
        if (!FullGCForwarding::is_forwarded(cast_to_oop(cur_addr))) {
          cur_addr = _spaces[i]._first_dead;
        }

        while (cur_addr < top) {
          if (!FullGCForwarding::is_forwarded(cast_to_oop(cur_addr))) {
            cur_addr = *(HeapWord**)cur_addr;
            continue;
          }
          cur_addr += relocate(cur_addr);
        }
      }

      HeapWord* new_top = _spaces[i]._compaction_top;
      space->set_top(new_top);
      if (ZapUnusedHeapArea && new_top < top) {
        space->mangle_unused_area(MemRegion(new_top, top));
      }
    }
  }
};

void LeanFullGC::initialize() {
  _gc_timer = new STWGCTimer();
  _gc_tracer = new SerialOldTracer();
  _ref_processor = new ReferenceProcessor(&_always_true_closure);
  mark_and_push_closure.set_ref_discoverer(_ref_processor);
}

void LeanFullGC::push_objarray(objArrayOop obj, size_t index) {
  ObjArrayTask task(obj, index);
  _objarray_stack.push(task);
}

void LeanFullGC::follow_array(objArrayOop array) {
  mark_and_push_closure.do_klass(array->klass());
  if (array->length() > 0) {
    push_objarray(array, 0);
  }
}

void LeanFullGC::follow_object(oop obj) {
  assert(obj->is_gc_marked(), "should be marked");
  if (obj->is_array_with_oops()) {
    follow_array((objArrayOop)obj);
  } else {
    obj->oop_iterate(&mark_and_push_closure);
  }
}

void LeanFullGC::follow_array_chunk(objArrayOop array, int index) {
  const int len = array->length();
  const int stride = MIN2(len - index, (int)ObjArrayMarkingStride);
  const int end_index = index + stride;
  array->oop_iterate_elements_range(&mark_and_push_closure, index, end_index);
  if (end_index < len) {
    push_objarray(array, end_index);
  }
}

void LeanFullGC::follow_stack() {
  do {
    while (!_marking_stack.is_empty()) {
      oop obj = _marking_stack.pop();
      follow_object(obj);
    }
    if (!_objarray_stack.is_empty()) {
      ObjArrayTask task = _objarray_stack.pop();
      follow_array_chunk(objArrayOop(task.obj()), task.index());
    }
  } while (!_marking_stack.is_empty() || !_objarray_stack.is_empty());
}

void LeanFullGC::FollowStackClosure::do_void() { follow_stack(); }

void LeanFullGC::mark_object(oop obj) {
  markWord mark = obj->mark();
  _live_words += obj->size();
  obj->set_mark(obj->prototype_mark().set_marked());
  ContinuationGCSupport::transform_stack_chunk(obj);
  if (obj->mark_must_be_preserved(mark)) {
    _preserved_marks_set.get()->push_always(obj, mark);
  }
}

template <class T> void LeanFullGC::follow_root(T* p) {
  T heap_oop = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(heap_oop)) {
    oop obj = CompressedOops::decode_not_null(heap_oop);
    if (!obj->mark().is_marked()) {
      mark_object(obj);
      follow_object(obj);
    }
  }
  follow_stack();
}

void LeanFullGC::FollowRootClosure::do_oop(oop* p)       { follow_root(p); }
void LeanFullGC::FollowRootClosure::do_oop(narrowOop* p) { follow_root(p); }

template <class T> void LeanFullGC::mark_and_push(T* p) {
  T heap_oop = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(heap_oop)) {
    oop obj = CompressedOops::decode_not_null(heap_oop);
    if (!obj->mark().is_marked()) {
      mark_object(obj);
      _marking_stack.push(obj);
    }
  }
}

template <typename T>
void LeanMarkAndPushClosure::do_oop_work(T* p)      { LeanFullGC::mark_and_push(p); }
void LeanMarkAndPushClosure::do_oop(oop* p)         { do_oop_work(p); }
void LeanMarkAndPushClosure::do_oop(narrowOop* p)   { do_oop_work(p); }

template <class T> void LeanFullGC::adjust_pointer(T* p) {
  T heap_oop = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(heap_oop)) {
    oop obj = CompressedOops::decode_not_null(heap_oop);
    if (FullGCForwarding::is_forwarded(obj)) {
      oop new_obj = FullGCForwarding::forwardee(obj);
      RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
    }
  }
}

template <typename T>
void LeanAdjustPointerClosure::do_oop_work(T* p)    { LeanFullGC::adjust_pointer(p); }
void LeanAdjustPointerClosure::do_oop(oop* p)       { do_oop_work(p); }
void LeanAdjustPointerClosure::do_oop(narrowOop* p) { do_oop_work(p); }

bool LeanFullGC::IsAliveClosure::do_object_b(oop p) { return p->is_gc_marked(); }

template <class T> void LeanFullGC::KeepAliveClosure::do_oop_work(T* p) {
  LeanFullGC::mark_and_push(p);
}
void LeanFullGC::KeepAliveClosure::do_oop(oop* p)       { do_oop_work(p); }
void LeanFullGC::KeepAliveClosure::do_oop(narrowOop* p) { do_oop_work(p); }

void LeanFullGC::phase1_mark(bool clear_all_softrefs) {
  GCTraceTime(Debug, gc, phases) tm("Phase 1: Mark live objects", _gc_timer);

  LeanHeap* heap = LeanHeap::heap();
  ClassLoaderDataGraph::verify_claimed_marks_cleared(ClassLoaderData::_claim_stw_fullgc_mark);
  _ref_processor->start_discovery(clear_all_softrefs);

  ClassLoaderDataGraph::always_strong_cld_do(&follow_cld_closure);
  {
    NMethodMarkingScope nmethod_marking_scope;
    MarkingNMethodClosure mark_code_closure(&follow_root_closure);
    Threads::oops_do(&follow_root_closure, &mark_code_closure);
  }
  OopStorageSet::strong_oops_do(&follow_root_closure);

  {
    ReferenceProcessorPhaseTimes pt(_gc_timer, _ref_processor->max_num_queues());
    LeanRefProcProxyTask task(is_alive, keep_alive, follow_stack_closure);
    const ReferenceProcessorStats& stats = _ref_processor->process_discovered_references(task, nullptr, pt);
    _gc_tracer->report_gc_reference_stats(stats);
  }

  CodeCache::on_gc_marking_cycle_finish();

  WeakProcessor::weak_oops_do(&is_alive, &do_nothing_cl);

  {
    ClassUnloadingContext* ctx = ClassUnloadingContext::context();
    bool unloading_occurred;
    {
      CodeCache::UnlinkingScope scope(&is_alive);
      unloading_occurred = SystemDictionary::do_unloading(_gc_timer);
      CodeCache::do_unloading(unloading_occurred);
    }
    ctx->purge_nmethods();
    heap->prune_unlinked_nmethods();
    ctx->free_nmethods();
    Klass::clean_weak_klass_links(unloading_occurred);
  }

  _gc_tracer->report_object_count_after_gc(&is_alive, nullptr);
}

void LeanFullGC::invoke_at_safepoint(bool clear_all_softrefs, bool force_full_compact) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at a safepoint");

  LeanHeap* heap = LeanHeap::heap();
  heap->trace_heap_before_gc(_gc_tracer);

  MemRegion prev_old_used = heap->old_space()->used_region();

  _live_words = 0;
  _preserved_marks_set.init(1);

  ClassUnloadingContext ctx(1, false, false);

  phase1_mark(clear_all_softrefs);

  // Ensure old space is large enough to receive all live objects from both
  // old and nursery so nursery becomes 100% empty after compaction.
  heap->ensure_old_capacity_for_compaction(_live_words);

  LeanCompacter compacter(heap, _live_words, force_full_compact);

  {
    GCTraceTime(Debug, gc, phases) tm("Phase 2: Compute new object addresses", _gc_timer);
    compacter.phase2_calculate_new_addr();
  }

#ifdef COMPILER2
  assert(DerivedPointerTable::is_active(), "Sanity");
  DerivedPointerTable::set_active(false);
#endif

  {
    GCTraceTime(Debug, gc, phases) tm("Phase 3: Adjust pointers", _gc_timer);
    ClassLoaderDataGraph::verify_claimed_marks_cleared(ClassLoaderData::_claim_stw_fullgc_adjust);
    ClassLoaderDataGraph::cld_do(&adjust_cld_closure);
    Threads::oops_do(&adjust_pointer_closure, nullptr);
    NMethodToOopClosure nmethod_cl(&adjust_pointer_closure, NMethodToOopClosure::FixRelocations);
    CodeCache::nmethods_do(&nmethod_cl);
    OopStorageSet::strong_oops_do(&adjust_pointer_closure);
    WeakProcessor::oops_do(&adjust_pointer_closure);
    _preserved_marks_set.get()->adjust_during_full_gc();
    compacter.phase3_adjust_pointers();
  }

  {
    GCTraceTime(Debug, gc, phases) tm("Phase 4: Move objects", _gc_timer);
    compacter.phase4_compact();
  }

  ClassLoaderDataGraph::purge(true /* at_safepoint */);
  ClassLoaderDataGraph::clear_claimed_marks();

  _preserved_marks_set.restore(nullptr);
  _preserved_marks_set.reclaim();
  _marking_stack.clear(true);
  _objarray_stack.clear(true);

  // Re-establish old-to-young card table invariant.
  MemRegion new_old_used = heap->old_space()->used_region();
  if (heap->nursery_used() == 0) {
    MemRegion clear_mr(prev_old_used.start(), MAX2(prev_old_used.end(), new_old_used.end()));
    if (!clear_mr.is_empty()) {
      heap->card_table()->clear_MemRegion(clear_mr);
    }
  } else {
    if (new_old_used.end() < prev_old_used.end()) {
      heap->card_table()->clear_MemRegion(MemRegion(new_old_used.end(), prev_old_used.end()));
    }
    if (!new_old_used.is_empty()) {
      heap->card_table()->dirty_MemRegion(new_old_used);
    }
  }

  heap->prune_scavengable_nmethods();
  Universe::heap()->update_capacity_and_used_at_gc();
  Universe::heap()->record_whole_heap_examined_timestamp();
  heap->trace_heap_after_gc(_gc_tracer);
}
