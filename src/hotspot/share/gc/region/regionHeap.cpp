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

#include "gc/region/regionCollector.hpp"
#include "gc/region/regionHeap.inline.hpp"
#include "gc/region/regionMemoryPool.hpp"
#include "gc/region/regionVMOperations.hpp"
#include "gc/region/regionYoungCollector.hpp"
#include "gc/shared/cardTableBarrierSet.hpp"
#include "gc/shared/fullGCForwarding.hpp"
#include "gc/shared/gc_globals.hpp"
#include "gc/shared/gcLocker.hpp"
#include "gc/shared/gcLogPrecious.hpp"
#include "gc/shared/locationPrinter.inline.hpp"
#include "gc/shared/scavengableNMethods.hpp"
#include "logging/log.hpp"
#include "memory/metaspaceUtils.hpp"
#include "memory/universe.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/atomicAccess.hpp"
#include "runtime/init.hpp"
#include "runtime/mutexLocker.hpp"
#include "runtime/os.hpp"
#include "runtime/safepoint.hpp"
#include "runtime/task.hpp"
#include "runtime/vmThread.hpp"
#include "services/memoryService.hpp"
#include "utilities/align.hpp"
#include "utilities/ostream.hpp"

// Periodic task registered on HotSpot's existing WatcherThread (zero extra GC
// threads). Checks once per second for warm free Eden granules idle >= 10s
// (or immediately under OS memory pressure) and disclaims them to the OS.
class RegionIdleDisclaimTask : public PeriodicTask {
public:
  static constexpr size_t TickIntervalMs = 1000;
  static constexpr uint32_t IdleAgeSec   = 10;

  RegionIdleDisclaimTask() : PeriodicTask(TickIntervalMs) {}

  void task() override {
    RegionHeap* heap = RegionHeap::heap();
    if (heap != nullptr) {
      heap->idle_disclaim_tick();
    }
  }
};

bool RegionIsScavengableClosure::do_object_b(oop obj) {
  return RegionHeap::heap()->is_in_young(obj);
}

bool RegionYoungIsAliveClosure::do_object_b(oop obj) {
  return !RegionHeap::heap()->is_in_young_cset(obj) || obj->is_forwarded();
}

RegionHeap::RegionHeap() :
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
    _memory_manager("RegionGC"),
    _pool(nullptr),
    _current_small_region(nullptr),
    _current_medium_region(nullptr),
    _reusable_old_small(),
    _reusable_old_medium(),
    _small_object_limit_words(0),
    _medium_object_limit_words(0),
    _max_tlab_size(0),
    _used_bytes(0),
    _young_bytes(0),
    _old_bytes(0),
    _allocated_bytes_since_gc(0),
    _allocated_bytes_since_full_gc(0),
    _last_live_bytes(0),
    _last_old_live_bytes(0),
    _gc_trigger_bytes(0),
    _young_trigger_bytes(0),
    _old_trigger_bytes(0),
    _effective_headroom_percent(50),
    _effective_compact_threshold_percent(75),
    _dynamic_young_max_bytes(SIZE_MAX),
    _dynamic_soft_max_bytes(SIZE_MAX),
    _last_minor_gc_ns(0),
    _autotune_young_bytes(0),
    _idle_disclaim_task(nullptr) {
}

RegionHeap* RegionHeap::heap() {
  return named_heap<RegionHeap>(CollectedHeap::Region);
}

