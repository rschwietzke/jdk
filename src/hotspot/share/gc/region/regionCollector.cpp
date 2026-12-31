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
#include "compiler/oopMap.hpp"
#include "gc/region/regionCollector.hpp"
#include "gc/region/regionHeap.inline.hpp"
#include "gc/shared/classUnloadingContext.hpp"
#include "gc/shared/collectedHeap.inline.hpp"
#include "gc/shared/continuationGCSupport.inline.hpp"
#include "gc/shared/fullGCForwarding.inline.hpp"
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
#include "memory/metaspaceUtils.hpp"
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
#include "utilities/copy.hpp"

// ============================================================================
// Phase 1: Parallel Marking
// ============================================================================

using RegionMarkQueue    = OverflowTaskQueue<ScannerTask, mtGC>;
using RegionMarkQueueSet = GenericTaskQueueSet<RegionMarkQueue, mtGC>;

class RegionMarker;

class RegionMarkClosure : public ClaimMetadataVisitingOopIterateClosure {
  RegionMarker* _marker;
public:
  RegionMarkClosure(RegionMarker* marker, int claim, ReferenceDiscoverer* ref) :
      ClaimMetadataVisitingOopIterateClosure(claim, ref),
      _marker(marker) {}

  template <typename T> inline void do_oop_work(T* p);
  void do_oop(oop* p) override;
  void do_oop(narrowOop* p) override;
};

class RegionKeepAliveClosure : public OopClosure {
  RegionMarker* _marker;
public:
  explicit RegionKeepAliveClosure(RegionMarker* marker) : _marker(marker) {}
  void do_oop(oop* p) override;
  void do_oop(narrowOop* p) override;
};

class RegionMarkStackClosure : public VoidClosure {
  RegionMarker* _marker;
public:
  explicit RegionMarkStackClosure(RegionMarker* marker) : _marker(marker) {}
  void do_void() override;
};

class RegionMarker : public CHeapObj<mtGC> {
  RegionHeap*            _heap;
  RegionManager*         _rm;
  RegionMarkBitMap*      _bitmap;
  uint                   _worker_id;
  uint                   _num_workers;
  RegionMarkQueue        _task_queue;
  PartialArraySplitter   _partial_array_splitter;
  RegionMarkClosure      _mark_closure;
  RegionMarkStackClosure _stack_closure;
  CLDToOopClosure        _cld_closure;

  // Tiny single-entry cache to coalesce atomic live-byte updates per region.
  RegionDesc*            _cached_region;
  size_t                 _cached_live_bytes;

  inline void add_live_bytes(oop obj) {
    RegionDesc* r = _rm->head_region_for(obj);
    size_t bytes = obj->size() * HeapWordSize;
    if (r == _cached_region) {
      _cached_live_bytes += bytes;
    } else {
      if (_cached_region != nullptr) {
        _cached_region->add_live_bytes(_cached_live_bytes);
      }
      _cached_region = r;
      _cached_live_bytes = bytes;
    }
  }

  inline bool mark_object(oop obj) {
    if (!_bitmap->par_mark(obj)) {
      return false;
    }
    ContinuationGCSupport::transform_stack_chunk(obj);
    add_live_bytes(obj);
    return true;
  }

  inline void process_array_chunk(objArrayOop obj, size_t start, size_t end) {
    obj->oop_iterate_elements_range(&_mark_closure,
                                    checked_cast<int>(start),
                                    checked_cast<int>(end));
  }

