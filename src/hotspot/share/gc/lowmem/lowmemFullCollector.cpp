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
#include "gc/lowmem/lowmemFullCollector.hpp"
#include "gc/lowmem/lowmemHeap.inline.hpp"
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
#include "gc/shared/preservedMarks.inline.hpp"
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
#include "runtime/os.hpp"
#include "runtime/prefetch.inline.hpp"
#include "runtime/threads.hpp"
#include "services/memoryService.hpp"
#include "utilities/copy.hpp"

// ============================================================================
// Phase 1: Parallel Marking with 8-slot deferred-header prefetch ring,
// in-place typeArray marking, and live-byte coalescing cache
// ============================================================================

using LowmemMarkQueue    = OverflowTaskQueue<ScannerTask, mtGC>;
using LowmemMarkQueueSet = GenericTaskQueueSet<LowmemMarkQueue, mtGC>;

class LowmemMarker;

class LowmemMarkClosure : public ClaimMetadataVisitingOopIterateClosure {
  LowmemMarker* _marker;
public:
  LowmemMarkClosure(LowmemMarker* marker, int claim, ReferenceDiscoverer* ref) :
      ClaimMetadataVisitingOopIterateClosure(claim, ref),
      _marker(marker) {}

  template <typename T> inline void do_oop_work(T* p);
  void do_oop(oop* p) override;
  void do_oop(narrowOop* p) override;
};

class LowmemKeepAliveClosure : public OopClosure {
  LowmemMarker* _marker;
public:
  explicit LowmemKeepAliveClosure(LowmemMarker* marker) : _marker(marker) {}
  void do_oop(oop* p) override;
  void do_oop(narrowOop* p) override;
};

class LowmemMarker : public CHeapObj<mtGC> {
  static constexpr uint RingSize = 8;
  static constexpr uint RingMask = RingSize - 1;

  LowmemHeap*          _heap;
  LowmemRegionManager* _rm;
  LowmemMarkBitMap*    _bitmap;
  uint                 _worker_id;
  uint                 _num_workers;
  LowmemMarkQueue      _task_queue;
  PartialArraySplitter _partial_array_splitter;
  LowmemMarkClosure    _mark_closure;
  CLDToOopClosure      _cld_closure;

  // 8-slot deferred-header prefetch ring (from TinyGC).
  oop  _prefetch_ring[RingSize];
  uint _ring_head;
  uint _ring_tail;

  // Single-entry live-byte coalescing cache (from RegionGC).
  LowmemRegionDesc* _cached_region;
  size_t            _cached_live_bytes;

  inline void add_live_bytes(oop obj, size_t word_size) {
    LowmemRegionDesc* r = _rm->head_region_for(obj);
    size_t bytes = word_size * HeapWordSize;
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

  inline void process_marked_oop(oop obj) {
    Klass* k = obj->klass();
    size_t word_sz = obj->size_given_klass(k);
    add_live_bytes(obj, word_sz);

    // In-place typeArray fast path (from LeanGC): primitive arrays have no
    // oops and bootstrap klasses are immortal, so never push onto task queue.
    if (k->is_typeArray_klass()) {
      return;
    }
    if (!k->is_array_klass()) {
      ContinuationGCSupport::transform_stack_chunk(obj, k);
    }
    _task_queue.push(ScannerTask(obj));
  }

  inline void flush_prefetch_ring() {
    while (_ring_tail != _ring_head) {
      oop obj = _prefetch_ring[_ring_tail & RingMask];
      _ring_tail++;
      process_marked_oop(obj);
    }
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

public:
  LowmemMarker(LowmemHeap* heap, uint worker_id, uint num_workers) :
      _heap(heap),
      _rm(heap->region_manager()),
      _bitmap(heap->mark_bitmap()),
      _worker_id(worker_id),
      _num_workers(num_workers),
      _task_queue(),
      _partial_array_splitter(num_workers),
      _mark_closure(this, ClassLoaderData::_claim_strong, heap->ref_processor()),
      _cld_closure(&_mark_closure, ClassLoaderData::_claim_strong),
      _ring_head(0),
      _ring_tail(0),
      _cached_region(nullptr),
      _cached_live_bytes(0) {}

  LowmemMarkQueue*   task_queue()   { return &_task_queue; }
  LowmemMarkClosure* mark_closure() { return &_mark_closure; }
  CLDToOopClosure*   cld_closure()  { return &_cld_closure; }

  inline void mark_and_push(oop obj) {
    if (!_bitmap->par_mark(obj)) {
      return;
    }
    // Deferred header load: prefetch object header into L1 and enqueue into ring.
    Prefetch::read(cast_from_oop<void*>(obj), 0);
    _prefetch_ring[_ring_head & RingMask] = obj;
    _ring_head++;
    if (_ring_head - _ring_tail == RingSize) {
      oop ready = _prefetch_ring[_ring_tail & RingMask];
      _ring_tail++;
      process_marked_oop(ready);
    }
  }

  void drain_local() {
    ScannerTask task;
    for (;;) {
      if (_task_queue.pop_overflow(task) || _task_queue.pop_local(task)) {
        dispatch_task(task, false);
      } else if (_ring_tail != _ring_head) {
        // Only drain the prefetch ring when the local task queue runs dry
        // so the 8-slot pipeline keeps hiding DRAM latency on pointer-heavy graphs.
        flush_prefetch_ring();
      } else {
        break;
      }
    }
  }

  void complete_marking(LowmemMarkQueueSet* queues, TaskTerminator* terminator) {
    for (;;) {
      drain_local();
      if (_num_workers <= 1 || terminator == nullptr) {
        break;
      }
      ScannerTask stolen;
      if (queues->steal(_worker_id, stolen)) {
        dispatch_task(stolen, true);
        continue;
      }
      if (terminator->offer_termination()) {
        break;
      }
    }
  }

  void flush_live_stats() {
    flush_prefetch_ring();
    if (_cached_region != nullptr) {
      _cached_region->add_live_bytes(_cached_live_bytes);
      _cached_region = nullptr;
      _cached_live_bytes = 0;
    }
  }
};

template <typename T>
inline void LowmemMarkClosure::do_oop_work(T* p) {
  T raw = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(raw)) {
    _marker->mark_and_push(CompressedOops::decode_not_null(raw));
  }
}

void LowmemMarkClosure::do_oop(oop* p)       { do_oop_work(p); }
void LowmemMarkClosure::do_oop(narrowOop* p) { do_oop_work(p); }

void LowmemKeepAliveClosure::do_oop(oop* p) {
  oop obj = RawAccess<>::oop_load(p);
  if (obj != nullptr) {
    _marker->mark_and_push(obj);
  }
}

void LowmemKeepAliveClosure::do_oop(narrowOop* p) {
  narrowOop raw = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(raw)) {
    _marker->mark_and_push(CompressedOops::decode_not_null(raw));
  }
}

