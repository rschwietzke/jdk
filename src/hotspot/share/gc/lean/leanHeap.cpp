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

#include "classfile/classLoaderDataGraph.hpp"
#include "code/codeCache.hpp"
#include "compiler/oopMap.hpp"
#include "gc/lean/leanFullGC.hpp"
#include "gc/lean/leanHeap.hpp"
#include "gc/lean/leanMemoryPool.hpp"
#include "gc/lean/leanVMOperations.hpp"
#include "gc/shared/barrierSetNMethod.hpp"
#include "gc/shared/cardTableBarrierSet.hpp"
#include "gc/shared/collectedHeap.inline.hpp"
#include "gc/shared/concurrentGCThread.hpp"
#include "gc/shared/continuationGCSupport.inline.hpp"
#include "gc/shared/fullGCForwarding.hpp"
#include "gc/shared/gcId.hpp"
#include "gc/shared/gcInitLogger.hpp"
#include "gc/shared/gcLocker.inline.hpp"
#include "gc/shared/gcTimer.hpp"
#include "gc/shared/gcTrace.hpp"
#include "gc/shared/gcTraceTime.inline.hpp"
#include "gc/shared/isGCActiveMark.hpp"
#include "gc/shared/oopStorageSet.inline.hpp"
#include "gc/shared/referenceProcessorPhaseTimes.hpp"
#include "gc/shared/scavengableNMethods.hpp"
#include "gc/shared/weakProcessor.hpp"
#include "gc/shared/workerThread.hpp"
#include "logging/log.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/metaspaceCounters.hpp"
#include "memory/metaspaceUtils.hpp"
#include "memory/reservedSpace.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/compressedOops.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/atomicAccess.hpp"
#include "runtime/globals_extension.hpp"
#include "runtime/init.hpp"
#include "runtime/java.hpp"
#include "runtime/mutexLocker.hpp"
#include "runtime/os.hpp"
#include "runtime/prefetch.inline.hpp"
#include "runtime/safepoint.hpp"
#include "runtime/threads.hpp"
#include "runtime/vmThread.hpp"
#include "services/memoryService.hpp"
#include "utilities/align.hpp"
#include "utilities/copy.hpp"

// ---------------------------------------------------------------------------
// Minor GC closures (1-age survivor: Eden -> To, From -> Old)
// ---------------------------------------------------------------------------

class LeanMinorRootClosure : public OopClosure {
  LeanHeap* _heap;
  template <typename T>
  void do_oop_work(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(heap_oop)) {
      oop obj = CompressedOops::decode_not_null(heap_oop);
      if (_heap->is_in_young(obj)) {
        oop new_obj = obj->is_forwarded() ? obj->forwardee()
                                          : _heap->evacuate_young(obj);
        RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
      }
    }
  }
public:
  explicit LeanMinorRootClosure(LeanHeap* heap) : _heap(heap) {}
  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

class LeanMinorCLDClosure : public CLDClosure {
  class CLDOopClosure : public OopClosure {
    LeanHeap* _heap;
  public:
    bool _has_young_oops;
    explicit CLDOopClosure(LeanHeap* heap) : _heap(heap), _has_young_oops(false) {}

    void do_oop(oop* p) override {
      oop obj = RawAccess<>::oop_load(p);
      if (obj != nullptr && _heap->is_in_young(obj)) {
        oop new_obj = obj->is_forwarded() ? obj->forwardee()
                                          : _heap->evacuate_young(obj);
        RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
        if (!_has_young_oops && _heap->is_in_young(new_obj)) {
          _has_young_oops = true;
        }
      }
    }
    void do_oop(narrowOop* p) override { ShouldNotReachHere(); }
  };

  LeanHeap* _heap;
public:
  explicit LeanMinorCLDClosure(LeanHeap* heap) : _heap(heap) {}
  void do_cld(ClassLoaderData* cld) override {
    if (!cld->has_modified_oops()) {
      return;
    }
    CLDOopClosure oop_cl(_heap);
    cld->oops_do(&oop_cl, ClassLoaderData::_claim_none, true);
    if (oop_cl._has_young_oops) {
      cld->record_modified_oops();
    }
  }
};

class LeanMinorYoungScanClosure : public BasicOopIterateClosure {
  LeanHeap* _heap;
  template <typename T>
  void do_oop_work(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(heap_oop)) {
      oop obj = CompressedOops::decode_not_null(heap_oop);
      if (_heap->is_in_young(obj)) {
        oop new_obj = obj->is_forwarded() ? obj->forwardee()
                                          : _heap->evacuate_young(obj);
        RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
      }
    }
  }
public:
  LeanMinorYoungScanClosure(LeanHeap* heap, ReferenceProcessor* rp)
    : BasicOopIterateClosure(rp), _heap(heap) {}
  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

class LeanMinorOldScanClosure : public BasicOopIterateClosure {
  LeanHeap*      _heap;
  LeanCardTable* _card_table;
  template <typename T>
  void do_oop_work(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(heap_oop)) {
      oop obj = CompressedOops::decode_not_null(heap_oop);
      if (_heap->is_in_young(obj)) {
        oop new_obj = obj->is_forwarded() ? obj->forwardee()
                                          : _heap->evacuate_young(obj);
        RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
        if (_heap->is_in_young(new_obj)) {
          _card_table->inline_write_ref_field_gc(p);
        }
      }
    }
  }
public:
  LeanMinorOldScanClosure(LeanHeap* heap, ReferenceProcessor* rp)
    : BasicOopIterateClosure(rp), _heap(heap), _card_table(heap->card_table()) {}
  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

class LeanMinorKeepAliveClosure : public OopClosure {
  LeanHeap*      _heap;
  LeanCardTable* _card_table;
  template <typename T>
  void do_oop_work(T* p) {
    oop obj = RawAccess<IS_NOT_NULL>::oop_load(p);
    if (_heap->is_in_young(obj)) {
      oop new_obj = obj->is_forwarded() ? obj->forwardee()
                                        : _heap->evacuate_young(obj);
      RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
      if (_heap->is_in_young(new_obj) && !_heap->is_in_young(p)) {
        _card_table->inline_write_ref_field_gc(p);
      }
    }
  }
public:
  explicit LeanMinorKeepAliveClosure(LeanHeap* heap)
    : _heap(heap), _card_table(heap->card_table()) {}
  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

class LeanMinorIsAliveClosure : public BoolObjectClosure {
  LeanHeap* _heap;
public:
  explicit LeanMinorIsAliveClosure(LeanHeap* heap) : _heap(heap) {}
  bool do_object_b(oop p) override {
    return !_heap->is_in_young(p) || p->is_forwarded();
  }
};

class LeanMinorAdjustWeakClosure : public OopClosure {
  LeanHeap* _heap;
public:
  explicit LeanMinorAdjustWeakClosure(LeanHeap* heap) : _heap(heap) {}
  void do_oop(oop* p) override {
    oop obj = RawAccess<IS_NOT_NULL>::oop_load(p);
    if (_heap->is_in_young(obj)) {
      assert(obj->is_forwarded(), "must be forwarded");
      RawAccess<IS_NOT_NULL>::oop_store(p, obj->forwardee());
    }
  }
  void do_oop(narrowOop* p) override { ShouldNotReachHere(); }
};

template <typename OopClosureType>
static void lean_oop_iterate_from(OopClosureType* cl, ContiguousSpace* space, HeapWord** saved_top) {
  HeapWord* p = *saved_top;
  HeapWord* t;
  const intx interval = PrefetchScanIntervalInBytes;
  do {
    t = space->top();
    while (p < t) {
      if (interval >= 0) {
        Prefetch::write(p, interval);
      }
      p += cast_to_oop(p)->oop_iterate_size(cl);
    }
  } while (t < space->top());
  *saved_top = space->top();
}

class LeanMinorEvacuateFollowersClosure : public VoidClosure {
  LeanMinorYoungScanClosure* _young_cl;
  LeanMinorOldScanClosure*   _old_cl;
  ContiguousSpace*           _to_space;
  ContiguousSpace*           _old_space;
  HeapWord**                 _to_saved_top;
  HeapWord**                 _old_saved_top;
public:
  LeanMinorEvacuateFollowersClosure(LeanMinorYoungScanClosure* young_cl,
                                    LeanMinorOldScanClosure* old_cl,
                                    ContiguousSpace* to_space,
                                    ContiguousSpace* old_space,
                                    HeapWord** to_saved_top,
                                    HeapWord** old_saved_top)
    : _young_cl(young_cl),
      _old_cl(old_cl),
      _to_space(to_space),
      _old_space(old_space),
      _to_saved_top(to_saved_top),
      _old_saved_top(old_saved_top) {}

