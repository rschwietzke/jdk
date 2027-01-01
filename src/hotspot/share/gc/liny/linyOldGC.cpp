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
#include "classfile/systemDictionary.hpp"
#include "code/codeCache.hpp"
#include "code/nmethod.hpp"
#include "compiler/oopMap.hpp"
#include "gc/liny/linyHeap.inline.hpp"
#include "gc/shared/barrierSet.hpp"
#include "gc/shared/barrierSetNMethod.hpp"
#include "gc/shared/classUnloadingContext.hpp"
#include "gc/shared/collectedHeap.inline.hpp"
#include "gc/shared/continuationGCSupport.inline.hpp"
#include "gc/shared/fullGCForwarding.inline.hpp"
#include "gc/shared/gcId.hpp"
#include "gc/shared/gcTraceTime.inline.hpp"
#include "gc/shared/gcVMOperations.hpp"
#include "gc/shared/isGCActiveMark.hpp"
#include "gc/shared/oopStorageSet.inline.hpp"
#include "gc/shared/oopStorageSetParState.inline.hpp"
#include "gc/shared/partialArraySplitter.inline.hpp"
#include "gc/shared/partialArrayState.hpp"
#include "gc/shared/preservedMarks.inline.hpp"
#include "gc/shared/referenceProcessorPhaseTimes.hpp"
#include "gc/shared/scavengableNMethods.hpp"
#include "gc/shared/taskTerminator.hpp"
#include "gc/shared/taskqueue.inline.hpp"
#include "gc/shared/weakProcessor.inline.hpp"
#include "gc/shared/workerThread.hpp"
#include "logging/log.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/metaspaceUtils.hpp"
#include "memory/resourceArea.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/compressedOops.inline.hpp"
#include "oops/method.hpp"
#include "oops/objArrayKlass.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/atomic.hpp"
#include "runtime/prefetch.inline.hpp"
#include "runtime/threads.hpp"
#include "services/memoryManager.hpp"
#include "services/memoryService.hpp"
#include "utilities/checkedCast.hpp"
#include "utilities/copy.hpp"
#include "utilities/growableArray.hpp"
#include "utilities/stack.inline.hpp"

// ---------------------------------------------------------------------------
// Serial Major GC Marking (with full class unloading & 8-slot prefetch ring)
// ---------------------------------------------------------------------------

class LinyMarkContext {
public:
  LinyHeap*                 _heap;
  LinyMarkBitMap*           _bitmap;
  Stack<oop, mtGC>          _mark_stack;
  Stack<ObjArrayTask, mtGC> _objarray_stack;

  explicit LinyMarkContext(LinyHeap* heap)
    : _heap(heap),
      _bitmap(heap->mark_bitmap()),
      _mark_stack(),
      _objarray_stack() {}

  ~LinyMarkContext() {
    _mark_stack.clear(true);
    _objarray_stack.clear(true);
  }

  template <typename T>
  inline void mark_and_push(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(heap_oop)) {
      oop obj = CompressedOops::decode_not_null(heap_oop);
      if (_bitmap->mark(obj)) {
        Prefetch::read(cast_from_oop<void*>(obj), 0);
        _mark_stack.push(obj);
      }
    }
  }
};

class LinyMarkOopClosure : public ClaimMetadataVisitingOopIterateClosure {
  LinyMarkContext* _ctx;

  template <typename T>
  void do_oop_work(T* p) {
    _ctx->mark_and_push(p);
  }

public:
  LinyMarkOopClosure(LinyMarkContext* ctx, ReferenceProcessor* rp)
    : ClaimMetadataVisitingOopIterateClosure(ClassLoaderData::_claim_stw_fullgc_mark, rp),
      _ctx(ctx) {}

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

class LinyMarkIsAliveClosure : public BoolObjectClosure {
  LinyMarkBitMap* _bitmap;
public:
  explicit LinyMarkIsAliveClosure(LinyMarkBitMap* bm) : _bitmap(bm) {}
  bool do_object_b(oop p) override {
    return _bitmap->is_marked(p);
  }
};

class LinyMarkDrainClosure : public VoidClosure {
  LinyMarkContext*    _ctx;
  LinyMarkOopClosure* _mark_cl;

  inline void process_marked_object(oop obj, LinyHeap* heap, uint32_t high_frontier) {
    Klass* klass = obj->klass();
    if (klass->is_stack_chunk_instance_klass()) [[unlikely]] {
      ContinuationGCSupport::transform_stack_chunk(obj, klass);
    }

    uint32_t idx = heap->region_index_for(obj);
    if (idx >= high_frontier) {
      LinyRegion* r = heap->region_at(idx);
      heap->region_at(r->humongous_start())->set_live_words(1);
    } else {
      heap->region_at(idx)->add_live_words((uint32_t)obj->size_given_klass(klass));
    }

    // Primitive arrays have no oop fields and immortal bootstrap klasses.
    if (klass->is_typeArray_klass()) {
      return;
    }
    if (obj->is_array_with_oops()) {
      objArrayOop arr = (objArrayOop)obj;
      _mark_cl->do_klass(klass);
      if (arr->length() > 0) {
        _ctx->_objarray_stack.push(ObjArrayTask(arr, 0));
      }
    } else {
      obj->oop_iterate(_mark_cl);
    }
  }

public:
  LinyMarkDrainClosure(LinyMarkContext* ctx, LinyMarkOopClosure* mark_cl)
    : _ctx(ctx), _mark_cl(mark_cl) {}

  void do_void() override {
    LinyHeap* const heap = _ctx->_heap;
    const uint32_t high_frontier = heap->high_frontier();

    constexpr uint RING_SIZE = 8;
    constexpr uint RING_MASK = RING_SIZE - 1;
    oop ring[RING_SIZE];
    uint head = 0;
    uint count = 0;

    do {
      while (!_ctx->_mark_stack.is_empty() || count > 0) {
        while (count < RING_SIZE && !_ctx->_mark_stack.is_empty()) {
          oop next = _ctx->_mark_stack.pop();
          Prefetch::read(cast_from_oop<void*>(next), 0);
          ring[(head + count) & RING_MASK] = next;
          count++;
        }
        oop obj = ring[head];
        head = (head + 1) & RING_MASK;
        count--;
        process_marked_object(obj, heap, high_frontier);
      }
      if (!_ctx->_objarray_stack.is_empty()) {
        ObjArrayTask task = _ctx->_objarray_stack.pop();
        objArrayOop arr = (objArrayOop)task.obj();
        int beg = (int)task.index();
        int len = arr->length();
        int stride = MIN2(len - beg, (int)ObjArrayMarkingStride);
        int end = beg + stride;
        arr->oop_iterate_elements_range(_mark_cl, beg, end);
        if (end < len) {
          _ctx->_objarray_stack.push(ObjArrayTask(arr, end));
        }
      }
    } while (!_ctx->_mark_stack.is_empty() || !_ctx->_objarray_stack.is_empty());
  }
};

class LinyFullRefProcProxyTask : public RefProcProxyTask {
  BoolObjectClosure& _is_alive;
  OopClosure&        _keep_alive;
  VoidClosure&       _complete_gc;

public:
  LinyFullRefProcProxyTask(BoolObjectClosure& is_alive,
                           OopClosure& keep_alive,
                           VoidClosure& complete_gc)
    : RefProcProxyTask("LinyFullRefProcProxyTask", 1),
      _is_alive(is_alive),
      _keep_alive(keep_alive),
      _complete_gc(complete_gc) {}

  void work(uint worker_id) override {
    assert(worker_id < _max_workers, "sanity");
    BarrierEnqueueDiscoveredFieldClosure enqueue;
    _rp_task->rp_work(worker_id, &_is_alive, &_keep_alive, &enqueue, &_complete_gc);
  }
};

// ---------------------------------------------------------------------------
// Parallel Major GC Marking (adopted from LeanGC onto LinyMarkBitMap)
// ---------------------------------------------------------------------------

class LinyParallelMarkClosure : public ClaimMetadataVisitingOopIterateClosure {
  LinyHeap*             _heap;
  LinyMarkBitMap*       _bitmap;
  uint32_t              _high_frontier;
  uint                  _n_workers;
  LinyMarkTaskQueue*    _queue;
  PartialArraySplitter* _splitter;

  // Thread-local region live-word cache to avoid atomic cacheline contention.
  uint32_t              _cached_reg_idx;
  uint32_t              _cached_reg_words;

  static inline size_t calc_array_stride(size_t array_len, uint n_workers) {
    const size_t stride = (array_len + n_workers - 1) / n_workers;
    return clamp(stride, (size_t)ArrayMarkingMinStride, (size_t)ObjArrayMarkingStride);
  }