class LowmemMarkTask : public WorkerTask {
  LowmemMarker**                            _markers;
  LowmemMarkQueueSet*                       _queues;
  uint                                      _num_workers;
  OopStorageSetStrongParState<false, false> _strong_oop_storage_par_state;
  Atomic<bool>                              _nmethods_claimed;
  TaskTerminator                            _terminator;

public:
  LowmemMarkTask(LowmemMarker** markers, LowmemMarkQueueSet* queues, uint num_workers) :
      WorkerTask("LowmemGC Mark"),
      _markers(markers),
      _queues(queues),
      _num_workers(num_workers),
      _strong_oop_storage_par_state(),
      _nmethods_claimed(false),
      _terminator(num_workers, queues) {}

  void work(uint worker_id) override {
    LowmemMarker* marker = _markers[worker_id];
    LowmemMarkClosure* mark_cl = marker->mark_closure();
    CLDToOopClosure* cld_cl = marker->cld_closure();

    if (ClassUnloading) {
      MarkingNMethodClosure nmethod_cl(mark_cl);
      Threads::possibly_parallel_oops_do(true, mark_cl, &nmethod_cl);
      ClassLoaderDataGraph::always_strong_cld_do(cld_cl);
    } else {
      Threads::possibly_parallel_oops_do(true, mark_cl, nullptr);
      ClassLoaderDataGraph::cld_do(cld_cl);
      if (!_nmethods_claimed.load_relaxed() &&
          _nmethods_claimed.compare_set(false, true, memory_order_relaxed)) {
        NMethodToOopClosure nm_cl(mark_cl, NMethodToOopClosure::FixRelocations);
        CodeCache::nmethods_do(&nm_cl);
      }
    }

    _strong_oop_storage_par_state.oops_do(mark_cl);
    marker->complete_marking(_queues, &_terminator);
  }
};

// Parallel work-stealing ReferenceProcessor proxy task (fixes RegionGC's lack
// of work-stealing during Full GC RefProc!).
class LowmemRefProcProxyTask : public RefProcProxyTask {
  LowmemHeap*         _heap;
  LowmemMarker**      _markers;
  LowmemMarkQueueSet* _queues;
  TaskTerminator      _terminator;

  class CompleteGCClosure : public VoidClosure {
    LowmemMarker*       _marker;
    LowmemMarkQueueSet* _queues;
    TaskTerminator*     _terminator;
  public:
    CompleteGCClosure(LowmemMarker* m, LowmemMarkQueueSet* q, TaskTerminator* t) :
        _marker(m), _queues(q), _terminator(t) {}
    void do_void() override {
      _marker->complete_marking(_queues, _terminator);
    }
  };

public:
  LowmemRefProcProxyTask(LowmemHeap* heap,
                         LowmemMarker** markers,
                         LowmemMarkQueueSet* queues,
                         uint max_workers) :
      RefProcProxyTask("LowmemGC RefProc", max_workers),
      _heap(heap),
      _markers(markers),
      _queues(queues),
      _terminator(max_workers, queues) {}

  void prepare_run_task_hook() override {
    _terminator.reset_for_reuse(_queue_count);
  }

  void work(uint worker_id) override {
    uint idx = (_tm == RefProcThreadModel::Single) ? 0 : worker_id;
    LowmemMarker* marker = _markers[idx];
    LowmemKeepAliveClosure keep_alive(marker);
    BarrierEnqueueDiscoveredFieldClosure enqueue;
    CompleteGCClosure complete_gc(marker, _queues,
                                  (_tm == RefProcThreadModel::Single) ? nullptr : &_terminator);
    _rp_task->rp_work(worker_id, _heap->is_alive_closure(), &keep_alive, &enqueue, &complete_gc);
  }
};

// ============================================================================
// Tier 1 Phase 3: Parallel Disjoint Evacuation
// ============================================================================

class LowmemEvacTask : public WorkerTask {
  LowmemHeap*                                        _heap;
  const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* _cset;
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC>*       _targets;
  Mutex*                                             _target_lock;
  Atomic<int>                                        _next_cset;

  LowmemRegionDesc* alloc_target(bool is_small) {
    MutexLocker ml(_target_lock, Mutex::_no_safepoint_check_flag);
    LowmemRegionManager* rm = _heap->region_manager();
    LowmemRegionDesc* t = is_small
        ? rm->allocate_small_region(LowmemRegionDesc::Old)
        : rm->allocate_medium_region(LowmemRegionDesc::Old);
    guarantee(t != nullptr, "LowmemGC Tier 1 Evac: out of target regions");
    _targets->append(t);
    return t;
  }

public:
  LowmemEvacTask(LowmemHeap* heap,
                 const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* cset,
                 GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* targets,
                 Mutex* target_lock) :
      WorkerTask("LowmemGC Tier1 Evac"),
      _heap(heap),
      _cset(cset),
      _targets(targets),
      _target_lock(target_lock),
      _next_cset(0) {}

  void work(uint worker_id) override {
    (void)worker_id;
    LowmemMarkBitMap* bitmap = _heap->mark_bitmap();
    LowmemBlockOffsetTable* bot = _heap->bot();
    LowmemRegionDesc* cur_small  = nullptr;
    LowmemRegionDesc* cur_medium = nullptr;

    int total = _cset->length();
    for (;;) {
      int idx = _next_cset.fetch_then_add(1, memory_order_relaxed);
      if (idx >= total) {
        break;
      }
      LowmemRegionDesc* src = _cset->at(idx);
      const bool is_small = src->is_small();
      LowmemRegionDesc*& dst_reg = is_small ? cur_small : cur_medium;

      HeapWord* cur = src->parse_start();
      HeapWord* limit = src->top();
      while (cur < limit) {
        cur = bitmap->get_next_marked_addr(cur, limit);
        if (cur >= limit) {
          break;
        }
        oop obj = cast_to_oop(cur);
        size_t word_sz = obj->size();

        HeapWord* dst = (dst_reg != nullptr) ? dst_reg->allocate_stw(word_sz) : nullptr;
        if (dst == nullptr) {
          dst_reg = alloc_target(is_small);
          dst = dst_reg->allocate_stw(word_sz);
          guarantee(dst != nullptr, "LowmemGC Tier 1 Evac: fresh target cannot fit %zu words", word_sz);
        }

        // Copy intact object (preserves original markWord/hash/lock bits cleanly!).
        Copy::aligned_disjoint_words(cur, dst, word_sz);
        bot->update_for_block(dst, dst + word_sz);
        dst_reg->add_live_bytes(word_sz * HeapWordSize);
        FullGCForwarding::forward_to(obj, cast_to_oop(dst));

        cur += word_sz;
      }
    }
  }
};

// ============================================================================
// Parallel Pointer Adjustment (shared by Tier 1 with L1 _fast_attr filter and
// Tier 2 with FullGCForwarding check)
// ============================================================================

template <bool UseFastAttr>
class LowmemAdjustClosure : public BasicOopIterateClosure {
  LowmemRegionManager* _rm;