  void start_partial_array_processing(objArrayOop obj) {
    _mark_closure.do_klass(obj->klass());
    const int len = obj->length();
    if (len == 0) {
      return;
    }
    const size_t stride = clamp<size_t>((len + _num_workers - 1) / _num_workers,
                                        ArrayMarkingMinStride,
                                        ObjArrayMarkingStride);
    PartialArraySplitter::Claim chunk =
      _partial_array_splitter.start(&_task_queue, obj, len, stride);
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
        obj->oop_iterate(&_mark_closure);
      }
    }
  }

  inline void publish_and_drain_oop_tasks() {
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
  RegionMarker(RegionHeap* heap, uint worker_id, uint num_workers) :
      _heap(heap),
      _rm(heap->region_manager()),
      _bitmap(heap->mark_bitmap()),
      _worker_id(worker_id),
      _num_workers(num_workers),
      _task_queue(),
      _partial_array_splitter(num_workers),
      _mark_closure(this, ClassLoaderData::_claim_stw_fullgc_mark, heap->ref_processor()),
      _stack_closure(this),
      _cld_closure(&_mark_closure, ClassLoaderData::_claim_stw_fullgc_mark),
      _cached_region(nullptr),
      _cached_live_bytes(0) {}

  RegionMarkQueue* task_queue()       { return &_task_queue; }
  RegionMarkClosure* mark_closure()   { return &_mark_closure; }
  RegionMarkStackClosure* stack_closure() { return &_stack_closure; }
  CLDToOopClosure* cld_closure()      { return &_cld_closure; }

  template <typename T>
  inline void mark_and_push(T* p) {
    T raw = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(raw)) {
      oop obj = CompressedOops::decode_not_null(raw);
      if (mark_object(obj)) {
        _task_queue.push(ScannerTask(obj));
      }
    }
  }

  void process_marking_stacks() {
    do {
      publish_and_drain_oop_tasks();
    } while (!_task_queue.is_empty());
  }

  void complete_marking(RegionMarkQueueSet* queues, TaskTerminator* terminator) {
    do {
      process_marking_stacks();
      ScannerTask stolen;
      if (queues->steal(_worker_id, stolen)) {
        dispatch_task(stolen, true);
      }
    } while (!_task_queue.is_empty() || !terminator->offer_termination());
  }

  void flush_live_stats() {
    if (_cached_region != nullptr) {
      _cached_region->add_live_bytes(_cached_live_bytes);
      _cached_region = nullptr;
      _cached_live_bytes = 0;
    }
  }
};

template <typename T>
inline void RegionMarkClosure::do_oop_work(T* p) {
  _marker->mark_and_push(p);
}
void RegionMarkClosure::do_oop(oop* p)             { do_oop_work(p); }
void RegionMarkClosure::do_oop(narrowOop* p)       { do_oop_work(p); }
void RegionKeepAliveClosure::do_oop(oop* p)        { _marker->mark_and_push(p); }
void RegionKeepAliveClosure::do_oop(narrowOop* p)  { _marker->mark_and_push(p); }
void RegionMarkStackClosure::do_void()             { _marker->process_marking_stacks(); }

class RegionMarkTask : public WorkerTask {
  enum SubTask {
    CLDG_Roots = 0,
    CodeCache_Roots = 1,
    NumSubTasks = 2
  };

  RegionMarker**                    _markers;
  RegionMarkQueueSet*               _queues;
  uint                              _num_workers;
  SubTasksDone                      _subtasks;
  OopStorageSetStrongParState<false, false> _oop_storage_state;
  TaskTerminator                    _terminator;

public:
  RegionMarkTask(RegionMarker** markers, RegionMarkQueueSet* queues, uint num_workers) :
      WorkerTask("RegionGC Parallel Mark"),
      _markers(markers),
      _queues(queues),
      _num_workers(num_workers),
      _subtasks(ClassUnloading ? 1 : NumSubTasks),
      _oop_storage_state(),
      _terminator(num_workers, queues) {
    Threads::change_thread_claim_token();
  }

  void work(uint worker_id) override {
    ResourceMark rm;
    RegionMarker* marker = _markers[worker_id];
    MarkingNMethodClosure code_cl(marker->mark_closure());

    // 1. Java threads & active nmethods on stacks.
    Threads::possibly_parallel_oops_do(_num_workers > 1,
                                       marker->mark_closure(),
                                       ClassUnloading ? &code_cl : nullptr);

    // 2. VM strong OopStorages (parallel).
    _oop_storage_state.oops_do(marker->mark_closure());

    // 3. ClassLoaderDataGraph roots.
    if (_subtasks.try_claim_task(CLDG_Roots)) {
      ClassLoaderDataGraph::roots_cld_do(marker->cld_closure(),
                                         ClassUnloading ? nullptr : marker->cld_closure());
    }

    // 4. All nmethods if class unloading is disabled.
    if (!ClassUnloading && _subtasks.try_claim_task(CodeCache_Roots)) {
      CodeCache::nmethods_do(&code_cl);
    }
    _subtasks.all_tasks_claimed();

    // 5. Drain marking stacks with work stealing.
    marker->complete_marking(_queues, &_terminator);
  }
};

class RegionRefProcProxyTask : public RefProcProxyTask {
  RegionHeap*    _heap;
  RegionMarker** _markers;

  class RegionDiscoveredFieldClosure : public EnqueueDiscoveredFieldClosure {
  public:
    void enqueue(HeapWord* discovered_field_addr, oop value) override {
      RawAccess<>::oop_store(discovered_field_addr, value);
    }
  };

public:
  RegionRefProcProxyTask(RegionHeap* heap, RegionMarker** markers, uint max_workers) :
      RefProcProxyTask("RegionGC RefProc", max_workers),
      _heap(heap),
      _markers(markers) {}