jint RegionHeap::initialize() {
  size_t align = HeapAlignment;
  size_t max_byte_size = align_up(MaxHeapSize, align);

  ReservedHeapSpace heap_rs = Universe::reserve_heap(max_byte_size, align);
  if (!heap_rs.is_reserved()) {
    vm_exit_during_initialization("RegionGC: Could not reserve heap space");
    return JNI_ENOMEM;
  }

  initialize_reserved_region(heap_rs);

  os::trace_page_sizes("Heap",
                       MinHeapSize,
                       max_byte_size,
                       heap_rs.base(),
                       heap_rs.size(),
                       heap_rs.page_size());

  // Initialize CardTable and install standard CardTableBarrierSet (zero compiler changes).
  _card_table = new RegionCardTable(_reserved);
  _card_table->initialize(_reserved.start(), _reserved.end());
  BarrierSet::set_barrier_set(new CardTableBarrierSet(_card_table));

  // Initialize Block Offset Table, on-demand mark bitmap, and region manager.
  _bot.initialize(_reserved);
  _mark_bitmap.initialize(_reserved);
  _region_manager.initialize(heap_rs, _card_table, &_mark_bitmap, &_bot);

  ScavengableNMethods::initialize(&_is_scavengable);
  FullGCForwarding::initialize(_reserved);

  // STW pause worker pool (zero concurrent background threads).
  _workers = new WorkerThreads("GC Thread", ParallelGCThreads);
  if (_workers == nullptr) {
    return JNI_ENOMEM;
  }
  _workers->initialize_workers();

  // Compute object size class boundaries and TLAB limits.
  // Allow TLABs up to half a Small region (128K for default 256K Small regions),
  // matching G1's RegionSize/2 rule so high-rate mutators avoid tiny-TLAB thrash
  // while packing densely into Small regions.
  _small_object_limit_words  = RegionSmallObjectLimit / HeapWordSize;
  _medium_object_limit_words = RegionMediumObjectLimit / HeapWordSize;
  size_t max_tlab_words = align_down((RegionSmallSize / 2) / HeapWordSize, MinObjAlignment);
  max_tlab_words = MAX2(max_tlab_words, align_object_size(_small_object_limit_words));
  _max_tlab_size = MIN2(CollectedHeap::max_tlab_size(), max_tlab_words);

  // Evaluate initial OS / container memory pressure before setting triggers.
  _dynamic_soft_max_bytes = max_capacity();
  update_os_memory_pressure();

  // Initial triggers before first GC.
  size_t soft_max = effective_soft_max_bytes();
  size_t init_trigger = MAX2<size_t>(RegionGCMinTriggerBytes,
                                     MIN2<size_t>(InitialHeapSize, soft_max));
  size_t capped_init = MIN2<size_t>(init_trigger, MAX2<size_t>(32 * M, RegionGCMinTriggerBytes));
  _gc_trigger_bytes = MIN2(capped_init, soft_max);
  _old_trigger_bytes = _gc_trigger_bytes;
  _young_trigger_bytes = compute_young_trigger_bytes(0);

  physical_memory_size_type phys_mem = os::physical_memory();
  physical_memory_size_type avail_mem = 0;
  (void)os::available_memory(avail_mem);

  log_info_p(gc, init)("RegionGC initialized: Granule=%zuK Small=%zuK(<=%zuK) Medium=%zuK(<=%zuK) Large>%zuK ReserveMax=%zuM Min=%zuM SoftMax=%zuM HostRAM=%zuM(avail=%zuM) Workers=%u Gen=%s YoungMin=%zuM Tenuring=%u Disclaim=%s",
                       RegionGranuleSize / K,
                       RegionSmallSize / K,
                       RegionSmallObjectLimit / K,
                       RegionMediumSize / K,
                       RegionMediumObjectLimit / K,
                       RegionMediumObjectLimit / K,
                       max_byte_size / M,
                       MinHeapSize / M,
                       soft_max / M,
                       (size_t)(phys_mem / M),
                       (size_t)(avail_mem / M),
                       ParallelGCThreads,
                       BOOL_TO_STR(RegionGCGenerational),
                       RegionGCYoungSizeMin / M,
                       RegionGCTenuringThreshold,
                       BOOL_TO_STR(RegionGCDisclaimImmediate));

  return JNI_OK;
}

void RegionHeap::initialize_serviceability() {
  _pool = new RegionMemoryPool(this);
  _memory_manager.add_pool(_pool);
}

void RegionHeap::post_initialize() {
  CollectedHeap::post_initialize();
  // ReferenceProcessor depends on statics initialized in CollectedHeap::post_initialize().
  _ref_processor = new ReferenceProcessor(&_always_true_closure,
                                          ParallelGCThreads,
                                          ParallelGCThreads,
                                          false /* concurrent_discovery */,
                                          &_is_alive_closure);
  _young_ref_processor = new ReferenceProcessor(&_always_true_closure,
                                                ParallelGCThreads,
                                                ParallelGCThreads,
                                                false /* concurrent_discovery */,
                                                &_young_is_alive_closure);
  if (RegionGCDisclaimImmediate) {
    _idle_disclaim_task = new RegionIdleDisclaimTask();
    _idle_disclaim_task->enroll();
  }
}

void RegionHeap::stop() {
  if (_idle_disclaim_task != nullptr) {
    _idle_disclaim_task->disenroll();
    delete _idle_disclaim_task;
    _idle_disclaim_task = nullptr;
  }
}

uint32_t RegionHeap::warm_young_granules_budget() const {
  if (!RegionGCDisclaimImmediate || is_under_os_memory_pressure()) {
    return 0;
  }
  // Keep freed granules warm for active reuse; WatcherThread automatically
  // disclaims any granule unused for >= 10s (or immediately under OS pressure).
  return UINT32_MAX;
}

uint32_t RegionHeap::warm_full_gc_granules_budget() const {
  if (!RegionGCDisclaimImmediate || is_under_os_memory_pressure()) {
    return 0;
  }
  // Keep freed granules warm across active Full GCs (System.gc() and OS pressure
  // force keep_warm=0 + disclaim_all_warm_granules()).
  return UINT32_MAX;
}

void RegionHeap::idle_disclaim_tick() {
  if (!is_init_completed() || !RegionGCDisclaimImmediate) {
    return;
  }
  uint32_t max_age_sec = RegionIdleDisclaimTask::IdleAgeSec;
  physical_memory_size_type phys = os::physical_memory();
  physical_memory_size_type avail = 0;
  if (phys > 0 && os::available_memory(avail)) {
    uint avail_pct = (uint)MIN2<uint64_t>(100, (uint64_t(avail) * 100) / uint64_t(phys));
    const bool pressure = (avail < 512 * M) || (avail_pct < 10 && avail < 2 * G);
    if (pressure) {
      max_age_sec = 0;
    }
  }
  _region_manager.disclaim_expired_warm_granules(max_age_sec);
}

GrowableArray<GCMemoryManager*> RegionHeap::memory_managers() {
  GrowableArray<GCMemoryManager*> managers(1);
  managers.append(&_memory_manager);
  return managers;
}

GrowableArray<MemoryPool*> RegionHeap::memory_pools() {
  GrowableArray<MemoryPool*> pools(1);
  pools.append(_pool);
  return pools;
}

size_t RegionHeap::capacity() const {
  size_t cap = _region_manager.resident_capacity_bytes();
  size_t u = used();
  return MIN2(MAX2(cap, u), max_capacity());
}