  template <typename T>
  inline void do_oop_work(T* p) {
    T raw = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(raw)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(raw);
    if (UseFastAttr && _rm->fast_attr_for(obj) != LowmemAttrInCSet) {
      return;
    }
    if (FullGCForwarding::is_forwarded(obj)) {
      oop new_obj = FullGCForwarding::forwardee(obj);
      assert(new_obj != nullptr, "forwardee must be non-null");
      RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
    }
  }

public:
  explicit LowmemAdjustClosure(LowmemRegionManager* rm) : _rm(rm) {}
  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

template <bool UseFastAttr>
class LowmemAdjustTask : public WorkerTask {
  LowmemHeap*                                        _heap;
  const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* _marked_regions;  // scan via mark bitmap
  const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* _linear_regions;  // scan linearly (Tier 1 targets)
  const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* _large_regions;   // live pointer-bearing Large
  PreservedMarksSet*                                 _preserved_marks;
  WeakProcessor::Task                                _weak_proc_task;
  OopStorageSetStrongParState<false, false>          _strong_oop_storage_par_state;
  Atomic<bool>                                       _nmethods_claimed;
  Atomic<int>                                        _next_marked;
  Atomic<int>                                        _next_linear;
  Atomic<int>                                        _next_large;

public:
  LowmemAdjustTask(LowmemHeap* heap,
                   const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* marked_regions,
                   const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* linear_regions,
                   const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* large_regions,
                   PreservedMarksSet* preserved_marks,
                   uint num_workers) :
      WorkerTask("LowmemGC Adjust Pointers"),
      _heap(heap),
      _marked_regions(marked_regions),
      _linear_regions(linear_regions),
      _large_regions(large_regions),
      _preserved_marks(preserved_marks),
      _weak_proc_task(num_workers),
      _strong_oop_storage_par_state(),
      _nmethods_claimed(false),
      _next_marked(0),
      _next_linear(0),
      _next_large(0) {}

  void work(uint worker_id) override {
    LowmemAdjustClosure<UseFastAttr> adjust(_heap->region_manager());
    LowmemMarkBitMap* bitmap = _heap->mark_bitmap();

    // 1. PreservedMarks (Tier 2).
    if (_preserved_marks != nullptr && worker_id < _preserved_marks->num()) {
      _preserved_marks->get(worker_id)->adjust_during_full_gc();
    }

    // 2. Weak OopStorages (parallel).
    AlwaysTrueClosure always_true;
    _weak_proc_task.work(worker_id, &always_true, &adjust);

    // 3. Thread roots (parallel).
    Threads::possibly_parallel_oops_do(true, &adjust, nullptr);

    // 4. Strong OopStorages (parallel).
    _strong_oop_storage_par_state.oops_do(&adjust);

    // 5. CLDs (parallel atomic claim).
    CLDToOopClosure cld_cl(&adjust, ClassLoaderData::_claim_strong);
    ClassLoaderDataGraph::cld_do(&cld_cl);

    // 6. CodeCache nmethods (single-claimed).
    if (!_nmethods_claimed.load_relaxed() &&
        _nmethods_claimed.compare_set(false, true, memory_order_relaxed)) {
      NMethodToOopClosure nm_cl(&adjust, NMethodToOopClosure::FixRelocations);
      CodeCache::nmethods_do(&nm_cl);
    }

    // 7. Marked regions (kept Old / dense prefix / archive / Tier 2 sources).
    if (_marked_regions != nullptr) {
      int n = _marked_regions->length();
      for (;;) {
        int idx = _next_marked.fetch_then_add(1, memory_order_relaxed);
        if (idx >= n) break;
        LowmemRegionDesc* r = _marked_regions->at(idx);
        HeapWord* cur = r->parse_start();
        HeapWord* lim = r->top();
        if (!r->is_archive() && r->live_bytes() == r->used_bytes()) {
          // 100%-live region: walk linearly without bitmap lookups.
          while (cur < lim) {
            oop obj = cast_to_oop(cur);
            Klass* k = obj->klass();
            size_t sz = obj->size_given_klass(k);
            if (!k->is_typeArray_klass()) {
              obj->oop_iterate(&adjust);
            }
            cur += sz;
          }
        } else {
          while (cur < lim) {
            cur = bitmap->get_next_marked_addr(cur, lim);
            if (cur >= lim) break;
            oop obj = cast_to_oop(cur);
            Klass* k = obj->klass();
            size_t sz = obj->size_given_klass(k);
            if (!k->is_typeArray_klass()) {
              obj->oop_iterate(&adjust);
            }
            cur += sz;
          }
        }
      }
    }

    // 8. Newly evacuated linear target regions (Tier 1).
    if (_linear_regions != nullptr) {
      int n = _linear_regions->length();
      for (;;) {
        int idx = _next_linear.fetch_then_add(1, memory_order_relaxed);
        if (idx >= n) break;
        LowmemRegionDesc* r = _linear_regions->at(idx);
        HeapWord* cur = r->bottom();
        HeapWord* lim = r->top();
        while (cur < lim) {
          oop obj = cast_to_oop(cur);
          Klass* k = obj->klass();
          size_t sz = obj->size_given_klass(k);
          if (!k->is_typeArray_klass()) {
            obj->oop_iterate(&adjust);
          }
          cur += sz;
        }
      }
    }

    // 9. Live pointer-bearing Large regions.
    if (_large_regions != nullptr) {
      int n = _large_regions->length();
      for (;;) {
        int idx = _next_large.fetch_then_add(1, memory_order_relaxed);
        if (idx >= n) break;
        LowmemRegionDesc* r = _large_regions->at(idx);
        oop obj = cast_to_oop(r->bottom());
        if (!obj->is_typeArray()) {
          obj->oop_iterate(&adjust);
        }
      }
    }
  }
};

// Candidate sorting: lowest live ratio first; tie-break by highest index first
// (pulling tail regions downward to enable frontier shrinking).
static int compare_lowmem_candidates(LowmemRegionDesc** a, LowmemRegionDesc** b) {
  uint pct_a = (*a)->live_percent();
  uint pct_b = (*b)->live_percent();
  if (pct_a < pct_b) return -1;
  if (pct_a > pct_b) return 1;
  if ((*a)->index() > (*b)->index()) return -1;
  if ((*a)->index() < (*b)->index()) return 1;
  return 0;
}

static inline markWord lowmem_prototype_mark_for_klass(Klass* k) {
  return UseCompactObjectHeaders ? k->prototype_header() : markWord::prototype();
}

// ============================================================================
// LowmemFullCollector implementation
// ============================================================================

LowmemFullCollector::LowmemFullCollector(LowmemHeap* heap) :
    _heap(heap),
    _cset_regions(64),
    _kept_regions(64),
    _live_large_regions(16),
    _target_regions(32) {}

void LowmemFullCollector::phase1_mark(bool clear_all_soft_refs, uint num_workers) {
  GCTraceTime(Debug, gc, phases) tm("Phase 1: Mark", _heap->gc_timer());

  ClassLoaderDataGraph::clear_claimed_marks();
  ReferenceProcessor* rp = _heap->ref_processor();
  rp->start_discovery(clear_all_soft_refs);

  LowmemMarkQueueSet queues(num_workers);
  LowmemMarker** markers = NEW_C_HEAP_ARRAY(LowmemMarker*, num_workers, mtGC);
  for (uint i = 0; i < num_workers; i++) {
    markers[i] = new LowmemMarker(_heap, i, num_workers);
    queues.register_queue(i, markers[i]->task_queue());
  }

  {
    ThreadsClaimTokenScope claim_scope;
    NMethodMarkingScope nmethod_marking_scope;
    LowmemMarkTask mark_task(markers, &queues, num_workers);
    _heap->workers()->run_task(&mark_task, num_workers);
  }

  {
    GCTraceTime(Debug, gc, phases) tm_rp("Phase 1: Reference Processing", _heap->gc_timer());
    ReferenceProcessorPhaseTimes pt(_heap->gc_timer(), rp->max_num_queues());
    LowmemRefProcProxyTask rp_task(_heap, markers, &queues, rp->max_num_queues());
    const ReferenceProcessorStats& stats =
        rp->process_discovered_references(rp_task, _heap->workers(), pt);
    _heap->gc_tracer()->report_gc_reference_stats(stats);
    pt.print_all_references();
  }

  for (uint i = 0; i < num_workers; i++) {
    markers[i]->flush_live_stats();
    delete markers[i];
  }
  FREE_C_HEAP_ARRAY(markers);

  CodeCache::on_gc_marking_cycle_finish();

  {
    GCTraceTime(Debug, gc, phases) tm_wp("Phase 1: Weak Processing", _heap->gc_timer());
    WeakProcessor::weak_oops_do(_heap->workers(), _heap->is_alive_closure(), &do_nothing_cl, 1);
  }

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
    // Safe to purge CLDs now because both Tier 1 and Tier 2 iterate ONLY
    // marked live objects via LowmemMarkBitMap and never read dead Klass*!
    ClassLoaderDataGraph::purge(true /* at_safepoint */);
  }
}