  void do_void() override {
    do {
      lean_oop_iterate_from(_young_cl, _to_space, _to_saved_top);
      lean_oop_iterate_from(_old_cl, _old_space, _old_saved_top);
    } while (*_to_saved_top != _to_space->top());
  }
};

class LeanMinorRefProcProxyTask : public RefProcProxyTask {
  BoolObjectClosure& _is_alive;
  OopClosure&        _keep_alive;
  VoidClosure&       _complete_gc;
public:
  LeanMinorRefProcProxyTask(BoolObjectClosure& is_alive,
                            OopClosure& keep_alive,
                            VoidClosure& complete_gc)
    : RefProcProxyTask("LeanMinorRefProcProxyTask", 1),
      _is_alive(is_alive),
      _keep_alive(keep_alive),
      _complete_gc(complete_gc) {}

  void work(uint worker_id) override {
    BarrierEnqueueDiscoveredFieldClosure enqueue;
    _rp_task->rp_work(worker_id, &_is_alive, &_keep_alive, &enqueue, &_complete_gc);
  }
};

class LeanIsScavengable : public BoolObjectClosure {
public:
  bool do_object_b(oop obj) override {
    return LeanHeap::heap()->is_in_young(obj);
  }
};
static LeanIsScavengable _lean_is_scavengable;

// ---------------------------------------------------------------------------
// LeanServiceThread (0% CPU sleeping thread for idle shrink & native trim)
// ---------------------------------------------------------------------------

class LeanServiceThread : public ConcurrentGCThread {
  LeanHeap* _heap;
  Monitor   _monitor;

protected:
  void run_service() override {
    while (!should_terminate()) {
      {
        MonitorLocker ml(&_monitor, Mutex::_no_safepoint_check_flag);
        if (should_terminate()) {
          break;
        }
        uint interval_ms = AtomicAccess::load(&LeanPeriodicFullGCIntervalMs);
        jlong wait_ms = (interval_ms > 0)
                        ? clamp((jlong)interval_ms / 4, (jlong)100, (jlong)500)
                        : (jlong)500;
        ml.wait(wait_ms);
      }
      if (should_terminate()) {
        break;
      }
      if (!is_init_completed()) {
        continue;
      }
      _heap->service_tick();
    }
  }