bool RegionHeap::is_in(const void* p) const {
  if (!_reserved.contains(p)) {
    return false;
  }
  uint32_t idx = _region_manager.addr_to_granule(p);
  if (idx >= _region_manager.committed_granules()) {
    return false;
  }
  RegionDesc* head = _region_manager.head_region_for(p);
  return head->is_head() && head->is_allocated(p);
}

void RegionHeap::update_os_memory_pressure() {
  physical_memory_size_type phys = os::physical_memory();
  physical_memory_size_type avail = 0;
  if (phys == 0 || !os::available_memory(avail)) {
    _effective_headroom_percent = RegionGCHeadroomPercent;
    _effective_compact_threshold_percent = RegionGCCompactThresholdPercent;
    _dynamic_young_max_bytes = SIZE_MAX;
    _dynamic_soft_max_bytes = max_capacity();
    return;
  }

  uint avail_pct = (uint)MIN2<uint64_t>(100, (uint64_t(avail) * 100) / uint64_t(phys));
  size_t active = _region_manager.active_bytes();

  // Trigger OS memory pressure only when free host/container RAM is genuinely tight
  // (avoid false triggers on large hosts that still have gigabytes of free RAM).
  const bool high_pressure     = (avail < 256 * M) || (avail_pct < 5  && avail < 1 * G);
  const bool moderate_pressure = (avail < 512 * M) || (avail_pct < 10 && avail < 2 * G);

  if (high_pressure) {
    // High OS/container memory pressure: tighten headroom, cap Young, compact aggressively,
    // and dynamically lower soft-max so RegionGC returns pages before the OS OOM killer fires.
    _effective_headroom_percent = MIN2<uint>(RegionGCHeadroomPercent, 15);
    _effective_compact_threshold_percent = MAX2<uint>(RegionGCCompactThresholdPercent, 90);
    _dynamic_young_max_bytes = clamp<size_t>((size_t)(avail / 8), 4 * M, 16 * M);
    size_t headroom_cap = (size_t)(avail / 2);
    _dynamic_soft_max_bytes = (active + headroom_cap >= active)
                              ? MIN2(active + headroom_cap, max_capacity())
                              : max_capacity();
    log_debug(gc, ergo)("RegionGC high OS memory pressure: avail=%zuM/%zuM (%u%%) -> headroom=%u%% compact=%u%% youngMax=%zuM softMax=%zuM",
                        (size_t)(avail / M), (size_t)(phys / M), avail_pct,
                        _effective_headroom_percent, _effective_compact_threshold_percent,
                        _dynamic_young_max_bytes / M, _dynamic_soft_max_bytes / M);
  } else if (moderate_pressure) {
    // Moderate OS/container memory pressure: keep heap extra lean.
    _effective_headroom_percent = MIN2<uint>(RegionGCHeadroomPercent, 25);
    _effective_compact_threshold_percent = MAX2<uint>(RegionGCCompactThresholdPercent, 85);
    _dynamic_young_max_bytes = clamp<size_t>((size_t)(avail / 4), 8 * M, 64 * M);
    _dynamic_soft_max_bytes = max_capacity();
    log_debug(gc, ergo)("RegionGC moderate OS memory pressure: avail=%zuM/%zuM (%u%%) -> headroom=%u%% compact=%u%% youngMax=%zuM",
                        (size_t)(avail / M), (size_t)(phys / M), avail_pct,
                        _effective_headroom_percent, _effective_compact_threshold_percent,
                        _dynamic_young_max_bytes / M);
  } else {
    _effective_headroom_percent = RegionGCHeadroomPercent;
    _effective_compact_threshold_percent = RegionGCCompactThresholdPercent;
    _dynamic_young_max_bytes = SIZE_MAX;
    _dynamic_soft_max_bytes = max_capacity();
  }
}

size_t RegionHeap::effective_soft_max_bytes() const {
  size_t soft_max = AtomicAccess::load(&SoftMaxHeapSize);
  size_t base = (soft_max == 0) ? max_capacity() : clamp(soft_max, MinHeapSize, max_capacity());
  return MIN2(base, MAX2(_dynamic_soft_max_bytes, MinHeapSize));
}

size_t RegionHeap::compute_young_trigger_bytes(size_t old_live) const {
  size_t soft_max = effective_soft_max_bytes();
  size_t young_min = MIN2<size_t>(RegionGCYoungSizeMin, soft_max / 2);
  young_min = MIN2(young_min, _dynamic_young_max_bytes);
  young_min = MAX2<size_t>(young_min, RegionSmallSize * 4);

  size_t young_max = (RegionGCYoungSizeMax > 0)
                     ? RegionGCYoungSizeMax
                     : clamp<size_t>(soft_max / 4, young_min, 256 * M);
  young_max = MIN2(young_max, _dynamic_young_max_bytes);
  young_max = MAX2(young_max, young_min);

  size_t scaled = (size_t)((double)old_live * (double)RegionGCYoungPercent / 100.0);
  size_t target = clamp(scaled, young_min, young_max);

  // Keep Old + Young within SoftMaxHeapSize when possible while preventing tiny Young thrash.
  if (old_live + young_min <= soft_max) {
    target = MIN2(target, soft_max - old_live);
  }
  return MAX2(target, RegionSmallSize * 4);
}