void LowmemFullCollector::sweep_completely_dead(bool disclaim_now) {
  LowmemRegionManager* rm = _heap->region_manager();
  GrowableArray<LowmemRegionDesc*> dead_regions(64);

  auto find_dead = [&](LowmemRegionDesc* r) {
    // Check !is_pinned() and !is_archive() BEFORE freeing (fixes RegionGC Bug #7!).
    if (r->live_bytes() == 0 && !r->is_pinned() && !r->is_archive()) {
      dead_regions.append(r);
    }
  };
  rm->regions_do(find_dead);

  if (!dead_regions.is_empty()) {
    rm->free_regions_batched(dead_regions,
                             disclaim_now ? 0 : _heap->warm_low_granules_budget(true),
                             disclaim_now ? 0 : _heap->warm_high_granules_budget(true),
                             !disclaim_now /* queue_post_safepoint */);
  }
}

void LowmemFullCollector::fill_gaps_and_trim_kept_region(LowmemRegionDesc* r) {
  if (r->is_archive()) {
    return;
  }
  bool was_old = r->is_old();
  r->set_generation(LowmemRegionDesc::Old);

  // 100%-live previously-Old region: zero dead gaps, top unchanged, BOT already valid.
  if (was_old && r->live_bytes() == r->used_bytes()) {
    return;
  }

  LowmemMarkBitMap* bitmap = _heap->mark_bitmap();
  LowmemBlockOffsetTable* bot = _heap->bot();

  HeapWord* cur = r->parse_start();
  HeapWord* old_top = r->top();
  HeapWord* prev_end = cur;

  if (r->live_bytes() == r->used_bytes()) {
    // 100%-live newly-promoted Young region: no dead gaps, build BOT in one pass.
    bot->rebuild_for_region(r);
    _heap->region_manager()->disclaim_tail_pages(r);
    return;
  }

  while (cur < old_top) {
    HeapWord* next_marked = bitmap->get_next_marked_addr(cur, old_top);
    if (next_marked >= old_top) {
      break;
    }
    if (next_marked > prev_end) {
      size_t gap_words = pointer_delta(next_marked, prev_end);
      CollectedHeap::fill_with_objects(prev_end, gap_words);
      // Update BOT inline for newly written filler object(s) covering [prev_end, next_marked).
      HeapWord* f = prev_end;
      while (f < next_marked) {
        size_t fsz = cast_to_oop(f)->size();
        bot->update_for_block(f, f + fsz);
        f += fsz;
      }
    }
    oop obj = cast_to_oop(next_marked);
    size_t sz = obj->size();
    if (!was_old) {
      // Newly-promoted Young region: build BOT inline in this single pass.
      bot->update_for_block(next_marked, next_marked + sz);
    }
    prev_end = next_marked + sz;
    cur = prev_end;
  }

  r->set_top(prev_end);

  // Only disclaim tail pages when newly promoted or when top retreated across an
  // OS page boundary (avoids redundant STW madvise TLB shootdowns on every Full GC).
  const size_t page_sz = os::vm_page_size();
  if (!was_old || align_up((char*)prev_end, page_sz) < align_up((char*)old_top, page_sz)) {
    _heap->region_manager()->disclaim_tail_pages(r);
  }
}

void LowmemFullCollector::rebuild_kept_regions_parallel(
    const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>& regions,
    uint num_workers) {
  if (regions.is_empty()) {
    return;
  }
  GCTraceTime(Debug, gc, phases) tm("Rebuild Kept Regions", _heap->gc_timer());

  if (num_workers <= 1 || regions.length() < 4) {
    for (int i = 0; i < regions.length(); i++) {
      fill_gaps_and_trim_kept_region(regions.at(i));
    }
    return;
  }

  class LowmemRebuildKeptTask : public WorkerTask {
    LowmemFullCollector* _collector;
    const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* _regions;
    Atomic<int> _next_idx;
  public:
    LowmemRebuildKeptTask(LowmemFullCollector* collector,
                          const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* regions) :
        WorkerTask("LowmemGC Rebuild Kept"),
        _collector(collector),
        _regions(regions),
        _next_idx(0) {}

    void work(uint worker_id) override {
      (void)worker_id;
      int n = _regions->length();
      for (;;) {
        int idx = _next_idx.fetch_then_add(1, memory_order_relaxed);
        if (idx >= n) break;
        _collector->fill_gaps_and_trim_kept_region(_regions->at(idx));
      }
    }
  };

  LowmemRebuildKeptTask task(this, &regions);
  _heap->workers()->run_task(&task, MIN2(num_workers, (uint)regions.length()));
}