  void stop_service() override {
    MonitorLocker ml(&_monitor, Mutex::_no_safepoint_check_flag);
    ml.notify_all();
  }

public:
  explicit LeanServiceThread(LeanHeap* heap)
    : ConcurrentGCThread(),
      _heap(heap),
      _monitor(Mutex::nosafepoint, "LeanGCService_lock") {
    set_name("LeanGC Service");
    create_and_start();
  }
};

// ---------------------------------------------------------------------------
// LeanHeap implementation
// ---------------------------------------------------------------------------

LeanHeap::LeanHeap() :
  CollectedHeap(),
  _surv0_space(nullptr),
  _surv1_space(nullptr),
  _from_space(nullptr),
  _to_space(nullptr),
  _eden_space(nullptr),
  _old_space(nullptr),
  _survivor_bytes(512 * K),
  _eden_min_bytes(512 * K),
  _eden_max_bytes(3 * M),
  _eden_target_bytes(512 * K),
  _card_table(nullptr),
  _old_bot(nullptr),
  _workers(nullptr),
  _service_thread(nullptr),
  _young_ref_processor(nullptr),
  _minor_gc_timer(nullptr),
  _minor_manager(new GCMemoryManager("Lean Minor")),
  _full_manager(new GCMemoryManager("Lean Full")),
  _nursery_pool(nullptr),
  _old_pool(nullptr),
  _last_full_gc_time_ns(0),
  _last_minor_gc_time_ns(0),
  _last_periodic_check_ns(0),
  _last_native_trim_ns(0),
  _last_gc_activity_ns(0),
  _idle_gc_done(false),
  _trim_native_requested(false),
  _minor_gcs_since_full_gc(0),
  _commit_granularity(64 * K),
  _old_gc_threshold(1 * M),
  _old_used_at_periodic_check(0),
  _last_gc_end_ns(0),
  _minor_gc_time_ns_since_full(0),
  _gc_cpu_debt_ns(0),
  _gc_cpu_ewma(0.0),
  _adaptive_headroom_mult(1.0),
  _last_seen_soft_max_heap_size(0),
  _last_full_gc_duration_ns(0),
  _last_headroom_decay_ns(0) {
  GCLocker::initialize();
}

LeanHeap* LeanHeap::heap() {
  return named_heap<LeanHeap>(CollectedHeap::Lean);
}

size_t LeanHeap::align_commit(size_t bytes) const {
  return align_up(bytes, _commit_granularity);
}

jint LeanHeap::initialize() {
  _commit_granularity = MAX2(os::vm_page_size(), (size_t)(64 * K));

  size_t total_reserved = align_up(MaxHeapSize, HeapAlignment);
  if (total_reserved < 2 * HeapAlignment) {
    total_reserved = 2 * HeapAlignment;
  }

  ReservedHeapSpace heap_rs = Universe::reserve_heap(total_reserved, HeapAlignment);
  if (!heap_rs.is_reserved()) {
    vm_shutdown_during_initialization("Could not reserve enough space for LeanGC object heap");
    return JNI_ENOMEM;
  }

  initialize_reserved_region(heap_rs);

  size_t young_res_bytes = align_up((size_t)LeanNurseryMaxSize, HeapAlignment);
  if (young_res_bytes >= total_reserved) {
    young_res_bytes = HeapAlignment;
  }
  size_t old_res_bytes = total_reserved - young_res_bytes;

  ReservedSpace young_rs = heap_rs.first_part(young_res_bytes, HeapAlignment);
  ReservedSpace old_rs   = heap_rs.last_part(young_res_bytes, HeapAlignment);

  _young_reserved = MemRegion((HeapWord*)young_rs.base(), young_res_bytes / HeapWordSize);
  _old_reserved   = MemRegion((HeapWord*)old_rs.base(), old_res_bytes / HeapWordSize);

  _card_table = new LeanCardTable(_reserved, _old_reserved.start());
  _card_table->initialize(young_rs.base(), old_rs.base());

  CardTableBarrierSet* bs = new CardTableBarrierSet(_card_table);
  BarrierSet::set_barrier_set(bs);

  // Partition young: [surv0 | surv1 | dynamic eden] within the same LeanNurseryMaxSize cap.
  if (young_res_bytes >= 8 * M) {
    _survivor_bytes = align_commit((size_t)(1 * M));
  } else if (young_res_bytes >= 4 * M) {
    _survivor_bytes = align_commit((size_t)(512 * K));
  } else {
    _survivor_bytes = align_commit((size_t)(256 * K));
  }
  _eden_max_bytes = young_res_bytes - 2 * _survivor_bytes;
  _eden_min_bytes = MIN2(align_commit((size_t)LeanNurseryMinSize), _eden_max_bytes);
  _eden_target_bytes = _eden_min_bytes;

  size_t init_young = 2 * _survivor_bytes + _eden_min_bytes;
  size_t default_init_old = MIN2(align_commit((size_t)(1 * M)), old_res_bytes);
  size_t init_old = default_init_old;
  if ((FLAG_IS_CMDLINE(InitialHeapSize) || FLAG_IS_CMDLINE(MinHeapSize)) &&
      InitialHeapSize > init_young) {
    init_old = clamp(align_commit(InitialHeapSize - init_young), default_init_old, old_res_bytes);
  }

  if (!_young_vs.initialize(young_rs, init_young)) {
    vm_shutdown_during_initialization("Could not commit initial LeanGC young space");
    return JNI_ENOMEM;
  }
  if (!_old_vs.initialize(old_rs, init_old)) {
    vm_shutdown_during_initialization("Could not commit initial LeanGC old space");
    return JNI_ENOMEM;
  }

  _card_table->resize_covered_region(MemRegion((HeapWord*)_young_vs.low(),
                                               _young_vs.committed_size() / HeapWordSize));
  _card_table->resize_covered_region(MemRegion((HeapWord*)_old_vs.low(),
                                               _old_vs.committed_size() / HeapWordSize));

  _old_bot = new LeanBlockOffsetTable(_old_reserved, _old_vs.committed_size() / HeapWordSize);

  HeapWord* surv0_start = (HeapWord*)_young_vs.low();
  HeapWord* surv1_start = surv0_start + (_survivor_bytes / HeapWordSize);
  HeapWord* eden_start  = surv1_start + (_survivor_bytes / HeapWordSize);
  HeapWord* eden_end    = (HeapWord*)_young_vs.high();

  _surv0_space = new ContiguousSpace();
  _surv0_space->initialize(MemRegion(surv0_start, surv1_start), SpaceDecorator::Clear);

  _surv1_space = new ContiguousSpace();
  _surv1_space->initialize(MemRegion(surv1_start, eden_start), SpaceDecorator::Clear);

  _from_space = _surv0_space;
  _to_space   = _surv1_space;

  _eden_space = new ContiguousSpace();
  _eden_space->initialize(MemRegion(eden_start, eden_end), SpaceDecorator::Clear);

  _old_space = new ContiguousSpace();
  _old_space->initialize(MemRegion((HeapWord*)_old_vs.low(),
                                   (HeapWord*)_old_vs.high()),
                         SpaceDecorator::Clear);

  _minor_gc_timer = new STWGCTimer();
  jlong now_ns = os::javaTimeNanos();
  _last_full_gc_time_ns = now_ns;
  _last_minor_gc_time_ns = now_ns;
  _last_periodic_check_ns = now_ns;
  _last_native_trim_ns = now_ns;
  _last_gc_end_ns = now_ns;
  _last_gc_activity_ns.store_relaxed(now_ns);
  _last_seen_soft_max_heap_size.store_relaxed(AtomicAccess::load(&SoftMaxHeapSize));
  _old_gc_threshold = MAX2(_old_vs.committed_size(),
                           compute_desired_old_bytes(0, 0, true /* snap_to_base */));
  _old_used_at_periodic_check = 0;

  if (LeanParallelFullGC) {
    uint n = (LeanParallelGCThreads > 0)
             ? LeanParallelGCThreads
             : MIN2((uint)os::active_processor_count(), 4u);
    if (n > 1) {
      _workers = new WorkerThreads("LeanGC Worker", n);
      _workers->initialize_workers();
      _workers->set_active_workers(n);
      log_info(gc, init)("LeanGC Parallel Full GC: Enabled (%u workers)", n);
    }
  }

  _service_thread = new LeanServiceThread(this);
  if (_service_thread->osthread() == nullptr) {
    vm_shutdown_during_initialization("Could not create LeanGC service thread");
    return JNI_ENOMEM;
  }

  GCInitLogger::print();
  log_info(gc, init)("LeanGC Policy: Headroom=%u%%, GCTimeRatio=%u, MaxGCCPU=%u%%, "
                     "MaxAdaptiveHeadroom=%zuM, SoftMaxHeapSize=%zuM",
                     LeanHeadroomPercent, GCTimeRatio, LeanMaxGCCPUPercent,
                     LeanMaxAdaptiveHeadroomSize / M, SoftMaxHeapSize / M);
  FullGCForwarding::initialize(_reserved);

  return JNI_OK;
}

void LeanHeap::post_initialize() {
  CollectedHeap::post_initialize();
  _young_ref_discoverer.set_span(_young_reserved);
  _young_ref_processor = new ReferenceProcessor(&_young_ref_discoverer);
  LeanFullGC::initialize(_workers);
  ScavengableNMethods::initialize(&_lean_is_scavengable);
}

void LeanHeap::initialize_serviceability() {
  _nursery_pool = new LeanMemoryPool(this, "Lean Nursery", true);
  _old_pool     = new LeanMemoryPool(this, "Lean Old", false);

  _minor_manager->add_pool(_nursery_pool);
  _full_manager->add_pool(_nursery_pool);
  _full_manager->add_pool(_old_pool);
}

size_t LeanHeap::capacity() const {
  return nursery_capacity() + _old_space->capacity();
}

size_t LeanHeap::used() const {
  return nursery_used() + _old_space->used();
}

size_t LeanHeap::max_capacity() const {
  return nursery_max_capacity() + _old_reserved.byte_size();
}

bool LeanHeap::is_in(const void* p) const {
  if (!is_in_reserved(p)) {
    return false;
  }
  return _eden_space->is_in(p) ||
         _from_space->is_in(p) ||
         _to_space->is_in(p) ||
         _old_space->is_in(p);
}

HeapWord* LeanHeap::old_block_start(const void* addr) const {
  HeapWord* cur = _old_bot->block_start_reaching_into_card(addr);
  while (true) {
    HeapWord* next = cur + cast_to_oop(cur)->size();
    if (next > addr) {
      return cur;
    }
    cur = next;
  }
}

oop LeanHeap::evacuate_young(oop obj) {
  assert(is_in_young(obj) && !obj->is_forwarded(), "precondition");
  Klass* klass = obj->klass();
  size_t s = obj->size_given_klass(klass);

  HeapWord* dst = nullptr;
  bool promoted = false;

  // 1-age survivor policy: objects from Eden try To-space first; objects from
  // From-space (already survived one minor GC) promote directly to Old space.
  if (is_in_eden(obj)) {
    dst = _to_space->allocate(s);
  }
  if (dst == nullptr) {
    promoted = true;
    dst = _old_space->allocate(s);
    if (dst == nullptr) {
      size_t needed = _old_space->used() + MAX2(s * HeapWordSize, _commit_granularity);
      bool expanded = expand_old_to(needed);
      guarantee(expanded, "LeanGC minor GC failed to expand old space for promotion");
      dst = _old_space->allocate(s);
    }
    guarantee(dst != nullptr, "LeanGC minor GC failed to allocate in old space");
    _old_bot->update_for_block(dst, dst + s);
  }

  if (PrefetchCopyIntervalInBytes >= 0) {
    Prefetch::write(dst, PrefetchCopyIntervalInBytes);
  }
  Copy::aligned_disjoint_words(cast_from_oop<HeapWord*>(obj), dst, s);
  oop new_obj = cast_to_oop(dst);
  ContinuationGCSupport::transform_stack_chunk(new_obj, klass);
  obj->forward_to(new_obj);
  (void)promoted;
  return new_obj;
}

// ---------------------------------------------------------------------------
// Commit / uncommit helpers
// ---------------------------------------------------------------------------

size_t LeanHeap::compute_base_eden_bytes(size_t old_live_bytes) const {
  size_t desired = (old_live_bytes * LeanNurseryPercent) / 100;
  return clamp(align_commit(desired), _eden_min_bytes, _eden_max_bytes);
}

bool LeanHeap::resize_eden_to(size_t target_eden_bytes) {
  target_eden_bytes = clamp(align_commit(target_eden_bytes), _eden_min_bytes, _eden_max_bytes);
  size_t target_young = 2 * _survivor_bytes + target_eden_bytes;
  size_t cur_young = _young_vs.committed_size();

  if (target_young == cur_young) {
    return true;
  }

  if (target_young > cur_young) {
    if (!_young_vs.expand_by(target_young - cur_young)) {
      return false;
    }
  } else {
    assert(_eden_space->is_empty(), "eden must be empty to shrink");
    _young_vs.shrink_by(cur_young - target_young);
  }

  _card_table->resize_covered_region(MemRegion((HeapWord*)_young_vs.low(),
                                               _young_vs.committed_size() / HeapWordSize));
  _eden_space->set_end((HeapWord*)_young_vs.high());
  return true;
}

void LeanHeap::adapt_eden_after_minor_gc(jlong now_ns) {
  if (!_eden_space->is_empty()) {
    return;
  }
  jlong elapsed_ms = (now_ns - _last_minor_gc_time_ns) / NANOSECS_PER_MILLISEC;
  size_t base_target = compute_base_eden_bytes(_old_space->used());

  if (elapsed_ms < 15) {
    // High allocation rate: grow Eden up toward _eden_max_bytes to avoid safepoint thrashing.
    _eden_target_bytes = MIN2(align_commit(_eden_target_bytes * 2), _eden_max_bytes);
  } else if (elapsed_ms > 50 && _eden_target_bytes > base_target) {
    // Quiet allocation rate: decay Eden back toward base target and uncommit tail pages.
    _eden_target_bytes = MAX2(base_target, align_commit((_eden_target_bytes + base_target) / 2));
  } else {
    _eden_target_bytes = MAX2(_eden_target_bytes, base_target);
  }

  resize_eden_to(_eden_target_bytes);
}

void LeanHeap::reset_eden_after_full_gc(size_t old_live_bytes) {
  if (!_eden_space->is_empty()) {
    return;
  }
  _eden_target_bytes = compute_base_eden_bytes(old_live_bytes);
  resize_eden_to(_eden_target_bytes);
}

bool LeanHeap::expand_old_to(size_t target_bytes) {
  target_bytes = MIN2(align_commit(target_bytes), _old_reserved.byte_size());
  size_t cur = _old_vs.committed_size();
  if (target_bytes <= cur) {
    return true;
  }
  size_t delta = target_bytes - cur;
  if (!_old_vs.expand_by(delta)) {
    return false;
  }
  size_t new_words = _old_vs.committed_size() / HeapWordSize;
  _old_bot->resize(new_words);
  _card_table->resize_covered_region(MemRegion((HeapWord*)_old_vs.low(), new_words));
  _old_space->set_end((HeapWord*)_old_vs.high());
  return true;
}

void LeanHeap::shrink_old_to(size_t target_bytes) {
  size_t max_old = _old_reserved.byte_size();
  size_t min_needed = MIN2(align_commit(MAX2(_old_space->used(), _commit_granularity)), max_old);
  target_bytes = clamp(align_commit(target_bytes), min_needed, max_old);
  size_t cur = _old_vs.committed_size();
  if (target_bytes >= cur) {
    return;
  }
  size_t delta = cur - target_bytes;
  _old_vs.shrink_by(delta);
  size_t new_words = _old_vs.committed_size() / HeapWordSize;
  _old_space->set_end((HeapWord*)_old_vs.high());
  _old_bot->resize(new_words);
  _card_table->resize_covered_region(MemRegion((HeapWord*)_old_vs.low(), new_words));
}

void LeanHeap::ensure_old_capacity_for_compaction(size_t live_words) {
  size_t needed_bytes = align_commit(live_words * HeapWordSize);
  if (needed_bytes > _old_vs.committed_size()) {
    expand_old_to(needed_bytes);
  }
  if (needed_bytes > _old_vs.committed_size() && _eden_space->capacity() < _eden_max_bytes) {
    resize_eden_to(_eden_max_bytes);
  }
}

static inline size_t lean_saturating_sub(size_t a, size_t b) {
  return (a > b) ? (a - b) : 0;
}

static inline size_t lean_saturating_add(size_t a, size_t b) {
  return (a > max_uintx - b) ? max_uintx : (a + b);
}

void LeanHeap::update_gc_cpu_bucket(jlong gc_start_ns, jlong gc_end_ns) {
  const jlong gc_ns = MAX2((jlong)0, gc_end_ns - gc_start_ns);
  const jlong mut_ns = (_last_gc_end_ns > 0 && gc_start_ns > _last_gc_end_ns)
                       ? (gc_start_ns - _last_gc_end_ns) : 0;

  // Recompute credit ratio from live MANAGEABLE LeanMaxGCCPUPercent (range 10..95).
  // Equilibrium when credit == debit:
  //   mut_ns * (max_pct / (100 - max_pct)) == gc_ns
  //   <=> gc_ns / (gc_ns + mut_ns) == max_pct / 100.
  const uint max_pct = clamp(AtomicAccess::load(&LeanMaxGCCPUPercent), 10u, 95u);
  const double credit_ratio = (double)max_pct / (double)(100u - max_pct);
  const double credit_d = (double)mut_ns * credit_ratio;

  // Compute in double to prevent signed 64-bit overflow on very long pauses/idle intervals.
  double debt_d = (double)_gc_cpu_debt_ns + (double)gc_ns - credit_d;
  if (debt_d <= 0.0) {
    _gc_cpu_debt_ns = 0;
  } else if (debt_d >= (double)GcCpuBucketMaxNs) {
    _gc_cpu_debt_ns = GcCpuBucketMaxNs;
  } else {
    _gc_cpu_debt_ns = (jlong)debt_d;
  }
  _last_gc_end_ns = gc_end_ns;
}

void LeanHeap::record_minor_gc_timing(jlong gc_start_ns, jlong gc_end_ns) {
  const jlong gc_ns = MAX2((jlong)0, gc_end_ns - gc_start_ns);
  _minor_gc_time_ns_since_full += gc_ns;
  update_gc_cpu_bucket(gc_start_ns, gc_end_ns);
}

void LeanHeap::record_full_gc_timing(jlong gc_start_ns,
                                     jlong gc_end_ns,
                                     bool is_idle,
                                     bool is_explicit) {
  const jlong full_gc_ns = MAX2((jlong)0, gc_end_ns - gc_start_ns);
  if (is_idle) {
    _gc_cpu_ewma = 0.0;
    _gc_cpu_debt_ns = 0;
    _minor_gc_time_ns_since_full = 0;
    _last_full_gc_duration_ns = 0;
    _last_gc_end_ns = gc_end_ns;
    return;
  }

  if (is_explicit) {
    // Explicit System.gc() / jcmd GC.run: apply mutator credit earned before this
    // call without debiting user-forced GC pause time into the thrash guard.
    update_gc_cpu_bucket(gc_start_ns, gc_start_ns);
    _minor_gc_time_ns_since_full = 0;
    _last_full_gc_duration_ns = 0;
    _last_gc_end_ns = gc_end_ns;
    return;
  }

  update_gc_cpu_bucket(gc_start_ns, gc_end_ns);

  const jlong cycle_gc_ns = _minor_gc_time_ns_since_full + full_gc_ns;
  jlong cycle_wall_ns = (_last_full_gc_time_ns > 0 && gc_end_ns > _last_full_gc_time_ns)
                        ? (gc_end_ns - _last_full_gc_time_ns)
                        : cycle_gc_ns;
  cycle_wall_ns = MAX2(cycle_wall_ns, cycle_gc_ns);
  const double gc_frac = (cycle_wall_ns > 0)
                         ? clamp((double)cycle_gc_ns / (double)cycle_wall_ns, 0.0, 1.0)
                         : 0.0;
  _gc_cpu_ewma = 0.5 * _gc_cpu_ewma + 0.5 * gc_frac;
  _minor_gc_time_ns_since_full = 0;
  _last_full_gc_duration_ns = full_gc_ns;
}

double LeanHeap::live_gc_cpu_frac(jlong now_ns) const {
  if (_last_full_gc_time_ns <= 0 || now_ns <= _last_full_gc_time_ns) {
    return _gc_cpu_ewma;
  }
  const jlong gc_ns = _last_full_gc_duration_ns + _minor_gc_time_ns_since_full;
  const jlong wall_ns = MAX2(now_ns - _last_full_gc_time_ns, gc_ns);
  return (wall_ns > 0) ? clamp((double)gc_ns / (double)wall_ns, 0.0, 1.0) : 0.0;
}

bool LeanHeap::is_thrash_guard_active() const {
  if (_gc_cpu_debt_ns >= GcCpuBucketMaxNs) {
    return true;
  }
  const uint max_pct = clamp(AtomicAccess::load(&LeanMaxGCCPUPercent), 10u, 95u);
  const double max_frac = (double)max_pct / 100.0;
  if (_gc_cpu_ewma < max_frac) {
    return false;
  }
  if (_last_full_gc_time_ns > 0 && _minor_gcs_since_full_gc >= 1 &&
      live_gc_cpu_frac(os::javaTimeNanos()) < max_frac) {
    return false;
  }
  return true;
}

void LeanHeap::decay_adaptive_headroom_after_minor_gc(jlong now_ns) {
  if (_adaptive_headroom_mult <= 1.0) {
    return;
  }
  const uint periodic_ms = AtomicAccess::load(&LeanPeriodicFullGCIntervalMs);
  const jlong interval_ms = (periodic_ms > 0) ? MAX2((jlong)250, (jlong)periodic_ms) : (jlong)1000;
  const jlong interval_ns = interval_ms * NANOSECS_PER_MILLISEC;
  const jlong last_ns = MAX2(_last_full_gc_time_ns, _last_headroom_decay_ns);
  if (last_ns > 0 && (now_ns - last_ns) < interval_ns) {
    return;
  }
  const double target_gc_frac = 1.0 / (1.0 + (double)GCTimeRatio);
  const double live_frac = live_gc_cpu_frac(now_ns);
  if (live_frac >= target_gc_frac * 0.5) {
    return;
  }
  _last_headroom_decay_ns = now_ns;
  _gc_cpu_ewma = 0.5 * _gc_cpu_ewma + 0.5 * live_frac;
  _adaptive_headroom_mult = MAX2(1.0, (1.0 + _adaptive_headroom_mult) * 0.5);
  if (_adaptive_headroom_mult < 1.05) {
    _adaptive_headroom_mult = 1.0;
  }
  const size_t target_old = compute_desired_old_bytes(_old_space->used(), 0, false);
  if (target_old < _old_vs.committed_size()) {
    shrink_old_to(target_old);
    _old_gc_threshold = _old_vs.committed_size();
    _trim_native_requested.store_relaxed(true);
  }
}

void LeanHeap::update_adaptive_headroom_mult(bool snap_to_base) {
  if (snap_to_base) {
    _adaptive_headroom_mult = 1.0;
    return;
  }

  // Standard HotSpot GCTimeRatio semantics: target GC time fraction = 1 / (1 + GCTimeRatio).
  // LeanArguments::initialize() sets ergonomic default GCTimeRatio = 9 (10% GC CPU target).
  // GCTimeRatio == 0 => target_gc_frac == 1.0 (never expands adaptive headroom).
  const double target_gc_frac = 1.0 / (1.0 + (double)GCTimeRatio);
  constexpr double MaxAdaptiveMult = 5.0;

  if (_gc_cpu_ewma > target_gc_frac) {
    const double ratio = _gc_cpu_ewma / target_gc_frac;
    const double step = clamp(ratio, 1.25, 2.0);
    _adaptive_headroom_mult = MIN2(_adaptive_headroom_mult * step, MaxAdaptiveMult);
  } else if (_gc_cpu_ewma < target_gc_frac * 0.5) {
    _adaptive_headroom_mult = MAX2(1.0, (1.0 + _adaptive_headroom_mult) * 0.5);
  }
}

size_t LeanHeap::compute_desired_old_bytes(size_t old_live_bytes,
                                           size_t extra_needed_bytes,
                                           bool snap_to_base) const {
  const size_t min_hr   = AtomicAccess::load(&LeanMinHeadroomSize);
  const size_t max_hr   = MAX2(min_hr, AtomicAccess::load(&LeanMaxHeadroomSize));
  const uint   hr_pct   = clamp(AtomicAccess::load(&LeanHeadroomPercent), 1u, 100u);
  const size_t eden_cap = _eden_space->capacity();
  const size_t max_old  = _old_reserved.byte_size();

  // Step 1: Base headroom (overflow-safe percentage, clamped to [min_hr, max_hr], >= eden).
  const size_t base_pct_hr = (old_live_bytes / 100) * hr_pct +
                             ((old_live_bytes % 100) * hr_pct) / 100;
  size_t base_hr = clamp(base_pct_hr, min_hr, max_hr);
  base_hr = MAX2(base_hr, eden_cap);

  // Step 2: Adaptive headroom for GCTimeRatio (skipped when snap_to_base is true).
  size_t headroom = base_hr;
  if (!snap_to_base && _adaptive_headroom_mult > 1.0) {
    // Ensure base_hr <= max_adaptive_hr even if eden_cap > LeanMaxAdaptiveHeadroomSize.
    const size_t max_adaptive_hr = MAX2(base_hr, AtomicAccess::load(&LeanMaxAdaptiveHeadroomSize));
    const double scaled_d = (double)old_live_bytes * ((double)hr_pct / 100.0) * _adaptive_headroom_mult;
    const size_t adaptive_hr = (scaled_d >= (double)max_adaptive_hr)
                               ? max_adaptive_hr
                               : (size_t)scaled_d;
    headroom = clamp(adaptive_hr, base_hr, max_adaptive_hr);
  }

  // Step 3: OS available-memory smooth pressure ramp & SoftMaxHeapSize (GOMEMLIMIT) ceiling.
  physical_memory_size_type avail = 0;
  if (os::available_memory(avail)) {
    if (avail >= 128 * M) {
      // Plentiful RAM: cap adaptive expansion above base_hr to 25% of free RAM.
      if (headroom > base_hr) {
        const size_t avail_cap = (size_t)(avail / 4);
        headroom = MIN2(headroom, MAX2(base_hr, avail_cap));
      }
    } else if (avail >= 64 * M) {
      // Smooth pressure ramp [64 MiB, 128 MiB): disallow adaptive expansion and
      // linearly taper base_hr down toward min_hr as avail approaches 64 MiB.
      const size_t clamped_base = MIN2(headroom, base_hr);
      if (clamped_base > min_hr) {
        const size_t span = clamped_base - min_hr;
        const size_t frac_num = (size_t)(avail - 64 * M);
        headroom = min_hr + (size_t)(((double)span * (double)frac_num) / (double)(64 * M));
      } else {
        headroom = clamped_base;
      }
    } else {
      // Memory-pressure zone (< 64 MiB): smooth taper from min_hr at 64 MiB to 0 at <= 32 MiB
      // (eliminates the previous binary cliff at 64 MiB).
      if (avail <= 32 * M) {
        headroom = 0;
      } else {
        const size_t frac_num = (size_t)(avail - 32 * M);
        headroom = (size_t)(((double)min_hr * (double)frac_num) / (double)(32 * M));
      }
    }
  }

  const size_t soft_max = AtomicAccess::load(&SoftMaxHeapSize);
  if (soft_max > 0) {
    // Saturating subtraction prevents unsigned underflow when soft_max < nursery_capacity()
    // or when live + extra exceeds soft_old_ceiling.
    size_t soft_old_ceiling = MIN2(max_old, lean_saturating_sub(soft_max, nursery_capacity()));
    soft_old_ceiling = align_down(soft_old_ceiling, _commit_granularity);
    const size_t used_base = lean_saturating_add(old_live_bytes, extra_needed_bytes);
    const size_t max_hr_under_soft = lean_saturating_sub(soft_old_ceiling, used_base);
    headroom = MIN2(headroom, max_hr_under_soft);
  }

  // Step 4: ~50% GC CPU thrash guard (overrides OS <64M clamping and SoftMaxHeapSize,
  // NEVER overrides hard -Xmx / _old_reserved.byte_size()).
  if (is_thrash_guard_active() && !snap_to_base) {
    const size_t thrash_floor = MAX2(min_hr, MAX2(eden_cap, MIN2(old_live_bytes / 10, (size_t)(16 * M))));
    headroom = MAX2(headroom, thrash_floor);
  }

  // Step 5: Align and clamp strictly to [floor_sz, max_old].
  const size_t required = lean_saturating_add(old_live_bytes, extra_needed_bytes);
  const size_t floor_sz = (required >= max_old)
                          ? max_old
                          : MIN2(align_commit(MAX2(required, _commit_granularity)), max_old);
  const size_t raw_target = lean_saturating_add(required, headroom);
  const size_t target = (raw_target >= max_old) ? max_old : align_commit(raw_target);
  return clamp(target, floor_sz, max_old);
}

void LeanHeap::resize_after_full_gc(size_t extra_needed_bytes, bool snap_to_base) {
  size_t live_bytes = _old_space->used();
  reset_eden_after_full_gc(live_bytes);

  update_adaptive_headroom_mult(snap_to_base);

  size_t target_old = compute_desired_old_bytes(live_bytes, extra_needed_bytes, snap_to_base);
  size_t cur_old = _old_vs.committed_size();
  if (target_old < cur_old) {
    shrink_old_to(target_old);
  } else if (target_old > cur_old) {
    expand_old_to(target_old);
  }
  _old_gc_threshold = _old_vs.committed_size();
  _last_seen_soft_max_heap_size.store_relaxed(AtomicAccess::load(&SoftMaxHeapSize));
  _last_periodic_check_ns = os::javaTimeNanos();
  _old_used_at_periodic_check = live_bytes;
}

// ---------------------------------------------------------------------------
// Allocation
// ---------------------------------------------------------------------------

HeapWord* LeanHeap::allocate_in_old_locked(size_t word_size, bool allow_expand) {
  assert_locked_or_safepoint(Heap_lock);
  HeapWord* res = _old_space->allocate(word_size);
  if (res == nullptr && allow_expand) {
    size_t needed = _old_space->used() + word_size * HeapWordSize;
    if (expand_old_to(needed)) {
      res = _old_space->allocate(word_size);
    }
  }
  if (res != nullptr) {
    _old_bot->update_for_block(res, res + word_size);
  }
  return res;
}

HeapWord* LeanHeap::mem_allocate_noexpand(size_t word_size, bool is_tlab, bool heap_lock_held) {
  const size_t humongous_bytes = humongous_threshold_bytes();
  if (is_tlab || word_size * HeapWordSize <= humongous_bytes) {
    HeapWord* res = _eden_space->par_allocate(word_size);
    if (res != nullptr) {
      return res;
    }
  }
  if (!is_tlab && word_size * HeapWordSize > humongous_bytes) {
    ConditionalMutexLocker ml(Heap_lock, !heap_lock_held);
    return allocate_in_old_locked(word_size, false /* allow_expand */);
  }
  return nullptr;
}

HeapWord* LeanHeap::expand_and_allocate_during_init(size_t word_size, bool is_tlab) {
  assert(Heap_lock->is_locked(), "precondition");
  if (is_tlab || word_size * HeapWordSize <= _eden_max_bytes / 2) {
    HeapWord* res = _eden_space->allocate(word_size);
    if (res != nullptr) {
      return res;
    }
    size_t needed = _eden_space->used() + word_size * HeapWordSize;
    if (needed <= _eden_max_bytes && resize_eden_to(needed)) {
      res = _eden_space->allocate(word_size);
      if (res != nullptr) {
        return res;
      }
    }
  }
  if (!is_tlab) {
    HeapWord* res = allocate_in_old_locked(word_size, true /* allow_expand */);
    if (res != nullptr) {
      _old_gc_threshold = MAX2(_old_gc_threshold,
                               compute_desired_old_bytes(_old_space->used(), 0, true /* snap_to_base */));
    }
    return res;
  }
  return nullptr;
}

HeapWord* LeanHeap::mem_allocate_work(size_t word_size, bool is_tlab) {
  HeapWord* result = nullptr;
  for (uint try_count = 1; ; ++try_count) {
    {
      bool need_lock = !is_init_completed();
      ConditionalMutexLocker locker(Heap_lock, need_lock);
      result = mem_allocate_noexpand(word_size, is_tlab, need_lock);
      if (result != nullptr) {
        break;
      }

      ConditionalMutexLocker ml_init(InitCompleted_lock, need_lock, Mutex::_no_safepoint_check_flag);
      if (!is_init_completed()) {
        result = expand_and_allocate_during_init(word_size, is_tlab);
        if (result != nullptr || is_tlab) {
          return result;
        }
      }
    }

    uint gc_count_before;
    {
      MutexLocker ml(Heap_lock);
      result = mem_allocate_noexpand(word_size, is_tlab, true /* heap_lock_held */);
      if (result != nullptr) {
        break;
      }
      gc_count_before = total_collections();
    }

    VM_LeanCollectForAllocation op(word_size, is_tlab, gc_count_before);
    VMThread::execute(&op);
    if (op.gc_succeeded()) {
      result = op.result();
      break;
    }
  }
  return result;
}

HeapWord* LeanHeap::mem_allocate(size_t size) {
  return mem_allocate_work(size, false);
}

HeapWord* LeanHeap::allocate_new_tlab(size_t min_size,
                                      size_t requested_size,
                                      size_t* actual_size) {
  size_t cap = max_tlab_size();
  size_t req = MIN2(requested_size, cap);
  req = MAX2(req, min_size);
  HeapWord* result = mem_allocate_work(req, true);
  if (result != nullptr) {
    *actual_size = req;
  }
  return result;
}

size_t LeanHeap::tlab_capacity() const {
  return _eden_space->capacity();
}

size_t LeanHeap::tlab_used() const {
  return _eden_space->used();
}

size_t LeanHeap::max_tlab_size() const {
  size_t quarter_eden = (_eden_space->capacity() / 4) / HeapWordSize;
  size_t cap = MIN2(quarter_eden, (size_t)(64 * K) / HeapWordSize);
  return MAX2(cap, ThreadLocalAllocBuffer::min_size());
}

size_t LeanHeap::unsafe_max_tlab_alloc() const {
  return _eden_space->free();
}

// ---------------------------------------------------------------------------
// GC execution
// ---------------------------------------------------------------------------

void LeanHeap::gc_prologue() {
  ensure_parsability(true);
}

void LeanHeap::gc_epilogue() {
#ifdef COMPILER2
  assert(DerivedPointerTable::is_empty(), "derived pointer present");
#endif
  resize_all_tlabs();
  MetaspaceCounters::update_performance_counters();
}

bool LeanHeap::should_do_minor_gc(size_t word_size, bool is_tlab, bool* out_is_periodic) {
  if (out_is_periodic != nullptr) {
    *out_is_periodic = false;
  }
  if (_eden_space->is_empty() && _from_space->is_empty()) {
    return false;
  }
  if (!_to_space->is_empty()) {
    return false;
  }
  if (!is_tlab && word_size * HeapWordSize > humongous_threshold_bytes()) {
    return false;
  }
  // Use the full committed headroom before triggering Full GC.
  if (_old_space->used() >= _old_gc_threshold) {
    return false;
  }
  // Safety check: ensure reserved old space can absorb worst-case promotion.
  if (_old_space->free() + _old_vs.uncommitted_size() < nursery_used()) {
    return false;
  }
  // Dynamic SoftMaxHeapSize check: if SoftMaxHeapSize was newly set or lowered
  // at runtime below current committed capacity, escalate once to Full GC to shrink.
  const size_t soft_max = AtomicAccess::load(&SoftMaxHeapSize);
  const size_t prev_soft_max = _last_seen_soft_max_heap_size.load_relaxed();
  if (soft_max > 0 && soft_max != prev_soft_max) {
    if (capacity() > soft_max) {
      if (out_is_periodic != nullptr) {
        *out_is_periodic = true; // snap adaptive headroom back toward new soft ceiling
      }
      return false;
    }
    _last_seen_soft_max_heap_size.store_relaxed(soft_max);
  } else if (soft_max == 0 && prev_soft_max != 0) {
    _last_seen_soft_max_heap_size.store_relaxed(0);
  }

  // Periodic Full GC check: if old_used barely grew over the last interval,
  // reclaim any dropped spikes regardless of configured LeanHeadroomPercent.
  // Suppressed while GC CPU thrash guard is active.
  const uint periodic_ms = AtomicAccess::load(&LeanPeriodicFullGCIntervalMs);
  if (periodic_ms > 0 &&
      !is_thrash_guard_active() &&
      _old_space->used() > 4 * M &&
      _minor_gcs_since_full_gc >= 1) {
    jlong now_ns = os::javaTimeNanos();
    jlong elapsed_ms = (now_ns - _last_periodic_check_ns) / NANOSECS_PER_MILLISEC;
    if (elapsed_ms >= (jlong)periodic_ms) {
      size_t cur_old = _old_space->used();
      size_t recent_promoted = (cur_old > _old_used_at_periodic_check)
                               ? (cur_old - _old_used_at_periodic_check) : 0;
      _last_periodic_check_ns = now_ns;
      _old_used_at_periodic_check = cur_old;
      if (recent_promoted <= MAX2((size_t)(256 * K), cur_old / 100)) {
        if (out_is_periodic != nullptr) {
          *out_is_periodic = true;
        }
        return false;
      }
    }
  }
  return true;
}

void LeanHeap::do_minor_collection(bool clear_soft_refs) {
  IsSTWGCActiveMark gc_active_mark;
  SvcGCMarker sgcm(SvcGCMarker::MINOR);
  GCIdMark gc_id_mark;
  jlong gc_start_ns = os::javaTimeNanos();
  size_t used_before = used();
  const MetaspaceCombinedStats prev_meta_stats = MetaspaceUtils::get_combined_statistics();
  GCTraceTime(Info, gc) t("Pause Young (Lean)", nullptr, gc_cause(), true);
  TraceMemoryManagerStats tmms(_minor_manager, gc_cause(), "end of minor GC");

  increment_total_collections(false);
  gc_prologue();
  COMPILER2_PRESENT(DerivedPointerTable::clear());

  HeapWord* to_saved_top  = _to_space->top();
  HeapWord* old_saved_top = _old_space->top();
  MemRegion old_before_mr = _old_space->used_region();

  _minor_gc_timer->register_gc_start();
  _young_ref_processor->start_discovery(clear_soft_refs);

  LeanMinorRootClosure      root_cl(this);
  LeanMinorCLDClosure       cld_cl(this);
  LeanMinorYoungScanClosure young_scan_cl(this, _young_ref_processor);
  LeanMinorOldScanClosure   old_scan_cl(this, _young_ref_processor);
  NMethodToOopClosure       nmethod_cl(&root_cl, NMethodToOopClosure::FixRelocations);

  // 1. Old-to-young dirty cards (re-dirties cards if target lands in To-space)
  _card_table->scan_old_to_young_refs(this, old_before_mr, &old_scan_cl);
  // 2. Modified CLDs
  ClassLoaderDataGraph::cld_do(&cld_cl);
  // 3. Threads and scavengable nmethods
  Threads::oops_do(&root_cl, nullptr);
  ScavengableNMethods::nmethods_do(&nmethod_cl);
  // 4. Strong VM roots
  OopStorageSet::strong_oops_do(&root_cl);

  // Evacuate transitive closure across To-space and newly promoted Old-space objects.
  LeanMinorEvacuateFollowersClosure evacuate_followers(&young_scan_cl,
                                                       &old_scan_cl,
                                                       _to_space,
                                                       _old_space,
                                                       &to_saved_top,
                                                       &old_saved_top);
  evacuate_followers.do_void();

  // Reference processing
  {
    LeanMinorIsAliveClosure is_alive(this);
    LeanMinorKeepAliveClosure keep_alive(this);
    ReferenceProcessorPhaseTimes pt(_minor_gc_timer, _young_ref_processor->max_num_queues());
    LeanMinorRefProcProxyTask task(is_alive, keep_alive, evacuate_followers);
    _young_ref_processor->process_discovered_references(task, nullptr, pt);

    LeanMinorAdjustWeakClosure adjust_weak(this);
    WeakProcessor::weak_oops_do(&is_alive, &adjust_weak);
  }

  _eden_space->clear(SpaceDecorator::DontMangle);
  _from_space->clear(SpaceDecorator::DontMangle);
  swap(_from_space, _to_space);
  assert(_to_space->is_empty(), "to-space must be empty after swap");

  prune_scavengable_nmethods();

  _minor_gc_timer->register_gc_end();
  COMPILER2_PRESENT(DerivedPointerTable::update_pointers());

  _minor_gcs_since_full_gc++;
  jlong now_ns = os::javaTimeNanos();
  record_minor_gc_timing(gc_start_ns, now_ns);
  adapt_eden_after_minor_gc(now_ns);
  decay_adaptive_headroom_after_minor_gc(now_ns);
  _last_minor_gc_time_ns = now_ns;
  _last_gc_activity_ns.store_relaxed(now_ns);
  _idle_gc_done.store_relaxed(false);

  log_info(gc, heap)("Lean Minor: %zuM->%zuM(%zuM) [eden=%zuK,surv=%zuK]",
                     used_before / M, used() / M, capacity() / M,
                     _eden_space->capacity() / K, _from_space->used() / K);
  MetaspaceUtils::print_metaspace_change(prev_meta_stats);
  MemoryService::track_memory_usage();
  gc_epilogue();
}

void LeanHeap::do_full_collection_internal(bool clear_all_soft_refs,
                                           bool force_full_compact,
                                           size_t extra_needed_bytes,
                                           bool is_idle,
                                           bool is_periodic) {
  IsSTWGCActiveMark gc_active_mark;
  SvcGCMarker sgcm(SvcGCMarker::FULL);
  GCIdMark gc_id_mark;
  jlong gc_start_ns = os::javaTimeNanos();
  size_t used_before = used();
  size_t cap_before  = capacity();
  const MetaspaceCombinedStats prev_meta_stats = MetaspaceUtils::get_combined_statistics();
  GCTraceTime(Info, gc) t("Pause Full (Lean)", nullptr, gc_cause(), true);
  TraceMemoryManagerStats tmms(_full_manager, gc_cause(), "end of major GC");

  increment_total_collections(true);
  gc_prologue();
  COMPILER2_PRESENT(DerivedPointerTable::clear());
  CodeCache::on_gc_marking_cycle_start();

  STWGCTimer* gc_timer = LeanFullGC::gc_timer();
  gc_timer->register_gc_start();
  SerialOldTracer* gc_tracer = LeanFullGC::gc_tracer();
  gc_tracer->report_gc_start(gc_cause(), gc_timer->gc_start());

  pre_full_gc_dump(gc_timer);
  LeanFullGC::invoke_at_safepoint(clear_all_soft_refs, force_full_compact);
  post_full_gc_dump(gc_timer);

  gc_timer->register_gc_end();
  gc_tracer->report_gc_end(gc_timer->gc_end(), gc_timer->time_partitions());

  CodeCache::arm_all_nmethods();
  COMPILER2_PRESENT(DerivedPointerTable::update_pointers());

  // Update GC CPU accounting BEFORE resizing so adaptive headroom & thrash guard
  // react immediately to this Full GC cycle.
  jlong gc_end_ns = os::javaTimeNanos();
  const bool is_explicit = GCCause::is_user_requested_gc(_gc_cause);
  const bool snap_to_base = is_idle || is_periodic || is_explicit ||
                            (_gc_cause == GCCause::_lean_periodic_collection);
  record_full_gc_timing(gc_start_ns, gc_end_ns, is_idle, is_explicit);
  _minor_gcs_since_full_gc = 0;

  // Immediately shrink/uncommit (or expand adaptively) old & eden.
  resize_after_full_gc(extra_needed_bytes, snap_to_base);
  MetaspaceGC::compute_new_size();

  jlong now_ns = os::javaTimeNanos();
  _last_full_gc_time_ns = now_ns;
  _last_headroom_decay_ns = now_ns;
  _last_minor_gc_time_ns = now_ns;
  _last_gc_end_ns = now_ns;
  _last_gc_activity_ns.store_relaxed(now_ns);
  _idle_gc_done.store_relaxed(is_idle);
  if (is_idle || capacity() < cap_before) {
    _trim_native_requested.store_relaxed(true);
  }

  log_info(gc, heap)("Lean Full: %zuM(%zuM)->%zuM(%zuM)",
                     used_before / M, cap_before / M, used() / M, capacity() / M);
  log_debug(gc, ergo)("LeanGC sizing: live=%zuK old_cap=%zuK soft_max=%zuK "
                      "gc_cpu=%.1f%% mult=%.2fx thrash=%s snap=%s",
                      old_used() / K, old_capacity() / K,
                      AtomicAccess::load(&SoftMaxHeapSize) / K,
                      _gc_cpu_ewma * 100.0, _adaptive_headroom_mult,
                      is_thrash_guard_active() ? "on" : "off",
                      snap_to_base ? "yes" : "no");
  MetaspaceUtils::print_metaspace_change(prev_meta_stats);
  MemoryService::track_memory_usage();
  gc_epilogue();
}

void LeanHeap::do_idle_full_collection() {
  do_full_collection_internal(false /* clear_all_soft_refs */,
                              true  /* force_full_compact */,
                              0     /* extra_needed_bytes */,
                              true  /* is_idle */);
}

void LeanHeap::service_tick() {
  if ((_service_thread != nullptr && _service_thread->should_terminate()) ||
      SafepointSynchronize::is_at_safepoint()) {
    return;
  }

  jlong now_ns = os::javaTimeNanos();
  uint interval_ms = AtomicAccess::load(&LeanPeriodicFullGCIntervalMs);
  const size_t soft_max = AtomicAccess::load(&SoftMaxHeapSize);
  if (soft_max > 0 && soft_max != _last_seen_soft_max_heap_size.load_relaxed()) {
    MutexLocker ml(Heap_lock);
    if (!CollectedHeap::is_shutting_down() && capacity() > soft_max) {
      _idle_gc_done.store_relaxed(false);
    }
  }

  // 1. True-idle Full GC: if no GC has happened for max(200ms, interval),
  // compact and uncommit once so completely idle JVMs return memory to the OS.
  if (interval_ms > 0 && !_idle_gc_done.load_relaxed()) {
    jlong idle_delay_ms = MAX2((jlong)200, (jlong)interval_ms);
    jlong last_ns = _last_gc_activity_ns.load_relaxed();
    jlong elapsed_ms = (now_ns - last_ns) / NANOSECS_PER_MILLISEC;
    if (elapsed_ms >= idle_delay_ms) {
      uint gc_count_before;
      size_t cur_old;
      size_t cur_young;
      size_t cur_cap;
      {
        MutexLocker ml(Heap_lock);
        if (CollectedHeap::is_shutting_down()) {
          return;
        }
        gc_count_before = total_collections();
        cur_old = _old_space->used();
        cur_young = nursery_used();
        cur_cap = capacity();
      }
      if (cur_old > 2 * M || cur_young > 1 * M || (soft_max > 0 && cur_cap > soft_max)) {
        VM_LeanIdleCollect op(gc_count_before);
        VMThread::execute(&op);
        if (op.executed()) {
          now_ns = os::javaTimeNanos();
        }
      } else {
        _idle_gc_done.store_relaxed(true);
        _trim_native_requested.store_relaxed(true);
      }
    }
  }

  // 2. Post-shrink native C-heap trim (glibc malloc_trim(0)) safely outside safepoints.
  if (_trim_native_requested.load_relaxed() &&
      os::can_trim_native_heap() &&
      (_service_thread == nullptr || !_service_thread->should_terminate()) &&
      !SafepointSynchronize::is_at_safepoint()) {
    jlong since_trim_ms = (now_ns - _last_native_trim_ns) / NANOSECS_PER_MILLISEC;
    if (_idle_gc_done.load_relaxed() || since_trim_ms >= 2000) {
      {
        MutexLocker ml(Heap_lock);
        if (CollectedHeap::is_shutting_down()) {
          return;
        }
      }
      _trim_native_requested.store_relaxed(false);
      _last_native_trim_ns = now_ns;
      os::trim_native_heap();
      log_debug(gc, heap)("LeanGC: trimmed native C-heap");
    }
  }
}

void LeanHeap::stop() {
  if (_service_thread != nullptr) {
    _service_thread->stop();
  }
}

void LeanHeap::do_full_collection(bool clear_all_soft_refs) {
  do_full_collection_internal(clear_all_soft_refs, true /* force_full_compact */, 0);
}

HeapWord* LeanHeap::satisfy_failed_allocation(size_t word_size, bool is_tlab) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");
  bool clear_soft = GCCause::should_clear_all_soft_refs(_gc_cause);
  size_t req_bytes = word_size * HeapWordSize;