  void work(uint worker_id) override {
    uint idx = (_tm == RefProcThreadModel::Single) ? 0 : worker_id;
    RegionIsAliveClosure is_alive(_heap->mark_bitmap());
    RegionKeepAliveClosure keep_alive(_markers[idx]);
    RegionDiscoveredFieldClosure enqueue;
    _rp_task->rp_work(worker_id, &is_alive, &keep_alive, &enqueue, _markers[idx]->stack_closure());
  }
};

// ============================================================================
// Phase 3: Parallel Disjoint Evacuation (Copy + Forward)
// ============================================================================

class RegionEvacuateTask : public WorkerTask {
  RegionHeap*                             _heap;
  RegionManager*                          _rm;
  RegionMarkBitMap*                       _bitmap;
  RegionBlockOffsetTable*                 _bot;
  GrowableArrayCHeap<RegionDesc*, mtGC>*  _cset;
  GrowableArrayCHeap<RegionDesc*, mtGC>*  _targets;
  Mutex*                                  _target_lock;
  Atomic<int>                             _next_cset;
  Atomic<size_t>                          _total_evacuated;

  RegionDesc* allocate_target_region(bool is_small) {
    MutexLocker ml(_target_lock, Mutex::_no_safepoint_check_flag);
    RegionDesc* t = is_small ? _rm->allocate_small_region(RegionDesc::Old)
                             : _rm->allocate_medium_region(RegionDesc::Old);
    guarantee(t != nullptr, "RegionGC: failed to allocate evacuation target region (is_small=%d)", is_small);
    t->set_evac_target(true);
    _targets->append(t);
    return t;
  }

public:
  RegionEvacuateTask(RegionHeap* heap,
                     GrowableArrayCHeap<RegionDesc*, mtGC>* cset,
                     GrowableArrayCHeap<RegionDesc*, mtGC>* targets,
                     Mutex* target_lock) :
      WorkerTask("RegionGC Parallel Evacuate"),
      _heap(heap),
      _rm(heap->region_manager()),
      _bitmap(heap->mark_bitmap()),
      _bot(heap->bot()),
      _cset(cset),
      _targets(targets),
      _target_lock(target_lock),
      _next_cset(0),
      _total_evacuated(0) {}

  size_t total_evacuated_bytes() const { return _total_evacuated.load_relaxed(); }

  void work(uint worker_id) override {
    RegionDesc* cur_small = nullptr;
    RegionDesc* cur_medium = nullptr;
    size_t worker_bytes = 0;

    int len = _cset->length();
    while (true) {
      int idx = _next_cset.fetch_then_add(1);
      if (idx >= len) {
        break;
      }

      RegionDesc* src = _cset->at(idx);
      bool is_small = src->is_small();
      RegionDesc*& target = is_small ? cur_small : cur_medium;

      HeapWord* cur = src->bottom();
      HeapWord* limit = src->top();
      while (cur < limit) {
        HeapWord* live = _bitmap->get_next_marked_addr(cur, limit);
        if (live >= limit) {
          break;
        }
        oop src_obj = cast_to_oop(live);
        size_t words = src_obj->size();

        HeapWord* dst = (target != nullptr) ? target->allocate_stw(words) : nullptr;
        if (dst == nullptr) {
          target = allocate_target_region(is_small);
          dst = target->allocate_stw(words);
          guarantee(dst != nullptr, "Fresh target region must hold words=%zu", words);
        }

        // Copy intact object (including original markWord / hash / lock bits) to disjoint target.
        Copy::aligned_disjoint_words(live, dst, words);
        // Record forwarding pointer in source object header for Phase 4 fixup.
        FullGCForwarding::forward_to(src_obj, cast_to_oop(dst));
        // Maintain BOT on the new Old target region.
        if (RegionGCGenerational) {
          _bot->update_for_block(dst, dst + words);
        }

        size_t bytes = words * HeapWordSize;
        target->add_live_bytes(bytes);
        worker_bytes += bytes;

        cur = live + words;
      }
    }

    _total_evacuated.add_then_fetch(worker_bytes);
  }
};

// ============================================================================
// Phase 4: Parallel Pointer Fixup
// ============================================================================

class RegionAdjustClosure : public BasicOopIterateClosure {
  RegionManager* _rm;

  template <typename T>
  inline void adjust_pointer(T* p) {
    T raw = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(raw)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(raw);
    RegionDesc* r = _rm->head_region_for(obj);
    if (!r->is_compacting()) {
      return;
    }
    if (FullGCForwarding::is_forwarded(obj)) {
      oop forwardee = FullGCForwarding::forwardee(obj);
      RawAccess<IS_NOT_NULL>::oop_store(p, forwardee);
    }
  }

public:
  explicit RegionAdjustClosure(RegionManager* rm) : _rm(rm) {}

