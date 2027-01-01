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

#include "classfile/javaClasses.inline.hpp"
#include "code/codeCache.hpp"
#include "gc/lowmem/lowmemFullCollector.hpp"
#include "gc/lowmem/lowmemHeap.inline.hpp"
#include "gc/lowmem/lowmemMemoryPool.hpp"
#include "gc/lowmem/lowmemVMOperations.hpp"
#include "gc/lowmem/lowmemYoungCollector.hpp"
#include "gc/shared/cardTableBarrierSet.hpp"
#include "gc/shared/concurrentGCThread.hpp"
#include "gc/shared/fullGCForwarding.hpp"
#include "gc/shared/gcArguments.hpp"
#include "gc/shared/gcInitLogger.hpp"
#include "gc/shared/gcLocker.hpp"
#include "gc/shared/gc_globals.hpp"
#include "gc/shared/referencePolicy.hpp"
#include "gc/shared/scavengableNMethods.hpp"
#include "gc/shared/tlab_globals.hpp"
#include "logging/log.hpp"
#include "memory/memoryReserver.hpp"
#include "memory/metaspaceCounters.hpp"
#include "memory/metaspaceUtils.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/globals_extension.hpp"
#include "runtime/init.hpp"
#include "runtime/java.hpp"
#include "runtime/mutexLocker.hpp"
#include "runtime/os.hpp"
#include "runtime/safepoint.hpp"
#include "runtime/threads.hpp"
#include "runtime/vmThread.hpp"
#include "services/memoryService.hpp"
#include "utilities/align.hpp"
#include "utilities/powerOfTwo.hpp"

// ---------------------------------------------------------------------------
// Custom SoftReference policy (from TinyGC):
// Prevents SoftReference caches from treating the 75%-RAM virtual ceiling as
// free memory when -Xmx is not explicitly set, and tapers retention with usage.
// ---------------------------------------------------------------------------
class LowmemSoftRefPolicy : public ReferencePolicy {
  LowmemHeap* _heap;
  uint64_t    _max_interval;

public:
  explicit LowmemSoftRefPolicy(LowmemHeap* heap) : _heap(heap), _max_interval(0) {}

  void setup() override {
    const size_t used_bytes = _heap->used_at_last_gc();
    uint64_t free_mb;
    if (FLAG_IS_CMDLINE(MaxHeapSize)) {
      const size_t free_bytes = (MaxHeapSize > used_bytes) ? (MaxHeapSize - used_bytes) : 0;
      free_mb = free_bytes / M;
    } else {
      const size_t target = _heap->soft_target_bytes();
      const size_t free_bytes = (target > used_bytes) ? (target - used_bytes) : 0;
      const uint64_t raw_free_mb = free_bytes / M;
      const uint64_t used_mb = used_bytes / M;
      free_mb = (raw_free_mb * 32) / (32 + used_mb);
    }
    uint64_t interval = free_mb * integer_cast<uint64_t>(SoftRefLRUPolicyMSPerMB);
    if (interval > AbstractLRUReferencePolicy::MaximumMaxInterval) {
      interval = AbstractLRUReferencePolicy::MaximumMaxInterval;
    }
    _max_interval = interval;
  }

  bool should_clear_reference(oop p, jlong timestamp_clock) override {
    jlong delta = java_subtract(timestamp_clock, java_lang_ref_SoftReference::timestamp(p));
    if (delta <= 0) {
      return false;
    }
    return integer_cast<uint64_t>(delta) > _max_interval;
  }
};

