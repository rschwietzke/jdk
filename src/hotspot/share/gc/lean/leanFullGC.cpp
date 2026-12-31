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
#include "gc/shared/oopStorageSetParState.inline.hpp"
#include "gc/shared/partialArraySplitter.inline.hpp"
#include "gc/shared/partialArrayState.hpp"
#include "gc/shared/preservedMarks.inline.hpp"
#include "gc/shared/referenceProcessorPhaseTimes.hpp"
#include "gc/shared/space.hpp"
#include "gc/shared/taskqueue.inline.hpp"
#include "gc/shared/taskTerminator.hpp"
#include "gc/shared/weakProcessor.inline.hpp"
#include "gc/shared/workerThread.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/metaspaceUtils.hpp"
#include "memory/resourceArea.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/compressedOops.inline.hpp"
#include "oops/markWord.hpp"
#include "oops/objArrayKlass.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/arguments.hpp"
#include "runtime/atomic.hpp"
#include "runtime/prefetch.inline.hpp"
#include "runtime/threads.hpp"
#include "utilities/checkedCast.hpp"
#include "utilities/copy.hpp"
#include "utilities/growableArray.hpp"
#include "utilities/stack.inline.hpp"

static inline markWord lean_prototype_mark_for_klass(Klass* k) {
  if (UseCompactObjectHeaders || Arguments::is_valhalla_enabled()) {
    return k->prototype_header();
  } else {
    return markWord::prototype();
  }
}

Stack<oop, mtGC>             LeanFullGC::_marking_stack;
Stack<ObjArrayTask, mtGC>    LeanFullGC::_objarray_stack;
PreservedMarksSet            LeanFullGC::_preserved_marks_set(false /* in_c_heap */);
size_t                       LeanFullGC::_live_words = 0;

AlwaysTrueClosure            LeanFullGC::_always_true_closure;
ReferenceProcessor*          LeanFullGC::_ref_processor = nullptr;
STWGCTimer*                  LeanFullGC::_gc_timer = nullptr;
SerialOldTracer*             LeanFullGC::_gc_tracer = nullptr;

WorkerThreads*               LeanFullGC::_workers = nullptr;
uint                         LeanFullGC::_max_workers = 1;
LeanMarkTaskQueueSet*        LeanFullGC::_task_queues = nullptr;
LeanMarkTaskQueue**          LeanFullGC::_worker_queues = nullptr;
PartialArraySplitter*        LeanFullGC::_worker_splitters = nullptr;
size_t*                      LeanFullGC::_worker_live_words = nullptr;

LeanFullGC::FollowRootClosure  LeanFullGC::follow_root_closure;
LeanFullGC::FollowStackClosure LeanFullGC::follow_stack_closure;
LeanFullGC::IsAliveClosure     LeanFullGC::is_alive;
LeanFullGC::KeepAliveClosure   LeanFullGC::keep_alive;

LeanMarkAndPushClosure   LeanFullGC::mark_and_push_closure(ClassLoaderData::_claim_stw_fullgc_mark);
CLDToOopClosure          LeanFullGC::follow_cld_closure(&mark_and_push_closure, ClassLoaderData::_claim_stw_fullgc_mark);
LeanAdjustPointerClosure LeanFullGC::adjust_pointer_closure;
CLDToOopClosure          LeanFullGC::adjust_cld_closure(&adjust_pointer_closure, ClassLoaderData::_claim_stw_fullgc_adjust);

// ---------------------------------------------------------------------------
// Serial & Parallel Reference Processing Proxy Tasks
// ---------------------------------------------------------------------------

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

class LeanParallelMarkClosure : public ClaimMetadataVisitingOopIterateClosure {
  uint                  _worker_id;
  uint                  _n_workers;
  LeanMarkTaskQueue*    _queue;
  PartialArraySplitter* _splitter;
  PreservedMarks*       _preserved_marks;
  size_t                _live_words;