  template <typename T> void do_oop_work(T* p) { adjust_pointer(p); }
  void do_oop(oop* p) override       { adjust_pointer(p); }
  void do_oop(narrowOop* p) override { adjust_pointer(p); }

  ReferenceIterationMode reference_iteration_mode() override { return DO_FIELDS; }
};

class RegionAdjustTask : public WorkerTask {
  enum SubTask {
    CLDG_Adjust = 0,
    CodeCache_Adjust = 1,
    NumSubTasks = 2
  };

  RegionHeap*                            _heap;
  RegionManager*                         _rm;
  RegionMarkBitMap*                      _bitmap;
  GrowableArrayCHeap<RegionDesc*, mtGC>* _kept;
  GrowableArrayCHeap<RegionDesc*, mtGC>* _large;
  GrowableArrayCHeap<RegionDesc*, mtGC>* _targets;
  uint                                   _num_workers;
  SubTasksDone                           _subtasks;
  OopStorageSetStrongParState<false, false> _oop_storage_state;
  WeakProcessor::Task                    _weak_proc_task;
  Atomic<int>                            _next_kept;
  Atomic<int>                            _next_large;
  Atomic<int>                            _next_target;

public:
  RegionAdjustTask(RegionHeap* heap,
                   GrowableArrayCHeap<RegionDesc*, mtGC>* kept,
                   GrowableArrayCHeap<RegionDesc*, mtGC>* large,
                   GrowableArrayCHeap<RegionDesc*, mtGC>* targets,
                   uint num_workers) :
      WorkerTask("RegionGC Parallel Adjust"),
      _heap(heap),
      _rm(heap->region_manager()),
      _bitmap(heap->mark_bitmap()),
      _kept(kept),
      _large(large),
      _targets(targets),
      _num_workers(num_workers),
      _subtasks(NumSubTasks),
      _oop_storage_state(),
      _weak_proc_task(num_workers),
      _next_kept(0),
      _next_large(0),
      _next_target(0) {
    Threads::change_thread_claim_token();
  }

  void work(uint worker_id) override {
    ResourceMark rm;
    RegionAdjustClosure adjust(_rm);

    // 1. Weak OopStorages (StringTable, JNI weak, etc.)
    {
      AlwaysTrueClosure always_alive;
      _weak_proc_task.work(worker_id, &always_alive, &adjust);
    }

    // 2. Thread roots.
    Threads::possibly_parallel_oops_do(_num_workers > 1, &adjust, nullptr);

    // 3. Strong OopStorages.
    _oop_storage_state.oops_do(&adjust);

    // 4. CLDG roots.
    if (_subtasks.try_claim_task(CLDG_Adjust)) {
      CLDToOopClosure cld_cl(&adjust, ClassLoaderData::_claim_stw_fullgc_adjust);
      ClassLoaderDataGraph::cld_do(&cld_cl);
    }

    // 5. All nmethods with relocation fixups.
    if (_subtasks.try_claim_task(CodeCache_Adjust)) {
      NMethodToOopClosure code_cl(&adjust, NMethodToOopClosure::FixRelocations);
      CodeCache::nmethods_do(&code_cl);
    }
    _subtasks.all_tasks_claimed();

    // 6. Kept Small/Medium regions (iterate ONLY marked live objects via bitmap).
    int kept_len = _kept->length();
    while (true) {
      int idx = _next_kept.fetch_then_add(1);
      if (idx >= kept_len) {
        break;
      }
      RegionDesc* r = _kept->at(idx);
      HeapWord* cur = r->bottom();
      HeapWord* limit = r->top();
      while (cur < limit) {
        HeapWord* live = _bitmap->get_next_marked_addr(cur, limit);
        if (live >= limit) {
          break;
        }
        oop obj = cast_to_oop(live);
        size_t words = obj->oop_iterate_size(&adjust);
        cur = live + words;
      }
    }

    // 7. Live Large regions (1 object at bottom(); primitive arrays return immediately).
    int large_len = _large->length();
    while (true) {
      int idx = _next_large.fetch_then_add(1);
      if (idx >= large_len) {
        break;
      }
      RegionDesc* r = _large->at(idx);
      oop obj = cast_to_oop(r->bottom());
      obj->oop_iterate(&adjust);
    }

    // 8. Newly evacuated target regions (100% live, densely packed linear walk).
    int target_len = _targets->length();
    while (true) {
      int idx = _next_target.fetch_then_add(1);
      if (idx >= target_len) {
        break;
      }
      RegionDesc* r = _targets->at(idx);
      HeapWord* cur = r->bottom();
      HeapWord* limit = r->top();
      while (cur < limit) {
        oop obj = cast_to_oop(cur);
        size_t words = obj->oop_iterate_size(&adjust);
        cur += words;
      }
    }
  }
};