  inline void account_live(oop obj, Klass* k) {
    uint32_t idx = _heap->region_index_for(obj);
    if (idx >= _high_frontier) {
      LinyRegion* r = _heap->region_at(idx);
      LinyRegion* sr = _heap->region_at(r->humongous_start());
      if (sr->live_words() == 0) {
        sr->set_live_words(1);
      }
      return;
    }
    uint32_t words = (uint32_t)obj->size_given_klass(k);
    if (idx == _cached_reg_idx) {
      _cached_reg_words += words;
    } else {
      if (_cached_reg_words > 0) {
        _heap->region_at(_cached_reg_idx)->par_add_live_words(_cached_reg_words);
      }
      _cached_reg_idx = idx;
      _cached_reg_words = words;
    }
  }

public:
  LinyParallelMarkClosure(LinyHeap* heap, uint worker_id, uint n_workers, ReferenceDiscoverer* rd)
    : ClaimMetadataVisitingOopIterateClosure(ClassLoaderData::_claim_stw_fullgc_mark, rd),
      _heap(heap),
      _bitmap(heap->mark_bitmap()),
      _high_frontier(heap->high_frontier()),
      _n_workers(n_workers),
      _queue(heap->worker_mark_queue(worker_id)),
      _splitter(heap->worker_splitter(worker_id)),
      _cached_reg_idx(0),
      _cached_reg_words(0) {}

  inline void mark_and_push_obj(oop obj) {
    if (!_bitmap->par_mark(obj)) {
      return;
    }
    Klass* k = obj->klass();
    account_live(obj, k);
    // Primitive arrays have no oop fields and immortal bootstrap klasses:
    // mark and account in-place without touching the work-stealing queue.
    if (!k->is_typeArray_klass()) {
      if (k->is_stack_chunk_instance_klass()) [[unlikely]] {
        ContinuationGCSupport::transform_stack_chunk(obj, k);
      }
      _queue->push(ScannerTask(obj));
    }
  }

  template <typename T>
  inline void do_oop_work(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(heap_oop)) {
      oop obj = CompressedOops::decode_not_null(heap_oop);
      mark_and_push_obj(obj);
    }
  }

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }

  inline void process_array_chunk(objArrayOop array, size_t start, size_t end) {
    if (start < end) {
      array->oop_iterate_elements_range(this, checked_cast<int>(start), checked_cast<int>(end));
    }
  }

  inline void dispatch_task(const ScannerTask& task, bool stolen) {
    if (task.is_partial_array_state()) {
      PartialArraySplitter::Claim claim =
        _splitter->claim(task.to_partial_array_state(), _queue, stolen);
      process_array_chunk(claim._array, claim._start, claim._end);
      return;
    }
    oop obj = task.to_oop();
    assert(_bitmap->is_marked(obj), "should be marked");
    if (obj->is_array_with_oops()) {
      objArrayOop array = (objArrayOop)obj;
      do_klass(array->klass());
      const int len = array->length();
      if (len > 0) {
        const size_t stride = calc_array_stride((size_t)len, _n_workers);
        PartialArraySplitter::Claim chunk =
          _splitter->start(_queue, array, (size_t)len, stride);
        process_array_chunk(chunk._array, chunk._start, chunk._end);
      }
    } else {
      // Pass concrete `this` so HotSpot Devirtualizer inlines do_oop_work.
      obj->oop_iterate(this);
    }
  }

  void drain_local() {
    do {
      ScannerTask task;
      while (_queue->pop_overflow(task)) {
        if (!_queue->try_push_to_taskqueue(task)) {
          dispatch_task(task, false);
        }
      }
      while (_queue->pop_local(task)) {
        dispatch_task(task, false);
      }
    } while (!_queue->is_empty());
  }

  void flush_live_words() {
    if (_cached_reg_words > 0) {
      _heap->region_at(_cached_reg_idx)->par_add_live_words(_cached_reg_words);
      _cached_reg_words = 0;
    }
  }
};

class LinyParallelMarkTask : public WorkerTask {
  LinyHeap*                                 _heap;
  uint                                      _n_workers;
  OopStorageSetStrongParState<false, false> _strong_roots_par_state;
  TaskTerminator                            _terminator;

public:
  LinyParallelMarkTask(LinyHeap* heap, uint n_workers)
    : WorkerTask("Liny Parallel Mark"),
      _heap(heap),
      _n_workers(n_workers),
      _strong_roots_par_state(),
      _terminator(n_workers, heap->mark_task_queues()) {}

  void work(uint worker_id) override {
    ResourceMark rm;
    LinyParallelMarkClosure mark_cl(_heap, worker_id, _n_workers, _heap->full_ref_processor());
    CLDToOopClosure cld_cl(&mark_cl, ClassLoaderData::_claim_stw_fullgc_mark);
    MarkingNMethodClosure mark_code_cl(&mark_cl);

    // 1. Strong CLDs (parallel-safe via atomic CLD claim)
    ClassLoaderDataGraph::always_strong_cld_do(&cld_cl);

    // 2. Java threads and active nmethods (parallel-safe via ThreadsClaimTokenScope)
    Threads::possibly_parallel_oops_do(true, &mark_cl, &mark_code_cl);

    // 3. VM strong OopStorage roots (parallel-safe)
    _strong_roots_par_state.oops_do(&mark_cl);

    // Drain local queue and steal work until all workers terminate.
    LinyMarkTaskQueueSet* qset = _heap->mark_task_queues();
    while (true) {
      mark_cl.drain_local();
      ScannerTask stolen;
      if (qset->steal(worker_id, stolen)) {
        mark_cl.dispatch_task(stolen, true);
        continue;
      }
      if (_terminator.offer_termination()) {
        break;
      }
    }

    mark_cl.flush_live_words();
  }
};

class LinyParallelRefProcProxyTask : public RefProcProxyTask {
  LinyHeap*             _heap;
  LinyMarkIsAliveClosure& _is_alive;

  class ParKeepAliveClosure : public OopClosure {
    LinyParallelMarkClosure* _mark_cl;
  public:
    explicit ParKeepAliveClosure(LinyParallelMarkClosure* mark_cl) : _mark_cl(mark_cl) {}
    template <typename T>
    void do_oop_work(T* p) {
      _mark_cl->do_oop_work(p);
    }
    void do_oop(oop* p) override       { do_oop_work(p); }
    void do_oop(narrowOop* p) override { do_oop_work(p); }
  };

  class ParCompleteGCClosure : public VoidClosure {
    LinyParallelMarkClosure* _mark_cl;
  public:
    explicit ParCompleteGCClosure(LinyParallelMarkClosure* mark_cl) : _mark_cl(mark_cl) {}
    void do_void() override {
      _mark_cl->drain_local();
    }
  };

public:
  LinyParallelRefProcProxyTask(LinyHeap* heap, LinyMarkIsAliveClosure& is_alive, uint max_workers)
    : RefProcProxyTask("LinyParallelRefProcProxyTask", max_workers),
      _heap(heap),
      _is_alive(is_alive) {}

  void work(uint worker_id) override {
    ResourceMark rm;
    LinyParallelMarkClosure mark_cl(_heap, worker_id, _max_workers, _heap->full_ref_processor());
    ParKeepAliveClosure keep_alive(&mark_cl);
    ParCompleteGCClosure complete_gc(&mark_cl);
    BarrierEnqueueDiscoveredFieldClosure enqueue;
    _rp_task->rp_work(worker_id, &_is_alive, &keep_alive, &enqueue, &complete_gc);
    mark_cl.flush_live_words();
  }
};

// ---------------------------------------------------------------------------
// Pointer Adjustment Closures & Parallel Adjust Tasks (Tier 1 & Tier 2)
// ---------------------------------------------------------------------------

class LinyAdjustPointerClosure : public BasicOopIterateClosure {
  LinyHeap* _heap;
  bool      _check_cset_only;

  template <typename T>
  void do_oop_work(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(heap_oop)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(heap_oop);
    if (_check_cset_only) {
      if (_heap->fast_attr_for(obj) != LinyHeap::AttrInCSet) {
        return;
      }
    }
    if (FullGCForwarding::is_forwarded(obj)) {
      oop new_obj = FullGCForwarding::forwardee(obj);
      RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
    }
  }

public:
  LinyAdjustPointerClosure(LinyHeap* heap, bool check_cset_only)
    : _heap(heap), _check_cset_only(check_cset_only) {}