  bool is_periodic = false;
  if (should_do_minor_gc(word_size, is_tlab, &is_periodic)) {
    do_minor_collection(clear_soft);
    HeapWord* res = _eden_space->allocate(word_size);
    if (res == nullptr && !is_tlab && req_bytes <= humongous_threshold_bytes()) {
      size_t needed_eden = _eden_space->used() + req_bytes;
      if (needed_eden <= _eden_max_bytes && resize_eden_to(MAX2(_eden_target_bytes, needed_eden))) {
        res = _eden_space->allocate(word_size);
      }
    }
    if (res != nullptr) {
      return res;
    }
  }

  size_t extra_old = (!is_tlab && req_bytes > humongous_threshold_bytes()) ? req_bytes : 0;
  do_full_collection_internal(clear_soft, false /* force_full_compact */, extra_old,
                              false /* is_idle */, is_periodic);

  HeapWord* res = nullptr;
  if (is_tlab || req_bytes <= humongous_threshold_bytes()) {
    res = _eden_space->allocate(word_size);
    if (res == nullptr && !is_tlab) {
      res = allocate_in_old_locked(word_size, true);
    }
  } else {
    res = allocate_in_old_locked(word_size, true);
  }
  if (res != nullptr) {
    return res;
  }

  // Last-resort emergency Full GC: clear all soft refs + zero dense prefix.
  do_full_collection_internal(true /* clear_all_soft_refs */, true /* force_full_compact */, req_bytes);
  if (is_tlab) {
    res = _eden_space->allocate(word_size);
  } else {
    if (req_bytes <= humongous_threshold_bytes()) {
      res = _eden_space->allocate(word_size);
    }
    if (res == nullptr) {
      res = allocate_in_old_locked(word_size, true);
    }
  }
  return res;
}