// ============================================================================
// RegionCollector Orchestration
// ============================================================================

RegionCollector::RegionCollector(RegionHeap* heap) :
    _heap(heap),
    _kept_regions(),
    _large_regions(),
    _cset_regions(),
    _target_regions(),
    _freed_small(0),
    _freed_medium(0),
    _freed_large(0),
    _evacuated_bytes(0) {
}

static int compare_candidates(RegionDesc** a, RegionDesc** b) {
  // Primary: lowest live ratio first (reclaim most garbage per copied byte).
  double ra = (double)(*a)->live_bytes() / (double)(*a)->byte_size();
  double rb = (double)(*b)->live_bytes() / (double)(*b)->byte_size();
  if (ra < rb) return -1;
  if (ra > rb) return 1;
  // Tie-break: highest region index first (compact tail toward low addresses).
  if ((*a)->index() > (*b)->index()) return -1;
  if ((*a)->index() < (*b)->index()) return 1;
  return 0;
}

void RegionCollector::phase1_mark(bool clear_all_soft_refs, uint num_workers) {
  GCTraceTime(Debug, gc, phases) tm("Phase 1: Mark", _heap->gc_timer());

  ClassLoaderDataGraph::clear_claimed_marks();

  ReferenceProcessor* rp = _heap->ref_processor();
  rp->start_discovery(clear_all_soft_refs);

  RegionMarkQueueSet queues(num_workers);
  RegionMarker** markers = NEW_C_HEAP_ARRAY(RegionMarker*, num_workers, mtGC);
  for (uint i = 0; i < num_workers; i++) {
    markers[i] = new RegionMarker(_heap, i, num_workers);
    queues.register_queue(i, markers[i]->task_queue());
  }

  {
    NMethodMarkingScope nmethod_marking_scope;
    RegionMarkTask mark_task(markers, &queues, num_workers);
    _heap->workers()->run_task(&mark_task, num_workers);
  }

  // Reference processing (parallel across STW workers).
  {
    GCTraceTime(Debug, gc, phases) tm_rp("Phase 1: Reference Processing", _heap->gc_timer());
    ReferenceProcessorPhaseTimes pt(_heap->gc_timer(), rp->max_num_queues());
    RegionRefProcProxyTask rp_task(_heap, markers, rp->max_num_queues());
    const ReferenceProcessorStats& stats = rp->process_discovered_references(rp_task, _heap->workers(), pt);
    _heap->gc_tracer()->report_gc_reference_stats(stats);
    pt.print_all_references();
  }

  for (uint i = 0; i < num_workers; i++) {
    markers[i]->flush_live_stats();
    delete markers[i];
  }
  FREE_C_HEAP_ARRAY(markers);

  CodeCache::on_gc_marking_cycle_finish();

  // Weak root cleanup (StringTable, JNIWeak, ResolvedMethodTable, etc.).
  {
    GCTraceTime(Debug, gc, phases) tm_wp("Phase 1: Weak Processing", _heap->gc_timer());
    WeakProcessor::weak_oops_do(_heap->workers(), _heap->is_alive_closure(), &do_nothing_cl, 1);
  }

  // Class & code unloading.
  if (ClassUnloading) {
    GCTraceTime(Debug, gc, phases) tm_cu("Phase 1: Class Unloading", _heap->gc_timer());
    ClassUnloadingContext ctx(num_workers,
                              false /* unregister_nmethods_during_purge */,
                              false /* lock_nmethod_free_separately */);
    bool unloading_occurred = false;
    {
      CodeCache::UnlinkingScope scope(_heap->is_alive_closure());
      unloading_occurred = SystemDictionary::do_unloading(_heap->gc_timer());
      CodeCache::do_unloading(unloading_occurred);
    }
    ctx.purge_nmethods();
    ScavengableNMethods::prune_unlinked_nmethods();
    ctx.free_nmethods();
    Klass::clean_weak_klass_links(unloading_occurred);
    ClassLoaderDataGraph::purge(true /* at_safepoint */);
  }
}