  ReferenceIterationMode reference_iteration_mode() override { return DO_FIELDS; }

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

static void adjust_all_roots_serial(LinyAdjustPointerClosure* adjust_cl) {
  CLDToOopClosure cld_cl(adjust_cl, ClassLoaderData::_claim_stw_fullgc_adjust);
  ClassLoaderDataGraph::cld_do(&cld_cl);

  Threads::oops_do(adjust_cl, nullptr);

  NMethodToOopClosure nm_cl(adjust_cl, NMethodToOopClosure::FixRelocations);
  CodeCache::nmethods_do(&nm_cl);

  OopStorageSet::strong_oops_do(adjust_cl);
  WeakProcessor::oops_do(adjust_cl);
}

static void adjust_and_fill_archive_span(LinyHeap* heap,
                                         LinyRegion* regions,
                                         uint32_t archive_start_idx,
                                         uint32_t archive_region_count,
                                         HeapWord* archive_end,
                                         LinyMarkBitMap* bitmap,
                                         LinyBlockOffsetTable* bot,
                                         LinyAdjustPointerClosure* adjust_cl) {
  if (archive_region_count == 0) {
    return;
  }

  for (uint32_t i = 0; i < archive_region_count; i++) {
    regions[archive_start_idx + i].set_first_obj_offset(0);
  }

  auto record_span_offsets = [&](HeapWord* obj_start, HeapWord* obj_end) {
    uint32_t r_start = heap->region_index_for(obj_start);
    uint32_t r_last  = heap->region_index_for(obj_end - 1);
    if (r_last > r_start) {
      for (uint32_t r = r_start + 1; r < r_last; r++) {
        regions[r].set_first_obj_offset((uint32_t)heap->region_words());
      }
      LinyRegion* last_r = &regions[r_last];
      uint32_t off = (obj_end < last_r->top())
                     ? (uint32_t)pointer_delta(obj_end, last_r->bottom())
                     : (uint32_t)pointer_delta(last_r->top(), last_r->bottom());
      last_r->set_first_obj_offset(off);
    }
  };

  auto fill_gap = [&](HeapWord* gap_start, HeapWord* gap_end) {
    if (gap_start >= gap_end) {
      return;
    }
    CollectedHeap::fill_with_objects(gap_start, pointer_delta(gap_end, gap_start));
    HeapWord* f = gap_start;
    while (f < gap_end) {
      size_t fsz = cast_to_oop(f)->size();
      bot->update_for_block(f, f + fsz);
      record_span_offsets(f, f + fsz);
      f += fsz;
    }
  };

  HeapWord* start = regions[archive_start_idx].bottom();
  HeapWord* prev_end = start;
  HeapWord* p = start;

  while (p < archive_end) {
    p = bitmap->get_next_marked_addr(p, archive_end);
    if (p >= archive_end) {
      break;
    }
    fill_gap(prev_end, p);
    oop obj = cast_to_oop(p);
    size_t sz = obj->size();
    if (adjust_cl != nullptr && !obj->is_typeArray()) {
      obj->oop_iterate(adjust_cl);
    }
    record_span_offsets(p, p + sz);
    prev_end = p + sz;
    p = prev_end;
  }
  fill_gap(prev_end, archive_end);
}

static void adjust_and_fill_kept_old_region(LinyRegion* r,
                                            HeapWord* limit,
                                            LinyMarkBitMap* bitmap,
                                            LinyBlockOffsetTable* bot,
                                            LinyAdjustPointerClosure* adjust_cl) {
  HeapWord* prev_end = r->bottom();
  HeapWord* p = r->bottom();
  while (p < limit) {
    p = bitmap->get_next_marked_addr(p, limit);
    if (p >= limit) {
      break;
    }
    if (p > prev_end) {
      CollectedHeap::fill_with_objects(prev_end, pointer_delta(p, prev_end));
      HeapWord* f = prev_end;
      while (f < p) {
        size_t fsz = cast_to_oop(f)->size();
        bot->update_for_block(f, f + fsz);
        f += fsz;
      }
    }
    oop obj = cast_to_oop(p);
    size_t sz = obj->size();
    if (adjust_cl != nullptr && !obj->is_typeArray()) {
      obj->oop_iterate(adjust_cl);
    }
    prev_end = p + sz;
    p = prev_end;
  }
  if (prev_end < limit) {
    r->set_top(prev_end);
    r->set_saved_top(prev_end);
  }
}

class LinyParallelTier1AdjustTask : public WorkerTask {
  LinyHeap*                                 _heap;
  LinyRegion*                               _regions;
  LinyMarkBitMap*                           _bitmap;
  LinyBlockOffsetTable*                     _bot;
  uint32_t                                  _archive_start_idx;
  uint32_t                                  _archive_region_count;
  HeapWord*                                 _archive_end;
  const GrowableArrayCHeap<uint32_t, mtGC>& _old_regions;
  int                                       _pre_old_count;
  const GrowableArrayCHeap<uint32_t, mtGC>& _humongous_regions;

  Atomic<bool>                              _code_cache_claimed;
  Atomic<bool>                              _archive_claimed;
  Atomic<int>                               _next_kept_old;
  Atomic<int>                               _next_dst_old;
  Atomic<int>                               _next_hum;
  OopStorageSetStrongParState<false, false> _strong_roots_par_state;
  WeakProcessor::Task                       _weak_proc_task;

public:
  LinyParallelTier1AdjustTask(uint n_workers,
                              LinyHeap* heap,
                              LinyRegion* regions,
                              uint32_t archive_start_idx,
                              uint32_t archive_region_count,
                              HeapWord* archive_end,
                              const GrowableArrayCHeap<uint32_t, mtGC>& old_regions,
                              int pre_old_count,
                              const GrowableArrayCHeap<uint32_t, mtGC>& humongous_regions)
    : WorkerTask("Liny Parallel Tier1 Adjust"),
      _heap(heap),
      _regions(regions),
      _bitmap(heap->mark_bitmap()),
      _bot(heap->bot()),
      _archive_start_idx(archive_start_idx),
      _archive_region_count(archive_region_count),
      _archive_end(archive_end),
      _old_regions(old_regions),
      _pre_old_count(pre_old_count),
      _humongous_regions(humongous_regions),
      _code_cache_claimed(false),
      _archive_claimed(false),
      _next_kept_old(0),
      _next_dst_old(pre_old_count),
      _next_hum(0),
      _strong_roots_par_state(),
      _weak_proc_task(n_workers) {}

  void work(uint worker_id) override {
    ResourceMark rm;
    LinyAdjustPointerClosure adjust_cl(_heap, true /* check_cset_only */);

    // 1. Weak roots in parallel
    {
      AlwaysTrueClosure always_alive;
      _weak_proc_task.work(worker_id, &always_alive, &adjust_cl);
    }

    // 2. CLDs in parallel
    CLDToOopClosure cld_cl(&adjust_cl, ClassLoaderData::_claim_stw_fullgc_adjust);
    ClassLoaderDataGraph::cld_do(&cld_cl);

    // 3. Thread stacks in parallel
    Threads::possibly_parallel_oops_do(true, &adjust_cl, nullptr);

    // 4. CodeCache nmethods (claimed once)
    if (_code_cache_claimed.compare_set(false, true)) {
      NMethodToOopClosure nm_cl(&adjust_cl, NMethodToOopClosure::FixRelocations);
      CodeCache::nmethods_do(&nm_cl);
    }

    // 5. Strong VM OopStorage roots in parallel
    _strong_roots_par_state.oops_do(&adjust_cl);

    // 6. Archive span (claimed once)
    if (_archive_region_count > 0 && _archive_claimed.compare_set(false, true)) {
      adjust_and_fill_archive_span(_heap, _regions, _archive_start_idx, _archive_region_count,
                                   _archive_end, _bitmap, _bot, &adjust_cl);
    }

    // 7. Kept pre-existing non-archive Old regions (disjoint per-region BOT/object ranges)
    while (true) {
      int idx = _next_kept_old.fetch_then_add(1);
      if (idx >= _pre_old_count) {
        break;
      }
      LinyRegion* r = &_regions[_old_regions.at(idx)];
      if (r->in_cset() || r->is_archive()) {
        continue;
      }
      adjust_and_fill_kept_old_region(r, r->saved_top(), _bitmap, _bot, &adjust_cl);
    }

    // 8. Newly evacuated destination Old regions
    const int total_old = _old_regions.length();
    while (true) {
      int idx = _next_dst_old.fetch_then_add(1);
      if (idx >= total_old) {
        break;
      }
      LinyRegion* r = &_regions[_old_regions.at(idx)];
      HeapWord* p = r->bottom();
      HeapWord* limit = r->top();
      while (p < limit) {
        oop obj = cast_to_oop(p);
        size_t sz = obj->size();
        if (!obj->is_typeArray()) {
          obj->oop_iterate(&adjust_cl);
        }
        p += sz;
      }
    }

    // 9. Kept pointer-bearing Humongous objects
    const int total_hum = _humongous_regions.length();
    while (true) {
      int idx = _next_hum.fetch_then_add(1);
      if (idx >= total_hum) {
        break;
      }
      LinyRegion* sr = &_regions[_humongous_regions.at(idx)];
      if (!sr->fresh_humongous() && !sr->is_objarray_humongous()) {
        continue;
      }
      oop obj = cast_to_oop(sr->bottom());
      if (!obj->is_typeArray()) {
        obj->oop_iterate(&adjust_cl);
      }
    }
  }
};

class LinyParallelTier2AdjustTask : public WorkerTask {
  LinyHeap*                                 _heap;
  LinyRegion*                               _regions;
  LinyMarkBitMap*                           _bitmap;
  LinyBlockOffsetTable*                     _bot;
  PreservedMarks*                           _preserved_marks;
  uint32_t                                  _archive_start_idx;
  uint32_t                                  _archive_region_count;
  HeapWord*                                 _archive_end;
  uint32_t                                  _dense_prefix_end;
  const GrowableArrayCHeap<uint32_t, mtGC>& _small_live;
  const GrowableArrayCHeap<uint32_t, mtGC>& _hum_live;