bool RegionHeap::should_trigger_minor_gc_locked(size_t extra_bytes) const {
  if (!is_init_completed() || !RegionGCGenerational) {
    return false;
  }
  if (_young_bytes.load_relaxed() + extra_bytes > _young_trigger_bytes) {
    return true;
  }
  return false;
}

bool RegionHeap::should_trigger_full_gc_locked(size_t extra_bytes) const {
  if (!is_init_completed()) {
    return false;
  }

  size_t soft_max = effective_soft_max_bytes();
  if (!RegionGCGenerational) {
    size_t active_after = _region_manager.active_bytes() + extra_bytes;
    if (active_after > soft_max) {
      return true;
    }
    size_t alloc_since = _allocated_bytes_since_gc.load_relaxed();
    if (_last_live_bytes + alloc_since + extra_bytes > _gc_trigger_bytes) {
      return true;
    }
    return false;
  }

  // Generational Full GC triggers:
  // 1. Old set exceeded adaptive Old headroom budget.
  size_t old_now = _old_bytes.load_relaxed();
  if (old_now + extra_bytes > _old_trigger_bytes) {
    return true;
  }
  // 2. Old bytes alone exceed SoftMaxHeapSize (Minor GC cannot free Old).
  if (old_now + extra_bytes > soft_max && old_now > _last_old_live_bytes) {
    return true;
  }
  // 3. Periodic Old reclamation: if Old holds meaningful data (>= 32M) and cumulative
  // allocations since the last Full GC exceed RegionGCOldReclaimAllocRatio * Old (min 256M),
  // run a Full GC so dropped caches in Old are reclaimed promptly even with 0 promotion,
  // without thrashing tiny Old sets (10-20M) during high-churn Young bursts.
  if (old_now >= MAX2<size_t>(RegionGCMinTriggerBytes, 32 * M)) {
    size_t reclaim_threshold = MAX2<size_t>(old_now * RegionGCOldReclaimAllocRatio, 256 * M);
    if (_allocated_bytes_since_full_gc.load_relaxed() + extra_bytes > reclaim_threshold) {
      return true;
    }
  }
  return false;
}

bool RegionHeap::should_trigger_gc_locked(size_t extra_bytes, bool is_young_alloc) const {
  if (!is_init_completed()) {
    return false;
  }
  if (!RegionGCGenerational) {
    return should_trigger_full_gc_locked(extra_bytes);
  }
  if (is_young_alloc) {
    if (should_trigger_minor_gc_locked(extra_bytes)) {
      return true;
    }
    size_t active_after = _region_manager.active_bytes() + extra_bytes;
    if (active_after > effective_soft_max_bytes()) {
      return true;
    }
    return false;
  } else {
    if (should_trigger_full_gc_locked(extra_bytes)) {
      return true;
    }
    size_t active_after = _region_manager.active_bytes() + extra_bytes;
    if (active_after > effective_soft_max_bytes()) {
      return true;
    }
    return false;
  }
}

HeapWord* RegionHeap::try_allocate_small_fast(size_t word_size) {
  RegionDesc* r = _current_small_region.load_acquire();
  if (r != nullptr) {
    HeapWord* res = r->par_allocate(word_size);
    if (res != nullptr) {
      size_t bytes = word_size * HeapWordSize;
      _used_bytes.add_then_fetch(bytes, memory_order_relaxed);
      if (RegionGCGenerational) {
        _young_bytes.add_then_fetch(bytes, memory_order_relaxed);
      } else {
        _old_bytes.add_then_fetch(bytes, memory_order_relaxed);
      }
      _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
      _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
      return res;
    }
  }
  return nullptr;
}

HeapWord* RegionHeap::try_allocate_tlab_fast(size_t min_words,
                                             size_t max_words,
                                             size_t* actual_words) {
  RegionDesc* r = _current_small_region.load_acquire();
  if (r != nullptr) {
    size_t got = 0;
    HeapWord* res = r->par_allocate_at_least(min_words, max_words, &got);
    if (res != nullptr) {
      size_t bytes = got * HeapWordSize;
      _used_bytes.add_then_fetch(bytes, memory_order_relaxed);
      if (RegionGCGenerational) {
        _young_bytes.add_then_fetch(bytes, memory_order_relaxed);
      } else {
        _old_bytes.add_then_fetch(bytes, memory_order_relaxed);
      }
      _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
      _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
      *actual_words = got;
      return res;
    }
  }
  return nullptr;
}

HeapWord* RegionHeap::try_allocate_medium_fast(size_t word_size) {
  RegionDesc* r = _current_medium_region.load_acquire();
  if (r != nullptr) {
    HeapWord* res = r->par_allocate(word_size);
    if (res != nullptr) {
      size_t bytes = word_size * HeapWordSize;
      _used_bytes.add_then_fetch(bytes, memory_order_relaxed);
      if (RegionGCGenerational) {
        _young_bytes.add_then_fetch(bytes, memory_order_relaxed);
      } else {
        _old_bytes.add_then_fetch(bytes, memory_order_relaxed);
      }
      _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
      _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
      return res;
    }
  }
  return nullptr;
}