bool LowmemFullCollector::try_tier1_selective_evac(bool clear_all_soft_refs,
                                                   uint32_t needed_large_granules,
                                                   uint num_workers) {
  LowmemRegionManager* rm = _heap->region_manager();

  // If a pending Large allocation still cannot find a contiguous high run,
  // escalate directly to Tier 2 to slide Large spans top-down.
  if (needed_large_granules > 0 && !rm->has_contiguous_high_run(needed_large_granules)) {
    return false;
  }

  const uint threshold = _heap->effective_compact_threshold_percent();
  const uint32_t low_lim = rm->low_committed_granules();
  const uint32_t tail_cutoff = (low_lim * 3) / 4;

  GrowableArray<LowmemRegionDesc*> small_candidates(32);
  GrowableArray<LowmemRegionDesc*> medium_candidates(16);
  GrowableArray<LowmemRegionDesc*> sparse_young_fallback(16);
  uint32_t total_old_regions = 0;

  auto classify = [&](LowmemRegionDesc* r) {
    r->set_in_cset(false);
    rm->clear_region_fast_attr(r);

    if (r->is_large()) {
      // Promote surviving Large regions to Old; classify if still fresh.
      if (r->is_fresh_large()) {
        oop obj = cast_to_oop(r->bottom());
        r->set_large_pointer_bearing(!obj->is_typeArray());
        r->set_fresh_large(false);
      }
      r->set_generation(LowmemRegionDesc::Old);
      r->set_age(LowmemLargeTenuringThreshold);
      _live_large_regions.append(r);
      return;
    }

    if (r->is_archive() || r->is_pinned()) {
      // Preserve existing generation until rebuild_kept_regions_parallel so
      // newly-promoted pinned Young regions still get their BOT built!
      _kept_regions.append(r);
      return;
    }

    uint live_pct = r->live_percent();
    bool is_tail = LowmemCompactTailRegions && (r->index() >= tail_cutoff) && (live_pct < 95);
    bool eligible = (live_pct < threshold) || is_tail;

    if (r->is_young()) {
      if (!eligible) {
        // Dense Young region (>= threshold): promote in-place (BOT built in rebuild phase).
        _kept_regions.append(r);
      } else {
        sparse_young_fallback.append(r);
        if (r->is_small()) {
          small_candidates.append(r);
        } else {
          medium_candidates.append(r);
        }
      }
      return;
    }

    total_old_regions++;
    if (eligible) {
      if (r->is_small()) {
        small_candidates.append(r);
      } else {
        medium_candidates.append(r);
      }
    } else {
      _kept_regions.append(r);
    }
  };
  rm->regions_do(classify);

  small_candidates.sort(compare_lowmem_candidates);
  medium_candidates.sort(compare_lowmem_candidates);

  // Reserve needed_large_granules from the uncommitted middle gap before computing
  // available low runs so Tier 1 NEVER steals middle-gap space from a waiting Large alloc!
  uint32_t avail_small_runs  = rm->count_contiguous_low_runs(rm->small_granules());
  uint32_t avail_medium_runs = rm->count_contiguous_low_runs(rm->medium_granules());
  uint32_t reserve_g = needed_large_granules;
  if (reserve_g > 0) {
    uint32_t rs = (reserve_g + rm->small_granules() - 1) / rm->small_granules();
    uint32_t rm_r = (reserve_g + rm->medium_granules() - 1) / rm->medium_granules();
    avail_small_runs  = (avail_small_runs > rs) ? (avail_small_runs - rs) : 0;
    avail_medium_runs = (avail_medium_runs > rm_r) ? (avail_medium_runs - rm_r) : 0;
  }

  // Conservative 2x packing estimate + per-worker slack (fixes RegionGC Bug #3!).
  uint32_t est_small_targets = 0;
  uint32_t est_medium_targets = 0;
  size_t small_live_sum = 0;
  size_t medium_live_sum = 0;
  uint32_t net_reclaimed_regions = 0;
  bool has_tail_in_cset = false;

  int max_small_cands  = (small_candidates.length() * (int)LowmemMaxCompactPercent + 99) / 100;
  int max_medium_cands = (medium_candidates.length() * (int)LowmemMaxCompactPercent + 99) / 100;

  for (int i = 0; i < small_candidates.length(); i++) {
    LowmemRegionDesc* r = small_candidates.at(i);
    if (i < max_small_cands) {
      size_t next_live = small_live_sum + r->live_bytes();
      uint32_t needed = (uint32_t)((next_live + (rm->small_bytes() / 2) - 1) / (rm->small_bytes() / 2)) + num_workers + 1;
      if (needed <= avail_small_runs) {
        small_live_sum = next_live;
        est_small_targets = needed;
        _cset_regions.append(r);
        if (r->index() >= tail_cutoff) has_tail_in_cset = true;
        continue;
      }
    }
    _kept_regions.append(r);
  }

  // Deduct Small target granules from available Medium runs conservatively.
  uint32_t small_used_granules = est_small_targets * rm->small_granules();
  uint32_t med_deduct = (small_used_granules + rm->medium_granules() - 1) / rm->medium_granules();
  uint32_t rem_medium_runs = (avail_medium_runs > med_deduct) ? (avail_medium_runs - med_deduct) : 0;

  for (int i = 0; i < medium_candidates.length(); i++) {
    LowmemRegionDesc* r = medium_candidates.at(i);
    if (i < max_medium_cands) {
      size_t next_live = medium_live_sum + r->live_bytes();
      uint32_t needed = (uint32_t)((next_live + (rm->medium_bytes() / 2) - 1) / (rm->medium_bytes() / 2)) + num_workers + 1;
      if (needed <= rem_medium_runs) {
        medium_live_sum = next_live;
        est_medium_targets = needed;
        _cset_regions.append(r);
        if (r->index() >= tail_cutoff) has_tail_in_cset = true;
        continue;
      }
    }
    _kept_regions.append(r);
  }

  uint32_t total_cset = (uint32_t)_cset_regions.length();
  uint32_t est_targets_ideal =
      (uint32_t)((small_live_sum + rm->small_bytes() - 1) / rm->small_bytes()) +
      (uint32_t)((medium_live_sum + rm->medium_bytes() - 1) / rm->medium_bytes());
  net_reclaimed_regions = (total_cset > est_targets_ideal) ? (total_cset - est_targets_ideal) : 0;

  // Low-ROI skip gate (from TinyGC): skip evacuation + full-heap pointer fixup
  // if reclaiming < 4 regions and < 5% of Old while headroom is comfortable.
  bool low_roi = !_heap->is_under_os_memory_pressure() &&
                 !has_tail_in_cset &&
                 (_heap->used() < (_heap->max_capacity() / 100) * 80) &&
                 (avail_small_runs >= 16) &&
                 (net_reclaimed_regions < 4) &&
                 (net_reclaimed_regions * 20 < total_old_regions);

  if (_cset_regions.is_empty() || low_roi) {
    // Promote any remaining CSet regions in-place and skip copying & fixup!
    for (int i = 0; i < _cset_regions.length(); i++) {
      _kept_regions.append(_cset_regions.at(i));
    }
    _cset_regions.clear();

    // Fill dead gaps and rebuild BOT in all kept regions in parallel.
    rebuild_kept_regions_parallel(_kept_regions, num_workers);
    return true;
  }

  // Tag CSet regions in L1 _fast_attr table so Phase 4 skips non-CSet pointers in 1 byte load!
  for (int i = 0; i < _cset_regions.length(); i++) {
    LowmemRegionDesc* r = _cset_regions.at(i);
    r->set_in_cset(true);
    rm->set_region_fast_attr(r, LowmemAttrInCSet);
  }

  // Phase 3: Parallel Disjoint Evacuation.
  {
    GCTraceTime(Debug, gc, phases) t3("Tier 1: Parallel Evacuate", _heap->gc_timer());
    Mutex target_lock(Mutex::nosafepoint, "LowmemGC_EvacTarget_lock");
    LowmemEvacTask evac_task(_heap, &_cset_regions, &_target_regions, &target_lock);
    _heap->workers()->run_task(&evac_task, num_workers);
  }

  // Phase 4: Parallel Pointer Adjustment (L1 _fast_attr filtered).
  {
    GCTraceTime(Debug, gc, phases) t4("Tier 1: Adjust Pointers", _heap->gc_timer());
    COMPILER2_PRESENT(DerivedPointerTable::set_active(false));
    ClassLoaderDataGraph::clear_claimed_marks();
    ThreadsClaimTokenScope claim_scope;
    LowmemAdjustTask<true /* UseFastAttr */> adjust_task(_heap,
                                                         &_kept_regions,
                                                         &_target_regions,
                                                         &_live_large_regions,
                                                         nullptr,
                                                         num_workers);
    _heap->workers()->run_task(&adjust_task, num_workers);
  }

  // Fill dead gaps, trim tails, and rebuild BOT in kept regions in PARALLEL.
  rebuild_kept_regions_parallel(_kept_regions, num_workers);
  for (int i = 0; i < _target_regions.length(); i++) {
    rm->disclaim_tail_pages(_target_regions.at(i));
  }

  // Free evacuated CSet regions (batch with post-safepoint queue unless pressure/clear_soft).
  bool eager_disclaim = clear_all_soft_refs || _heap->is_under_os_memory_pressure();
  rm->free_regions_batched(_cset_regions,
                           eager_disclaim ? 0 : _heap->warm_low_granules_budget(true),
                           eager_disclaim ? 0 : _heap->warm_high_granules_budget(true),
                           !eager_disclaim /* queue_post_safepoint */);
  (void)est_medium_targets;
  return true;
}