void RegionCollector::phase2_sweep_and_select_cset(bool clear_all_soft_refs, uint num_workers) {
  GCTraceTime(Debug, gc, phases) tm("Phase 2: Sweep & Select Compaction Set", _heap->gc_timer());

  RegionManager* rm = _heap->region_manager();
  RegionMarkBitMap* bitmap = _heap->mark_bitmap();

  // Snapshot active head regions before freeing so iteration is completely safe.
  GrowableArrayCHeap<RegionDesc*, mtGC> active_regions;
  auto collect_active = [&](RegionDesc* r) {
    active_regions.append(r);
  };
  rm->active_regions_do(collect_active);

  GrowableArrayCHeap<RegionDesc*, mtGC> dead_regions;
  GrowableArrayCHeap<RegionDesc*, mtGC> small_candidates;
  GrowableArrayCHeap<RegionDesc*, mtGC> medium_candidates;
  uint32_t tail_cutoff = (rm->committed_granules() * 3) / 4;

  // Step 1: Zero-copy immediate reclamation of completely dead regions (Small/Medium/Large).
  for (int i = 0; i < active_regions.length(); i++) {
    RegionDesc* r = active_regions.at(i);
    size_t live = r->live_bytes();

    if (live == 0) {
      if (r->is_small())       _freed_small++;
      else if (r->is_medium()) _freed_medium++;
      else if (r->is_large())  _freed_large++;
      dead_regions.append(r);
      continue;
    }

    if (r->is_large()) {
      r->set_generation(RegionDesc::Old);
      _large_regions.append(r);
      continue;
    }

    if (r->is_pinned()) {
      _kept_regions.append(r);
      continue;
    }

    size_t region_bytes = r->byte_size();
    uint live_pct = (uint)((live * 100) / region_bytes);
    bool in_tail = RegionGCCompactTailRegions && (r->index() >= tail_cutoff) && (live_pct < 95);
    bool sparse  = clear_all_soft_refs || (live_pct < _heap->effective_compact_threshold_percent()) || in_tail;

    if (sparse) {
      if (r->is_small()) {
        small_candidates.append(r);
      } else {
        medium_candidates.append(r);
      }
    } else {
      _kept_regions.append(r);
    }
  }

  if (!dead_regions.is_empty()) {
    const bool force_full_disclaim = GCCause::is_user_requested_gc(_heap->gc_cause()) ||
                                     _heap->gc_cause() == GCCause::_wb_full_gc ||
                                     _heap->is_under_os_memory_pressure();
    uint32_t keep_warm = force_full_disclaim ? 0 : _heap->warm_full_gc_granules_budget();
    rm->free_regions_batched(dead_regions.adr_at(0), dead_regions.length(), keep_warm);
  }

  // Step 2: Select CSet bounded by RegionGCMaxCompactPercent and available free granules.
  small_candidates.sort(compare_candidates);
  medium_candidates.sort(compare_candidates);

  uint32_t avail_granules = rm->available_granules();
  auto select_class = [&](GrowableArrayCHeap<RegionDesc*, mtGC>& cands, uint32_t region_granules) {
    int count = cands.length();
    if (count == 0) {
      return;
    }

    int max_select = clear_all_soft_refs
                     ? count
                     : MAX2(1, (int)((size_t)count * RegionGCMaxCompactPercent / 100));

    // Only compact if we can actually save at least 1 region, OR relocate a tail region
    // to a meaningfully lower address when clearing soft refs / tail-compacting.
    size_t region_bytes = (size_t)region_granules * rm->granule_bytes();
    size_t total_cand_live = 0;
    bool has_tail = false;
    for (int i = 0; i < max_select; i++) {
      total_cand_live += cands.at(i)->live_bytes();
      if (RegionGCCompactTailRegions && cands.at(i)->index() >= tail_cutoff) {
        has_tail = true;
      }
    }
    uint32_t min_target_regions = (uint32_t)((total_cand_live + region_bytes - 1) / region_bytes);
    if (!clear_all_soft_refs && min_target_regions >= (uint32_t)max_select && !has_tail) {
      for (int i = 0; i < count; i++) {
        _kept_regions.append(cands.at(i));
      }
      return;
    }

    // Reserve enough destination granules for worst-case per-worker target slack.
    size_t accum_live_bytes = 0;
    uint32_t worker_slack_granules = MIN2<uint32_t>(num_workers, (uint32_t)max_select) * region_granules;

    for (int i = 0; i < count; i++) {
      RegionDesc* r = cands.at(i);
      if (i < max_select) {
        size_t next_live = accum_live_bytes + r->live_bytes();
        uint32_t needed_regions = (uint32_t)((next_live + region_bytes - 1) / region_bytes) + 1;
        uint32_t needed_granules = needed_regions * region_granules + worker_slack_granules;
        if (needed_granules <= avail_granules) {
          r->set_compacting(true);
          _cset_regions.append(r);
          accum_live_bytes = next_live;
          continue;
        }
      }
      _kept_regions.append(r);
    }

    if (accum_live_bytes > 0) {
      uint32_t used_granules = (uint32_t)((accum_live_bytes + region_bytes - 1) / region_bytes) * region_granules
                               + worker_slack_granules;
      avail_granules = (avail_granules > used_granules) ? (avail_granules - used_granules) : 0;
    }
  };

  select_class(small_candidates, rm->small_granules());
  select_class(medium_candidates, rm->medium_granules());

  // Step 3: Fill dead gaps in kept Small/Medium regions (100% heap parsability,
  // safe across ClassLoaderDataGraph::purge), promote to Old, rebuild BOT, and
  // disclaim newly-freed tail pages.
  RegionBlockOffsetTable* bot = _heap->bot();
  for (int i = 0; i < _kept_regions.length(); i++) {
    RegionDesc* r = _kept_regions.at(i);
    r->set_generation(RegionDesc::Old);
    HeapWord* prev_end = r->bottom();
    HeapWord* limit = r->top();

    while (prev_end < limit) {
      HeapWord* live = bitmap->get_next_marked_addr(prev_end, limit);
      if (live >= limit) {
        break;
      }
      if (live > prev_end) {
        CollectedHeap::fill_with_objects(prev_end, pointer_delta(live, prev_end));
      }
      oop obj = cast_to_oop(live);
      prev_end = live + obj->size();
    }

    // Shrink top to end of last live object and disclaim any freed trailing OS pages!
    if (prev_end < limit) {
      r->set_top(prev_end);
      rm->disclaim_tail_pages(r);
    }

    if (RegionGCGenerational) {
      bot->rebuild_for_region(r);
    }
  }
}