void LeanHeap::collect_at_safepoint(bool full) {
  bool clear_soft = GCCause::should_clear_all_soft_refs(_gc_cause);
  bool is_periodic = false;
  if (!full) {
    bool force_young = (_gc_cause == GCCause::_wb_young_gc) &&
                       _to_space->is_empty() &&
                       (_old_space->free() + _old_vs.uncommitted_size() >= nursery_used());
    if (force_young || should_do_minor_gc(1, true, &is_periodic)) {
      do_minor_collection(clear_soft);
      return;
    }
  }
  do_full_collection_internal(clear_soft, true /* force_full_compact */, 0,
                              false /* is_idle */, is_periodic);
}

void LeanHeap::collect(GCCause::Cause cause) {
  uint gc_count_before;
  uint full_gc_count_before;
  {
    MutexLocker ml(Heap_lock);
    gc_count_before = total_collections();
    full_gc_count_before = total_full_collections();
  }
  bool full = (cause != GCCause::_wb_young_gc);
  VM_LeanGCCollect op(full, gc_count_before, full_gc_count_before, cause);
  VMThread::execute(&op);
}

void LeanHeap::register_nmethod(nmethod* nm) {
  ScavengableNMethods::register_nmethod(nm);
  BarrierSetNMethod* bs_nm = BarrierSet::barrier_set()->barrier_set_nmethod();
  bs_nm->disarm(nm);
}