  static inline size_t calc_array_stride(size_t array_len, uint n_workers) {
    const size_t stride = (array_len + n_workers - 1) / n_workers;
    return clamp(stride, (size_t)ArrayMarkingMinStride, (size_t)ObjArrayMarkingStride);
  }

public:
  LeanParallelMarkClosure(uint worker_id, uint n_workers, ReferenceDiscoverer* rd)
    : ClaimMetadataVisitingOopIterateClosure(ClassLoaderData::_claim_stw_fullgc_mark, rd),
      _worker_id(worker_id),
      _n_workers(n_workers),
      _queue(LeanFullGC::worker_queue(worker_id)),
      _splitter(LeanFullGC::worker_splitter(worker_id)),
      _preserved_marks(LeanFullGC::preserved_marks_set()->get(worker_id)),
      _live_words(0) {}

  inline void mark_and_push_obj(oop obj) {
    markWord cur = obj->mark();
    if (cur.is_marked()) {
      return;
    }
    Klass* k = obj->klass();
    markWord new_mark = lean_prototype_mark_for_klass(k).set_marked();
    do {
      markWord prev = obj->cas_set_mark(new_mark, cur, memory_order_relaxed);
      if (prev == cur) {
        _live_words += obj->size_given_klass(k);
        if (obj->mark_must_be_preserved(cur)) {
          _preserved_marks->push_always(obj, cur);
        }
        // Primitive arrays have no oop fields and immortal bootstrap klasses:
        // mark and account in-place without touching the work-stealing queue.
        if (!k->is_typeArray_klass()) {
          ContinuationGCSupport::transform_stack_chunk(obj);
          _queue->push(ScannerTask(obj));
        }
        return;
      }
      cur = prev;
    } while (!cur.is_marked());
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
    assert(obj->is_gc_marked(), "should be marked");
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
    if (_live_words > 0) {
      LeanFullGC::add_worker_live_words(_worker_id, _live_words);
      _live_words = 0;
    }
  }
};

class LeanParallelRefProcProxyTask : public RefProcProxyTask {
  class ParKeepAliveClosure : public OopClosure {
    LeanParallelMarkClosure* _mark_cl;
  public:
    explicit ParKeepAliveClosure(LeanParallelMarkClosure* mark_cl) : _mark_cl(mark_cl) {}
    template <typename T>
    void do_oop_work(T* p) {
      _mark_cl->do_oop_work(p);
    }
    void do_oop(oop* p) override       { do_oop_work(p); }
    void do_oop(narrowOop* p) override { do_oop_work(p); }
  };

  class ParCompleteGCClosure : public VoidClosure {
    LeanParallelMarkClosure* _mark_cl;
  public:
    explicit ParCompleteGCClosure(LeanParallelMarkClosure* mark_cl) : _mark_cl(mark_cl) {}
    void do_void() override {
      _mark_cl->drain_local();
    }
  };

public:
  explicit LeanParallelRefProcProxyTask(uint max_workers)
    : RefProcProxyTask("LeanParallelRefProcProxyTask", max_workers) {}

  void work(uint worker_id) override {
    ResourceMark rm;
    LeanParallelMarkClosure mark_cl(worker_id, _max_workers, LeanFullGC::ref_processor());
    ParKeepAliveClosure keep_alive(&mark_cl);
    ParCompleteGCClosure complete_gc(&mark_cl);
    BarrierEnqueueDiscoveredFieldClosure enqueue;
    _rp_task->rp_work(worker_id, &LeanFullGC::is_alive, &keep_alive, &enqueue, &complete_gc);
    mark_cl.flush_live_words();
  }
};

// ---------------------------------------------------------------------------
// Parallel Phase 1 Mark Task
// ---------------------------------------------------------------------------

class LeanParallelMarkTask : public WorkerTask {
  uint                                      _n_workers;
  OopStorageSetStrongParState<false, false> _strong_roots_par_state;
  TaskTerminator                            _terminator;
public:
  explicit LeanParallelMarkTask(uint n_workers)
    : WorkerTask("Lean Parallel Mark"),
      _n_workers(n_workers),
      _strong_roots_par_state(),
      _terminator(n_workers, LeanFullGC::task_queues()) {}