// ---------------------------------------------------------------------------
// LowmemServiceThread: sleeping 0%-CPU background thread handling:
//  1. Warm free granule idle disclaim (race-free via _in_flight_disclaim_granules)
//  2. Single true-idle Full GC + synchronized uncommit after zero-alloc idleness
//  3. Native C-heap trimming (os::trim_native_heap) outside safepoints
// Sleeps indefinitely (0 CPU wakeups) once idle work is complete until woken.
// ---------------------------------------------------------------------------
class LowmemServiceThread : public ConcurrentGCThread {
  LowmemHeap* _heap;
  Monitor     _monitor;

protected:
  void run_service() override {
    while (!should_terminate()) {
      {
        MonitorLocker ml(&_monitor, Mutex::_no_safepoint_check_flag);
        if (should_terminate()) {
          break;
        }
        if (is_init_completed() && _heap->service_can_deep_sleep()) {
          ml.wait(0); // True 0% CPU sleep until new activity or shutdown
        } else {
          ml.wait(1000);
        }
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
  explicit LowmemServiceThread(LowmemHeap* heap) :
      ConcurrentGCThread(),
      _heap(heap),
      _monitor(Mutex::nosafepoint, "LowmemGCService_lock") {
    set_name("LowmemGC Service");
    create_and_start();
  }

  void wake() {
    if (_monitor.try_lock_without_rank_check()) {
      _monitor.notify_all();
      _monitor.unlock();
    }
  }
};

bool LowmemIsScavengableClosure::do_object_b(oop obj) {
  return LowmemHeap::heap()->is_in_young(obj);
}

bool LowmemYoungIsAliveClosure::do_object_b(oop obj) {
  LowmemHeap* heap = LowmemHeap::heap();
  if (!heap->is_in_reserved(obj)) {
    return true;
  }
  LowmemFastAttr attr = heap->region_manager()->fast_attr_for(obj);
  if (attr == LowmemAttrInCSet) {
    return obj->is_forwarded();
  }
  if (attr == LowmemAttrYoungLarge) {
    LowmemRegionDesc* r = heap->region_manager()->head_region_for(obj);
    return r->is_large_marked();
  }
  return true;
}

// ---------------------------------------------------------------------------
// LowmemHeap construction & initialization
// ---------------------------------------------------------------------------

LowmemHeap::LowmemHeap() :
    CollectedHeap(),
    _region_manager(),
    _card_table(nullptr),
    _bot(),
    _mark_bitmap(),
    _workers(nullptr),
    _always_true_closure(),
    _is_alive_closure(&_mark_bitmap),
    _is_scavengable(),
    _young_is_alive_closure(),
    _ref_processor(nullptr),
    _young_ref_processor(nullptr),
    _gc_timer(),
    _gc_tracer(),
    _young_gc_tracer(),
    _young_memory_manager("Lowmem Young"),
    _old_memory_manager("Lowmem Old"),
    _young_pool(nullptr),
    _old_pool(nullptr),
    _current_small_region(nullptr),
    _current_medium_region(nullptr),
    _reusable_old_small(16),
    _reusable_old_medium(8),
    _archive_start_granule(0),
    _archive_region_count(0),
    _archive_end(nullptr),
    _small_object_limit_words(0),
    _medium_object_limit_words(0),
    _max_tlab_size(0),
    _young_used_bytes(0),
    _young_large_bytes(0),
    _old_used_bytes(0),
    _allocated_bytes_since_gc(0),
    _allocated_bytes_since_full_gc(0),
    _last_old_live_bytes(0),
    _old_promoted_since_full(0),
    _soft_target_bytes(0),
    _young_trigger_bytes(0),
    _old_trigger_bytes(0),
    _effective_headroom_percent(LowmemHeadroomPercent),
    _effective_compact_threshold_percent(LowmemCompactThresholdPercent),
    _dynamic_young_max_bytes(SIZE_MAX),
    _dynamic_soft_max_bytes(SIZE_MAX),
    _young_surv_pct_ewma(25.0),
    _gc_cpu_ewma_pct(0.0),
    _adaptive_eden_extra_bytes(0),
    _tenuring_threshold(MIN2<uint>(2, LowmemMaxTenuringThreshold)),
    _periodic_reclaim_backoff(1),
    _last_gc_end_ns(0),
    _last_minor_gc_ns(0),
    _service_thread(nullptr),
    _last_activity_ns(0),
    _idle_gc_done(false),
    _trim_native_requested(false),
    _last_trim_ns(0) {}

LowmemHeap* LowmemHeap::heap() {
  return named_heap<LowmemHeap>(CollectedHeap::Lowmem);
}

jint LowmemHeap::initialize() {
  const size_t max_heap = align_up(MaxHeapSize, HeapAlignment);
  ReservedHeapSpace heap_rs = Universe::reserve_heap(max_heap, HeapAlignment);
  if (!heap_rs.is_reserved()) {
    vm_exit_during_initialization("LowmemGC: Could not reserve enough space for object heap");
  }

  initialize_reserved_region(heap_rs);

  _card_table = new LowmemCardTable(_reserved);
  _card_table->initialize_lowmem();

  BarrierSet::set_barrier_set(new CardTableBarrierSet(_card_table));

  _bot.initialize(_reserved);
  _mark_bitmap.initialize(_reserved);
  _region_manager.initialize(heap_rs, _card_table, &_bot, &_mark_bitmap);

  // Honor explicit -Xms / InitialHeapSize at startup (fixes TinyGC bug!).
  if (InitialHeapSize > 0) {
    _region_manager.commit_initial_low(MIN2(InitialHeapSize, max_capacity()));
  }

  FullGCForwarding::initialize(_reserved);
  ScavengableNMethods::initialize(&_is_scavengable);

  _workers = new WorkerThreads("LowmemGC Worker", ParallelGCThreads);
  _workers->initialize_workers();
  if (_workers->active_workers() == 0) {
    vm_exit_during_initialization("LowmemGC: Failed to initialize GC worker threads");
  }

  _small_object_limit_words  = LowmemSmallObjectLimit / HeapWordSize;
  _medium_object_limit_words = LowmemMediumObjectLimit / HeapWordSize;

  // Max TLAB = LowmemSmallSize / 2 (128 KB for 256 KB Small regions, strictly
  // below Large threshold so Large objects NEVER bypass High-Arena allocation!).
  _max_tlab_size = align_down((LowmemSmallSize / 2) / HeapWordSize, MinObjAlignment);
  _max_tlab_size = MAX2(_max_tlab_size, ThreadLocalAllocBuffer::min_size());
  _filler_array_max_size = _max_tlab_size;

  _last_gc_end_ns = os::javaTimeNanos();
  _last_minor_gc_ns = _last_gc_end_ns;
  _last_activity_ns.store_relaxed(_last_gc_end_ns);
  _last_trim_ns = _last_gc_end_ns;

  update_os_memory_pressure();
  recompute_pacing();

  // Install custom SoftReference policy (from TinyGC).
  ReferenceProcessor::set_default_soft_ref_policy(new LowmemSoftRefPolicy(this));

  GCInitLogger::print();
  log_info(gc, init)("LowmemGC: max=%zuM, init=%zuM, granule=%zuK, small=%zuK (obj<=%zuK), "
                     "medium=%zuK (obj<=%zuK), large>%zuK, workers=%u, GCTimeRatio=%zu",
                     max_capacity() / M, InitialHeapSize / M,
                     _region_manager.granule_bytes() / K,
                     _region_manager.small_bytes() / K, LowmemSmallObjectLimit / K,
                     _region_manager.medium_bytes() / K, LowmemMediumObjectLimit / K,
                     LowmemMediumObjectLimit / K,
                     _workers->max_workers(), (size_t)GCTimeRatio);

  return JNI_OK;
}

void LowmemHeap::initialize_serviceability() {
  _young_pool = new LowmemMemoryPool(this, "Lowmem Young", true /* is_young */);
  _old_pool   = new LowmemMemoryPool(this, "Lowmem Old", false /* is_young */);
  _young_memory_manager.add_pool(_young_pool);
  _old_memory_manager.add_pool(_young_pool);
  _old_memory_manager.add_pool(_old_pool);
}

void LowmemHeap::post_initialize() {
  CollectedHeap::post_initialize();

  _ref_processor = new ReferenceProcessor(&_always_true_closure,
                                          _workers->max_workers(),
                                          _workers->max_workers(),
                                          true /* mt_discovery */);

  _young_ref_processor = new ReferenceProcessor(&_is_scavengable,
                                                _workers->max_workers(),
                                                _workers->max_workers(),
                                                true /* mt_discovery */);

  _service_thread = new LowmemServiceThread(this);
}

void LowmemHeap::stop() {
  if (_service_thread != nullptr) {
    _service_thread->stop();
  }
}

GrowableArray<GCMemoryManager*> LowmemHeap::memory_managers() {
  GrowableArray<GCMemoryManager*> managers(2);
  managers.append(&_young_memory_manager);
  managers.append(&_old_memory_manager);
  return managers;
}

GrowableArray<MemoryPool*> LowmemHeap::memory_pools() {
  GrowableArray<MemoryPool*> pools(2);
  pools.append(_young_pool);
  pools.append(_old_pool);
  return pools;
}

size_t LowmemHeap::capacity() const {
  return _region_manager.resident_capacity_bytes();
}

bool LowmemHeap::is_in(const void* p) const {
  if (!is_in_reserved(p)) {
    return false;
  }
  uint32_t idx = _region_manager.addr_to_granule(p);
  if (!_region_manager.is_granule_committed(idx)) {
    return false;
  }
  const LowmemRegionDesc* head = _region_manager.head_region_for(p);
  return head->is_allocated() && (const HeapWord*)p >= head->bottom() &&
         (const HeapWord*)p < head->top_acquire();
}

bool LowmemHeap::requires_barriers(stackChunkOop obj) const {
  return !is_in_young(obj);
}

// ---------------------------------------------------------------------------
// Live OS memory-pressure sensing & tapered live-set ergonomics
// ---------------------------------------------------------------------------

void LowmemHeap::update_os_memory_pressure() {
  uint base_headroom = LowmemHeadroomPercent;
  uint base_compact  = LowmemCompactThresholdPercent;

  physical_memory_size_type phys_mem = os::physical_memory();
  physical_memory_size_type avail_mem = 0;
  bool have_avail = os::available_memory(avail_mem);

  if (!have_avail || phys_mem == 0) {
    _effective_headroom_percent = base_headroom;
    _effective_compact_threshold_percent = base_compact;
    _dynamic_young_max_bytes = SIZE_MAX;
    _dynamic_soft_max_bytes = max_capacity();
    return;
  }

  uint avail_pct = (uint)((avail_mem * 100) / phys_mem);

  if (avail_mem < 256 * M || (avail_pct < 5 && avail_mem < 1 * G)) {
    // High OS / container memory pressure
    _effective_headroom_percent = MIN2(base_headroom, 25u);
    _effective_compact_threshold_percent = MAX2(base_compact, 90u);
    _dynamic_young_max_bytes = clamp<size_t>((size_t)(avail_mem / 8), 4 * M, 16 * M);
    size_t active = _region_manager.resident_capacity_bytes();
    _dynamic_soft_max_bytes = MIN2(active + (size_t)(avail_mem / 2), max_capacity());
    _adaptive_eden_extra_bytes = 0;
    log_debug(gc, ergo)("LowmemGC HIGH OS memory pressure (avail=%zuM/%zuM %u%%): "
                        "headroom=%u%% compact=%u%% young_max=%zuM",
                        (size_t)(avail_mem / M), (size_t)(phys_mem / M), avail_pct,
                        _effective_headroom_percent, _effective_compact_threshold_percent,
                        _dynamic_young_max_bytes / M);
  } else if (avail_mem < 512 * M || (avail_pct < 10 && avail_mem < 2 * G)) {
    // Moderate OS memory pressure
    _effective_headroom_percent = MIN2(base_headroom, 45u);
    _effective_compact_threshold_percent = MAX2(base_compact, 85u);
    _dynamic_young_max_bytes = clamp<size_t>((size_t)(avail_mem / 4), 8 * M, 64 * M);
    _dynamic_soft_max_bytes = max_capacity();
    _adaptive_eden_extra_bytes = 0;
  } else {
    _effective_headroom_percent = base_headroom;
    _effective_compact_threshold_percent = base_compact;
    _dynamic_young_max_bytes = SIZE_MAX;
    _dynamic_soft_max_bytes = max_capacity();
  }
}

size_t LowmemHeap::effective_soft_max_bytes() const {
  size_t sm = AtomicAccess::load(&SoftMaxHeapSize);
  if (sm == 0 || sm > max_capacity()) {
    sm = max_capacity();
  }
  return MIN2(sm, _dynamic_soft_max_bytes);
}

// Tapered headroom (from TinyGC): full headroom up to 32 MB live, tapering to
// 35% of that percentage for live bytes above 32 MB so large heaps stay compact.
size_t LowmemHeap::compute_tapered_headroom(size_t live_bytes) const {
  const size_t taper_knee = 32 * M;
  const uint pct = _effective_headroom_percent;
  if (live_bytes <= taper_knee) {
    return (live_bytes / 100) * pct + ((live_bytes % 100) * pct) / 100;
  }
  size_t base = (taper_knee / 100) * pct;
  size_t excess = live_bytes - taper_knee;
  // 35% of pct on excess, overflow-safe.
  uint tapered_pct = MAX2<uint>(10, (pct * 35) / 100);
  size_t extra = (excess / 100) * tapered_pct + ((excess % 100) * tapered_pct) / 100;
  return base + extra;
}

void LowmemHeap::recompute_pacing() {
  size_t soft_max = effective_soft_max_bytes();
  size_t stable_live = _last_old_live_bytes;

  size_t headroom = compute_tapered_headroom(stable_live);
  size_t soft_target = stable_live + headroom;
  soft_target = MAX2(soft_target, LowmemMinSoftTargetBytes);
  soft_target = MIN2(soft_target, soft_max);
  _soft_target_bytes = soft_target;

  // Learned Young copy-reserve (from TinyGC): reserve 2*surv_ewma + 5% (min 10%),
  // granting the rest of available headroom to Young allocation budget.
  uint young_pct = LowmemYoungPercent;
  if (FLAG_IS_DEFAULT(LowmemYoungPercent)) {
    uint reserve = MAX2<uint>(10, (uint)(2.0 * _young_surv_pct_ewma + 5.0));
    reserve = MIN2<uint>(reserve, 60);
    young_pct = 100 - reserve;
  }

  size_t old_used = _old_used_bytes.load_relaxed();
  size_t avail_headroom = (soft_target > old_used)
                          ? (soft_target - old_used)
                          : 0;
  size_t young_budget = (avail_headroom / 100) * young_pct;

  // Add GCTimeRatio adaptive Eden bonus when not under OS pressure.
  if (!is_under_os_memory_pressure()) {
    young_budget += _adaptive_eden_extra_bytes;
  }

  size_t y_min = LowmemYoungSizeMin;
  size_t y_max = (LowmemYoungSizeMax > 0)
                 ? LowmemYoungSizeMax
                 : clamp<size_t>(soft_max / 4, y_min, 256 * M);
  y_max = MIN2(y_max, _dynamic_young_max_bytes);
  y_max = MAX2(y_max, y_min);

  young_budget = clamp<size_t>(young_budget, y_min, y_max);
  young_budget = align_up(young_budget, _region_manager.small_bytes());

  // Ensure Eden never exceeds the Minor GC worst-case copy-reserve bound for
  // the remaining free heap (max_capacity - old_used), preventing tight -Xmx
  // heaps from starving Minor GC into a Full GC loop.
  size_t free_heap = (max_capacity() > old_used) ? (max_capacity() - old_used) : 0;
  uint active_w = (_workers != nullptr) ? _workers->active_workers() : ParallelGCThreads;
  size_t worker_slack = (size_t)(2 * active_w + 4) * _region_manager.small_bytes();
  if (free_heap > worker_slack) {
    // Minor GC pre-check requires young + 1.5*young + slack <= free_heap -> young <= 0.38*(free - slack).
    size_t max_safe_young = ((free_heap - worker_slack) / 100) * 38;
    max_safe_young = align_down(max_safe_young, _region_manager.small_bytes());
    if (max_safe_young >= _region_manager.small_bytes()) {
      young_budget = MIN2(young_budget, max_safe_young);
    }
  }
  _young_trigger_bytes = MIN2(young_budget, soft_max / 2);

  // Old trigger: stable live + tapered headroom (bounded by 85% of soft_max unless
  // live set already exceeds 85%).
  size_t old_trigger = stable_live + headroom;
  old_trigger = MAX2(old_trigger, MAX2<size_t>(LowmemMinSoftTargetBytes * 2, 8 * M));
  size_t cap_85 = (soft_max / 100) * 85;
  if (stable_live < cap_85) {
    old_trigger = MIN2(old_trigger, cap_85);
  } else {
    size_t rem = (soft_max > stable_live) ? (soft_max - stable_live) : 0;
    old_trigger = MIN2(stable_live + MAX2(rem / 2, (size_t)4 * M), soft_max);
  }
  _old_trigger_bytes = old_trigger;
}

void LowmemHeap::update_gc_cpu_pacing(jlong pause_ns) {
  jlong now_ns = os::javaTimeNanos();
  jlong interval_ns = now_ns - _last_gc_end_ns;
  _last_gc_end_ns = now_ns;
  if (interval_ns <= 0 || pause_ns <= 0) {
    return;
  }

  double sample_pct = (100.0 * (double)pause_ns) / (double)(interval_ns + pause_ns);
  if (sample_pct > 100.0) sample_pct = 100.0;
  _gc_cpu_ewma_pct = 0.75 * _gc_cpu_ewma_pct + 0.25 * sample_pct;

  if (is_under_os_memory_pressure()) {
    _adaptive_eden_extra_bytes = 0;
    return;
  }

  double target_pct = 100.0 / (double)(1 + GCTimeRatio);
  double decay_pct  = target_pct * 0.5;

  size_t ratio_cap;
  if (GCTimeRatio <= 1) {
    ratio_cap = 0;
  } else if (GCTimeRatio <= 4) {
    ratio_cap = 6 * M;
  } else if (GCTimeRatio <= 9) {
    ratio_cap = 16 * M;
  } else if (GCTimeRatio <= 19) {
    ratio_cap = 32 * M;
  } else {
    ratio_cap = 64 * M;
  }
  ratio_cap = MIN2(ratio_cap, max_capacity() / 4);

  if (_gc_cpu_ewma_pct > target_pct && _adaptive_eden_extra_bytes < ratio_cap) {
    _adaptive_eden_extra_bytes = MIN2(_adaptive_eden_extra_bytes + 4 * M, ratio_cap);
  } else if (_gc_cpu_ewma_pct < decay_pct && _adaptive_eden_extra_bytes > 0) {
    _adaptive_eden_extra_bytes = (_adaptive_eden_extra_bytes * 3) / 4;
    if (_adaptive_eden_extra_bytes < 2 * M) {
      _adaptive_eden_extra_bytes = 0;
    }
  }
}

bool LowmemHeap::should_trigger_minor_gc_locked(size_t extra_bytes) const {
  return young_used_bytes() + extra_bytes > _young_trigger_bytes;
}

bool LowmemHeap::should_trigger_full_gc_locked(size_t extra_bytes) const {
  size_t old_now = _old_used_bytes.load_relaxed();
  size_t soft_max = effective_soft_max_bytes();

  if (old_now + extra_bytes > _old_trigger_bytes && _old_promoted_since_full > 0) {
    return true;
  }
  // Safety ceiling at 92% of soft_max if Old grew > 2 MB since last Full GC.
  size_t cap_92 = (soft_max / 100) * 92;
  if (old_now + extra_bytes > cap_92 && _old_promoted_since_full > 2 * M) {
    return true;
  }
  // Periodic Old reclamation based on cumulative allocation ratio with
  // exponential backoff when consecutive Full GCs find Old mostly live.
  if (old_now >= 32 * M) {
    size_t base_threshold = MAX2<size_t>(old_now * LowmemOldReclaimAllocRatio, 256 * M);
    size_t reclaim_threshold = base_threshold * _periodic_reclaim_backoff;
    if (_allocated_bytes_since_full_gc.load_relaxed() >= reclaim_threshold) {
      return true;
    }
  }
  return false;
}

bool LowmemHeap::should_trigger_gc_locked(size_t extra_bytes, bool is_young_alloc) const {
  if (!is_init_completed()) {
    return false;
  }
  if (is_young_alloc) {
    return should_trigger_minor_gc_locked(extra_bytes);
  }
  return should_trigger_full_gc_locked(extra_bytes);
}

uint32_t LowmemHeap::warm_low_granules_budget(bool is_full_gc) const {
  if (!LowmemReturnMemoryToOS) {
    return UINT32_MAX;
  }
  if (is_under_os_memory_pressure()) {
    return 0;
  }
  if (is_full_gc) {
    // Keep a small 2 MB warm Eden cushion after Full GC (0 on System.gc/idle).
    GCCause::Cause c = gc_cause();
    if (c == GCCause::_java_lang_system_gc ||
        c == GCCause::_wb_full_gc ||
        c == GCCause::_dcmd_gc_run ||
        c == GCCause::_lowmem_idle_collection) {
      return 0;
    }
    return (uint32_t)(2 * M / _region_manager.granule_bytes());
  }
  // Minor GC: budget-matched 1-GC warm hysteresis up to active young budget!
  size_t keep_bytes = MAX2<size_t>(2 * M, _young_trigger_bytes);
  return (uint32_t)(keep_bytes / _region_manager.granule_bytes());
}

uint32_t LowmemHeap::warm_high_granules_budget(bool is_full_gc) const {
  if (!LowmemReturnMemoryToOS) {
    return UINT32_MAX;
  }
  if (is_under_os_memory_pressure()) {
    return 0;
  }
  if (is_full_gc) {
    GCCause::Cause c = gc_cause();
    if (c == GCCause::_java_lang_system_gc ||
        c == GCCause::_wb_full_gc ||
        c == GCCause::_dcmd_gc_run ||
        c == GCCause::_lowmem_idle_collection) {
      return 0;
    }
    return (uint32_t)(4 * M / _region_manager.granule_bytes());
  }
  size_t keep_bytes = MAX2<size_t>(4 * M, _young_trigger_bytes);
  return (uint32_t)(keep_bytes / _region_manager.granule_bytes());
}

void LowmemHeap::note_allocation_activity() {
  _last_activity_ns.store_relaxed(os::javaTimeNanos());
  if (_idle_gc_done.load_relaxed()) {
    _idle_gc_done.release_store(false);
    wake_service_thread();
  }
}

void LowmemHeap::wake_service_thread() {
  if (_service_thread != nullptr) {
    _service_thread->wake();
  }
}

// ---------------------------------------------------------------------------
// Allocation fast paths & slow paths
// ---------------------------------------------------------------------------

HeapWord* LowmemHeap::try_allocate_small_fast(size_t word_size) {
  LowmemRegionDesc* r = _current_small_region.load_acquire();
  if (r == nullptr) {
    return nullptr;
  }
  HeapWord* res = r->par_allocate(word_size);
  if (res != nullptr) {
    size_t bytes = word_size * HeapWordSize;
    _young_used_bytes.add_then_fetch(bytes, memory_order_relaxed);
    _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
    _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
  }
  return res;
}

HeapWord* LowmemHeap::try_allocate_tlab_fast(size_t min_words,
                                             size_t max_words,
                                             size_t* actual_words) {
  LowmemRegionDesc* r = _current_small_region.load_acquire();
  if (r == nullptr) {
    return nullptr;
  }
  size_t granted = 0;
  HeapWord* res = r->par_allocate_at_least(min_words, max_words, &granted);
  if (res != nullptr) {
    *actual_words = granted;
    size_t bytes = granted * HeapWordSize;
    _young_used_bytes.add_then_fetch(bytes, memory_order_relaxed);
    _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
    _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
  }
  return res;
}

HeapWord* LowmemHeap::try_allocate_medium_fast(size_t word_size) {
  LowmemRegionDesc* r = _current_medium_region.load_acquire();
  if (r == nullptr) {
    return nullptr;
  }
  HeapWord* res = r->par_allocate(word_size);
  if (res != nullptr) {
    size_t bytes = word_size * HeapWordSize;
    _young_used_bytes.add_then_fetch(bytes, memory_order_relaxed);
    _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
    _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
  }
  return res;
}

HeapWord* LowmemHeap::allocate_small_locked(size_t word_size, bool respect_trigger) {
  HeapWord* res = try_allocate_small_fast(word_size);
  if (res != nullptr) {
    return res;
  }
  if (respect_trigger && should_trigger_gc_locked(_region_manager.small_bytes(), true)) {
    return nullptr;
  }
  LowmemRegionDesc* r = _region_manager.allocate_small_region(LowmemRegionDesc::Young);
  if (r == nullptr) {
    return nullptr;
  }
  res = r->par_allocate(word_size);
  assert(res != nullptr, "fresh small region must fit small/TLAB allocation");
  _current_small_region.release_store(r);

  size_t bytes = word_size * HeapWordSize;
  _young_used_bytes.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
  note_allocation_activity();
  return res;
}

HeapWord* LowmemHeap::allocate_medium_locked(size_t word_size, bool respect_trigger) {
  HeapWord* res = try_allocate_medium_fast(word_size);
  if (res != nullptr) {
    return res;
  }
  if (respect_trigger && should_trigger_gc_locked(_region_manager.medium_bytes(), true)) {
    return nullptr;
  }
  LowmemRegionDesc* r = _region_manager.allocate_medium_region(LowmemRegionDesc::Young);
  if (r == nullptr) {
    return nullptr;
  }
  res = r->par_allocate(word_size);
  assert(res != nullptr, "fresh medium region must fit medium allocation");
  _current_medium_region.release_store(r);

  size_t bytes = word_size * HeapWordSize;
  _young_used_bytes.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
  note_allocation_activity();
  return res;
}

HeapWord* LowmemHeap::allocate_large_locked(size_t word_size, bool respect_trigger) {
  size_t bytes = word_size * HeapWordSize;
  size_t span_bytes = align_up(bytes, _region_manager.granule_bytes());

  // Large objects allocate into High Arena as YoungLarge (zero-copy eager reclaim
  // on Minor GC!) unless budget exceeded.
  if (respect_trigger && is_init_completed()) {
    if ((young_used_bytes() > 0 && young_used_bytes() + span_bytes > _young_trigger_bytes) ||
        (used() > 0 && used() + span_bytes > _soft_target_bytes)) {
      return nullptr;
    }
  }

  LowmemRegionDesc* r = _region_manager.allocate_large_region(word_size, LowmemRegionDesc::Young);
  if (r == nullptr) {
    return nullptr;
  }

  _young_large_bytes.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
  note_allocation_activity();
  return r->bottom();
}

HeapWord* LowmemHeap::allocate_no_gc(size_t word_size, bool is_tlab, bool respect_trigger) {
  if (is_tlab || word_size <= _small_object_limit_words) {
    HeapWord* res = try_allocate_small_fast(word_size);
    if (res != nullptr) {
      return res;
    }
    if (SafepointSynchronize::is_at_safepoint()) {
      return allocate_small_locked(word_size, respect_trigger);
    }
    MutexLocker ml(Heap_lock);
    return allocate_small_locked(word_size, respect_trigger);
  }

  if (word_size <= _medium_object_limit_words) {
    HeapWord* res = try_allocate_medium_fast(word_size);
    if (res != nullptr) {
      return res;
    }
    if (SafepointSynchronize::is_at_safepoint()) {
      return allocate_medium_locked(word_size, respect_trigger);
    }
    MutexLocker ml(Heap_lock);
    return allocate_medium_locked(word_size, respect_trigger);
  }

  if (SafepointSynchronize::is_at_safepoint()) {
    return allocate_large_locked(word_size, respect_trigger);
  }
  MutexLocker ml(Heap_lock);
  return allocate_large_locked(word_size, respect_trigger);
}

HeapWord* LowmemHeap::allocate_work(size_t word_size, bool is_tlab) {
  for (;;) {
    uint gc_count_before;
    {
      MutexLocker ml(Heap_lock);
      HeapWord* res = nullptr;
      if (is_tlab || word_size <= _small_object_limit_words) {
        res = allocate_small_locked(word_size, true /* respect_trigger */);
      } else if (word_size <= _medium_object_limit_words) {
        res = allocate_medium_locked(word_size, true /* respect_trigger */);
      } else {
        res = allocate_large_locked(word_size, true /* respect_trigger */);
      }
      if (res != nullptr) {
        return res;
      }
      gc_count_before = total_collections();
    }

    VM_LowmemCollectForAllocation op(word_size, is_tlab, gc_count_before);
    VMThread::execute(&op);

    // Drain any queued post-safepoint madvise outside locks & safepoint (using ThreadBlockInVM).
    _region_manager.drain_pending_disclaim(true /* allow_safepoint_block */);

    if (op.gc_succeeded()) {
      return op.result();
    }
  }
}

HeapWord* LowmemHeap::mem_allocate(size_t size) {
  HeapWord* res = allocate_no_gc(size, false /* is_tlab */, true /* respect_trigger */);
  if (res != nullptr) {
    return res;
  }
  return allocate_work(size, false /* is_tlab */);
}

HeapWord* LowmemHeap::allocate_new_tlab(size_t min_size,
                                        size_t requested_size,
                                        size_t* actual_size) {
  size_t min_aligned = align_up(min_size, MinObjAlignment);
  size_t size = clamp(align_up(requested_size, MinObjAlignment), min_aligned, _max_tlab_size);

  // Tail-packing lock-free fast path (from RegionGC): grab [size/2, size] tail of
  // current 256 KB Small region without locking or wasting half-regions.
  size_t fast_min = MAX2(min_aligned, align_up(size / 2, MinObjAlignment));
  HeapWord* res = try_allocate_tlab_fast(fast_min, size, actual_size);
  if (res != nullptr) {
    return res;
  }

  res = allocate_no_gc(size, true /* is_tlab */, true /* respect_trigger */);
  if (res != nullptr) {
    *actual_size = size;
    return res;
  }

  // Try a smaller TLAB in the remaining tail before triggering GC.
  if (min_aligned < fast_min) {
    res = try_allocate_tlab_fast(min_aligned, size, actual_size);
    if (res != nullptr) {
      return res;
    }
  }

  res = allocate_work(size, true /* is_tlab */);
  if (res != nullptr) {
    *actual_size = size;
  }
  return res;
}

// ---------------------------------------------------------------------------
// CDS archived heap support (from TinyGC)
// ---------------------------------------------------------------------------

HeapWord* LowmemHeap::allocate_loaded_archive_space(size_t word_size) {
  MutexLocker ml(Heap_lock);
  size_t small_words = _region_manager.small_bytes() / HeapWordSize;
  uint32_t num_regs = (uint32_t)((word_size + small_words - 1) / small_words);
  if (num_regs == 0) {
    return nullptr;
  }

  uint32_t start_g = _region_manager.low_committed_granules();
  // Archive loads early at VM init; place at index 0 if low arena is empty.
  if (_region_manager.active_granules() == 0) {
    start_g = 0;
  }

  HeapWord* base = _region_manager.granule_to_addr(start_g);
  HeapWord* archive_end = base + word_size;
  uint32_t small_g = _region_manager.small_granules();

  for (uint32_t i = 0; i < num_regs; i++) {
    LowmemRegionDesc* r = _region_manager.allocate_archive_small_region_at(start_g + i * small_g);
    if (r == nullptr) {
      return nullptr;
    }
    HeapWord* r_top = MIN2(r->end(), archive_end);
    r->set_top(r_top);
    r->set_saved_top(r_top);
    r->set_first_obj_offset(0);
  }

  _archive_start_granule = start_g;
  _archive_region_count = num_regs;
  _archive_end = archive_end;

  size_t bytes = word_size * HeapWordSize;
  _old_used_bytes.add_then_fetch(bytes, memory_order_relaxed);
  _last_old_live_bytes += bytes;
  return base;
}

void LowmemHeap::complete_loaded_archive_space(MemRegion archive_space) {
  assert(_archive_region_count > 0, "precondition");
  uint32_t small_g = _region_manager.small_granules();
  size_t small_words = _region_manager.small_bytes() / HeapWordSize;

  for (uint32_t i = 0; i < _archive_region_count; i++) {
    _region_manager.granule_at(_archive_start_granule + i * small_g)->set_first_obj_offset(0);
  }

  HeapWord* p = archive_space.start();
  HeapWord* end = archive_space.end();
  while (p < end) {
    size_t sz = cast_to_oop(p)->size();
    HeapWord* p_end = p + sz;
    _bot.update_for_block(p, p_end);

    LowmemRegionDesc* r_start = _region_manager.head_region_for(p);
    LowmemRegionDesc* r_last  = _region_manager.head_region_for(p_end - 1);
    if (r_last->index() > r_start->index()) {
      for (uint32_t g = r_start->index() + small_g; g < r_last->index(); g += small_g) {
        _region_manager.granule_at(g)->set_first_obj_offset((uint32_t)small_words);
      }
      uint32_t off = (p_end < r_last->top())
                     ? (uint32_t)pointer_delta(p_end, r_last->bottom())
                     : (uint32_t)pointer_delta(r_last->top(), r_last->bottom());
      r_last->set_first_obj_offset(off);
    }
    p = p_end;
  }

  recompute_pacing();
  log_info(gc, init)("LowmemGC loaded CDS archived heap: %zuK (%u Small regions)",
                     archive_space.byte_size() / K, _archive_region_count);
}

// ---------------------------------------------------------------------------
// Collection entry points & safepoint orchestration
// ---------------------------------------------------------------------------

void LowmemHeap::collect(GCCause::Cause cause) {
  uint gc_count_before;
  uint full_gc_count_before;
  {
    MutexLocker ml(Heap_lock);
    gc_count_before = total_collections();
    full_gc_count_before = total_full_collections();
  }
  bool full = (cause != GCCause::_wb_young_gc);
  VM_LowmemGCCollect op(full, gc_count_before, full_gc_count_before, cause);
  VMThread::execute(&op);
  _region_manager.drain_pending_disclaim(true /* allow_safepoint_block */);
}

void LowmemHeap::do_full_collection(bool clear_all_soft_refs) {
  collect_full_at_safepoint(clear_all_soft_refs, true /* force_compact */, 0);
}

bool LowmemHeap::should_clear_all_soft_refs() const {
  return gc_cause() == GCCause::_metadata_GC_clear_soft_refs ||
         gc_cause() == GCCause::_wb_full_gc;
}

HeapWord* LowmemHeap::satisfy_failed_allocation(size_t word_size, bool is_tlab) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");

  // Retry first in case another thread already collected.
  HeapWord* res = allocate_no_gc(word_size, is_tlab, true /* respect_trigger */);
  if (res != nullptr) {
    return res;
  }

  bool is_large = (!is_tlab && word_size > _medium_object_limit_words);
  uint32_t needed_large_granules = is_large
      ? (uint32_t)(align_up(word_size * HeapWordSize, _region_manager.granule_bytes()) >> _region_manager.log_granule_bytes())
      : 0;

  // Step 1: Try fast parallel Minor GC (unless Full GC trigger already fired).
  bool full_ran = false;
  if (!should_trigger_full_gc_locked(word_size * HeapWordSize)) {
    if (collect_minor_at_safepoint()) {
      res = allocate_no_gc(word_size, is_tlab, false /* respect_trigger */);
      if (res != nullptr) {
        return res;
      }
    }
  }

  // Step 2: Run Tier 1 (or Tier 2 if needed) Full GC keeping soft refs.
  collect_full_at_safepoint(false /* clear_soft */, false /* force_compact */, needed_large_granules);
  full_ran = true;
  res = allocate_no_gc(word_size, is_tlab, false /* respect_trigger */);
  if (res != nullptr) {
    return res;
  }

  // Step 3: Emergency Tier 2 Full GC clearing all soft refs + forcing full sliding compaction.
  (void)full_ran;
  collect_full_at_safepoint(true /* clear_soft */, true /* force_compact */, needed_large_granules);
  return allocate_no_gc(word_size, is_tlab, false /* respect_trigger */);
}

bool LowmemHeap::collect_minor_at_safepoint() {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");
  LowmemYoungCollector collector(this);
  return collector.collect();
}

void LowmemHeap::collect_full_at_safepoint(bool clear_all_soft_refs,
                                           bool force_compact,
                                           uint32_t needed_large_granules) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");
  LowmemFullCollector collector(this);
  collector.collect(clear_all_soft_refs, force_compact, needed_large_granules, false /* is_idle */);
}

void LowmemHeap::do_idle_full_collection() {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");
  LowmemFullCollector collector(this);
  collector.collect(false /* clear_soft */, true /* force_compact */, 0, true /* is_idle */);
}

// ---------------------------------------------------------------------------
// Post-GC accounting, ergonomics, & background service tick
// ---------------------------------------------------------------------------

void LowmemHeap::update_after_minor_gc(size_t survived_young_small_bytes,
                                       size_t survived_young_large_bytes,
                                       size_t young_small_before_bytes,
                                       size_t promoted_old_bytes,
                                       size_t old_used_total_bytes,
                                       jlong pause_ns) {
  _young_used_bytes.store_relaxed(survived_young_small_bytes);
  _young_large_bytes.store_relaxed(survived_young_large_bytes);
  _old_used_bytes.store_relaxed(old_used_total_bytes);
  _old_promoted_since_full += promoted_old_bytes;
  _allocated_bytes_since_gc.store_relaxed(0);

  // If significant new bytes promoted to Old, re-enable responsive periodic reclaim.
  if (_old_promoted_since_full >= MAX2<size_t>(old_used_total_bytes / 4, 16 * M)) {
    _periodic_reclaim_backoff = 1;
  }

  // Fast-attack / slow-decay survival EWMA & dynamic tenuring burst bypass (from TinyGC).
  if (young_small_before_bytes >= _region_manager.small_bytes() * 2) {
    size_t retained = survived_young_small_bytes + promoted_old_bytes;
    double surv_pct = MIN2(100.0, (100.0 * (double)retained) / (double)young_small_before_bytes);
    if (surv_pct > _young_surv_pct_ewma) {
      _young_surv_pct_ewma = surv_pct; // fast attack
    } else {
      _young_surv_pct_ewma = 0.80 * _young_surv_pct_ewma + 0.20 * surv_pct; // slow decay
    }

    if (surv_pct >= 60.0 && young_small_before_bytes >= _region_manager.small_bytes() * 4) {
      _tenuring_threshold = 0; // direct-to-Old bypass during survival bursts
    } else if (surv_pct < 50.0) {
      _tenuring_threshold = MIN2<uint>(2, LowmemMaxTenuringThreshold);
    }
  }

  update_os_memory_pressure();
  update_gc_cpu_pacing(pause_ns);
  recompute_pacing();

  _last_minor_gc_ns = _last_gc_end_ns;
  _last_activity_ns.store_relaxed(_last_gc_end_ns);
  _idle_gc_done.release_store(false);
  update_capacity_and_used_at_gc();
  MetaspaceCounters::update_performance_counters();
  MemoryService::track_memory_usage();
  wake_service_thread();
}

void LowmemHeap::update_after_full_gc(size_t live_old_bytes,
                                      size_t old_used_total_bytes,
                                      size_t old_used_before_bytes,
                                      bool shrunk_frontiers,
                                      bool is_idle_gc,
                                      jlong pause_ns) {
  size_t prev_live = _last_old_live_bytes;
  _young_used_bytes.store_relaxed(0);
  _young_large_bytes.store_relaxed(0);
  _old_used_bytes.store_relaxed(old_used_total_bytes);
  _last_old_live_bytes = live_old_bytes;
  _old_promoted_since_full = 0;
  _allocated_bytes_since_gc.store_relaxed(0);
  _allocated_bytes_since_full_gc.store_relaxed(0);

  // Exponentially back off periodic Old reclaim when Full GC finds Old mostly live
  // (< 12.5% reclaimed); reset immediately when a productive drop or idle GC occurs.
  if (is_idle_gc) {
    _periodic_reclaim_backoff = 1;
  } else if (old_used_before_bytes >= 32 * M &&
             old_used_total_bytes * 8 > old_used_before_bytes * 7) {
    _periodic_reclaim_backoff = MIN2(_periodic_reclaim_backoff * 2, 16u);
  } else {
    _periodic_reclaim_backoff = 1;
  }

  // Restore normal tenuring after a phase drop.
  if (live_old_bytes * 2 < prev_live) {
    _tenuring_threshold = MIN2<uint>(2, LowmemMaxTenuringThreshold);
    _adaptive_eden_extra_bytes = 0;
  }

  update_os_memory_pressure();
  if (!is_idle_gc) {
    update_gc_cpu_pacing(pause_ns);
  }
  recompute_pacing();

  if (is_idle_gc) {
    _idle_gc_done.release_store(true);
    _trim_native_requested.release_store(true);
  } else {
    _last_activity_ns.store_relaxed(os::javaTimeNanos());
    _idle_gc_done.release_store(false);
    if (shrunk_frontiers) {
      _trim_native_requested.release_store(true);
    }
  }

  update_capacity_and_used_at_gc();
  MetaspaceCounters::update_performance_counters();
  MemoryService::track_memory_usage();
  wake_service_thread();
}

bool LowmemHeap::service_can_deep_sleep() const {
  if (_trim_native_requested.load_acquire()) {
    return false;
  }
  if (_region_manager.has_pending_disclaim()) {
    return false;
  }
  // If warm free granules exist, keep periodic check to disclaim after LowmemWarmDisclaimDelayMs.
  uint32_t warm_free = _region_manager.total_committed_granules() -
                       _region_manager.active_granules() -
                       _region_manager.disclaimed_granules();
  if (LowmemReturnMemoryToOS && warm_free > 0) {
    return false;
  }
  if (LowmemIdleGCIntervalMs > 0 && !_idle_gc_done.load_acquire()) {
    return false;
  }
  return true;
}

void LowmemHeap::service_tick() {
  // 1. Drain any pending post-safepoint madvise batches.
  _region_manager.drain_pending_disclaim(false /* ConcurrentGCThread */);

  // 2. Refresh OS memory pressure and disclaim expired warm free granules.
  if (LowmemReturnMemoryToOS) {
    uint64_t delay_ns = is_under_os_memory_pressure()
                        ? 0
                        : (uint64_t)LowmemWarmDisclaimDelayMs * NANOSECS_PER_MILLISEC;
    uint32_t max_per_tick = (uint32_t)((64 * M) / _region_manager.granule_bytes());
    _region_manager.disclaim_expired_warm_granules(delay_ns, max_per_tick);
  }

  // 3. True-idle Full GC (from LeanGC): trigger once after LowmemIdleGCIntervalMs
  //    of zero-GC idleness when heap has reclaimable/shrinkable memory.
  uint idle_ms = LowmemIdleGCIntervalMs;
  if (idle_ms > 0 && !_idle_gc_done.load_acquire()) {
    jlong now_ns = os::javaTimeNanos();
    jlong idle_ns = now_ns - _last_activity_ns.load_relaxed();
    if (idle_ns >= (jlong)idle_ms * NANOSECS_PER_MILLISEC) {
      size_t cur_used = used();
      size_t cur_comm = _region_manager.committed_capacity_bytes();
      if (cur_used > 2 * M || cur_comm > MinHeapSize + 4 * M) {
        uint gc_count = total_collections();
        VM_LowmemIdleCollect op(gc_count);
        VMThread::execute(&op);
        _region_manager.drain_pending_disclaim(false);
      } else {
        _idle_gc_done.release_store(true);
      }
    }
  }

  // 4. Native C-heap trimming outside safepoints (from LeanGC, throttled >= 2s).
  if (LowmemTrimNativeHeap && _trim_native_requested.load_acquire()) {
    jlong now_ns = os::javaTimeNanos();
    bool is_idle = _idle_gc_done.load_acquire();
    if (is_idle || (now_ns - _last_trim_ns) >= 2 * NANOSECS_PER_SEC) {
      if (_trim_native_requested.compare_set(true, false, memory_order_acq_rel)) {
        os::trim_native_heap();
        _last_trim_ns = now_ns;
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Per-region JNI pinning, heap walk, threads, nmethods, verification, printing
// ---------------------------------------------------------------------------

void LowmemHeap::pin_object(JavaThread* thread, oop obj) {
  assert(is_in_reserved(obj), "pin_object outside heap");
  LowmemRegionDesc* r = _region_manager.head_region_for(obj);
  r->inc_pin_count();
}

void LowmemHeap::unpin_object(JavaThread* thread, oop obj) {
  assert(is_in_reserved(obj), "unpin_object outside heap");
  LowmemRegionDesc* r = _region_manager.head_region_for(obj);
  r->dec_pin_count();
}

void LowmemHeap::object_iterate(ObjectClosure* cl) {
  auto walk_region = [&](LowmemRegionDesc* r) {
    if (r->is_large()) {
      if (!r->is_empty()) {
        cl->do_object(cast_to_oop(r->bottom()));
      }
      return;
    }
    HeapWord* cur = r->parse_start();
    HeapWord* limit = r->top();
    while (cur < limit) {
      oop obj = cast_to_oop(cur);
      size_t sz = obj->size();
      cl->do_object(obj);
      cur += sz;
    }
  };
  _region_manager.regions_do(walk_region);
}

void LowmemHeap::gc_threads_do(ThreadClosure* tc) const {
  if (_workers != nullptr) {
    _workers->threads_do(tc);
  }
  if (_service_thread != nullptr) {
    tc->do_thread(_service_thread);
  }
}

void LowmemHeap::register_nmethod(nmethod* nm) {
  ScavengableNMethods::register_nmethod(nm);
}

void LowmemHeap::unregister_nmethod(nmethod* nm) {
  ScavengableNMethods::unregister_nmethod(nm);
}

void LowmemHeap::verify_nmethod(nmethod* nm) {
  ScavengableNMethods::verify_nmethod(nm);
}

void LowmemHeap::prepare_for_verify() {
  ensure_parsability(false /* retire_tlabs */);
}

class LowmemVerifyOopClosure : public BasicOopIterateClosure {
  LowmemHeap* _heap;
  LowmemRegionDesc* _src_region;
  oop _src_obj;
  bool _check_old_to_young;

public:
  LowmemVerifyOopClosure(LowmemHeap* heap, LowmemRegionDesc* src, oop src_obj, bool check_cards) :
      _heap(heap), _src_region(src), _src_obj(src_obj), _check_old_to_young(check_cards) {}

  template <class T>
  void do_oop_work(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(heap_oop)) {
      return;
    }
    oop target = CompressedOops::decode_not_null(heap_oop);
    guarantee(_heap->is_in(target),
              "LowmemGC verify: field " PTR_FORMAT " in obj " PTR_FORMAT " points outside live heap to " PTR_FORMAT,
              p2i(p), p2i(_src_obj), p2i(target));
    guarantee(oopDesc::is_oop(target),
              "LowmemGC verify: target " PTR_FORMAT " is not a valid oop", p2i(target));

    if (_check_old_to_young && _heap->is_in_young(target)) {
      // Precise card check for objArray; imprecise (field OR header card) for non-objArray.
      LowmemCardTable* ct = _heap->card_table();
      bool field_dirty = LowmemCardTable::is_dirty(ct->byte_for(p));
      bool header_dirty = !_src_obj->is_objArray() &&
                          LowmemCardTable::is_dirty(ct->byte_for(_src_obj));
      guarantee(field_dirty || header_dirty,
                "LowmemGC verify: missing card mark for Old->Young ref " PTR_FORMAT " -> " PTR_FORMAT
                " (src obj " PTR_FORMAT " in region %u)",
                p2i(p), p2i(target), p2i(_src_obj), _src_region->index());
    }
  }

  void do_oop(oop* p) override { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

void LowmemHeap::verify(VerifyOption option) {
  (void)option;
  assert(SafepointSynchronize::is_at_safepoint(), "verify at safepoint only");

  uint32_t low_lim = _region_manager.low_committed_granules();
  uint32_t hi_lim  = _region_manager.high_committed_granules();
  guarantee(low_lim <= hi_lim, "LowmemGC verify: low frontier %u > high frontier %u", low_lim, hi_lim);

  auto verify_region = [&](LowmemRegionDesc* r) {
    guarantee(r->top() >= r->bottom() && r->top() <= r->end(),
              "LowmemGC verify: invalid top in region %u", r->index());
    if (r->is_large()) {
      guarantee(r->index() >= hi_lim, "LowmemGC verify: Large region %u in low arena", r->index());
      if (!r->is_empty()) {
        oop obj = cast_to_oop(r->bottom());
        guarantee(oopDesc::is_oop(obj), "LowmemGC verify: invalid Large oop " PTR_FORMAT, p2i(obj));
        if (!obj->is_typeArray()) {
          bool check_cards = r->is_old();
          LowmemVerifyOopClosure cl(this, r, obj, check_cards);
          obj->oop_iterate(&cl);
        }
      }
      return;
    }

    guarantee(r->index() + r->num_granules() <= low_lim,
              "LowmemGC verify: Small/Medium region %u outside low arena", r->index());

    if (r->is_old()) {
      _bot.verify_region(r);
    }

    HeapWord* cur = r->parse_start();
    HeapWord* limit = r->top();
    while (cur < limit) {
      oop obj = cast_to_oop(cur);
      guarantee(oopDesc::is_oop(obj), "LowmemGC verify: invalid oop at " PTR_FORMAT, p2i(cur));
      size_t sz = obj->size();
      guarantee(r->is_archive() || cur + sz <= limit,
                "LowmemGC verify: object extends past region top");
      if (!obj->is_typeArray()) {
        LowmemVerifyOopClosure cl(this, r, obj, r->is_old());
        obj->oop_iterate(&cl);
      }
      cur += sz;
    }
  };

  _region_manager.regions_do(verify_region);
}

void LowmemHeap::print_heap_on(outputStream* st) const {
  st->print_cr("LowmemGC heap: reserved [" PTR_FORMAT ", " PTR_FORMAT ") max=%zuM",
               p2i(_reserved.start()), p2i(_reserved.end()), max_capacity() / M);
  st->print_cr("  used=%zuK (young=%zuK, old=%zuK) resident=%zuK committed=%zuK (low=%zuK, high=%zuK)",
               used() / K, young_used_bytes() / K, old_used_bytes() / K,
               capacity() / K, _region_manager.committed_capacity_bytes() / K,
               _region_manager.low_committed_bytes() / K,
               _region_manager.high_committed_bytes() / K);
  st->print_cr("  soft_target=%zuK young_trigger=%zuK old_trigger=%zuK headroom=%u%% compact=%u%%",
               _soft_target_bytes / K, _young_trigger_bytes / K, _old_trigger_bytes / K,
               _effective_headroom_percent, _effective_compact_threshold_percent);
  MetaspaceUtils::print_on(st);
}

void LowmemHeap::print_gc_on(outputStream* st) const {
  print_heap_on(st);
}

bool LowmemHeap::print_location(outputStream* st, void* addr) const {
  if (!is_in_reserved(addr)) {
    return false;
  }
  uint32_t idx = _region_manager.addr_to_granule(addr);
  if (!_region_manager.is_granule_committed(idx)) {
    st->print_cr(PTR_FORMAT " is in uncommitted middle gap of LowmemGC heap", p2i(addr));
    return true;
  }
  const LowmemRegionDesc* head = _region_manager.head_region_for(addr);
  st->print_cr(PTR_FORMAT " is in LowmemGC region %u (class=%u gen=%s [%p, %p) top=%p)",
               p2i(addr), head->index(), (uint)head->size_class(),
               head->is_young() ? "Young" : "Old",
               head->bottom(), head->end(), head->top());
  return true;
}