void RegionCollector::phase3_evacuate(uint num_workers) {
  GCTraceTime(Debug, gc, phases) tm("Phase 3: Selective Evacuation", _heap->gc_timer());

  Mutex target_lock(Mutex::nosafepoint, "RegionGC_EvacTarget_lock");
  uint evac_workers = MIN2<uint>(num_workers, (uint)_cset_regions.length());
  RegionEvacuateTask evac_task(_heap, &_cset_regions, &_target_regions, &target_lock);
  _heap->workers()->run_task(&evac_task, evac_workers);
  _evacuated_bytes = evac_task.total_evacuated_bytes();
}

void RegionCollector::phase4_adjust_pointers(uint num_workers) {
  GCTraceTime(Debug, gc, phases) tm("Phase 4: Adjust Pointers", _heap->gc_timer());

  RegionAdjustTask adjust_task(_heap, &_kept_regions, &_large_regions, &_target_regions, num_workers);
  _heap->workers()->run_task(&adjust_task, num_workers);
}

void RegionCollector::phase5_reclaim_and_disclaim() {
  GCTraceTime(Debug, gc, phases) tm("Phase 5: Reclaim & Disclaim", _heap->gc_timer());

  RegionManager* rm = _heap->region_manager();
  RegionCardTable* ct = _heap->card_table();

  // Free evacuated CSet regions (coalesced).
  for (int i = 0; i < _cset_regions.length(); i++) {
    _cset_regions.at(i)->set_compacting(false);
  }
  const bool force_full_disclaim = GCCause::is_user_requested_gc(_heap->gc_cause()) ||
                                   _heap->gc_cause() == GCCause::_wb_full_gc ||
                                   _heap->is_under_os_memory_pressure();
  if (!_cset_regions.is_empty()) {
    uint32_t keep_warm = force_full_disclaim ? 0 : _heap->warm_full_gc_granules_budget();
    rm->free_regions_batched(_cset_regions.adr_at(0), _cset_regions.length(), keep_warm);
  }
  if (force_full_disclaim) {
    rm->disclaim_all_warm_granules();
  }

  // Finalize target regions and disclaim any unused trailing OS pages.
  for (int i = 0; i < _target_regions.length(); i++) {
    RegionDesc* r = _target_regions.at(i);
    r->set_evac_target(false);
    r->set_generation(RegionDesc::Old);
    rm->disclaim_tail_pages(r);
  }

  // After Full GC all surviving regions are Old (zero Young regions exist),
  // so clear all Old cards cleanly and prune ScavengableNMethods.
  if (RegionGCGenerational) {
    auto clear_old_cards = [&](RegionDesc* r) {
      assert(r->is_old(), "All regions surviving Full GC must be Old");
      ct->clear_region(r->bottom(), r->end());
    };
    rm->active_regions_do(clear_old_cards);
    ScavengableNMethods::prune_nmethods_not_into_young();
  }

  // Shrink high-water committed tail (uncommits heap, card table, BOT, and bitmap tail).
  rm->shrink_committed_tail();

  // Drop the entire mark bitmap's physical RSS back to 0 between cycles!
  _heap->mark_bitmap()->disclaim_after_gc();
}