void LeanHeap::unregister_nmethod(nmethod* nm) {
  ScavengableNMethods::unregister_nmethod(nm);
}

void LeanHeap::verify_nmethod(nmethod* nm) {
  ScavengableNMethods::verify_nmethod(nm);
}

void LeanHeap::prune_scavengable_nmethods() {
  ScavengableNMethods::prune_nmethods_not_into_young();
}

void LeanHeap::prune_unlinked_nmethods() {
  ScavengableNMethods::prune_unlinked_nmethods();
}

void LeanHeap::object_iterate(ObjectClosure* cl) {
  _eden_space->object_iterate(cl);
  _from_space->object_iterate(cl);
  _old_space->object_iterate(cl);
}

class LeanVerifyRefsClosure : public BasicOopIterateClosure {
  const LeanHeap*      _heap;
  const LeanCardTable* _card_table;
  HeapWord*            _cur_obj;
  bool                 _check_cards;
  bool                 _is_obj_array;

  template <typename T>
  void check_field(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(heap_oop)) {
      oop target = CompressedOops::decode_not_null(heap_oop);
      guarantee(_heap->is_in(target),
                "Object " PTR_FORMAT " field " PTR_FORMAT " points to invalid oop " PTR_FORMAT,
                p2i(_cur_obj), p2i(p), p2i(target));
      if (_check_cards && _heap->is_in_young(target)) {
        const bool field_card_dirty = !_card_table->is_clean(_card_table->byte_for(p));
        const bool obj_card_dirty   = !_is_obj_array &&
                                      !_card_table->is_clean(_card_table->byte_for(_cur_obj));
        guarantee(field_card_dirty || obj_card_dirty,
                  "Clean card for old->young reference in %s " PTR_FORMAT " field " PTR_FORMAT " -> " PTR_FORMAT,
                  _is_obj_array ? "objArray" : "instance", p2i(_cur_obj), p2i(p), p2i(target));
      }
    }
  }