  Atomic<bool>                              _preserved_claimed;
  Atomic<bool>                              _code_cache_claimed;
  Atomic<bool>                              _archive_claimed;
  Atomic<uint32_t>                          _next_dense;
  Atomic<int>                               _next_small;
  Atomic<int>                               _next_hum;
  OopStorageSetStrongParState<false, false> _strong_roots_par_state;
  WeakProcessor::Task                       _weak_proc_task;

public:
  LinyParallelTier2AdjustTask(uint n_workers,
                              LinyHeap* heap,
                              LinyRegion* regions,
                              PreservedMarks* preserved_marks,
                              uint32_t archive_start_idx,
                              uint32_t archive_region_count,
                              HeapWord* archive_end,
                              uint32_t dense_prefix_end,
                              const GrowableArrayCHeap<uint32_t, mtGC>& small_live,
                              const GrowableArrayCHeap<uint32_t, mtGC>& hum_live)
    : WorkerTask("Liny Parallel Tier2 Adjust"),
      _heap(heap),
      _regions(regions),
      _bitmap(heap->mark_bitmap()),
      _bot(heap->bot()),
      _preserved_marks(preserved_marks),
      _archive_start_idx(archive_start_idx),
      _archive_region_count(archive_region_count),
      _archive_end(archive_end),
      _dense_prefix_end(dense_prefix_end),
      _small_live(small_live),
      _hum_live(hum_live),
      _preserved_claimed(false),
      _code_cache_claimed(false),
      _archive_claimed(false),
      _next_dense(0),
      _next_small(0),
      _next_hum(0),
      _strong_roots_par_state(),
      _weak_proc_task(n_workers) {}