HeapWord* RegionHeap::allocate_small_locked(size_t word_size, bool respect_trigger) {
  // Retry current region in case another thread installed a new one.
  HeapWord* res = try_allocate_small_fast(word_size);
  if (res != nullptr) {
    return res;
  }

  if (respect_trigger && should_trigger_gc_locked(RegionSmallSize, RegionGCGenerational)) {
    return nullptr;
  }

  RegionDesc::Generation gen = RegionGCGenerational ? RegionDesc::Young : RegionDesc::Old;
  RegionDesc* r = _region_manager.allocate_small_region(gen);
  if (r == nullptr) {
    return nullptr;
  }

  res = r->par_allocate(word_size);
  assert(res != nullptr, "Fresh Small region must satisfy word_size=%zu", word_size);
  _current_small_region.release_store(r);

  size_t bytes = word_size * HeapWordSize;
  _used_bytes.add_then_fetch(bytes, memory_order_relaxed);
  if (RegionGCGenerational) {
    _young_bytes.add_then_fetch(bytes, memory_order_relaxed);
  } else {
    _old_bytes.add_then_fetch(bytes, memory_order_relaxed);
  }
  _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
  return res;
}

HeapWord* RegionHeap::allocate_medium_locked(size_t word_size, bool respect_trigger) {
  HeapWord* res = try_allocate_medium_fast(word_size);
  if (res != nullptr) {
    return res;
  }

  if (respect_trigger && should_trigger_gc_locked(RegionMediumSize, RegionGCGenerational)) {
    return nullptr;
  }

  RegionDesc::Generation gen = RegionGCGenerational ? RegionDesc::Young : RegionDesc::Old;
  RegionDesc* r = _region_manager.allocate_medium_region(gen);
  if (r == nullptr) {
    return nullptr;
  }

  res = r->par_allocate(word_size);
  assert(res != nullptr, "Fresh Medium region must satisfy word_size=%zu", word_size);
  _current_medium_region.release_store(r);

  size_t bytes = word_size * HeapWordSize;
  _used_bytes.add_then_fetch(bytes, memory_order_relaxed);
  if (RegionGCGenerational) {
    _young_bytes.add_then_fetch(bytes, memory_order_relaxed);
  } else {
    _old_bytes.add_then_fetch(bytes, memory_order_relaxed);
  }
  _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
  return res;
}

HeapWord* RegionHeap::allocate_large_locked(size_t word_size, bool respect_trigger) {
  size_t bytes = word_size * HeapWordSize;
  size_t span_bytes = align_up(bytes, _region_manager.granule_bytes());

  if (respect_trigger && should_trigger_gc_locked(span_bytes, /* is_young_alloc */ false)) {
    return nullptr;
  }

  // Large objects always allocate directly into Old (never copied, 0 BOT overhead).
  RegionDesc* r = _region_manager.allocate_large_region(word_size, RegionDesc::Old);
  if (r == nullptr) {
    return nullptr;
  }

  _used_bytes.add_then_fetch(bytes, memory_order_relaxed);
  _old_bytes.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_full_gc.add_then_fetch(bytes, memory_order_relaxed);
  return r->bottom();
}

HeapWord* RegionHeap::allocate_no_gc(size_t word_size, bool is_tlab, bool respect_trigger) {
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

HeapWord* RegionHeap::allocate_work(size_t word_size, bool is_tlab) {
  assert(is_object_aligned(word_size), "word_size=%zu must be object-aligned", word_size);

  if (!is_init_completed()) {
    // During bootstrap before safepoints are enabled, bypass soft trigger.
    return allocate_no_gc(word_size, is_tlab, /* respect_trigger */ false);
  }

  for (uint try_count = 1; ; try_count++) {
    HeapWord* res = allocate_no_gc(word_size, is_tlab, /* respect_trigger */ true);
    if (res != nullptr) {
      return res;
    }

    uint gc_count_before;
    {
      MutexLocker ml(Heap_lock);
      // Retry under lock in case a GC completed while waiting for Heap_lock.
      if (is_tlab || word_size <= _small_object_limit_words) {
        res = allocate_small_locked(word_size, /* respect_trigger */ true);
      } else if (word_size <= _medium_object_limit_words) {
        res = allocate_medium_locked(word_size, /* respect_trigger */ true);
      } else {
        res = allocate_large_locked(word_size, /* respect_trigger */ true);
      }
      if (res != nullptr) {
        return res;
      }
      gc_count_before = total_collections();
    }

    VM_RegionCollectForAllocation op(word_size, is_tlab, gc_count_before);
    VMThread::execute(&op);
    if (op.gc_succeeded()) {
      return op.result();
    }

    if ((QueuedAllocationWarningCount > 0) &&
        (try_count % QueuedAllocationWarningCount == 0)) {
      log_warning(gc, ergo)("RegionHeap::allocate_work retries %u times, size=%zu %s",
                            try_count, word_size, is_tlab ? "(TLAB)" : "");
    }
  }
}

HeapWord* RegionHeap::mem_allocate(size_t size) {
  return allocate_work(size, /* is_tlab */ false);
}

HeapWord* RegionHeap::allocate_new_tlab(size_t min_size,
                                        size_t requested_size,
                                        size_t* actual_size) {
  size_t size = clamp(requested_size, min_size, _max_tlab_size);
  size = align_up(size, MinObjAlignment);
  if (size > _max_tlab_size) {
    size = align_down(_max_tlab_size, MinObjAlignment);
  }
  if (size < min_size) {
    return nullptr;
  }

  // Fast path: pack cleanly into the current Small region (accepting down to
  // half the requested TLAB size if at least min_size fits) to avoid wasting
  // Small region tail space with larger 128K TLABs.
  size_t min_aligned = align_up(min_size, MinObjAlignment);
  size_t fast_min = MAX2(min_aligned, align_up(size / 2, MinObjAlignment));
  HeapWord* res = try_allocate_tlab_fast(fast_min, size, actual_size);
  if (res != nullptr) {
    return res;
  }

  res = allocate_no_gc(size, /* is_tlab */ true, /* respect_trigger */ true);
  if (res != nullptr) {
    *actual_size = size;
    return res;
  }

  // If requested TLAB didn't fit, try smaller TLAB before triggering GC.
  if (min_size < size) {
    if (min_aligned <= _max_tlab_size) {
      res = allocate_no_gc(min_aligned, /* is_tlab */ true, /* respect_trigger */ true);
      if (res != nullptr) {
        *actual_size = min_aligned;
        return res;
      }
    }
  }

  // Trigger GC and allocate TLAB.
  res = allocate_work(size, /* is_tlab */ true);
  if (res != nullptr) {
    *actual_size = size;
  }
  return res;
}

HeapWord* RegionHeap::satisfy_failed_allocation(size_t word_size, bool is_tlab) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");

  // Retry first in case a preceding GC already freed space.
  HeapWord* res = allocate_no_gc(word_size, is_tlab, /* respect_trigger */ true);
  if (res != nullptr) {
    return res;
  }

  // In generational mode, try a fast parallel Minor GC first unless an Old/Full
  // GC trigger has already fired (accounting for Large Old allocations).
  bool is_large_alloc = !is_tlab && (word_size > _medium_object_limit_words);
  size_t old_extra = is_large_alloc
                     ? align_up(word_size * HeapWordSize, _region_manager.granule_bytes())
                     : 0;
  if (RegionGCGenerational && !should_trigger_full_gc_locked(old_extra)) {
    bool minor_ran = collect_minor_at_safepoint();
    if (minor_ran) {
      // If Minor GC promotions did not push Old past its Full GC trigger,
      // satisfy the allocation directly without running a Full GC.
      if (!should_trigger_full_gc_locked(old_extra)) {
        res = allocate_no_gc(word_size, is_tlab, /* respect_trigger */ false);
        if (res != nullptr) {
          return res;
        }
      }
    }
  }

  // Run Full STW collection (preserve soft references).
  collect_at_safepoint(/* clear_all_soft_refs */ false);

  res = allocate_no_gc(word_size, is_tlab, /* respect_trigger */ false);
  if (res != nullptr) {
    return res;
  }

  // Still out of space: retry clearing all soft references & maximal compaction.
  collect_at_safepoint(/* clear_all_soft_refs */ true);

  return allocate_no_gc(word_size, is_tlab, /* respect_trigger */ false);
}