public:
  LeanVerifyRefsClosure(const LeanHeap* heap, const LeanCardTable* ct, bool check_cards)
    : _heap(heap), _card_table(ct), _cur_obj(nullptr), _check_cards(check_cards), _is_obj_array(false) {}

  void set_current_object(HeapWord* addr, oop obj) {
    _cur_obj = addr;
    _is_obj_array = obj->is_objArray();
  }

  void do_oop(oop* p) override       { check_field(p); }
  void do_oop(narrowOop* p) override { check_field(p); }
};

static void verify_young_space_refs(const LeanHeap* heap, ContiguousSpace* space) {
  LeanVerifyRefsClosure verify_young(heap, heap->card_table(), false /* check_cards */);
  HeapWord* cur = space->bottom();
  HeapWord* top = space->top();
  while (cur < top) {
    oop obj = cast_to_oop(cur);
    size_t sz = obj->size();
    if (!obj->is_typeArray()) {
      verify_young.set_current_object(cur, obj);
      obj->oop_iterate(&verify_young);
    }
    cur += sz;
  }
}

void LeanHeap::verify(VerifyOption option) {
  guarantee(_to_space->is_empty(), "LeanGC to-space must be empty outside minor GC");
  _old_space->verify();
  _eden_space->verify();
  _from_space->verify();

  verify_young_space_refs(this, _eden_space);
  verify_young_space_refs(this, _from_space);

  // Verify Old-space BOT accuracy and Old->Young CardTable invariant.
  LeanVerifyRefsClosure verify_old(this, _card_table, true /* check_cards */);
  HeapWord* cur = _old_space->bottom();
  HeapWord* top = _old_space->top();
  const size_t card_words = CardTable::card_size_in_words();
  while (cur < top) {
    oop obj = cast_to_oop(cur);
    size_t sz = obj->size();
    HeapWord* next = cur + sz;

    HeapWord* first_card = align_up(cur, card_words * HeapWordSize);
    for (HeapWord* card_addr = first_card; card_addr < next; card_addr += card_words) {
      HeapWord* bot_start = old_block_start(card_addr);
      guarantee(bot_start == cur,
                "BOT mismatch for card " PTR_FORMAT ": expected " PTR_FORMAT ", got " PTR_FORMAT,
                p2i(card_addr), p2i(cur), p2i(bot_start));
    }

    if (!obj->is_typeArray()) {
      verify_old.set_current_object(cur, obj);
      obj->oop_iterate(&verify_old);
    }
    cur = next;
  }
}