// ============================================================================
// Tier 2: Deadlock-Free Two-Ended Sliding Compaction Fallback
// - Small movable regions slide bottom-up strictly within Small regions
// - Medium movable regions slide bottom-up strictly within Medium regions
// - Large movable regions slide top-down in the High arena
// - Respects CDS archive, JNI-pinned regions, and >=95% dense prefix
// - Runs Phase 3 pointer fixup in PARALLEL across all workers!
// ============================================================================

void LowmemFullCollector::do_tier2_sliding_compact(bool clear_all_soft_refs,
                                                   bool is_idle,
                                                   uint num_workers) {
  GCTraceTime(Debug, gc, phases) tm("Tier 2: Two-Ended Sliding Compact", _heap->gc_timer());

  LowmemRegionManager* rm = _heap->region_manager();
  LowmemMarkBitMap* bitmap = _heap->mark_bitmap();
  LowmemBlockOffsetTable* bot = _heap->bot();

  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> movable_small(64);
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> movable_medium(32);
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> fixed_low(32);
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> movable_large_desc(32); // descending order
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> pinned_large(8);
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> all_live_large(32);

  // Partition all live regions across both arenas.
  bool in_dense_prefix = (!clear_all_soft_refs && !is_idle);

  uint32_t low_lim = rm->low_committed_granules();
  uint32_t idx = 0;
  while (idx < low_lim) {
    LowmemRegionDesc* r = rm->granule_at(idx);
    if (!r->is_allocated()) {
      in_dense_prefix = false;
      idx++;
      continue;
    }
    rm->clear_region_fast_attr(r);
    r->set_in_cset(false);

    if (r->is_archive() || r->is_pinned()) {
      fixed_low.append(r);
    } else if (in_dense_prefix && r->is_small() && r->live_percent() >= 95) {
      // Dense prefix skip (from TinyGC / LeanGC).
      fixed_low.append(r);
    } else {
      r->set_generation(LowmemRegionDesc::Old);
      in_dense_prefix = false;
      if (r->is_small()) {
        movable_small.append(r);
      } else {
        movable_medium.append(r);
      }
    }
    idx += r->num_granules();
  }

  // Scan high arena descending from _max_granules - 1 to _high_committed_granules.
  uint32_t hi_lim = rm->high_committed_granules();
  idx = hi_lim;
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> large_asc(32);
  while (idx < rm->max_granules()) {
    LowmemRegionDesc* r = rm->granule_at(idx);
    if (!r->is_allocated()) {
      idx++;
      continue;
    }
    rm->clear_region_fast_attr(r);
    r->set_in_cset(false);
    if (r->is_fresh_large()) {
      oop obj = cast_to_oop(r->bottom());
      r->set_large_pointer_bearing(!obj->is_typeArray());
      r->set_fresh_large(false);
    }
    r->set_generation(LowmemRegionDesc::Old);
    r->set_age(LowmemLargeTenuringThreshold);
    large_asc.append(r);
    idx += r->num_granules();
  }
  for (int i = large_asc.length() - 1; i >= 0; i--) {
    LowmemRegionDesc* r = large_asc.at(i);
    all_live_large.append(r);
    if (r->is_pinned()) {
      pinned_large.append(r);
    } else {
      movable_large_desc.append(r);
    }
  }

  PreservedMarksSet preserved_marks(true /* in_c_heap */);
  preserved_marks.init(1);

  // Phase 2a: Compute compacted destinations for Small & Medium classes bottom-up.
  auto plan_class_slide = [&](GrowableArrayCHeap<LowmemRegionDesc*, mtGC>& regions,
                              GrowableArrayCHeap<HeapWord*, mtGC>& new_tops,
                              int& dst_used_count) {
    dst_used_count = 0;
    if (regions.is_empty()) {
      return;
    }
    int dst_idx = 0;
    HeapWord* dst_top = regions.at(0)->bottom();
    bool any_live = false;

    for (int i = 0; i < regions.length(); i++) {
      LowmemRegionDesc* src = regions.at(i);
      HeapWord* cur = src->parse_start();
      HeapWord* lim = src->top();
      while (cur < lim) {
        cur = bitmap->get_next_marked_addr(cur, lim);
        if (cur >= lim) break;
        oop obj = cast_to_oop(cur);
        size_t sz = obj->size();
        any_live = true;

        if (pointer_delta(regions.at(dst_idx)->end(), dst_top) < sz) {
          new_tops.append(dst_top);
          dst_idx++;
          assert(dst_idx <= i, "monotonic slide invariant: dst_idx=%d > src_idx=%d", dst_idx, i);
          dst_top = regions.at(dst_idx)->bottom();
        }

        HeapWord* new_addr = dst_top;
        dst_top += sz;
        if (new_addr != cur) {
          markWord m = obj->mark();
          if (obj->mark_must_be_preserved(m)) {
            preserved_marks.get(0)->push_always(obj, m);
          }
          FullGCForwarding::forward_to(obj, cast_to_oop(new_addr));
        }
        cur += sz;
      }
    }

    if (any_live) {
      new_tops.append(dst_top);
      dst_used_count = dst_idx + 1;
    }
  };

  GrowableArrayCHeap<HeapWord*, mtGC> new_small_tops(movable_small.length() + 1);
  GrowableArrayCHeap<HeapWord*, mtGC> new_medium_tops(movable_medium.length() + 1);
  int used_small_count = 0;
  int used_medium_count = 0;

  plan_class_slide(movable_small, new_small_tops, used_small_count);
  plan_class_slide(movable_medium, new_medium_tops, used_medium_count);

  // Phase 2b: Plan top-down Large sliding in High arena (skipping pinned Large spans).
  struct LargeMove {
    uint32_t src_start;
    uint32_t dst_start;
    uint32_t num_granules;
    size_t   word_size;
    bool     ptr_bearing;
  };
  GrowableArrayCHeap<LargeMove, mtGC> large_moves(movable_large_desc.length());

  auto is_range_pinned_large = [&](uint32_t s, uint32_t e) -> bool {
    for (int p = 0; p < pinned_large.length(); p++) {
      uint32_t ps = pinned_large.at(p)->index();
      uint32_t pe = ps + pinned_large.at(p)->num_granules();
      if (s < pe && ps < e) {
        return true;
      }
    }
    return false;
  };

  uint32_t dst_high_end = rm->max_granules();
  for (int i = 0; i < movable_large_desc.length(); i++) {
    LowmemRegionDesc* sr = movable_large_desc.at(i);
    uint32_t span = sr->num_granules();
    uint32_t src_s = sr->index();
    oop obj = cast_to_oop(sr->bottom());
    size_t sz = obj->size();

    // Find highest non-pinned slot ending at <= dst_high_end with dst_start >= src_s.
    uint32_t chosen_dst = src_s;
    uint32_t probe_end = dst_high_end;
    while (probe_end >= src_s + span) {
      uint32_t cand_s = probe_end - span;
      if (!is_range_pinned_large(cand_s, probe_end)) {
        chosen_dst = cand_s;
        break;
      }
      // Step below the blocking pinned region.
      uint32_t next_end = cand_s;
      for (int p = 0; p < pinned_large.length(); p++) {
        uint32_t ps = pinned_large.at(p)->index();
        uint32_t pe = ps + pinned_large.at(p)->num_granules();
        if (cand_s < pe && ps < probe_end && ps < next_end) {
          next_end = ps;
        }
      }
      probe_end = next_end;
    }

    dst_high_end = chosen_dst;
    large_moves.append(LargeMove{src_s, chosen_dst, span, sz, sr->is_large_pointer_bearing()});

    if (chosen_dst != src_s) {
      HeapWord* new_addr = rm->granule_to_addr(chosen_dst);
      markWord m = obj->mark();
      if (obj->mark_must_be_preserved(m)) {
        preserved_marks.get(0)->push_always(obj, m);
      }
      FullGCForwarding::forward_to(obj, cast_to_oop(new_addr));
    }
  }

  // Phase 3: Parallel Pointer Adjustment across ALL roots & live objects.
  {
    GCTraceTime(Debug, gc, phases) t3("Tier 2: Adjust Pointers", _heap->gc_timer());
    COMPILER2_PRESENT(DerivedPointerTable::set_active(false));
    ClassLoaderDataGraph::clear_claimed_marks();
    ThreadsClaimTokenScope claim_scope;

    GrowableArrayCHeap<LowmemRegionDesc*, mtGC> all_marked_low(
        fixed_low.length() + movable_small.length() + movable_medium.length());
    for (int i = 0; i < fixed_low.length(); i++)      all_marked_low.append(fixed_low.at(i));
    for (int i = 0; i < movable_small.length(); i++)  all_marked_low.append(movable_small.at(i));
    for (int i = 0; i < movable_medium.length(); i++) all_marked_low.append(movable_medium.at(i));

    LowmemAdjustTask<false /* UseFastAttr */> adjust_task(_heap,
                                                          &all_marked_low,
                                                          nullptr,
                                                          &all_live_large,
                                                          &preserved_marks,
                                                          num_workers);
    _heap->workers()->run_task(&adjust_task, num_workers);
  }

  // Phase 4: Conjoint Relocation (Small ascending, Medium ascending, Large descending).
  {
    GCTraceTime(Debug, gc, phases) t4("Tier 2: Compact Move", _heap->gc_timer());

    auto execute_class_slide = [&](GrowableArrayCHeap<LowmemRegionDesc*, mtGC>& regions,
                                   const GrowableArrayCHeap<HeapWord*, mtGC>& new_tops,
                                   int used_count) {
      for (int i = 0; i < regions.length(); i++) {
        LowmemRegionDesc* src = regions.at(i);
        HeapWord* cur = src->parse_start();
        HeapWord* lim = src->top();
        while (cur < lim) {
          cur = bitmap->get_next_marked_addr(cur, lim);
          if (cur >= lim) break;
          oop obj = cast_to_oop(cur);
          Klass* k = obj->klass();
          size_t sz = obj->size_given_klass(k);
          if (FullGCForwarding::is_forwarded(obj)) {
            oop dst_obj = FullGCForwarding::forwardee(obj);
            HeapWord* dst = cast_from_oop<HeapWord*>(dst_obj);
            Copy::aligned_conjoint_words(cur, dst, sz);
            dst_obj->set_mark(lowmem_prototype_mark_for_klass(k));
          }
          cur += sz;
        }
      }

      // Finalize kept compacted regions and free trailing empty regions.
      for (int i = 0; i < used_count; i++) {
        LowmemRegionDesc* r = regions.at(i);
        r->set_top(new_tops.at(i));
        r->set_live_bytes(r->used_bytes());
        r->set_generation(LowmemRegionDesc::Old);
        bot->rebuild_for_region(r);
        rm->disclaim_tail_pages(r);
      }
      for (int i = used_count; i < regions.length(); i++) {
        rm->free_region_at_safepoint(regions.at(i), true /* disclaim_now */);
      }
    };

    execute_class_slide(movable_small, new_small_tops, used_small_count);
    execute_class_slide(movable_medium, new_medium_tops, used_medium_count);

    // Execute High-arena Large top-down conjoint moves (descending order: dst >= src).
    for (int i = 0; i < large_moves.length(); i++) {
      const LargeMove& mv = large_moves.at(i);
      if (mv.dst_start == mv.src_start) {
        continue;
      }
      HeapWord* src = rm->granule_to_addr(mv.src_start);
      HeapWord* dst = rm->granule_to_addr(mv.dst_start);
      oop src_obj = cast_to_oop(src);
      Klass* k = src_obj->klass();
      Copy::aligned_conjoint_words(src, dst, mv.word_size);
      cast_to_oop(dst)->set_mark(lowmem_prototype_mark_for_klass(k));

      // Free old source granules that don't overlap destination, then reassign destination head.
      LowmemRegionDesc* old_r = rm->granule_at(mv.src_start);
      rm->free_region_at_safepoint(old_r, false /* disclaim_now */);
      rm->reassign_granule_range_as_head(mv.dst_start, mv.num_granules,
                                         LowmemRegionDesc::Large, LowmemRegionDesc::Old);
      LowmemRegionDesc* new_r = rm->granule_at(mv.dst_start);
      new_r->set_top(dst + mv.word_size);
      new_r->set_live_bytes(mv.word_size * HeapWordSize);
      new_r->set_fresh_large(false);
      new_r->set_large_pointer_bearing(mv.ptr_bearing);
      new_r->set_age(LowmemLargeTenuringThreshold);
      rm->disclaim_tail_pages(new_r);
    }

    // Restore preserved marks (identity hashCodes, monitors) AFTER all moves complete!
    preserved_marks.restore(_heap->workers());
    preserved_marks.reclaim();
  }

  // Fill dead gaps in fixed (dense-prefix / pinned) low-arena regions in parallel.
  rebuild_kept_regions_parallel(fixed_low, num_workers);
}