void RegionHeap::collect(GCCause::Cause cause) {
  uint gc_count_before;
  uint full_gc_count_before;
  {
    MutexLocker ml(Heap_lock);
    gc_count_before = total_collections();
    full_gc_count_before = total_full_collections();
  }

  VM_RegionGCCollect op(gc_count_before, full_gc_count_before, cause);
  VMThread::execute(&op);
}

void RegionHeap::do_full_collection(bool clear_all_soft_refs) {
  collect_at_safepoint(clear_all_soft_refs);
}

bool RegionHeap::should_clear_all_soft_refs() const {
  return _gc_cause == GCCause::_metadata_GC_clear_soft_refs ||
         _gc_cause == GCCause::_wb_full_gc;
}

void RegionHeap::collect_at_safepoint(bool clear_all_soft_refs) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");
  RegionCollector collector(this);
  collector.collect(clear_all_soft_refs);
}

bool RegionHeap::collect_minor_at_safepoint() {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");
  RegionYoungCollector collector(this);
  return collector.collect();
}

void RegionHeap::update_after_full_gc(size_t live_bytes) {
  update_os_memory_pressure();

  _last_live_bytes = live_bytes;
  _last_old_live_bytes = live_bytes;
  _used_bytes.store_relaxed(live_bytes);
  _young_bytes.store_relaxed(0);
  _old_bytes.store_relaxed(live_bytes);
  _allocated_bytes_since_gc.store_relaxed(0);
  _allocated_bytes_since_full_gc.store_relaxed(0);

  size_t headroom = (size_t)((double)live_bytes * (double)_effective_headroom_percent / 100.0);
  headroom = MAX2<size_t>(headroom, MIN2<size_t>(RegionGCMinTriggerBytes, _dynamic_young_max_bytes));

  size_t soft_max = effective_soft_max_bytes();
  size_t target = live_bytes + headroom;
  if (target < live_bytes) { // overflow guard
    target = max_capacity();
  }
  // Honor SoftMaxHeapSize, while ensuring at least minimal headroom if live > soft_max
  // to avoid pathological back-to-back GC thrashing.
  size_t min_headroom = MIN2<size_t>(RegionGCMinTriggerBytes, 4 * M);
  if (live_bytes + min_headroom <= soft_max) {
    _gc_trigger_bytes = MIN2(target, soft_max);
  } else {
    _gc_trigger_bytes = MIN2(live_bytes + min_headroom, max_capacity());
  }

  _old_trigger_bytes = _gc_trigger_bytes;
  // Reset transient Young autotune bonus after Full GC so idle/post-burst footprints stay lean.
  _autotune_young_bytes = 0;
  _young_trigger_bytes = compute_young_trigger_bytes(live_bytes);

  update_capacity_and_used_at_gc();
}