void LeanHeap::print_heap_on(outputStream* st) const {
  st->print_cr("LeanHeap:");
  st->print_cr("  Eden:     used=%zuK committed=%zuK max=%zuK",
               _eden_space->used() / K, _eden_space->capacity() / K, _eden_max_bytes / K);
  st->print_cr("  Survivor: used=%zuK capacity=%zuK",
               _from_space->used() / K, _from_space->capacity() / K);
  st->print_cr("  Old:      used=%zuK committed=%zuK reserved=%zuK [" PTR_FORMAT ", " PTR_FORMAT ")",
               old_used() / K, old_capacity() / K, old_max_capacity() / K,
               p2i(_old_reserved.start()), p2i(_old_reserved.end()));
}

void LeanHeap::print_gc_on(outputStream* st) const {
  BarrierSet* bs = BarrierSet::barrier_set();
  if (bs != nullptr) {
    bs->print_on(st);
  }
}

bool LeanHeap::print_location(outputStream* st, void* addr) const {
  if (_eden_space->is_in(addr)) {
    st->print_cr(PTR_FORMAT " is in LeanGC eden", p2i(addr));
    return true;
  }
  if (_from_space->is_in(addr) || _to_space->is_in(addr)) {
    st->print_cr(PTR_FORMAT " is in LeanGC survivor", p2i(addr));
    return true;
  }
  if (_old_space->is_in(addr)) {
    st->print_cr(PTR_FORMAT " is in LeanGC old space", p2i(addr));
    return true;
  }
  return false;
}

void LeanHeap::gc_threads_do(ThreadClosure* tc) const {
  if (_workers != nullptr) {
    _workers->threads_do(tc);
  }
  if (_service_thread != nullptr) {
    tc->do_thread(_service_thread);
  }
}

GrowableArray<GCMemoryManager*> LeanHeap::memory_managers() {
  GrowableArray<GCMemoryManager*> managers(2);
  managers.append(_minor_manager);
  managers.append(_full_manager);
  return managers;
}

GrowableArray<MemoryPool*> LeanHeap::memory_pools() {
  GrowableArray<MemoryPool*> pools(2);
  pools.append(_nursery_pool);
  pools.append(_old_pool);
  return pools;
}

HeapWord* LeanHeap::allocate_loaded_archive_space(size_t word_size) {
  MutexLocker ml(Heap_lock);
  HeapWord* res = allocate_in_old_locked(word_size, true /* allow_expand */);
  if (res != nullptr) {
    _old_gc_threshold = MAX2(_old_gc_threshold,
                             compute_desired_old_bytes(_old_space->used(), 0, true /* snap_to_base */));
  }
  return res;
}

void LeanHeap::complete_loaded_archive_space(MemRegion archive_space) {
  HeapWord* start = archive_space.start();
  while (start < archive_space.end()) {
    size_t word_size = cast_to_oop(start)->size();
    _old_bot->update_for_block(start, start + word_size);
    start += word_size;
  }
}

void LeanHeap::pin_object(JavaThread* thread, oop obj) {
  GCLocker::enter(thread);
}

void LeanHeap::unpin_object(JavaThread* thread, oop obj) {
  GCLocker::exit(thread);
}