void LowmemFullCollector::collect(bool clear_all_soft_refs,
                                  bool force_compact,
                                  uint32_t needed_large_granules,
                                  bool is_idle) {
  jlong pause_start_ns = os::javaTimeNanos();
  LowmemRegionManager* rm = _heap->region_manager();
  LowmemCardTable* ct = _heap->card_table();
  const uint num_workers = _heap->workers()->active_workers();

  GCIdMark gc_id_mark;
  IsSTWGCActiveMark active_mark;
  SvcGCMarker svcm(SvcGCMarker::FULL);
  TraceMemoryManagerStats tms(_heap->old_memory_manager(), _heap->gc_cause(), "end of major GC");
  const char* gc_title = is_idle ? "Pause Full (Idle)" : "Pause Full";
  GCTraceTime(Info, gc) tm(gc_title, nullptr, _heap->gc_cause(), true);

  STWGCTimer* timer = _heap->gc_timer();
  timer->register_gc_start();
  _heap->gc_tracer()->report_gc_start(_heap->gc_cause(), timer->gc_start());
  _heap->increment_total_collections(true /* full */);

  size_t used_before = _heap->used();
  size_t old_used_before = _heap->old_used_bytes();
  MetaspaceCombinedStats meta_before = MetaspaceUtils::get_combined_statistics();

  _heap->ensure_parsability(true /* retire_tlabs */);
  _heap->clear_active_alloc_regions();
  _heap->clear_reusable_old_regions();
  if (VerifyBeforeGC) {
    Universe::verify("Before GC");
  }

  // Reclaim any non-in-flight queued disclaim runs before Full GC begins.
  rm->reclaim_queued_pending_at_safepoint();

  // Prepare two-ended on-demand mark bitmap and reset live counters on active regions.
  _heap->mark_bitmap()->prepare_for_mark(rm->low_committed_bytes(), rm->high_committed_bytes());
  auto reset_live = [&](LowmemRegionDesc* r) {
    r->reset_live_bytes();
    r->set_in_cset(false);
    rm->clear_region_fast_attr(r);
  };
  rm->regions_do(reset_live);

  COMPILER2_PRESENT(DerivedPointerTable::clear());
  CodeCache::on_gc_marking_cycle_start();

  // Phase 1: Parallel Mark + RefProc + WeakProc + Class/Code Unloading.
  phase1_mark(clear_all_soft_refs, num_workers);

  // Phase 2: Immediate zero-copy sweep of 100%-dead regions.
  bool eager_disclaim = force_compact || clear_all_soft_refs || is_idle || _heap->is_under_os_memory_pressure();
  sweep_completely_dead(eager_disclaim);

  // Tier 1 (selective sparse evacuation) vs Tier 2 (deadlock-free two-ended sliding compaction).
  bool used_tier2 = false;
  if (force_compact || clear_all_soft_refs || is_idle) {
    do_tier2_sliding_compact(clear_all_soft_refs, is_idle, num_workers);
    used_tier2 = true;
  } else if (!try_tier1_selective_evac(clear_all_soft_refs, needed_large_granules, num_workers)) {
    _cset_regions.clear();
    _kept_regions.clear();
    _live_large_regions.clear();
    _target_regions.clear();
    do_tier2_sliding_compact(clear_all_soft_refs, is_idle, num_workers);
    used_tier2 = true;
  }

  // Phase 5: Card clear, synchronized two-ended frontier uncommit, & bitmap disclaim.
  size_t live_old_bytes = 0;
  size_t used_old_bytes = 0;
  auto finalize_old = [&](LowmemRegionDesc* r) {
    r->set_in_cset(false);
    rm->clear_region_fast_attr(r);
    r->set_generation(LowmemRegionDesc::Old);
    if (!r->is_large() || r->is_large_pointer_bearing()) {
      ct->clear_range(r->bottom(), r->end());
    }
    used_old_bytes += r->used_bytes();
    live_old_bytes += (r->live_bytes() > 0 && r->live_bytes() <= r->used_bytes())
                      ? r->live_bytes()
                      : r->used_bytes();
  };
  rm->regions_do(finalize_old);

  ScavengableNMethods::prune_nmethods_not_into_young();

  if (eager_disclaim) {
    rm->disclaim_all_warm_granules_at_safepoint();
  }
  bool shrunk = rm->shrink_committed_frontiers(MinHeapSize);

  // Disclaim mark bitmap immediately on forced/idle GC, or defer post-safepoint.
  if (eager_disclaim) {
    _heap->mark_bitmap()->disclaim_after_gc();
  } else {
    rm->schedule_bitmap_disclaim();
  }

  COMPILER2_PRESENT(DerivedPointerTable::update_pointers());
  CodeCache::arm_all_nmethods();
  MetaspaceGC::compute_new_size();
  MetaspaceUtils::print_metaspace_change(meta_before);

  jlong pause_ns = os::javaTimeNanos() - pause_start_ns;
  _heap->update_after_full_gc(live_old_bytes, used_old_bytes, old_used_before, shrunk, is_idle, pause_ns);
  _heap->resize_all_tlabs();
  if (VerifyAfterGC) {
    Universe::verify("After GC");
  }

  size_t used_after = _heap->used();
  size_t cap_after  = _heap->capacity();
  log_info(gc)("%s (%s) %zuM->%zuM(%zuM) [live=%zuM comm=%zuM]",
               gc_title, used_tier2 ? "Tier2-Compact" : "Tier1-Evac",
               used_before / M, used_after / M, cap_after / M,
               live_old_bytes / M, rm->committed_capacity_bytes() / M);

  timer->register_gc_end();
  _heap->gc_tracer()->report_gc_end(timer->gc_end(), timer->time_partitions());
}