void RegionHeap::update_after_minor_gc(size_t survived_young_bytes,
                                       size_t promoted_old_bytes,
                                       size_t old_bytes_total) {
  update_os_memory_pressure();

  const size_t young_before = _young_bytes.load_relaxed();
  const jlong now_ns = os::javaTimeNanos();
  const double interval_ms = (_last_minor_gc_ns > 0 && now_ns > _last_minor_gc_ns)
                             ? (double)(now_ns - _last_minor_gc_ns) / 1000000.0
                             : 1000.0;
  _last_minor_gc_ns = now_ns;

  const size_t retained = survived_young_bytes + promoted_old_bytes;
  const uint retain_pct = (young_before > 0)
                          ? (uint)MIN2<size_t>(100, (retained * 100) / young_before)
                          : 100;

  size_t total_used = survived_young_bytes + old_bytes_total;
  _used_bytes.store_relaxed(total_used);
  _young_bytes.store_relaxed(survived_young_bytes);
  _old_bytes.store_relaxed(old_bytes_total);
  _allocated_bytes_since_gc.store_relaxed(0);

  // Baseline lean Young budget.
  size_t base_young = compute_young_trigger_bytes(old_bytes_total);

  // Survival-rate & allocation-rate driven Young autotune:
  // - Grow transiently when Minor GCs fire rapidly (< 80ms apart) and almost all
  //   Young objects die (<= 15% retained) while host/container RAM is abundant.
  // - Decay smoothly back to baseline when churn slows (> 250ms), retention climbs
  //   (> 25%), or OS memory pressure appears.
  // - Respect explicit RegionGCYoungSizeMax and SoftMaxHeapSize at all times.
  size_t soft_max = effective_soft_max_bytes();
  size_t hard_max = (RegionGCYoungSizeMax > 0)
                    ? RegionGCYoungSizeMax
                    : clamp<size_t>(soft_max / 4, base_young, 256 * M);
  hard_max = MIN2(hard_max, _dynamic_young_max_bytes);
  if (old_bytes_total + base_young <= soft_max) {
    hard_max = MIN2(hard_max, soft_max - old_bytes_total);
  }

  // Cap autotune growth cleanly so RegionGC stays far leaner than G1/ZGC even at peak churn.
  size_t autotune_ceil = MIN2(hard_max, MAX2<size_t>(96 * M, base_young * 2));
  physical_memory_size_type avail_mem = 0;
  if (os::available_memory(avail_mem) && avail_mem > 0) {
    autotune_ceil = MIN2(autotune_ceil, MAX2<size_t>(base_young, (size_t)(avail_mem / 16)));
  }

  if (_dynamic_young_max_bytes != SIZE_MAX) {
    // Under OS/container memory pressure: immediately drop any autotune expansion.
    _autotune_young_bytes = 0;
  } else if (interval_ms < 80.0 && retain_pct <= 15) {
    size_t cur = MAX2(_autotune_young_bytes, base_young);
    size_t next = align_up((cur * 3) / 2, RegionSmallSize);
    _autotune_young_bytes = MIN2(next, autotune_ceil);
    log_debug(gc, ergo)("RegionGC Young autotune grow: interval=%.1fms retain=%u%% youngBudget=%zuM (ceil=%zuM)",
                        interval_ms, retain_pct, _autotune_young_bytes / M, autotune_ceil / M);
  } else if (interval_ms > 250.0 || retain_pct > 25) {
    if (_autotune_young_bytes > base_young) {
      size_t decayed = align_down((_autotune_young_bytes * 3) / 4, RegionSmallSize);
      _autotune_young_bytes = (decayed > base_young) ? decayed : 0;
      log_debug(gc, ergo)("RegionGC Young autotune decay: interval=%.1fms retain=%u%% youngBudget=%zuM",
                          interval_ms, retain_pct, MAX2(_autotune_young_bytes, base_young) / M);
    } else {
      _autotune_young_bytes = 0;
    }
  } else if (_autotune_young_bytes > autotune_ceil) {
    _autotune_young_bytes = autotune_ceil;
  }

  size_t target_young = MAX2(base_young, _autotune_young_bytes);
  _young_trigger_bytes = MAX2(target_young, survived_young_bytes + MAX2(base_young / 2, RegionSmallSize * 8));

  update_capacity_and_used_at_gc();
}

void RegionHeap::pin_object(JavaThread* thread, oop obj) {
  if (obj != nullptr && _reserved.contains(obj)) {
    RegionDesc* r = _region_manager.head_region_for(obj);
    if (r->is_head()) {
      r->inc_pin_count();
    }
  }
}

void RegionHeap::unpin_object(JavaThread* thread, oop obj) {
  if (obj != nullptr && _reserved.contains(obj)) {
    RegionDesc* r = _region_manager.head_region_for(obj);
    if (r->is_head()) {
      r->dec_pin_count();
    }
  }
}

void RegionHeap::object_iterate(ObjectClosure* cl) {
  ensure_parsability(false);
  auto visit_region = [&](RegionDesc* r) {
    if (r->is_large()) {
      if (r->top() > r->bottom()) {
        cl->do_object(cast_to_oop(r->bottom()));
      }
    } else {
      HeapWord* cur = r->bottom();
      HeapWord* limit = r->top();
      while (cur < limit) {
        oop obj = cast_to_oop(cur);
        size_t sz = obj->size();
        cl->do_object(obj);
        cur += sz;
      }
    }
  };
  _region_manager.active_regions_do(visit_region);
}

bool RegionHeap::requires_barriers(stackChunkOop obj) const {
  return !is_in_young(obj);
}