void RegionCollector::collect(bool clear_all_soft_refs) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");

  IsSTWGCActiveMark gc_active_mark;
  SvcGCMarker sgcm(SvcGCMarker::FULL);
  GCIdMark gc_id_mark;
  GCTraceCPUTime tcpu(_heap->gc_tracer());
  GCTraceTime(Info, gc) tm("Pause Full", nullptr, _heap->gc_cause(), true);
  TraceMemoryManagerStats tmms(_heap->gc_memory_manager(), _heap->gc_cause(), "end of RegionGC");

  _heap->increment_total_collections(true);

  size_t used_before = _heap->used();
  size_t cap_before  = _heap->capacity();
  const MetaspaceCombinedStats pre_metaspace = MetaspaceUtils::get_combined_statistics();

  const bool should_verify = _heap->total_collections() >= VerifyGCStartAt;
  if (should_verify && VerifyBeforeGC) {
    _heap->prepare_for_verify();
    Universe::verify("Before GC");
  }

  // Retire TLABs, detach active mutator regions, and drop Minor GC reusable Old lists.
  _heap->ensure_parsability(true);
  _heap->clear_active_alloc_regions();
  _heap->clear_reusable_old_regions();

  COMPILER2_PRESENT(DerivedPointerTable::clear());
  CodeCache::on_gc_marking_cycle_start();

  STWGCTimer* timer = _heap->gc_timer();
  timer->register_gc_start();
  _heap->gc_tracer()->report_gc_start(_heap->gc_cause(), timer->gc_start());

  // Prepare on-demand mark bitmap (guaranteed zeroed).
  _heap->mark_bitmap()->prepare_for_mark(_heap->region_manager()->committed_bytes());

  // Reset per-region live counters and compaction flags.
  auto reset_region = [&](RegionDesc* r) {
    r->reset_live_bytes();
    r->set_compacting(false);
    r->set_evac_target(false);
    r->set_in_young_cset(false);
  };
  _heap->region_manager()->active_regions_do(reset_region);

  uint num_workers = _heap->workers()->active_workers();
  if (num_workers == 0) {
    num_workers = 1;
  }

  // Phase 1: Parallel Mark + RefProc + WeakProc + Class Unloading.
  phase1_mark(clear_all_soft_refs, num_workers);

  // Stop recording derived pointers before Phase 4 re-scans thread stacks.
  COMPILER2_PRESENT(DerivedPointerTable::set_active(false));

  // Phase 2: Immediate zero-copy sweep of dead regions + CSet selection + gap-fill.
  phase2_sweep_and_select_cset(clear_all_soft_refs, num_workers);

  // Phases 3 & 4: Only run if fragmented regions were selected for compaction.
  if (!_cset_regions.is_empty()) {
    phase3_evacuate(num_workers);
    phase4_adjust_pointers(num_workers);
  } else {
    log_debug(gc, phases)("No regions selected for compaction; skipping evacuate & adjust.");
  }

  // Phase 5: Reclaim CSet, clear Old cards, shrink committed tail, disclaim mark bitmap.
  phase5_reclaim_and_disclaim();

  COMPILER2_PRESENT(DerivedPointerTable::update_pointers());
  CodeCache::arm_all_nmethods();

  ClassLoaderDataGraph::clear_claimed_marks();

  // Compute exact post-GC live bytes across all surviving regions.
  size_t live_after = 0;
  auto sum_live = [&](RegionDesc* r) {
    live_after += r->live_bytes();
  };
  _heap->region_manager()->active_regions_do(sum_live);

  _heap->update_after_full_gc(live_after);
  MetaspaceGC::compute_new_size();
  MetaspaceUtils::print_metaspace_change(pre_metaspace);
  _heap->resize_all_tlabs();
  MemoryService::track_memory_usage();

  timer->register_gc_end();
  _heap->gc_tracer()->report_gc_end(timer->gc_end(), timer->time_partitions());

  size_t cap_after = _heap->capacity();
  log_info(gc)("Heap %zuM->%zuM(%zuM) (was %zuM cap) [freed S:%u M:%u L:%u, compacted:%d->%d (%zuK)]",
               used_before / M,
               live_after / M,
               cap_after / M,
               cap_before / M,
               _freed_small,
               _freed_medium,
               _freed_large,
               _cset_regions.length(),
               _target_regions.length(),
               _evacuated_bytes / K);

  if (should_verify && VerifyAfterGC) {
    Universe::verify("After GC");
  }
}