  void work(uint worker_id) override {
    ResourceMark rm;
    LeanParallelMarkClosure mark_cl(worker_id, _n_workers, LeanFullGC::ref_processor());
    CLDToOopClosure cld_cl(&mark_cl, ClassLoaderData::_claim_stw_fullgc_mark);
    MarkingNMethodClosure mark_code_cl(&mark_cl);

    // 1. Strong CLDs (parallel-safe via atomic CLD claim)
    ClassLoaderDataGraph::always_strong_cld_do(&cld_cl);

    // 2. Java threads and active nmethods (parallel-safe via ThreadsClaimTokenScope)
    Threads::possibly_parallel_oops_do(true, &mark_cl, &mark_code_cl);

    // 3. VM strong OopStorage roots (parallel-safe)
    _strong_roots_par_state.oops_do(&mark_cl);

    // Drain local queue and steal work until all workers terminate.
    LeanMarkTaskQueueSet* qset = LeanFullGC::task_queues();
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

// ---------------------------------------------------------------------------
// Compacter (Phase 2 records 256 KiB object-aligned chunks for parallel Phase 3)
// ---------------------------------------------------------------------------

struct LeanPhase3Chunk {
  uint      space_idx;
  HeapWord* start;
  HeapWord* end;
};

class LeanCompacter {
  static constexpr uint num_spaces = 3;
  static constexpr size_t Phase3ChunkWords = (256 * K) / HeapWordSize;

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

  CompactionSpace               _spaces[num_spaces];
  uint                          _index;
  LeanBlockOffsetTable*         _old_bot;
  size_t                        _allowed_dead_prefix_words;
  bool                          _dense_prefix_active;
  bool                          _record_chunks;
  GrowableArray<LeanPhase3Chunk>* _chunks;

  HeapWord* alloc(size_t words, HeapWord* orig_addr) {
    while (true) {
      if (words <= pointer_delta(_spaces[_index]._space->end(),
                                 _spaces[_index]._compaction_top)) {
        HeapWord* result = _spaces[_index]._compaction_top;
        _spaces[_index]._compaction_top += words;
        // Unmoved live objects in Old space already have valid BOT entries.
        if (_index == 0 && result != orig_addr) {
          _old_bot->update_for_block(result, result + words);
        }
        return result;
      }
      _index++;
      assert(_index < num_spaces, "compaction overflow");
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
    Klass* k = obj->klass();
    size_t obj_size = obj->size_given_klass(k);
    Copy::aligned_conjoint_words(addr, new_addr, obj_size);
    new_obj->set_mark(lean_prototype_mark_for_klass(k));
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
        alloc(sz, nullptr /* force BOT update for new filler */);
        p += sz;
      }
      return true;
    }
    _dense_prefix_active = false;
    return false;
  }

public:
  LeanCompacter(LeanHeap* heap,
                size_t live_words,
                bool force_full_compact,
                GrowableArray<LeanPhase3Chunk>* chunks) :
    _index(0),
    _old_bot(heap->old_bot()),
    _allowed_dead_prefix_words(0),
    _dense_prefix_active(false),
    _record_chunks(chunks != nullptr),
    _chunks(chunks) {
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

  HeapWord* first_dead(uint space_idx) const {
    return _spaces[space_idx]._first_dead;
  }

  void phase2_calculate_new_addr() {
    const intx prefetch_interval = PrefetchScanIntervalInBytes;
    for (uint i = 0; i < num_spaces; ++i) {
      ContiguousSpace* space = _spaces[i]._space;
      HeapWord* cur_addr = space->bottom();
      HeapWord* top = space->top();
      bool record_first_dead_done = false;

      HeapWord* chunk_start = cur_addr;
      HeapWord* next_chunk_boundary = cur_addr + Phase3ChunkWords;

      while (cur_addr < top) {
        if (prefetch_interval >= 0) {
          Prefetch::read(cur_addr, prefetch_interval);
        }
        if (_record_chunks && cur_addr >= next_chunk_boundary) {
          _chunks->append({i, chunk_start, cur_addr});
          chunk_start = cur_addr;
          next_chunk_boundary = cur_addr + Phase3ChunkWords;
        }

        oop obj = cast_to_oop(cur_addr);
        Klass* k = obj->klass();
        size_t obj_size = obj->size_given_klass(k);
        if (obj->is_gc_marked()) {
          HeapWord* new_addr = alloc(obj_size, cur_addr);
          if (cur_addr != new_addr) {
            FullGCForwarding::forward_to(obj, cast_to_oop(new_addr));
          } else {
            obj->set_mark(lean_prototype_mark_for_klass(k));
          }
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

      if (_record_chunks && chunk_start < top) {
        _chunks->append({i, chunk_start, top});
      }

      if (!record_first_dead_done) {
        _spaces[i]._first_dead = top;
      }
    }
  }

  void adjust_range(uint space_idx, HeapWord* start, HeapWord* end) const {
    HeapWord* cur_addr = start;
    HeapWord* const fd = _spaces[space_idx]._first_dead;
    while (cur_addr < end) {
      if (cur_addr < fd || cast_to_oop(cur_addr)->is_gc_marked()) {
        oop obj = cast_to_oop(cur_addr);
        Klass* k = obj->klass();
        if (k->is_typeArray_klass()) {
          cur_addr += obj->size_given_klass(k);
        } else {
          cur_addr += obj->oop_iterate_size(&LeanFullGC::adjust_pointer_closure);
        }
      } else {
        assert(*(HeapWord**)cur_addr > cur_addr, "forward progress");
        cur_addr = *(HeapWord**)cur_addr;
      }
    }
  }

  void phase3_adjust_pointers_serial() {
    for (uint i = 0; i < num_spaces; ++i) {
      ContiguousSpace* space = _spaces[i]._space;
      adjust_range(i, space->bottom(), space->top());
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

// ---------------------------------------------------------------------------
// Parallel Phase 3 Adjust Task
// ---------------------------------------------------------------------------

class LeanParallelAdjustTask : public WorkerTask {
  const LeanCompacter*                  _compacter;
  const GrowableArray<LeanPhase3Chunk>* _chunks;
  Atomic<size_t>                        _next_chunk;
  Atomic<bool>                          _code_cache_claimed;
  OopStorageSetStrongParState<false, false> _strong_roots_par_state;
  WeakProcessor::Task                   _weak_proc_task;

public:
  LeanParallelAdjustTask(uint n_workers,
                         const LeanCompacter* compacter,
                         const GrowableArray<LeanPhase3Chunk>* chunks)
    : WorkerTask("Lean Parallel Adjust"),
      _compacter(compacter),
      _chunks(chunks),
      _next_chunk(0),
      _code_cache_claimed(false),
      _strong_roots_par_state(),
      _weak_proc_task(n_workers) {}

  void work(uint worker_id) override {
    ResourceMark rm;

    // 1. Per-worker preserved marks
    LeanFullGC::preserved_marks_set()->get(worker_id)->adjust_during_full_gc();

    // 2. Weak roots in parallel
    {
      AlwaysTrueClosure always_alive;
      _weak_proc_task.work(worker_id, &always_alive, &LeanFullGC::adjust_pointer_closure);
    }

    // 3. CLDs in parallel
    CLDToOopClosure adjust_cld(&LeanFullGC::adjust_pointer_closure, ClassLoaderData::_claim_stw_fullgc_adjust);
    ClassLoaderDataGraph::cld_do(&adjust_cld);

    // 4. Thread stacks in parallel
    Threads::possibly_parallel_oops_do(true, &LeanFullGC::adjust_pointer_closure, nullptr);

    // 5. CodeCache nmethods (claimed once)
    if (_code_cache_claimed.compare_set(false, true)) {
      NMethodToOopClosure nmethod_cl(&LeanFullGC::adjust_pointer_closure, NMethodToOopClosure::FixRelocations);
      CodeCache::nmethods_do(&nmethod_cl);
    }

    // 6. Strong VM OopStorage roots in parallel
    _strong_roots_par_state.oops_do(&LeanFullGC::adjust_pointer_closure);

    // 7. Heap object chunks dynamically load-balanced across workers
    const size_t total = (size_t)_chunks->length();
    while (true) {
      size_t idx = _next_chunk.fetch_then_add(1u);
      if (idx >= total) {
        break;
      }
      const LeanPhase3Chunk& c = _chunks->at((int)idx);
      _compacter->adjust_range(c.space_idx, c.start, c.end);
    }
  }
};

// ---------------------------------------------------------------------------
// LeanFullGC implementation
// ---------------------------------------------------------------------------

void LeanFullGC::initialize(WorkerThreads* workers) {
  _workers = workers;
  _max_workers = (workers != nullptr) ? workers->max_workers() : 1;

  _gc_timer = new STWGCTimer();
  _gc_tracer = new SerialOldTracer();
  _ref_processor = new ReferenceProcessor(&_always_true_closure,
                                          _max_workers /* mt_processing_degree */,
                                          _max_workers /* mt_discovery_degree */);
  mark_and_push_closure.set_ref_discoverer(_ref_processor);

  if (_max_workers > 1) {
    _task_queues = new LeanMarkTaskQueueSet(_max_workers);
    _worker_queues = NEW_C_HEAP_ARRAY(LeanMarkTaskQueue*, _max_workers, mtGC);
    _worker_splitters = NEW_C_HEAP_ARRAY(PartialArraySplitter, _max_workers, mtGC);
    _worker_live_words = NEW_C_HEAP_ARRAY(size_t, _max_workers, mtGC);
    for (uint i = 0; i < _max_workers; ++i) {
      _worker_queues[i] = new LeanMarkTaskQueue();
      _task_queues->register_queue(i, _worker_queues[i]);
      ::new (&_worker_splitters[i]) PartialArraySplitter(_max_workers);
      _worker_live_words[i] = 0;
    }
  }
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

void LeanFullGC::mark_object(oop obj, Klass* k) {
  markWord mark = obj->mark();
  _live_words += obj->size_given_klass(k);
  obj->set_mark(lean_prototype_mark_for_klass(k).set_marked());
  if (obj->mark_must_be_preserved(mark)) {
    _preserved_marks_set.get(0)->push_always(obj, mark);
  }
  if (!k->is_typeArray_klass()) {
    ContinuationGCSupport::transform_stack_chunk(obj);
  }
}

template <class T> void LeanFullGC::follow_root(T* p) {
  T heap_oop = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(heap_oop)) {
    oop obj = CompressedOops::decode_not_null(heap_oop);
    if (!obj->mark().is_marked()) {
      Klass* k = obj->klass();
      mark_object(obj, k);
      if (!k->is_typeArray_klass()) {
        follow_object(obj);
      }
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
      Klass* k = obj->klass();
      mark_object(obj, k);
      if (!k->is_typeArray_klass()) {
        _marking_stack.push(obj);
      }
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

void LeanFullGC::phase1_class_unloading() {
  LeanHeap* heap = LeanHeap::heap();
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

  _gc_tracer->report_object_count_after_gc(&is_alive, nullptr);
}

void LeanFullGC::phase1_mark_serial(bool clear_all_softrefs) {
  GCTraceTime(Debug, gc, phases) tm("Phase 1: Mark live objects", _gc_timer);

  ClassLoaderDataGraph::verify_claimed_marks_cleared(ClassLoaderData::_claim_stw_fullgc_mark);
  _ref_processor->set_mt_discovery(false);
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
  phase1_class_unloading();
}

void LeanFullGC::phase1_mark_parallel(bool clear_all_softrefs) {
  GCTraceTime(Debug, gc, phases) tm("Phase 1: Mark live objects", _gc_timer);

  uint n_workers = _workers->active_workers();
  for (uint i = 0; i < n_workers; ++i) {
    _worker_live_words[i] = 0;
  }

  ClassLoaderDataGraph::verify_claimed_marks_cleared(ClassLoaderData::_claim_stw_fullgc_mark);
  _ref_processor->set_mt_discovery(true);
  _ref_processor->start_discovery(clear_all_softrefs);

  {
    NMethodMarkingScope nmethod_marking_scope;
    ThreadsClaimTokenScope threads_claim_scope;
    LeanParallelMarkTask mark_task(n_workers);
    _workers->run_task(&mark_task, n_workers);
  }

  {
    ReferenceProcessorPhaseTimes pt(_gc_timer, _ref_processor->max_num_queues());
    LeanParallelRefProcProxyTask task(n_workers);
    const ReferenceProcessorStats& stats = _ref_processor->process_discovered_references(task, _workers, pt);
    _gc_tracer->report_gc_reference_stats(stats);
  }

  CodeCache::on_gc_marking_cycle_finish();
  WeakProcessor::weak_oops_do(_workers, &is_alive, &do_nothing_cl, 1);
  phase1_class_unloading();

  _live_words = 0;
  for (uint i = 0; i < n_workers; ++i) {
    _live_words += _worker_live_words[i];
    _worker_splitters[i].reset();
  }
}

void LeanFullGC::invoke_at_safepoint(bool clear_all_softrefs, bool force_full_compact) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at a safepoint");

  LeanHeap* heap = LeanHeap::heap();
  heap->trace_heap_before_gc(_gc_tracer);

  MemRegion prev_old_used = heap->old_space()->used_region();

  const bool use_parallel = (_workers != nullptr && _workers->active_workers() > 1);
  const uint n_workers = use_parallel ? _workers->active_workers() : 1;

  _live_words = 0;
  _preserved_marks_set.init(n_workers);

  ClassUnloadingContext ctx(1, false, false);

  if (use_parallel) {
    phase1_mark_parallel(clear_all_softrefs);
  } else {
    phase1_mark_serial(clear_all_softrefs);
  }

  heap->ensure_old_capacity_for_compaction(_live_words);

  ResourceMark rm;
  GrowableArray<LeanPhase3Chunk> chunks;
  LeanCompacter compacter(heap, _live_words, force_full_compact, use_parallel ? &chunks : nullptr);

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

    if (use_parallel) {
      ThreadsClaimTokenScope threads_claim_scope;
      LeanParallelAdjustTask adjust_task(n_workers, &compacter, &chunks);
      _workers->run_task(&adjust_task, n_workers);
    } else {
      ClassLoaderDataGraph::cld_do(&adjust_cld_closure);
      Threads::oops_do(&adjust_pointer_closure, nullptr);
      NMethodToOopClosure nmethod_cl(&adjust_pointer_closure, NMethodToOopClosure::FixRelocations);
      CodeCache::nmethods_do(&nmethod_cl);
      OopStorageSet::strong_oops_do(&adjust_pointer_closure);
      WeakProcessor::oops_do(&adjust_pointer_closure);
      _preserved_marks_set.get(0)->adjust_during_full_gc();
      compacter.phase3_adjust_pointers_serial();
    }
  }

  {
    GCTraceTime(Debug, gc, phases) tm("Phase 4: Move objects", _gc_timer);
    compacter.phase4_compact();
  }

  ClassLoaderDataGraph::purge(true /* at_safepoint */);
  ClassLoaderDataGraph::clear_claimed_marks();

  _preserved_marks_set.restore(_workers);
  _preserved_marks_set.reclaim();
  _marking_stack.clear(true);
  _objarray_stack.clear(true);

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