  void work(uint worker_id) override {
    ResourceMark rm;
    LinyAdjustPointerClosure adjust_cl(_heap, false /* check_cset_only */);

    if (_preserved_claimed.compare_set(false, true)) {
      _preserved_marks->adjust_during_full_gc();
    }

    {
      AlwaysTrueClosure always_alive;
      _weak_proc_task.work(worker_id, &always_alive, &adjust_cl);
    }

    CLDToOopClosure cld_cl(&adjust_cl, ClassLoaderData::_claim_stw_fullgc_adjust);
    ClassLoaderDataGraph::cld_do(&cld_cl);

    Threads::possibly_parallel_oops_do(true, &adjust_cl, nullptr);

    if (_code_cache_claimed.compare_set(false, true)) {
      NMethodToOopClosure nm_cl(&adjust_cl, NMethodToOopClosure::FixRelocations);
      CodeCache::nmethods_do(&nm_cl);
    }

    _strong_roots_par_state.oops_do(&adjust_cl);

    if (_archive_region_count > 0 && _archive_claimed.compare_set(false, true)) {
      adjust_and_fill_archive_span(_heap, _regions, _archive_start_idx, _archive_region_count,
                                   _archive_end, _bitmap, _bot, &adjust_cl);
    }

    while (true) {
      uint32_t idx = _next_dense.fetch_then_add(1u);
      if (idx >= _dense_prefix_end) {
        break;
      }
      LinyRegion* r = &_regions[idx];
      if (r->is_archive()) {
        continue;
      }
      adjust_and_fill_kept_old_region(r, r->top(), _bitmap, _bot, &adjust_cl);
    }

    const int total_small = _small_live.length();
    while (true) {
      int idx = _next_small.fetch_then_add(1);
      if (idx >= total_small) {
        break;
      }
      LinyRegion* r = &_regions[_small_live.at(idx)];
      HeapWord* p = r->bottom();
      HeapWord* limit = r->top();
      while (p < limit) {
        p = _bitmap->get_next_marked_addr(p, limit);
        if (p >= limit) {
          break;
        }
        oop obj = cast_to_oop(p);
        size_t sz = obj->size();
        if (!obj->is_typeArray()) {
          obj->oop_iterate(&adjust_cl);
        }
        p += sz;
      }
    }

    const int total_hum = _hum_live.length();
    while (true) {
      int idx = _next_hum.fetch_then_add(1);
      if (idx >= total_hum) {
        break;
      }
      LinyRegion* sr = &_regions[_hum_live.at(idx)];
      oop obj = cast_to_oop(sr->bottom());
      if (!obj->is_typeArray()) {
        obj->oop_iterate(&adjust_cl);
      }
    }
  }
};

// ---------------------------------------------------------------------------
// Phase 1 Marking Entry Points (Serial & Parallel + Full Class Unloading)
// ---------------------------------------------------------------------------

void LinyHeap::mark_live_objects_serial(bool clear_soft_refs) {
  LinyMarkIsAliveClosure is_alive(_mark_bitmap);
  ReferenceProcessorIsAliveMutator is_alive_mutator(_full_ref_processor, &is_alive);
  _full_ref_processor->set_mt_discovery(false);
  _full_ref_processor->start_discovery(clear_soft_refs);

  LinyMarkContext ctx(this);
  LinyMarkOopClosure mark_cl(&ctx, _full_ref_processor);
  LinyMarkDrainClosure drain_cl(&ctx, &mark_cl);

  {
    NMethodMarkingScope nmethod_marking_scope;
    MarkingNMethodClosure mark_code_cl(&mark_cl);

    CLDToOopClosure cld_cl(&mark_cl, ClassLoaderData::_claim_stw_fullgc_mark);
    ClassLoaderDataGraph::always_strong_cld_do(&cld_cl);
    Threads::oops_do(&mark_cl, &mark_code_cl);
    OopStorageSet::strong_oops_do(&mark_cl);

    drain_cl.do_void();

    ReferenceProcessorPhaseTimes pt(_old_timer, _full_ref_processor->max_num_queues());
    LinyFullRefProcProxyTask task(is_alive, mark_cl, drain_cl);
    _full_ref_processor->process_discovered_references(task, nullptr, pt);
  }

  CodeCache::on_gc_marking_cycle_finish();

  WeakProcessor::weak_oops_do(&is_alive, &do_nothing_cl);
}

void LinyHeap::mark_live_objects_parallel(bool clear_soft_refs) {
  const uint n_workers = _workers->active_workers();
  LinyMarkIsAliveClosure is_alive(_mark_bitmap);
  ReferenceProcessorIsAliveMutator is_alive_mutator(_full_ref_processor, &is_alive);
  _full_ref_processor->set_mt_discovery(true);
  _full_ref_processor->start_discovery(clear_soft_refs);

  {
    NMethodMarkingScope nmethod_marking_scope;
    {
      ThreadsClaimTokenScope threads_claim_scope;
      LinyParallelMarkTask mark_task(this, n_workers);
      _workers->run_task(&mark_task, n_workers);
    }

    ReferenceProcessorPhaseTimes pt(_old_timer, _full_ref_processor->max_num_queues());
    LinyParallelRefProcProxyTask task(this, is_alive, n_workers);
    _full_ref_processor->process_discovered_references(task, _workers, pt);
  }

  CodeCache::on_gc_marking_cycle_finish();

  WeakProcessor::weak_oops_do(_workers, &is_alive, &do_nothing_cl, 1);

  for (uint i = 0; i < n_workers; ++i) {
    _worker_splitters[i].reset();
  }
}

void LinyHeap::mark_live_objects(bool clear_soft_refs) {
  if (_pending_bitmap_release) {
    _mark_bitmap->clear_and_release();
    _pending_bitmap_release = false;
  }
  HeapWord* low_end = _reserved.start() + ((size_t)_low_frontier << (_region_shift - LogHeapWordSize));
  HeapWord* high_start = _reserved.start() + ((size_t)_high_frontier << (_region_shift - LogHeapWordSize));
  _mark_bitmap->ensure_committed(low_end, high_start);

  auto reset_list = [&](const GrowableArrayCHeap<uint32_t, mtGC>& list) {
    for (int i = 0; i < list.length(); i++) {
      LinyRegion* r = &_regions[list.at(i)];
      r->set_live_words(0);
      r->set_in_cset(false);
    }
  };
  reset_list(_eden_regions);
  reset_list(_survivor_regions);
  reset_list(_old_regions);
  reset_list(_humongous_regions);

  ClassLoaderDataGraph::verify_claimed_marks_cleared(ClassLoaderData::_claim_stw_fullgc_mark);

  ClassUnloadingContext* unloading_ctx = ClassUnloadingContext::context();
  assert(unloading_ctx != nullptr, "ClassUnloadingContext must be active");
  CodeCache::on_gc_marking_cycle_start();

  const bool use_parallel = (_workers != nullptr && _workers->active_workers() > 1);
  if (use_parallel) {
    mark_live_objects_parallel(clear_soft_refs);
  } else {
    mark_live_objects_serial(clear_soft_refs);
  }

  // Full STW class unloading + CodeCache nmethod unlinking (adopted from LeanGC).
  LinyMarkIsAliveClosure is_alive(_mark_bitmap);
  bool unloading_occurred;
  {
    CodeCache::UnlinkingScope scope(&is_alive);
    unloading_occurred = SystemDictionary::do_unloading(_old_timer);
    CodeCache::do_unloading(unloading_occurred);
  }
  unloading_ctx->purge_nmethods();
  ScavengableNMethods::prune_unlinked_nmethods();
  unloading_ctx->free_nmethods();
  Klass::clean_weak_klass_links(unloading_occurred);
}

void LinyHeap::free_completely_dead_regions() {
  auto prune_small_list = [&](GrowableArrayCHeap<uint32_t, mtGC>& list, size_t& bytes_out) {
    int w = 0;
    for (int i = 0; i < list.length(); i++) {
      uint32_t idx = list.at(i);
      LinyRegion* r = &_regions[idx];
      if (r->live_words() == 0 && !r->is_archive()) {
        free_region(r);
      } else {
        list.at_put(w++, idx);
      }
    }
    list.trunc_to(w);
    bytes_out = (size_t)w * _region_bytes;
  };

  prune_small_list(_eden_regions, _eden_bytes);
  prune_small_list(_survivor_regions, _survivor_bytes);
  prune_small_list(_old_regions, _old_bytes);

  int hw = 0;
  size_t new_hum_bytes = 0;
  for (int i = 0; i < _humongous_regions.length(); i++) {
    uint32_t idx = _humongous_regions.at(i);
    LinyRegion* sr = &_regions[idx];
    if (sr->live_words() == 0) {
      free_humongous_span(sr);
    } else {
      _humongous_regions.at_put(hw++, idx);
      new_hum_bytes += (size_t)sr->humongous_span() * _region_bytes;
    }
  }
  _humongous_regions.trunc_to(hw);
  _humongous_bytes = new_hum_bytes;
  _current_old_alloc = nullptr;
}

static bool has_contiguous_high_span(LinyRegion* regions,
                                     uint32_t low_frontier,
                                     uint32_t high_frontier,
                                     uint32_t num_regions,
                                     uint32_t needed_span) {
  if (needed_span == 0) {
    return true;
  }
  uint32_t run = 0;
  for (int64_t i = (int64_t)num_regions - 1; i >= (int64_t)high_frontier; i--) {
    if (regions[i].is_free()) {
      run++;
      if (run >= needed_span) {
        return true;
      }
    } else {
      run = 0;
    }
  }
  uint32_t edge_free = 0;
  for (uint32_t i = high_frontier; i < num_regions && regions[i].is_free(); i++) {
    edge_free++;
  }
  uint32_t middle_free = high_frontier - low_frontier;
  return (edge_free + middle_free) >= needed_span;
}

void LinyHeap::do_emergency_compact(bool mark_already_done, bool clear_soft_refs) {
  if (!mark_already_done) {
    mark_live_objects(clear_soft_refs);
    free_completely_dead_regions();
  }

  PreservedMarksSet preserved_marks(false /* in_c_heap */);
  preserved_marks.init(1);

  // Phase 1 marking already cleared soft references when clear_soft_refs is true.
  // Preserve already-dense Old prefixes on System.gc() and normal compaction (>=95% live),
  // and even under OOM compaction skip >=99%-live Old prefix regions.
  const size_t dense_threshold = (clear_soft_refs && _gc_cause != GCCause::_java_lang_system_gc)
                                 ? (_region_words * 99) / 100
                                 : (_region_words * 95) / 100;
  uint32_t dense_prefix_end = 0;
  while (dense_prefix_end < _low_frontier) {
    LinyRegion* r = &_regions[dense_prefix_end];
    if (r->is_archive() || (r->is_old() && r->live_words() >= dense_threshold)) {
      dense_prefix_end++;
    } else {
      break;
    }
  }

  GrowableArrayCHeap<uint32_t, mtGC> small_live(32);
  for (uint32_t i = dense_prefix_end; i < _low_frontier; i++) {
    LinyRegion* r = &_regions[i];
    if (!r->is_free() && !r->is_uncommitted() && !r->is_archive() && r->live_words() > 0) {
      small_live.append(i);
    }
  }

  GrowableArrayCHeap<uint32_t, mtGC> hum_live(16);
  for (int64_t i = (int64_t)_num_regions - 1; i >= (int64_t)_high_frontier; i--) {
    LinyRegion* r = &_regions[i];
    if (r->is_starts_humongous() && r->live_words() > 0) {
      hum_live.append((uint32_t)i);
    }
  }

  auto next_non_archive = [&](uint32_t idx) -> uint32_t {
    while (idx < _low_frontier && _regions[idx].is_archive()) {
      idx++;
    }
    return idx;
  };

  // Phase 2a: Assign compacted destinations for non-archive small objects bottom-up.
  GrowableArrayCHeap<uint32_t, mtGC>  dst_reg_indices(small_live.length() + 1);
  GrowableArrayCHeap<HeapWord*, mtGC> new_small_tops(small_live.length() + 1);
  uint32_t dst_reg = next_non_archive(dense_prefix_end);
  HeapWord* dst_top = (dst_reg < _low_frontier) ? _regions[dst_reg].bottom() : nullptr;
  bool any_small_live = false;
  bool any_moved = false;

  for (int i = 0; i < small_live.length(); i++) {
    LinyRegion* r = &_regions[small_live.at(i)];
    HeapWord* p = r->bottom();
    HeapWord* limit = r->top();
    while (p < limit) {
      p = _mark_bitmap->get_next_marked_addr(p, limit);
      if (p >= limit) {
        break;
      }
      oop obj = cast_to_oop(p);
      size_t sz = obj->size();
      any_small_live = true;

      if (pointer_delta(_regions[dst_reg].end(), dst_top) < sz) {
        dst_reg_indices.append(dst_reg);
        new_small_tops.append(dst_top);
        dst_reg = next_non_archive(dst_reg + 1);
        assert(dst_reg < _low_frontier, "compaction cannot exceed low_frontier");
        dst_top = _regions[dst_reg].bottom();
      }

      HeapWord* new_addr = dst_top;
      dst_top += sz;

      if (new_addr != p) {
        any_moved = true;
        markWord m = obj->mark();
        if (obj->mark_must_be_preserved(m)) {
          preserved_marks.get()->push_always(obj, m);
        }
        FullGCForwarding::forward_to(obj, cast_to_oop(new_addr));
      }
      p += sz;
    }
  }
  if (any_small_live) {
    dst_reg_indices.append(dst_reg);
    new_small_tops.append(dst_top);
  }

  // Phase 2b: Assign compacted destinations for humongous spans top-down ending at _num_regions.
  struct HumMove {
    uint32_t src_idx;
    uint32_t dst_idx;
    uint32_t span;
    size_t   obj_words;
  };
  GrowableArrayCHeap<HumMove, mtGC> hum_moves(hum_live.length());
  uint32_t dst_high_end = _num_regions;

  for (int i = 0; i < hum_live.length(); i++) {
    uint32_t src_idx = hum_live.at(i);
    LinyRegion* sr = &_regions[src_idx];
    uint32_t span = sr->humongous_span();
    assert(dst_high_end >= _high_frontier + span, "humongous compaction cannot cross high_frontier");
    uint32_t dst_idx = dst_high_end - span;
    dst_high_end = dst_idx;

    oop obj = cast_to_oop(sr->bottom());
    size_t sz = obj->size();
    hum_moves.append({ src_idx, dst_idx, span, sz });

    if (dst_idx != src_idx) {
      any_moved = true;
      HeapWord* new_addr = _regions[dst_idx].bottom();
      markWord m = obj->mark();
      if (obj->mark_must_be_preserved(m)) {
        preserved_marks.get()->push_always(obj, m);
      }
      FullGCForwarding::forward_to(obj, cast_to_oop(new_addr));
    }
  }

  if (any_moved) {
    // Phase 3: Adjust all roots, preserved marks, archive span, dense prefix, and compacted objects.
    {
      COMPILER2_PRESENT(DerivedPointerTable::set_active(false));
      ClassLoaderDataGraph::verify_claimed_marks_cleared(ClassLoaderData::_claim_stw_fullgc_adjust);

      const bool use_parallel = (_workers != nullptr && _workers->active_workers() > 1);
      if (use_parallel) {
        const uint n_workers = _workers->active_workers();
        ThreadsClaimTokenScope threads_claim_scope;
        LinyParallelTier2AdjustTask adjust_task(n_workers, this, _regions, preserved_marks.get(),
                                                _archive_start_idx, _archive_region_count, _archive_end,
                                                dense_prefix_end, small_live, hum_live);
        _workers->run_task(&adjust_task, n_workers);
      } else {
        LinyAdjustPointerClosure adjust_cl(this, false /* check_cset_only */);

        adjust_all_roots_serial(&adjust_cl);
        preserved_marks.get()->adjust_during_full_gc();

        adjust_and_fill_archive_span(this, _regions, _archive_start_idx, _archive_region_count,
                                     _archive_end, _mark_bitmap, _bot, &adjust_cl);

        for (uint32_t i = 0; i < dense_prefix_end; i++) {
          LinyRegion* r = &_regions[i];
          if (r->is_archive()) {
            continue;
          }
          adjust_and_fill_kept_old_region(r, r->top(), _mark_bitmap, _bot, &adjust_cl);
        }

        for (int i = 0; i < small_live.length(); i++) {
          LinyRegion* r = &_regions[small_live.at(i)];
          HeapWord* p = r->bottom();
          HeapWord* limit = r->top();
          while (p < limit) {
            p = _mark_bitmap->get_next_marked_addr(p, limit);
            if (p >= limit) {
              break;
            }
            oop obj = cast_to_oop(p);
            size_t sz = obj->size();
            if (!obj->is_typeArray()) {
              obj->oop_iterate(&adjust_cl);
            }
            p += sz;
          }
        }

        for (int i = 0; i < hum_live.length(); i++) {
          LinyRegion* sr = &_regions[hum_live.at(i)];
          oop obj = cast_to_oop(sr->bottom());
          if (!obj->is_typeArray()) {
            obj->oop_iterate(&adjust_cl);
          }
        }
      }

      COMPILER2_PRESENT(DerivedPointerTable::set_active(true));
    }

    // Ensure destination regions are recommitted before copying (needed on non-Linux).
    for (int i = 0; i < dst_reg_indices.length(); i++) {
      recommit_returned_region(&_regions[dst_reg_indices.at(i)]);
    }
    for (int i = 0; i < hum_moves.length(); i++) {
      const HumMove& hm = hum_moves.at(i);
      for (uint32_t k = 0; k < hm.span; k++) {
        recommit_returned_region(&_regions[hm.dst_idx + k]);
      }
    }

    // Phase 4a: Relocate non-archive small objects bottom-up.
    for (int i = 0; i < small_live.length(); i++) {
      LinyRegion* r = &_regions[small_live.at(i)];
      HeapWord* p = r->bottom();
      HeapWord* limit = r->top();
      while (p < limit) {
        p = _mark_bitmap->get_next_marked_addr(p, limit);
        if (p >= limit) {
          break;
        }
        oop obj = cast_to_oop(p);
        size_t sz = obj->size();
        if (FullGCForwarding::is_forwarded(obj)) {
          oop new_obj = FullGCForwarding::forwardee(obj);
          HeapWord* new_addr = cast_from_oop<HeapWord*>(new_obj);
          Copy::aligned_conjoint_words(p, new_addr, sz);
          new_obj->init_mark();
        }
        p += sz;
      }
    }

    // Phase 4b: Relocate humongous spans top-down.
    for (int i = 0; i < hum_moves.length(); i++) {
      const HumMove& hm = hum_moves.at(i);
      if (hm.dst_idx != hm.src_idx) {
        HeapWord* src = _regions[hm.src_idx].bottom();
        HeapWord* dst = _regions[hm.dst_idx].bottom();
        Copy::aligned_conjoint_words(src, dst, hm.obj_words);
        cast_to_oop(dst)->init_mark();
      }
    }

    preserved_marks.restore(nullptr);
  } else {
    // No objects moved anywhere in the heap: skip pointer adjustment & relocation!
    // Only fill any dead holes inside the archive span and dense prefix regions.
    adjust_and_fill_archive_span(this, _regions, _archive_start_idx, _archive_region_count,
                                 _archive_end, _mark_bitmap, _bot, nullptr);
    for (uint32_t i = 0; i < dense_prefix_end; i++) {
      LinyRegion* r = &_regions[i];
      if (!r->is_archive() && r->live_words() < r->used_words()) {
        adjust_and_fill_kept_old_region(r, r->top(), _mark_bitmap, _bot, nullptr);
      }
    }
  }
  preserved_marks.reclaim();

  _eden_regions.clear();
  _survivor_regions.clear();
  _old_regions.clear();
  _eden_bytes = 0;
  _survivor_bytes = 0;

  for (uint32_t i = 0; i < _low_frontier; i++) {
    LinyRegion* r = &_regions[i];
    if (r->is_archive() || i < dense_prefix_end) {
      r->set_in_cset(false);
      r->set_live_words(0);
      _card_table->clear_range(r->bottom(), r->end());
      _old_regions.append(i);
    } else {
      free_region(r);
    }
  }

  for (int i = 0; i < dst_reg_indices.length(); i++) {
    uint32_t idx = dst_reg_indices.at(i);
    LinyRegion* r = &_regions[idx];
    r->set_state(LinyRegion::Old);
    r->set_first_obj_offset(0);
    r->reset_free_idle_gcs();
    r->set_top(new_small_tops.at(i));
    r->set_saved_top(r->top());
    r->set_in_cset(false);
    r->set_live_words(0);
    _old_regions.append(idx);
  }

  // Rebuild BOT and clear card table on compacted destination regions (parallel when large).
  if (_workers != nullptr && _workers->active_workers() > 1 && dst_reg_indices.length() >= 16) {
    class LinyParCompactPostTask : public WorkerTask {
      LinyRegion*                               _regions;
      const GrowableArrayCHeap<uint32_t, mtGC>& _dst_regs;
      LinyCardTable*                            _ct;
      LinyBlockOffsetTable*                     _bot;
      Atomic<int>                               _next;
    public:
      LinyParCompactPostTask(LinyRegion* regions,
                             const GrowableArrayCHeap<uint32_t, mtGC>& dst_regs,
                             LinyCardTable* ct,
                             LinyBlockOffsetTable* bot)
        : WorkerTask("Liny Par Compact Post"),
          _regions(regions), _dst_regs(dst_regs), _ct(ct), _bot(bot), _next(0) {}

      void work(uint worker_id) override {
        const int n = _dst_regs.length();
        while (true) {
          int start = _next.fetch_then_add(8);
          if (start >= n) {
            break;
          }
          int end = MIN2(start + 8, n);
          for (int i = start; i < end; i++) {
            LinyRegion* r = &_regions[_dst_regs.at(i)];
            _ct->clear_range(r->bottom(), r->end());
            HeapWord* p = r->bottom();
            HeapWord* t = r->top();
            while (p < t) {
              size_t sz = cast_to_oop(p)->size();
              _bot->update_for_block(p, p + sz);
              p += sz;
            }
          }
        }
      }
    };
    LinyParCompactPostTask post_task(_regions, dst_reg_indices, _card_table, _bot);
    _workers->run_task(&post_task, _workers->active_workers());
  } else {
    for (int i = 0; i < dst_reg_indices.length(); i++) {
      LinyRegion* r = &_regions[dst_reg_indices.at(i)];
      _card_table->clear_range(r->bottom(), r->end());
      HeapWord* p = r->bottom();
      HeapWord* t = r->top();
      while (p < t) {
        size_t sz = cast_to_oop(p)->size();
        _bot->update_for_block(p, p + sz);
        p += sz;
      }
    }
  }
  _old_bytes = (size_t)_old_regions.length() * _region_bytes;
  _current_old_alloc = (dst_reg_indices.length() > 0)
                       ? &_regions[dst_reg_indices.at(dst_reg_indices.length() - 1)]
                       : nullptr;

  for (uint32_t i = _high_frontier; i < _num_regions; i++) {
    free_region(&_regions[i]);
  }
  _humongous_regions.clear();
  size_t new_hum_bytes = 0;
  for (int i = 0; i < hum_moves.length(); i++) {
    const HumMove& hm = hum_moves.at(i);
    for (uint32_t k = 0; k < hm.span; k++) {
      LinyRegion* r = &_regions[hm.dst_idx + k];
      r->reset_free_idle_gcs();
      r->set_humongous_start(hm.dst_idx);
      r->set_humongous_span(hm.span);
      r->set_age(LinyHumongousTenuringThreshold);
      r->set_fresh_humongous(false);
      r->set_in_cset(false);
      r->set_live_words(0);
      if (k == 0) {
        r->set_state(LinyRegion::StartsHumongous);
        r->set_top(r->bottom() + hm.obj_words);
      } else {
        r->set_state(LinyRegion::ContinuesHumongous);
        r->set_top(r->end());
      }
    }
    oop obj = cast_to_oop(_regions[hm.dst_idx].bottom());
    bool is_objarr = !obj->is_typeArray();
    _regions[hm.dst_idx].set_objarray_humongous(is_objarr);
    if (is_objarr) {
      _card_table->clear_range(_regions[hm.dst_idx].bottom(), _regions[hm.dst_idx].top());
    }
    _humongous_regions.append(hm.dst_idx);
    new_hum_bytes += (size_t)hm.span * _region_bytes;
  }
  _humongous_bytes = new_hum_bytes;
  _young_humongous_bytes = 0;
}

bool LinyHeap::do_old_collection(bool clear_soft_refs,
                                 bool force_compact,
                                 uint32_t needed_humongous_span,
                                 bool is_idle) {
  IsSTWGCActiveMark gc_active_mark;
  SvcGCMarker sgcm(SvcGCMarker::FULL);
  GCIdMark gc_id_mark;
  const MetaspaceCombinedStats prev_meta_stats = MetaspaceUtils::get_combined_statistics();
  GCTraceTime(Info, gc) tm(force_compact ? "Pause Full (Liny Compact)" : "Pause Old (Liny Mixed)",
                           nullptr, gc_cause(), true);
  TraceMemoryManagerStats tmms(_old_manager, gc_cause(), "end of major GC");

  print_before_gc();
  size_t used_before = used();
  size_t cap_before = capacity();
  size_t old_hum_before = (_humongous_bytes > _young_humongous_bytes)
                          ? (_humongous_bytes - _young_humongous_bytes) : 0;
  size_t tenured_before = _old_bytes + old_hum_before;
  size_t prev_old_live  = _last_old_live_bytes;
  jlong gc_start_ns = os::javaTimeNanos();
  increment_total_collections(true);
  const bool should_verify = total_collections() >= VerifyGCStartAt;
  if (should_verify && VerifyBeforeGC) {
    prepare_for_verify();
    Universe::verify("Before GC");
  }

  gc_prologue();
  COMPILER2_PRESENT(DerivedPointerTable::clear());
  _old_timer->register_gc_start();
  pre_full_gc_dump(_old_timer);

  // Keep ClassUnloadingContext active across marking, adjustment/compaction, and CLD purge.
  ClassUnloadingContext unloading_ctx(1 /* num_nmethod_unlink_workers */,
                                      false /* unregister_nmethods_during_purge */,
                                      false /* lock_nmethod_free_separately */);

  // Phase 1: STW mark (parallel when workers > 1) + class unloading + dead region reclaim.
  mark_live_objects(clear_soft_refs);
  free_completely_dead_regions();

  if (!force_compact &&
      !has_contiguous_high_span(_regions, _low_frontier, _high_frontier,
                                _num_regions, needed_humongous_span)) {
    force_compact = true;
  }

  bool ran_tier2 = false;
  uint32_t evacuated_regions = 0;

  if (force_compact) {
    do_emergency_compact(true /* mark_already_done */, clear_soft_refs);
    ran_tier2 = true;
  } else {
    uint32_t free_low_and_middle = _high_frontier - _low_frontier;
    for (uint32_t i = 0; i < _low_frontier; i++) {
      if (_regions[i].is_free()) {
        free_low_and_middle++;
      }
    }

    const size_t half_reg = _region_words / 2;
    auto worst_case_dst_for = [&](size_t live_words) -> uint32_t {
      return (uint32_t)(((live_words + half_reg - 1) / half_reg) + 2);
    };

    const size_t sparse_word_limit = (_region_words * LinyMixedLiveThresholdPercent) / 100;

    auto promote_young_in_place = [&](LinyRegion* r) {
      HeapWord* prev_end = r->bottom();
      HeapWord* p = r->bottom();
      HeapWord* limit = r->top();
      while (p < limit) {
        p = _mark_bitmap->get_next_marked_addr(p, limit);
        if (p >= limit) {
          break;
        }
        if (p > prev_end) {
          CollectedHeap::fill_with_objects(prev_end, pointer_delta(p, prev_end));
          HeapWord* f = prev_end;
          while (f < p) {
            size_t fsz = cast_to_oop(f)->size();
            _bot->update_for_block(f, f + fsz);
            f += fsz;
          }
        }
        size_t sz = cast_to_oop(p)->size();
        _bot->update_for_block(p, p + sz);
        prev_end = p + sz;
        p = prev_end;
      }
      r->set_top(prev_end);
      r->set_saved_top(prev_end);
      r->set_state(LinyRegion::Old);
      r->set_in_cset(false);
      _old_regions.append(r->index());
      _old_bytes += _region_bytes;
    };

    const int orig_old_count = _old_regions.length();
    GrowableArrayCHeap<uint32_t, mtGC> evac_set(16);
    size_t evac_live_words = 0;

    for (int i = 0; i < _eden_regions.length(); i++) {
      uint32_t idx = _eden_regions.at(i);
      LinyRegion* r = &_regions[idx];
      if (r->live_words() >= sparse_word_limit) {
        promote_young_in_place(r);
      } else {
        r->set_in_cset(true);
        evac_set.append(idx);
        evac_live_words += r->live_words();
      }
    }
    for (int i = 0; i < _survivor_regions.length(); i++) {
      uint32_t idx = _survivor_regions.at(i);
      LinyRegion* r = &_regions[idx];
      if (r->live_words() >= sparse_word_limit) {
        promote_young_in_place(r);
      } else {
        r->set_in_cset(true);
        evac_set.append(idx);
        evac_live_words += r->live_words();
      }
    }

    if (free_low_and_middle >= worst_case_dst_for(evac_live_words)) {
      constexpr int NUM_BUCKETS = 10;
      GrowableArrayCHeap<uint32_t, mtGC> buckets[NUM_BUCKETS];

      for (int i = 0; i < orig_old_count; i++) {
        uint32_t idx = _old_regions.at(i);
        LinyRegion* r = &_regions[idx];
        if (!r->is_archive() && r->live_words() < sparse_word_limit) {
          int b = (int)((r->live_words() * NUM_BUCKETS) / _region_words);
          if (b >= NUM_BUCKETS) b = NUM_BUCKETS - 1;
          buckets[b].append(idx);
        }
      }

      for (int b = 0; b < NUM_BUCKETS; b++) {
        for (int i = 0; i < buckets[b].length(); i++) {
          uint32_t idx = buckets[b].at(i);
          size_t next_live = evac_live_words + _regions[idx].live_words();
          if (worst_case_dst_for(next_live) > free_low_and_middle) {
            break;
          }
          _regions[idx].set_in_cset(true);
          evac_set.append(idx);
          evac_live_words = next_live;
        }
      }
    }

    // Skip low-ROI evacuation (disabled during idle shrink so sparse holes are reclaimed).
    if (!is_idle &&
        evac_set.length() > 0 &&
        used() < (max_capacity() * 80) / 100 &&
        free_low_and_middle >= 16) {
      uint32_t est_dst_regs = (uint32_t)((evac_live_words + _region_words - 1) / _region_words);
      uint32_t net_reclaim_regs = ((uint32_t)evac_set.length() > est_dst_regs)
                                  ? ((uint32_t)evac_set.length() - est_dst_regs) : 0;
      if (net_reclaim_regs < 4 && (net_reclaim_regs * 20) < (uint32_t)_old_regions.length()) {
        for (int i = 0; i < evac_set.length(); i++) {
          LinyRegion* r = &_regions[evac_set.at(i)];
          r->set_in_cset(false);
          if (r->is_young_small()) {
            promote_young_in_place(r);
          }
        }
        evac_set.clear();
        evac_live_words = 0;
      }
    }

    if (evac_set.length() > 0) {
      if (free_low_and_middle < worst_case_dst_for(evac_live_words)) {
        for (int i = 0; i < evac_set.length(); i++) {
          _regions[evac_set.at(i)].set_in_cset(false);
        }
        do_emergency_compact(true /* mark_already_done */, clear_soft_refs);
        ran_tier2 = true;
      } else {
        evacuated_regions = (uint32_t)evac_set.length();
        int pre_old_count = _old_regions.length();
        for (int i = 0; i < pre_old_count; i++) {
          LinyRegion* r = &_regions[_old_regions.at(i)];
          r->set_saved_top(r->top());
        }
        _current_old_alloc = nullptr;

        // Evacuate all live objects out of evac_set into fresh destination Old regions.
        for (int i = 0; i < evac_set.length(); i++) {
          LinyRegion* r = &_regions[evac_set.at(i)];
          HeapWord* p = r->bottom();
          HeapWord* limit = r->top();
          while (p < limit) {
            p = _mark_bitmap->get_next_marked_addr(p, limit);
            if (p >= limit) {
              break;
            }
            oop obj = cast_to_oop(p);
            Klass* klass = obj->klass();
            size_t sz = obj->size_given_klass(klass);
            HeapWord* dst = allocate_in_old(sz);
            guarantee(dst != nullptr, "destination reserve check guarantees space");
            Copy::aligned_disjoint_words(p, dst, sz);
            oop new_obj = cast_to_oop(dst);
            ContinuationGCSupport::transform_stack_chunk(new_obj, klass);
            FullGCForwarding::forward_to(obj, new_obj);
            p += sz;
          }
        }

        // Tag evac_set in L1 _fast_attr table for single-byte cset checks.
        for (int i = 0; i < evac_set.length(); i++) {
          _fast_attr[evac_set.at(i)] = AttrInCSet;
        }

        // Single-pass pointer adjustment (parallel when workers > 1).
        {
          COMPILER2_PRESENT(DerivedPointerTable::set_active(false));
          ClassLoaderDataGraph::verify_claimed_marks_cleared(ClassLoaderData::_claim_stw_fullgc_adjust);

          const bool use_parallel = (_workers != nullptr && _workers->active_workers() > 1);
          if (use_parallel) {
            const uint n_workers = _workers->active_workers();
            ThreadsClaimTokenScope threads_claim_scope;
            LinyParallelTier1AdjustTask adjust_task(n_workers, this, _regions,
                                                    _archive_start_idx, _archive_region_count, _archive_end,
                                                    _old_regions, pre_old_count, _humongous_regions);
            _workers->run_task(&adjust_task, n_workers);
          } else {
            LinyAdjustPointerClosure adjust_cl(this, true /* check_cset_only */);

            adjust_all_roots_serial(&adjust_cl);

            adjust_and_fill_archive_span(this, _regions, _archive_start_idx, _archive_region_count,
                                         _archive_end, _mark_bitmap, _bot, &adjust_cl);

            for (int i = 0; i < pre_old_count; i++) {
              LinyRegion* r = &_regions[_old_regions.at(i)];
              if (r->in_cset() || r->is_archive()) {
                continue;
              }
              adjust_and_fill_kept_old_region(r, r->saved_top(), _mark_bitmap, _bot, &adjust_cl);
            }

            for (int i = pre_old_count; i < _old_regions.length(); i++) {
              LinyRegion* r = &_regions[_old_regions.at(i)];
              HeapWord* p = r->bottom();
              HeapWord* limit = r->top();
              while (p < limit) {
                oop obj = cast_to_oop(p);
                size_t sz = obj->size();
                if (!obj->is_typeArray()) {
                  obj->oop_iterate(&adjust_cl);
                }
                p += sz;
              }
            }

            for (int i = 0; i < _humongous_regions.length(); i++) {
              LinyRegion* sr = &_regions[_humongous_regions.at(i)];
              if (!sr->fresh_humongous() && !sr->is_objarray_humongous()) {
                continue;
              }
              oop obj = cast_to_oop(sr->bottom());
              if (!obj->is_typeArray()) {
                obj->oop_iterate(&adjust_cl);
              }
            }
          }

          COMPILER2_PRESENT(DerivedPointerTable::set_active(true));
        }

        for (int i = 0; i < evac_set.length(); i++) {
          uint32_t idx = evac_set.at(i);
          _fast_attr[idx] = AttrNotInCSet;
          free_region(&_regions[idx]);
        }
        _eden_regions.clear();
        _survivor_regions.clear();
        _eden_bytes = 0;
        _survivor_bytes = 0;

        int ow = 0;
        for (int i = 0; i < _old_regions.length(); i++) {
          uint32_t idx = _old_regions.at(i);
          if (_regions[idx].is_old()) {
            _old_regions.at_put(ow++, idx);
          }
        }
        _old_regions.trunc_to(ow);
        _old_bytes = (size_t)ow * _region_bytes;
      }
    } else {
      _eden_regions.clear();
      _survivor_regions.clear();
      _eden_bytes = 0;
      _survivor_bytes = 0;

      adjust_and_fill_archive_span(this, _regions, _archive_start_idx, _archive_region_count,
                                   _archive_end, _mark_bitmap, _bot, nullptr);

      for (int i = 0; i < orig_old_count; i++) {
        LinyRegion* r = &_regions[_old_regions.at(i)];
        if (r->is_archive() || r->live_words() >= r->used_words()) {
          continue;
        }
        adjust_and_fill_kept_old_region(r, r->top(), _mark_bitmap, _bot, nullptr);
      }
    }

    if (!ran_tier2) {
      for (int i = 0; i < _humongous_regions.length(); i++) {
        LinyRegion* sr = &_regions[_humongous_regions.at(i)];
        sr->set_age(LinyHumongousTenuringThreshold);
        sr->set_fresh_humongous(false);
        oop obj = cast_to_oop(sr->bottom());
        bool is_objarr = !obj->is_typeArray();
        sr->set_objarray_humongous(is_objarr);
        if (is_objarr) {
          _card_table->clear_range(sr->bottom(), sr->top());
        }
      }
      _young_humongous_bytes = 0;

      for (int i = 0; i < _old_regions.length(); i++) {
        LinyRegion* r = &_regions[_old_regions.at(i)];
        _card_table->clear_range(r->bottom(), r->end());
      }
    }
  }

  // Purge unloaded ClassLoaderData & clear claim marks after all pointer adjustment/compaction.
  ClassLoaderDataGraph::purge(true /* at_safepoint */);
  ClassLoaderDataGraph::clear_claimed_marks();

  // Defer mark bitmap OS release to post-safepoint drain.
  _pending_bitmap_release = true;

  ScavengableNMethods::prune_nmethods_not_into_young();

  // Eagerly return freed regions outside cushions (and drain cushions on idle GC).
  return_free_regions_to_os(true /* eager_all */, is_idle /* drain_cushions */);
  update_old_pacing();
  jlong gc_end_ns = os::javaTimeNanos();
  if (!is_idle) {
    update_gc_cpu_pacing(gc_start_ns, gc_end_ns);
  }
  recompute_pacing();

  if (_tenuring_threshold == 0 && used() * 2 < used_before) {
    _tenuring_threshold = MIN2((uint)2, (uint)LinyMaxTenuringThreshold);
  }

  update_capacity_and_used_at_gc();
  record_whole_heap_examined_timestamp();
  MetaspaceGC::compute_new_size();

  // Update active post-drop probe backoff: reset when Old grew or >=10% was reclaimed,
  // otherwise back off 4x (up to 300s) so genuinely live steady Old caches never thrash.
  const bool old_grew = (tenured_before > prev_old_live + (4 * M));
  const bool reclaimed_meaningful = (used_before > 0 && used() * 10 <= used_before * 9);
  if (old_grew || reclaimed_meaningful) {
    _old_probe_backoff_ms = (jlong)LinyPeriodicIdleGCIntervalMs;
  } else if (LinyPeriodicIdleGCIntervalMs > 0) {
    jlong base = MAX2((jlong)LinyPeriodicIdleGCIntervalMs, _old_probe_backoff_ms);
    _old_probe_backoff_ms = MIN2((jlong)300000, base * 4);
  }

  _last_old_gc_ns = gc_end_ns;
  _last_gc_activity_ns.store_relaxed(gc_end_ns);
  _idle_gc_done.store_relaxed(is_idle);
  if (is_idle || capacity() < cap_before) {
    _trim_native_requested.store_relaxed(true);
  }

  _promotion_failed.store_relaxed(false);
  post_full_gc_dump(_old_timer);
  _old_timer->register_gc_end();
  if (BarrierSet::barrier_set()->barrier_set_nmethod() != nullptr) {
    CodeCache::arm_all_nmethods();
  }
  COMPILER2_PRESENT(DerivedPointerTable::update_pointers());

  log_info(gc, heap)("Liny %s: %zuK->%zuK(%zuK->%zuK) old=%zuK hum=%zuK evac=%u os_ret=%zu",
                     ran_tier2 ? "Compact" : "Mixed",
                     used_before / K, used() / K, cap_before / K, capacity() / K,
                     _old_bytes / K, _humongous_bytes / K, evacuated_regions,
                     _os_returned_regions.load_relaxed() + _pending_os_return_regions.load_relaxed());
  MetaspaceUtils::print_metaspace_change(prev_meta_stats);

  gc_epilogue();
  print_after_gc();
  if (should_verify && VerifyAfterGC) {
    Universe::verify("After GC");
  }
  return true;
}