void RegionHeap::gc_threads_do(ThreadClosure* tc) const {
  if (_workers != nullptr) {
    _workers->threads_do(tc);
  }
}

void RegionHeap::register_nmethod(nmethod* nm) {
  ScavengableNMethods::register_nmethod(nm);
}

void RegionHeap::unregister_nmethod(nmethod* nm) {
  ScavengableNMethods::unregister_nmethod(nm);
}

void RegionHeap::verify_nmethod(nmethod* nm) {
  ScavengableNMethods::verify_nmethod(nm);
}

void RegionHeap::prepare_for_verify() {
  ensure_parsability(false);
}

class RegionVerifyOopClosure : public BasicOopIterateClosure {
  const RegionHeap* _heap;
  bool              _check_old_to_young;
  bool              _has_unmarked_young_ref;

public:
  RegionVerifyOopClosure(const RegionHeap* heap, bool check_old_to_young) :
      _heap(heap),
      _check_old_to_young(check_old_to_young),
      _has_unmarked_young_ref(false) {}

  bool has_unmarked_young_ref() const { return _has_unmarked_young_ref; }
  void reset_unmarked_young_ref()     { _has_unmarked_young_ref = false; }

  template <typename T>
  void do_oop_work(T* p) {
    T raw = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(raw)) {
      oop obj = CompressedOops::decode_not_null(raw);
      guarantee(_heap->is_in(obj), "RegionGC verify: oop " PTR_FORMAT " at " PTR_FORMAT " not in heap",
                p2i(obj), p2i(p));
      guarantee(oopDesc::is_oop(obj), "RegionGC verify: invalid oop " PTR_FORMAT, p2i(obj));
      if (_check_old_to_young && _heap->is_in_young(obj)) {
        if (!_heap->card_table()->is_dirty_for_addr(p)) {
          _has_unmarked_young_ref = true;
        }
      }
    }
  }
  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

void RegionHeap::verify(VerifyOption option) {
  ensure_parsability(false);
  auto verify_region = [&](RegionDesc* r) {
    guarantee(r->is_head(), "expected head region");
    const bool check_cards = RegionGCGenerational && r->is_old();
    RegionVerifyOopClosure cl(this, check_cards);

    if (r->is_large()) {
      if (r->top() > r->bottom()) {
        oop obj = cast_to_oop(r->bottom());
        guarantee(oopDesc::is_oop(obj), "invalid large oop " PTR_FORMAT, p2i(obj));
        cl.reset_unmarked_young_ref();
        obj->oop_iterate(&cl);
        if (check_cards && cl.has_unmarked_young_ref()) {
          guarantee(!obj->is_objArray() && _card_table->is_dirty_for_addr(obj),
                    "RegionGC verify: unmarked Old->Young pointer in Large oop " PTR_FORMAT, p2i(obj));
        }
      }
    } else {
      if (check_cards) {
        _bot.verify_region(r);
      }
      HeapWord* cur = r->bottom();
      HeapWord* limit = r->top();
      while (cur < limit) {
        oop obj = cast_to_oop(cur);
        guarantee(oopDesc::is_oop(obj), "invalid oop " PTR_FORMAT, p2i(obj));
        size_t sz = obj->size();
        cl.reset_unmarked_young_ref();
        obj->oop_iterate(&cl);
        if (check_cards && cl.has_unmarked_young_ref()) {
          guarantee(!obj->is_objArray() && _card_table->is_dirty_for_addr(obj),
                    "RegionGC verify: unmarked Old->Young pointer in Old oop " PTR_FORMAT, p2i(obj));
        }
        cur += sz;
      }
      guarantee(cur == limit, "region walk overshoot");
    }
  };
  _region_manager.active_regions_do(verify_region);
}

void RegionHeap::print_heap_on(outputStream* st) const {
  st->print_cr("RegionGC heap: used=%zuK (young=%zuK old=%zuK) capacity=%zuK active=%zuK committed=%zuK max=%zuK",
               used() / K,
               _young_bytes.load_relaxed() / K,
               _old_bytes.load_relaxed() / K,
               capacity() / K,
               _region_manager.active_bytes() / K,
               _region_manager.committed_bytes() / K,
               max_capacity() / K);
  st->print_cr("  regions: small=%u medium=%u large=%u (granules active=%u disclaimed=%u committed=%u max=%u)",
               _region_manager.num_small_regions(),
               _region_manager.num_medium_regions(),
               _region_manager.num_large_regions(),
               _region_manager.active_granules(),
               _region_manager.disclaimed_granules(),
               _region_manager.committed_granules(),
               _region_manager.max_granules());
}

void RegionHeap::print_gc_on(outputStream* st) const {
  print_heap_on(st);
}

bool RegionHeap::print_location(outputStream* st, void* addr) const {
  if (!_reserved.contains(addr)) {
    return false;
  }
  uint32_t idx = _region_manager.addr_to_granule(addr);
  if (idx < _region_manager.committed_granules()) {
    RegionDesc* r = _region_manager.head_region_for(addr);
    st->print_cr(PTR_FORMAT " is in RegionGC %s(%s) region #%u [" PTR_FORMAT ", " PTR_FORMAT ", " PTR_FORMAT ")",
                 p2i(addr), r->state_name(), r->is_young() ? "Young" : "Old", r->index(),
                 p2i(r->bottom()), p2i(r->top()), p2i(r->end()));
    return true;
  }
  return false;
}
