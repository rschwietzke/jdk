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

#include "classfile/javaClasses.hpp"
#include "gc/shared/barrierSetNMethod.hpp"
#include "gc/shared/cardTableBarrierSet.hpp"
#include "gc/shared/collectedHeap.inline.hpp"
#include "gc/shared/fullGCForwarding.hpp"
#include "gc/shared/gcInitLogger.hpp"
#include "gc/shared/gcLocker.inline.hpp"
#include "gc/shared/gc_globals.hpp"
#include "gc/shared/locationPrinter.inline.hpp"
#include "gc/shared/referencePolicy.hpp"
#include "gc/shared/scavengableNMethods.hpp"
#include "gc/tiny/tinyHeap.inline.hpp"
#include "gc/tiny/tinyMemoryPool.hpp"
#include "gc/tiny/tinyVMOperations.hpp"
#include "logging/log.hpp"
#include "memory/memoryReserver.hpp"
#include "memory/metaspaceCounters.hpp"
#include "memory/universe.hpp"
#include "nmt/memTracker.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/globals_extension.hpp"
#include "runtime/init.hpp"
#include "runtime/java.hpp"
#include "runtime/mutexLocker.hpp"
#include "runtime/os.hpp"
#include "runtime/safepointVerifiers.hpp"
#include "runtime/vmThread.hpp"
#include "services/memoryManager.hpp"
#include "services/memoryService.hpp"
#include "utilities/align.hpp"
#include "utilities/integerCast.hpp"
#include "utilities/powerOfTwo.hpp"
#include "utilities/stack.inline.hpp"

#ifdef LINUX
#include <sys/mman.h>
#endif

class TinyIsScavengable : public BoolObjectClosure {
public:
  bool do_object_b(oop obj) override {
    return TinyHeap::heap()->is_in_young(obj);
  }
};

static TinyIsScavengable _tiny_is_scavengable;

class TinyYoungSubjectToDiscovery : public BoolObjectClosure {
public:
  bool do_object_b(oop obj) override {
    return TinyHeap::heap()->is_in_young(obj);
  }
};

static TinyYoungSubjectToDiscovery _tiny_young_discovery;
static AlwaysTrueClosure _tiny_full_discovery;

class TinySoftRefPolicy : public ReferencePolicy {
  TinyHeap* _heap;
  uint64_t  _max_interval;
public:
  explicit TinySoftRefPolicy(TinyHeap* heap) : _heap(heap), _max_interval(0) {}

  void setup() override {
    const size_t used_bytes = _heap->used_at_last_gc();
    uint64_t free_mb;
    if (FLAG_IS_CMDLINE(MaxHeapSize)) {
      const size_t free_bytes = (MaxHeapSize > used_bytes) ? (MaxHeapSize - used_bytes) : 0;
      free_mb = free_bytes / M;
    } else {
      // Adaptive native-app mode (no explicit -Xmx): measure headroom against TinyGC's
      // active soft target rather than the 4 GB virtual ceiling, and taper with used_bytes
      // to cut any SoftReference cache expansion feedback loop.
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
    jlong effective_clock = _heap->use_safepoint_soft_ref_clock()
                            ? _heap->safepoint_soft_ref_clock()
                            : timestamp_clock;
    jlong delta = java_subtract(effective_clock, java_lang_ref_SoftReference::timestamp(p));
    if (delta <= 0) {
      return false;
    }
    return integer_cast<uint64_t>(delta) > _max_interval;
  }
};

TinyHeap::TinyHeap()
  : CollectedHeap(),
    _region_bytes(0),
    _region_words(0),
    _region_shift(0),
    _humongous_threshold_words(0),
    _num_regions(0),
    _low_frontier(0),
    _high_frontier(0),
    _archive_start_idx(0),
    _archive_region_count(0),
    _archive_end(nullptr),
    _regions(nullptr),
    _fast_attr(nullptr),
    _fast_attr_biased(nullptr),
    _current_eden(nullptr),
    _current_old_alloc(nullptr),
    _current_old_noscan_alloc(nullptr),
    _current_survivor_alloc(nullptr),
    _young_pre_old_alloc(nullptr),
    _young_surv_scan_idx(0),
    _young_old_scan_idx(0),
    _young_hum_objarr_scan_idx(0),
    _eden_regions(16),
    _survivor_regions(8),
    _to_survivor_regions(8),
    _old_regions(32),
    _humongous_regions(16),
    _young_hum_objarr_queue(8),
    _pending_os_returns(8),
    _pending_os_returns_lock(new Mutex(Mutex::nosafepoint, "TinyPendingReturn_lock")),
    _pending_bitmap_release(false),
    _eden_bytes(0),
    _survivor_bytes(0),
    _old_bytes(0),
    _humongous_bytes(0),
    _young_humongous_bytes(0),
    _committed_regions(0),
    _os_returned_regions(0),
    _last_live_bytes(0),
    _last_old_live_bytes(0),
    _old_gc_trigger_bytes(0),
    _low_free_hint(0),
    _soft_target_bytes(0),
    _young_budget_bytes(0),
    _young_allocated_bytes(0),
    _last_gc_end_ns(0),
    _gc_cpu_ewma_pct(0.0),
    _adaptive_eden_extra_bytes(0),
    _young_surv_pct_ewma(25.0),
    _consecutive_low_yield_old_gcs(0),
    _idle_last_activity_ns(0),
    _idle_last_gc_count(0),
    _idle_last_young_alloc_bytes(0),
    _idle_last_eden(nullptr),
    _idle_last_eden_top(nullptr),
    _idle_hysteresis_flushed(false),
    _idle_reclaimed_since_alloc(false),
    _idle_has_post_reclaim(false),
    _idle_post_reclaim_gc_count(0),
    _idle_post_reclaim_used(0),
    _age_table(false /* global */),
    _tenuring_threshold(TinyMaxTenuringThreshold),
    _to_survivor_region_limit(2),
    _young_promoted_words(0),
    _card_table(nullptr),
    _bot(nullptr),
    _mark_bitmap(nullptr),
    _scanned_bitmap(nullptr),
    _young_ref_processor(nullptr),
    _full_ref_processor(nullptr),
    _young_manager(new GCMemoryManager("Tiny Young")),
    _old_manager(new GCMemoryManager("Tiny Old")),
    _pool(nullptr),
    _young_timer(new STWGCTimer()),
    _old_timer(new STWGCTimer()),
    _promotion_failed(false),
    _promo_failure_scan_stack(),
    _promo_failure_drain_in_progress(false),
    _safepoint_soft_ref_clock(0),
    _use_safepoint_soft_ref_clock(false) {
  GCLocker::initialize();
}

jint TinyHeap::initialize() {
  _region_bytes = TinyRegionSize;
  _region_words = _region_bytes / HeapWordSize;
  _region_shift = log2i_exact(_region_bytes);
  _humongous_threshold_words = _region_words / 2;

  size_t total_reserved = align_down(MaxHeapSize, HeapAlignment);
  if (total_reserved < _region_bytes * 8) {
    total_reserved = align_up(_region_bytes * 8, HeapAlignment);
  }

  ReservedHeapSpace heap_rs = Universe::reserve_heap(total_reserved, HeapAlignment);
  if (!heap_rs.is_reserved()) {
    vm_shutdown_during_initialization("Could not reserve space for TinyGC object heap");
    return JNI_ENOMEM;
  }

  initialize_reserved_region(heap_rs);
  assert(is_aligned(_reserved.start(), _region_bytes), "heap base must be region-aligned");

  _num_regions = (uint32_t)(_reserved.byte_size() >> _region_shift);
  _low_frontier = 0;
  _high_frontier = _num_regions;

  // Map region descriptor array lazily (anonymous RW zero-filled pages -> untouched
  // middle regions stay at 0 bytes physical RSS).
  size_t desc_bytes = align_up((size_t)_num_regions * sizeof(TinyRegion), os::vm_page_size());
  ReservedSpace desc_rs = MemoryReserver::reserve(desc_bytes, os::vm_allocation_granularity(),
                                                  os::vm_page_size(), mtGC);
  if (!desc_rs.is_reserved()) {
    vm_shutdown_during_initialization("Could not reserve TinyGC region descriptors");
    return JNI_ENOMEM;
  }
  os::commit_memory_or_exit(desc_rs.base(), desc_rs.size(), os::vm_page_size(), !ExecMem,
                            "TinyGC region descriptors");
  MemTracker::record_virtual_memory_tag(desc_rs, mtGC);
  _regions = reinterpret_cast<TinyRegion*>(desc_rs.base());

  // Allocate compact 1-byte-per-region fast attribute table (32 KB for 4 GB heap).
  _fast_attr = NEW_C_HEAP_ARRAY(uint8_t, _num_regions, mtGC);
  memset(_fast_attr, AttrNotInCSet, _num_regions);
  _fast_attr_biased = _fast_attr - (uintptr_t(_reserved.start()) >> _region_shift);

  // Card table, BOT, and lazy mark bitmap (0 bytes committed initially).
  _card_table = new TinyCardTable(_reserved);
  _card_table->initialize_tiny();

  CardTableBarrierSet* bs = new CardTableBarrierSet(_card_table);
  BarrierSet::set_barrier_set(bs);

  _bot = new TinyBlockOffsetTable(_reserved);
  _bot->initialize();

  _mark_bitmap = new TinyMarkBitMap(_reserved);
  _mark_bitmap->initialize();

  _scanned_bitmap = new TinyMarkBitMap(_reserved);
  _scanned_bitmap->initialize();

  FullGCForwarding::initialize(_reserved);

  // Match G1: allow a single filler array up to one full region so whole-region
  // TLAB retirement never violates fill_with_object_impl's filler_array_max_size assert.
  _filler_array_max_size = _region_words;

  // Initial live-set-driven soft pacing before first GC.
  _soft_target_bytes = MIN2(MAX2(TinyMinSoftTargetBytes, (size_t)(4 * M)), max_capacity());
  _old_gc_trigger_bytes = MIN2(MAX2(TinyMinSoftTargetBytes * 2, (size_t)(8 * M)),
                               (max_capacity() * 75) / 100);
  size_t init_young = MAX2((size_t)TinyEdenCushionRegions * _region_bytes,
                           (_soft_target_bytes * TinyYoungPercent) / 100);
  _young_budget_bytes = MIN2(MAX2(init_young, (size_t)(4 * M)), max_capacity() / 2);

  GCInitLogger::print();
  log_info(gc, init)("TinyGC: region=%zuK, humongous>=%zuK, virtual_max=%zuM, soft_floor=%zuM, headroom=%u%%, cushion=%u/%u regions, GCTimeRatio=%u (<=%.1f%%), cb=%u%%, idle=%zums",
                     _region_bytes / K,
                     (_humongous_threshold_words * HeapWordSize) / K,
                     max_capacity() / M,
                     TinyMinSoftTargetBytes / M,
                     TinyHeapHeadroomPercent,
                     TinyEdenCushionRegions,
                     TinyHumongousCushionRegions,
                     GCTimeRatio,
                     100.0 / (1.0 + (double)GCTimeRatio),
                     TinyGCCpuCircuitBreakerPercent,
                     TinyIdleReclaimIntervalMs);

  return JNI_OK;
}

void TinyHeap::post_initialize() {
  CollectedHeap::post_initialize();

  ReferenceProcessor::set_default_soft_ref_policy(new TinySoftRefPolicy(this));

  _young_ref_processor = new ReferenceProcessor(&_tiny_young_discovery);
  _full_ref_processor  = new ReferenceProcessor(&_tiny_full_discovery);

  ScavengableNMethods::initialize(&_tiny_is_scavengable);
}

void TinyHeap::initialize_serviceability() {
  _pool = new TinyMemoryPool(this);
  _young_manager->add_pool(_pool);
  _old_manager->add_pool(_pool);
}

GrowableArray<GCMemoryManager*> TinyHeap::memory_managers() {
  GrowableArray<GCMemoryManager*> managers(2);
  managers.append(_young_manager);
  managers.append(_old_manager);
  return managers;
}

GrowableArray<MemoryPool*> TinyHeap::memory_pools() {
  GrowableArray<MemoryPool*> pools(1);
  pools.append(_pool);
  return pools;
}

size_t TinyHeap::capacity() const {
  // Active committed (non-OS-returned) region capacity.
  size_t returned = _os_returned_regions.load_relaxed();
  size_t active = (_committed_regions > returned)
                  ? (_committed_regions - returned) : 0;
  return active * _region_bytes;
}

size_t TinyHeap::used() const {
  return _eden_bytes + _survivor_bytes + _old_bytes + _humongous_bytes;
}

bool TinyHeap::is_in(const void* p) const {
  if (!is_in_reserved(p)) {
    return false;
  }
  uint32_t idx = region_index_for(p);
  if (idx >= _low_frontier && idx < _high_frontier) {
    return false;
  }
  const TinyRegion* r = &_regions[idx];
  if (r->is_free() || r->is_pending_return() || r->is_uncommitted()) {
    return false;
  }
  if (r->is_continues_humongous()) {
    const TinyRegion* sr = &_regions[r->humongous_start()];
    return p >= sr->bottom() && p < sr->top();
  }
  return p >= r->bottom() && p < r->top();
}

bool TinyHeap::requires_barriers(stackChunkOop obj) const {
  return !is_in_young(obj);
}

bool TinyHeap::commit_low_regions(uint32_t target_frontier) {
  assert(target_frontier <= _high_frontier, "frontier collision");
  if (target_frontier <= _low_frontier) {
    return true;
  }

  HeapWord* start = _reserved.start() + ((size_t)_low_frontier << (_region_shift - LogHeapWordSize));
  uint32_t count = target_frontier - _low_frontier;
  size_t bytes = (size_t)count << _region_shift;

  if (!os::commit_memory((char*)start, bytes, !ExecMem)) {
    return false;
  }

  HeapWord* end = start + (bytes / HeapWordSize);
  _card_table->ensure_committed_low(end);
  _bot->ensure_committed_low(end);

  for (uint32_t i = _low_frontier; i < target_frontier; i++) {
    HeapWord* r_bot = _reserved.start() + ((size_t)i << (_region_shift - LogHeapWordSize));
    _regions[i].init(i, r_bot, r_bot + _region_words);
    _regions[i].set_state(TinyRegion::Free);
  }

  _low_frontier = target_frontier;
  _committed_regions += count;
  return true;
}

bool TinyHeap::commit_high_regions(uint32_t target_frontier) {
  assert(target_frontier >= _low_frontier, "frontier collision");
  if (target_frontier >= _high_frontier) {
    return true;
  }

  uint32_t count = _high_frontier - target_frontier;
  HeapWord* start = _reserved.start() + ((size_t)target_frontier << (_region_shift - LogHeapWordSize));
  size_t bytes = (size_t)count << _region_shift;

  if (!os::commit_memory((char*)start, bytes, !ExecMem)) {
    return false;
  }

  _card_table->ensure_committed_high(start);

  for (uint32_t i = target_frontier; i < _high_frontier; i++) {
    HeapWord* r_bot = _reserved.start() + ((size_t)i << (_region_shift - LogHeapWordSize));
    _regions[i].init(i, r_bot, r_bot + _region_words);
    _regions[i].set_state(TinyRegion::Free);
  }

  _high_frontier = target_frontier;
  _committed_regions += count;
  return true;
}

TinyRegion* TinyHeap::allocate_low_region(TinyRegion::State new_state) {
  // Prefer lowest-index warm (!os_returned) Free region to avoid zero-page faults
  // on mutator Eden refills and during STW Young GC Survivor/Old promotions.
  // Advance _low_free_hint only past regions that are neither Free nor PendingReturn
  // so asynchronous PendingReturn->Free transitions in drain_pending_os_returns()
  // are never skipped.
  auto find_free_low = [&]() -> TinyRegion* {
    TinyRegion* c = nullptr;
    bool seen_free_or_pending = false;
    for (uint32_t i = _low_free_hint; i < _low_frontier; i++) {
      TinyRegion* r = &_regions[i];
      TinyRegion::State st = r->state_acquire();
      if (st == TinyRegion::Free) {
        if (!r->os_returned()) {
          if (!seen_free_or_pending) {
            _low_free_hint = i;
          }
          return r;
        }
        seen_free_or_pending = true;
        if (c == nullptr) {
          c = r;
        }
      } else if (st == TinyRegion::PendingReturn) {
        seen_free_or_pending = true;
      } else if (!seen_free_or_pending) {
        _low_free_hint = i + 1;
      }
    }
    return c;
  };

  TinyRegion* candidate = find_free_low();
  if (candidate == nullptr && reclaim_queued_pending_locked(false /* high_end */)) {
    candidate = find_free_low();
  }

  if (candidate == nullptr) {
    if (_low_frontier >= _high_frontier) {
      return nullptr;
    }
    uint32_t idx = _low_frontier;
    if (!commit_low_regions(idx + 1)) {
      return nullptr;
    }
    candidate = &_regions[idx];
  }

  if (candidate->os_returned()) {
    candidate->set_os_returned(false);
    assert(_os_returned_regions.load_relaxed() > 0, "accounting");
    _os_returned_regions.sub_then_fetch(1u);
  }

  candidate->set_top(candidate->bottom());
  candidate->set_saved_top(candidate->bottom());
  candidate->set_live_words(0);
  candidate->set_in_cset(false);
  candidate->set_noscan(false);
  candidate->set_has_marked_noscan(false);
  candidate->reset_free_idle_gcs();
  candidate->set_state(new_state);

  if (new_state == TinyRegion::Old) {
    // Ensure clean card bytes when a region transitions into Old.
    _card_table->clear_range(candidate->bottom(), candidate->end());
    _old_regions.append(candidate->index());
  } else if (new_state == TinyRegion::Eden) {
    _eden_regions.append(candidate->index());
  } else if (new_state == TinyRegion::ToSurvivor) {
    _to_survivor_regions.append(candidate->index());
    _fast_attr[candidate->index()] = AttrToSurvivor;
  }

  return candidate;
}

TinyRegion* TinyHeap::allocate_humongous_span(uint32_t num_regions, size_t word_size) {
  assert(num_regions >= 1, "precondition");

  // Best-fit search inside [_high_frontier, _num_regions):
  // 1) Prefer the smallest all-warm (!os_returned) contiguous Free run >= num_regions
  //    (stops immediately on an exact fit to preserve larger warm spans for bigger arrays).
  // 2) Fall back to the smallest contiguous Free run (any) >= num_regions.
  auto find_best_span = [&]() -> int64_t {
    int64_t  best_warm = -1;
    uint32_t best_warm_len = UINT32_MAX;
    int64_t  best_any = -1;
    uint32_t best_any_len = UINT32_MAX;

    int64_t i = (int64_t)_num_regions - 1;
    while (i >= (int64_t)_high_frontier) {
      if (!_regions[i].is_free()) {
        i--;
        continue;
      }
      int64_t run_end = i;
      while (i >= (int64_t)_high_frontier && _regions[i].is_free()) {
        i--;
      }
      int64_t run_start = i + 1;
      uint32_t run_len = (uint32_t)(run_end - run_start + 1);
      if (run_len >= num_regions && run_len < best_any_len) {
        best_any_len = run_len;
        // Allocate from the high end of the run to keep lower indices contiguous.
        best_any = run_end - (int64_t)num_regions + 1;
      }

      // Scan sub-runs of warm (!os_returned) regions inside [run_start, run_end].
      int64_t j = run_end;
      while (j >= run_start) {
        if (_regions[j].os_returned()) {
          j--;
          continue;
        }
        int64_t w_end = j;
        while (j >= run_start && !_regions[j].os_returned()) {
          j--;
        }
        int64_t w_start = j + 1;
        uint32_t w_len = (uint32_t)(w_end - w_start + 1);
        if (w_len >= num_regions && w_len < best_warm_len) {
          best_warm_len = w_len;
          best_warm = w_end - (int64_t)num_regions + 1;
          if (w_len == num_regions) {
            break;
          }
        }
      }
      if (best_warm_len == num_regions) {
        break;
      }
    }

    return (best_warm >= 0) ? best_warm : best_any;
  };

  int64_t best_start = find_best_span();
  if (best_start < 0 && reclaim_queued_pending_locked(true /* high_end */)) {
    best_start = find_best_span();
  }

  if (best_start < 0) {
    // Check if trailing Free regions right at _high_frontier can be combined with
    // newly committed regions below _high_frontier.
    uint32_t free_at_edge = 0;
    for (uint32_t i = _high_frontier; i < _num_regions && _regions[i].is_free(); i++) {
      free_at_edge++;
    }
    uint32_t need_commit = (num_regions > free_at_edge) ? (num_regions - free_at_edge) : 0;
    if (_high_frontier < _low_frontier + need_commit) {
      return nullptr;
    }
    uint32_t new_high = _high_frontier - need_commit;
    if (!commit_high_regions(new_high)) {
      return nullptr;
    }
    best_start = (int64_t)new_high;
  }

  uint32_t start_idx = (uint32_t)best_start;
  TinyRegion* start_r = &_regions[start_idx];

  for (uint32_t i = 0; i < num_regions; i++) {
    TinyRegion* r = &_regions[start_idx + i];
    if (r->os_returned()) {
      r->set_os_returned(false);
      assert(_os_returned_regions.load_relaxed() > 0, "accounting");
      _os_returned_regions.sub_then_fetch(1u);
    }
    r->reset_free_idle_gcs();
    r->set_humongous_start(start_idx);
    r->set_humongous_span(num_regions);
    r->set_live_words(0);
    r->set_in_cset(false);
    r->set_age(0);
    r->set_young_humongous_alive(false);
    r->set_fresh_humongous(i == 0);
    r->set_objarray_humongous(false);
    if (i == 0) {
      r->set_state(TinyRegion::StartsHumongous);
      r->set_top(r->bottom() + word_size);
    } else {
      r->set_state(TinyRegion::ContinuesHumongous);
      r->set_top(r->end());
    }
  }

  _humongous_regions.append(start_idx);
  size_t span_bytes = (size_t)num_regions * _region_bytes;
  _humongous_bytes += span_bytes;
  _young_humongous_bytes += span_bytes;

  return start_r;
}

HeapWord* TinyHeap::allocate_small_fast(size_t word_size) {
  TinyRegion* eden = _current_eden.load_acquire();
  if (eden != nullptr) {
    HeapWord* res = eden->par_allocate(word_size);
    if (res != nullptr) {
      return res;
    }
  }
  return nullptr;
}

HeapWord* TinyHeap::allocate_small_locked(size_t word_size, bool is_tlab, bool allow_exceed_budget) {
  // Retry current Eden first.
  TinyRegion* eden = _current_eden.load_relaxed();
  if (eden != nullptr) {
    HeapWord* res = eden->par_allocate(word_size);
    if (res != nullptr) {
      return res;
    }
  }

  // Enforce soft young pacing once VM initialization completes.
  if (!allow_exceed_budget && is_init_completed()) {
    size_t young_alloc = _young_allocated_bytes.load_relaxed();
    if (young_alloc + _region_bytes > _young_budget_bytes) {
      return nullptr;
    }
  }

  TinyRegion* new_eden = allocate_low_region(TinyRegion::Eden);
  if (new_eden == nullptr) {
    return nullptr;
  }

  HeapWord* res = new_eden->allocate(word_size);
  assert(res != nullptr, "fresh Eden region must fit small allocation");
  _eden_bytes += _region_bytes;
  _young_allocated_bytes.add_then_fetch(_region_bytes);
  _current_eden.release_store(new_eden);
  return res;
}

HeapWord* TinyHeap::allocate_humongous_locked(size_t word_size, bool allow_exceed_budget) {
  uint32_t span = (uint32_t)((word_size + _region_words - 1) / _region_words);
  size_t span_bytes = (size_t)span * _region_bytes;

  if (!allow_exceed_budget && is_init_completed()) {
    size_t young_alloc = _young_allocated_bytes.load_relaxed();
    // Trigger young/old collection if allocating this humongous span crosses the young
    // budget or pushes total used above the soft target (unless nothing is allocated yet).
    if ((young_alloc > 0 && young_alloc + span_bytes > _young_budget_bytes) ||
        (used() > 0 && used() + span_bytes > _soft_target_bytes)) {
      return nullptr;
    }
  }

  TinyRegion* start_r = allocate_humongous_span(span, word_size);
  if (start_r == nullptr) {
    return nullptr;
  }

  _young_allocated_bytes.add_then_fetch(span_bytes);
  return start_r->bottom();
}

HeapWord* TinyHeap::mem_allocate_work(size_t word_size, bool is_tlab) {
  const bool is_humongous = (!is_tlab && word_size >= _humongous_threshold_words);

  for (uint try_count = 1; ; try_count++) {
    // 1. Lock-free fast path for small allocations.
    if (!is_humongous) {
      HeapWord* res = allocate_small_fast(word_size);
      if (res != nullptr) {
        return res;
      }
    }

    // 2. Locked allocation / region refill.
    uint gc_count_before = 0;
    {
      MutexLocker ml(Heap_lock);
      bool allow_exceed = !is_init_completed();
      HeapWord* res = is_humongous
                      ? allocate_humongous_locked(word_size, allow_exceed)
                      : allocate_small_locked(word_size, is_tlab, allow_exceed);
      if (res != nullptr) {
        return res;
      }
      if (!is_init_completed()) {
        // Out of memory during bootstrap.
        return nullptr;
      }
      gc_count_before = total_collections();
    }

    // 3. Submit safepoint GC op.
    VM_TinyCollectForAllocation op(word_size, is_tlab, gc_count_before);
    VMThread::execute(&op);
    drain_pending_os_returns();
    if (op.gc_succeeded()) {
      return op.result();
    }

    if ((QueuedAllocationWarningCount > 0) &&
        (try_count % QueuedAllocationWarningCount == 0)) {
      log_warning(gc, ergo)("TinyHeap::mem_allocate_work retries %u times, size=%zu %s",
                            try_count, word_size, is_tlab ? "(TLAB)" : "");
    }
  }
}

HeapWord* TinyHeap::mem_allocate(size_t size) {
  return mem_allocate_work(size, false /* is_tlab */);
}

HeapWord* TinyHeap::allocate_new_tlab(size_t min_size,
                                      size_t requested_size,
                                      size_t* actual_size) {
  size_t req = MIN2(requested_size, max_tlab_size());
  if (req < min_size) {
    return nullptr;
  }

  // Fast path: try to take req (or remaining >= min_size) from current Eden.
  TinyRegion* eden = _current_eden.load_acquire();
  if (eden != nullptr) {
    HeapWord* obj = eden->top();
    while (true) {
      size_t avail = pointer_delta(eden->end(), obj);
      if (avail < min_size) {
        break;
      }
      size_t grant = MIN2(avail, req);
      HeapWord* res = eden->par_allocate(grant);
      if (res != nullptr) {
        *actual_size = grant;
        return res;
      }
      obj = eden->top();
    }
  }

  HeapWord* res = mem_allocate_work(req, true /* is_tlab */);
  if (res != nullptr) {
    *actual_size = req;
  }
  return res;
}

size_t TinyHeap::max_tlab_size() const {
  // Whole-region TLABs up to region capacity minus alignment reserve.
  return _region_words - ThreadLocalAllocBuffer::alignment_reserve();
}

size_t TinyHeap::tlab_capacity() const {
  return MAX2(_young_budget_bytes, _region_bytes);
}

size_t TinyHeap::tlab_used() const {
  return _eden_bytes;
}

size_t TinyHeap::unsafe_max_tlab_alloc() const {
  TinyRegion* eden = _current_eden.load_relaxed();
  if (eden != nullptr) {
    size_t free_bytes = eden->free_words() * HeapWordSize;
    if (free_bytes >= MinTLABSize) {
      return free_bytes;
    }
  }
  return max_tlab_size() * HeapWordSize;
}

HeapWord* TinyHeap::allocate_in_to_survivor_slow(size_t word_size) {
  if ((uint32_t)_to_survivor_regions.length() >= _to_survivor_region_limit) {
    return nullptr;
  }
  TinyRegion* r = allocate_low_region(TinyRegion::ToSurvivor);
  if (r == nullptr) {
    return nullptr;
  }
  _current_survivor_alloc = r;
  return r->allocate(word_size);
}

HeapWord* TinyHeap::allocate_in_old_slow(size_t word_size) {
  TinyRegion* r = allocate_low_region(TinyRegion::Old);
  if (r == nullptr) {
    return nullptr;
  }
  _current_old_alloc = r;
  _old_bytes += _region_bytes;
  HeapWord* res = r->allocate(word_size);
  assert(res != nullptr, "fresh Old region must fit small object");
  _bot->update_for_block(res, res + word_size);
  return res;
}

HeapWord* TinyHeap::allocate_in_old_noscan_slow(size_t word_size) {
  TinyRegion* r = allocate_low_region(TinyRegion::Old);
  if (r == nullptr) {
    // One-way invariant: regular Old may hold noscan objects when no new region is free.
    return allocate_in_old(word_size);
  }
  r->set_noscan(true);
  _current_old_noscan_alloc = r;
  _old_bytes += _region_bytes;
  HeapWord* res = r->allocate(word_size);
  assert(res != nullptr, "fresh noscan Old region must fit small object");
  _bot->update_for_block(res, res + word_size);
  return res;
}

void TinyHeap::free_region(TinyRegion* r) {
  r->reset_to_free();
  if (r->index() < _low_frontier && r->index() < _low_free_hint) {
    _low_free_hint = r->index();
  }
}

void TinyHeap::free_humongous_span(TinyRegion* start_r) {
  assert(start_r->is_starts_humongous(), "precondition");
  uint32_t start_idx = start_r->index();
  uint32_t span = start_r->humongous_span();
  for (uint32_t i = 0; i < span; i++) {
    _regions[start_idx + i].reset_to_free();
  }
}

static size_t compute_tapered_headroom(size_t live_bytes) {
  // Full TinyHeapHeadroomPercent (default 100% -> 2x) up to 32 MB live set so
  // tiny heaps stay fast, tapering excess above 32 MB to 35% to curb RSS bloat
  // on 64-200 MB workloads.
  const size_t knee = 32 * M;
  size_t base_live = MIN2(live_bytes, knee);
  size_t excess_live = (live_bytes > knee) ? (live_bytes - knee) : 0;
  size_t h1 = (base_live * TinyHeapHeadroomPercent) / 100;
  size_t h2 = (excess_live * TinyHeapHeadroomPercent * 35) / 10000;
  return h1 + h2;
}

bool TinyHeap::reclaim_queued_pending_locked(bool high_end) {
  MutexLocker ml(_pending_os_returns_lock, Mutex::_no_safepoint_check_flag);
  if (_pending_os_returns.is_empty()) {
    return false;
  }
  bool reclaimed = false;
  int write_pos = 0;
  for (int i = 0; i < _pending_os_returns.length(); i++) {
    PendingReturnBatch b = _pending_os_returns.at(i);
    bool is_high = (b.start_idx >= _high_frontier);
    if (is_high == high_end) {
      if (!high_end && b.start_idx < _low_free_hint) {
        _low_free_hint = b.start_idx;
      }
      for (uint32_t k = 0; k < b.len; k++) {
        TinyRegion* r = &_regions[b.start_idx + k];
        assert(r->is_pending_return(), "queued region must be PendingReturn");
        r->reset_free_idle_gcs();
        r->release_set_state(TinyRegion::Free);
        reclaimed = true;
      }
    } else {
      _pending_os_returns.at_put(write_pos++, b);
    }
  }
  _pending_os_returns.trunc_to(write_pos);
  return reclaimed;
}

void TinyHeap::reclaim_pending_os_returns_at_safepoint() {
  // Because drain_pending_os_returns() runs entirely under NoSafepointVerifier,
  // no thread can be mid-madvise at a safepoint: every PendingReturn region is
  // guaranteed to still be in _pending_os_returns and unadvised.
  for (int i = 0; i < _pending_os_returns.length(); i++) {
    PendingReturnBatch b = _pending_os_returns.at(i);
    if (b.start_idx < _low_frontier && b.start_idx < _low_free_hint) {
      _low_free_hint = b.start_idx;
    }
    for (uint32_t k = 0; k < b.len; k++) {
      TinyRegion* r = &_regions[b.start_idx + k];
      assert(r->is_pending_return(), "queued region must be PendingReturn");
      r->set_state(TinyRegion::Free);
    }
  }
  _pending_os_returns.clear();
}

void TinyHeap::drain_pending_os_returns() {
  Thread* thr = Thread::current_or_null();
  if (thr == nullptr || !thr->is_Java_thread()) {
    return;
  }
  // Never hit a safepoint poll here: callers in mem_allocate_work() may hold an
  // uninitialized raw HeapWord* op.result() returned from VM_TinyCollectForAllocation.
  NoSafepointVerifier nsv;
  bool release_bitmap = false;
  GrowableArrayCHeap<PendingReturnBatch, mtGC> local(8);
  {
    MutexLocker ml(_pending_os_returns_lock, Mutex::_no_safepoint_check_flag);
    release_bitmap = _pending_bitmap_release;
    _pending_bitmap_release = false;
#ifdef LINUX
    if (TinyReturnMemoryToOS && !_pending_os_returns.is_empty()) {
      for (int i = 0; i < _pending_os_returns.length(); i++) {
        local.append(_pending_os_returns.at(i));
      }
      _pending_os_returns.clear();
    }
#endif
  }

  if (release_bitmap) {
    _mark_bitmap->clear_and_release();
    _scanned_bitmap->clear_and_release();
  }

#ifdef LINUX
  // Issue batched madvise(MADV_DONTNEED) outside locks and outside the STW safepoint.
  for (int i = 0; i < local.length(); i++) {
    PendingReturnBatch b = local.at(i);
    char* addr = (char*)_regions[b.start_idx].bottom();
    size_t len = (size_t)b.len << _region_shift;
    bool ok = (::madvise(addr, len, MADV_DONTNEED) == 0);
    if (ok) {
      _os_returned_regions.add_then_fetch(b.len);
    }
    for (uint32_t k = 0; k < b.len; k++) {
      TinyRegion* r = &_regions[b.start_idx + k];
      assert(r->is_pending_return(), "popped region must stay PendingReturn");
      if (ok) {
        r->set_os_returned(true);
      }
      r->release_set_state(TinyRegion::Free);
    }
  }
#endif
}

void TinyHeap::return_free_regions_to_os(bool eager_all) {
  if (!TinyReturnMemoryToOS) {
    return;
  }
#ifdef LINUX
  uint32_t batch_start = UINT32_MAX;
  uint32_t batch_len = 0;

  auto flush_batch = [&]() {
    if (batch_len == 0) {
      return;
    }
    for (uint32_t k = 0; k < batch_len; k++) {
      TinyRegion* r = &_regions[batch_start + k];
      r->set_state(TinyRegion::PendingReturn);
    }
    _pending_os_returns.append(PendingReturnBatch{ batch_start, batch_len });
    batch_start = UINT32_MAX;
    batch_len = 0;
  };

  // Cap total warm-hysteresis free regions at the active young budget so hot
  // cycles avoid MADV_DONTNEED -> zero-page-fault ping-pong when _young_budget_bytes
  // grows above 64 MB, while post-spike excess above the budget (or idle for >=2 GCs)
  // is still returned immediately.
  uint32_t young_budget_regs = (uint32_t)MAX2((size_t)32, _young_budget_bytes >> _region_shift);
  uint32_t low_budget_regs   = young_budget_regs;
  uint32_t high_budget_regs  = young_budget_regs;
  uint32_t low_hyst_cap  = (TinyEdenCushionRegions == 0)
                           ? 0 : MAX2((uint32_t)TinyEdenCushionRegions, low_budget_regs);
  uint32_t high_hyst_cap = (TinyHumongousCushionRegions == 0)
                           ? 0 : MAX2((uint32_t)TinyHumongousCushionRegions, high_budget_regs);

  // 1. Low end [0, _low_frontier): keep up to TinyEdenCushionRegions permanently warm,
  // plus capped 1-GC hysteresis up to low_hyst_cap on Young GC.
  uint32_t kept_low = 0;
  uint32_t kept_low_hyst = 0;
  for (uint32_t i = 0; i < _low_frontier; i++) {
    TinyRegion* r = &_regions[i];
    if (r->is_free() && !r->os_returned()) {
      r->incr_free_idle_gcs();
      if (kept_low < TinyEdenCushionRegions) {
        kept_low++;
        r->reset_free_idle_gcs();
        flush_batch();
      } else if (!eager_all && r->free_idle_gcs() < 2 &&
                 (kept_low + kept_low_hyst) < low_hyst_cap) {
        kept_low_hyst++;
        flush_batch();
      } else {
        if (batch_len == 0) {
          batch_start = i;
        }
        batch_len++;
      }
    } else {
      flush_batch();
    }
  }
  flush_batch();

  // 2. High end [_high_frontier, _num_regions): scan top-down so the warm
  // humongous cushion and capped hysteresis stay at the highest indices.
  uint32_t kept_high = 0;
  uint32_t kept_high_hyst = 0;
  for (int64_t i = (int64_t)_num_regions - 1; i >= (int64_t)_high_frontier; i--) {
    TinyRegion* r = &_regions[i];
    if (r->is_free() && !r->os_returned()) {
      r->incr_free_idle_gcs();
      if (kept_high < TinyHumongousCushionRegions) {
        kept_high++;
        r->reset_free_idle_gcs();
      } else if (!eager_all && r->free_idle_gcs() < 2 &&
                 (kept_high + kept_high_hyst) < high_hyst_cap) {
        kept_high_hyst++;
      } else {
        // Mark excess above hysteresis cap for immediate return below.
        r->incr_free_idle_gcs();
      }
    }
  }

  for (uint32_t i = _high_frontier; i < _num_regions; i++) {
    TinyRegion* r = &_regions[i];
    if (r->is_free() && !r->os_returned()) {
      bool in_cushion = (TinyHumongousCushionRegions > 0 && r->free_idle_gcs() == 0);
      bool should_return = !in_cushion &&
                           (eager_all || TinyHumongousCushionRegions == 0 || r->free_idle_gcs() >= 2);
      if (should_return) {
        if (batch_len == 0) {
          batch_start = i;
        }
        batch_len++;
      } else {
        flush_batch();
      }
    } else {
      flush_batch();
    }
  }
  flush_batch();
#endif
}

bool TinyHeap::flush_idle_free_regions_to_os(bool flush_cushions) {
  if (!TinyReturnMemoryToOS) {
    return false;
  }
#ifdef LINUX
  bool queued = false;
  {
    MutexLocker ml(Heap_lock);
    if (CollectedHeap::is_shutting_down()) {
      return false;
    }
    MutexLocker pl(_pending_os_returns_lock, Mutex::_no_safepoint_check_flag);
    uint32_t batches_added = 0;
    uint32_t batch_start = UINT32_MAX;
    uint32_t batch_len = 0;

    auto flush_batch = [&]() {
      if (batch_len == 0) {
        return;
      }
      for (uint32_t k = 0; k < batch_len; k++) {
        TinyRegion* r = &_regions[batch_start + k];
        r->release_set_state(TinyRegion::PendingReturn);
      }
      _pending_os_returns.append(PendingReturnBatch{ batch_start, batch_len });
      batches_added++;
      batch_start = UINT32_MAX;
      batch_len = 0;
    };

    // Low end [0, _low_frontier): keep cushion (or <= 2 warm regions when flushing cushions).
    uint32_t low_keep = flush_cushions
                        ? MIN2((uint32_t)2, (uint32_t)TinyEdenCushionRegions)
                        : (uint32_t)TinyEdenCushionRegions;
    uint32_t kept_low = 0;
    for (uint32_t i = 0; i < _low_frontier; i++) {
      TinyRegion* r = &_regions[i];
      if (r->is_free() && !r->os_returned()) {
        if (kept_low < low_keep) {
          kept_low++;
          flush_batch();
        } else {
          if (batch_len == 0) {
            batch_start = i;
          }
          batch_len++;
        }
      } else {
        flush_batch();
      }
    }
    flush_batch();

    // High end [_high_frontier, _num_regions): keep highest-index cushion (or 0 when flushing cushions).
    uint32_t high_keep = flush_cushions ? 0u : (uint32_t)TinyHumongousCushionRegions;
    uint32_t high_cutoff = _num_regions;
    if (high_keep > 0) {
      uint32_t kept_high = 0;
      for (int64_t i = (int64_t)_num_regions - 1; i >= (int64_t)_high_frontier; i--) {
        TinyRegion* r = &_regions[i];
        if (r->is_free() && !r->os_returned()) {
          kept_high++;
          if (kept_high == high_keep) {
            high_cutoff = (uint32_t)i;
            break;
          }
        }
      }
      if (kept_high < high_keep) {
        high_cutoff = _high_frontier;
      }
    }
    for (uint32_t i = _high_frontier; i < high_cutoff; i++) {
      TinyRegion* r = &_regions[i];
      if (r->is_free() && !r->os_returned()) {
        if (batch_len == 0) {
          batch_start = i;
        }
        batch_len++;
      } else {
        flush_batch();
      }
    }
    flush_batch();

    queued = (batches_added > 0) || _pending_bitmap_release;
  }
  return queued;
#else
  return false;
#endif
}

bool TinyHeap::has_idle_reclaim_work() {
  if (TinyIdleReclaimIntervalMs == 0 || !is_init_completed()) {
    return false;
  }
  jlong now_ns = os::javaTimeNanos();
  uint gc_count = total_collections();
  size_t young_alloc = _young_allocated_bytes.load_relaxed();
  TinyRegion* cur_eden = _current_eden.load_acquire();
  HeapWord* cur_eden_top = (cur_eden != nullptr) ? cur_eden->top() : nullptr;

  if (_idle_last_activity_ns == 0 ||
      gc_count != _idle_last_gc_count ||
      young_alloc != _idle_last_young_alloc_bytes ||
      cur_eden != _idle_last_eden ||
      cur_eden_top != _idle_last_eden_top) {
    _idle_last_activity_ns = now_ns;
    _idle_last_gc_count = gc_count;
    _idle_last_young_alloc_bytes = young_alloc;
    _idle_last_eden = cur_eden;
    _idle_last_eden_top = cur_eden_top;
    _idle_hysteresis_flushed = false;
    _idle_reclaimed_since_alloc = false;
    return false;
  }

  if (_idle_reclaimed_since_alloc) {
    return false;
  }

  jlong last_event_ns = MAX2(_idle_last_activity_ns, _last_gc_end_ns.load_relaxed());
  if (now_ns <= last_event_ns) {
    return false;
  }
  jlong idle_ns = now_ns - last_event_ns;
  jlong interval_ns = (jlong)TinyIdleReclaimIntervalMs * 1000000LL;
  return (!_idle_hysteresis_flushed && idle_ns >= interval_ns / 2) ||
         (idle_ns >= interval_ns);
}

void TinyHeap::do_idle_reclaim() {
  if (TinyIdleReclaimIntervalMs == 0 || !is_init_completed()) {
    return;
  }
  jlong now_ns = os::javaTimeNanos();
  jlong last_event_ns = MAX2(_idle_last_activity_ns, _last_gc_end_ns.load_relaxed());
  if (now_ns <= last_event_ns) {
    return;
  }
  jlong idle_ns = now_ns - last_event_ns;
  jlong interval_ns = (jlong)TinyIdleReclaimIntervalMs * 1000000LL;

  // Step A: Zero-safepoint hysteresis flush at half-interval.
  if (idle_ns >= interval_ns / 2 && !_idle_hysteresis_flushed) {
    if (flush_idle_free_regions_to_os(false /* flush_cushions */)) {
      drain_pending_os_returns();
    }
    _idle_hysteresis_flushed = true;
    if (idle_ns < interval_ns) {
      return;
    }
  }

  // Step B: One-shot idle GC + full cushion uncommit at full interval.
  if (idle_ns >= interval_ns && !_idle_reclaimed_since_alloc) {
    bool need_idle_gc = false;
    bool gc_locker_active = false;
    uint gc_count_before = 0;
    {
      MutexLocker ml(Heap_lock);
      if (CollectedHeap::is_shutting_down()) {
        return;
      }
      size_t archive_bytes = (size_t)_archive_region_count * _region_bytes;
      size_t cur_used = used();
      size_t non_archive_used = (cur_used > archive_bytes) ? (cur_used - archive_bytes) : 0;
      size_t young_used = _eden_bytes + _survivor_bytes + _young_humongous_bytes;
      gc_locker_active = GCLocker::is_active();
      gc_count_before = total_collections();
      bool already_compacted_clean = _idle_has_post_reclaim &&
                                     (gc_count_before == _idle_post_reclaim_gc_count);
      if (already_compacted_clean) {
        size_t growth_threshold = MAX2(_region_bytes * 4, (size_t)(TinyMinSoftTargetBytes / 4));
        bool grew_materially = (non_archive_used > _idle_post_reclaim_used) &&
                               ((non_archive_used - _idle_post_reclaim_used) > growth_threshold);
        need_idle_gc = !gc_locker_active &&
                       (young_used > _region_bytes * 4 || grew_materially);
      } else {
        need_idle_gc = !gc_locker_active &&
                       (non_archive_used > TinyMinSoftTargetBytes || young_used > _region_bytes * 4);
      }
    }

    if (need_idle_gc) {
      log_info(gc, ergo)("TinyGC idle reclamation: triggering one-shot idle collection after %zums idle",
                         (size_t)(idle_ns / 1000000LL));
      collect(GCCause::_z_proactive);
    }

    if (flush_idle_free_regions_to_os(true /* flush_cushions */)) {
      drain_pending_os_returns();
    }

    bool collect_skipped = false;
    if (need_idle_gc) {
      MutexLocker ml(Heap_lock);
      if (CollectedHeap::is_shutting_down()) {
        return;
      }
      uint post_gc_count = total_collections();
      if (post_gc_count != gc_count_before) {
        size_t archive_bytes = (size_t)_archive_region_count * _region_bytes;
        size_t post_used = used();
        size_t post_non_archive_used = (post_used > archive_bytes) ? (post_used - archive_bytes) : 0;
        _idle_has_post_reclaim = true;
        _idle_post_reclaim_gc_count = post_gc_count;
        _idle_post_reclaim_used = post_non_archive_used;
      } else {
        collect_skipped = true;
      }
    }

    if (!gc_locker_active && !collect_skipped) {
      // Re-snapshot post-reclaim state so ServiceThread stays at 0 idle CPU until new allocation.
      _idle_last_gc_count = total_collections();
      _idle_last_young_alloc_bytes = _young_allocated_bytes.load_relaxed();
      TinyRegion* cur_eden = _current_eden.load_acquire();
      _idle_last_eden = cur_eden;
      _idle_last_eden_top = (cur_eden != nullptr) ? cur_eden->top() : nullptr;
      _idle_hysteresis_flushed = true;
      _idle_reclaimed_since_alloc = true;
    } else {
      // GCLocker prevented Step B collection: leave _idle_reclaimed_since_alloc false so it
      // retries once GCLocker exits, while backing off slightly to avoid ServiceThread spinning.
      jlong retry_delay_ns = MIN2(interval_ns, (jlong)(100 * 1000000LL));
      _idle_last_activity_ns = (now_ns > interval_ns) ? (now_ns - interval_ns + retry_delay_ns) : now_ns;
      _idle_hysteresis_flushed = true;
    }
  }
}

bool TinyHeap::is_tight_heap() const {
  return used() >= (max_capacity() * 75) / 100;
}

bool TinyHeap::is_cpu_circuit_breaker_active() const {
  return TinyGCCpuCircuitBreakerPercent > 0 &&
         _gc_cpu_ewma_pct >= (double)TinyGCCpuCircuitBreakerPercent &&
         is_tight_heap();
}

void TinyHeap::update_gc_cpu_pacing(jlong gc_start_ns, jlong gc_end_ns) {
  if (gc_cause() == GCCause::_z_proactive) {
    _adaptive_eden_extra_bytes = 0;
    _gc_cpu_ewma_pct *= 0.25;
    _consecutive_low_yield_old_gcs = 0;
    _last_gc_end_ns.store_relaxed(gc_end_ns);
    return;
  }
  jlong prev_end_ns = _last_gc_end_ns.load_relaxed();
  if (gc_end_ns <= gc_start_ns) {
    _last_gc_end_ns.store_relaxed(gc_end_ns);
    return;
  }
  jlong pause_ns = gc_end_ns - gc_start_ns;
  if (prev_end_ns > 0 && gc_end_ns > prev_end_ns) {
    jlong interval_ns = MAX2(pause_ns, gc_end_ns - prev_end_ns);
    const jlong idle_gap_ns = (jlong)5000 * 1000000LL; // 5s idle gap
    if (interval_ns > idle_gap_ns) {
      _adaptive_eden_extra_bytes = 0;
      _gc_cpu_ewma_pct *= 0.25;
      _consecutive_low_yield_old_gcs = 0;
    }

    double sample_pct = (100.0 * (double)pause_ns) / (double)interval_ns;
    _gc_cpu_ewma_pct = (_gc_cpu_ewma_pct == 0.0)
                       ? sample_pct
                       : (0.75 * _gc_cpu_ewma_pct + 0.25 * sample_pct);

    const double target_pct = 100.0 / (1.0 + (double)GCTimeRatio);
    const double decay_pct  = target_pct * 0.5;

    // Scale adaptive Eden ceiling with GCTimeRatio:
    // GCTimeRatio <= 1 -> 0 MB (strict min-memory); 4 -> ~6 MB; 9 -> ~15 MB;
    // 19 (default) -> 32 MB; >= 39 -> up to 64 MB.
    size_t ratio_cap = 0;
    if (GCTimeRatio > 1) {
      size_t scaled = ((size_t)(32 * M) * (size_t)GCTimeRatio) / 19;
      size_t upper  = (GCTimeRatio >= 39) ? (size_t)(64 * M) : (size_t)(32 * M);
      ratio_cap = MIN2(upper, scaled);
    }
    size_t max_extra = align_down(MIN2(ratio_cap, max_capacity() / 4), _region_bytes);

    if (_adaptive_eden_extra_bytes > max_extra) {
      _adaptive_eden_extra_bytes = max_extra;
    } else if (_gc_cpu_ewma_pct > target_pct && _adaptive_eden_extra_bytes < max_extra) {
      size_t step = MAX2(_region_bytes, (size_t)(4 * M));
      _adaptive_eden_extra_bytes = MIN2(max_extra, _adaptive_eden_extra_bytes + step);
    } else if (_gc_cpu_ewma_pct < decay_pct && _adaptive_eden_extra_bytes > 0) {
      _adaptive_eden_extra_bytes = align_down((_adaptive_eden_extra_bytes * 3) / 4, _region_bytes);
      if (_adaptive_eden_extra_bytes < 2 * M) {
        _adaptive_eden_extra_bytes = 0;
      }
    }
  }
  _last_gc_end_ns.store_relaxed(gc_end_ns);
}

void TinyHeap::recompute_pacing() {
  size_t live = _survivor_bytes + _old_bytes + _humongous_bytes;
  _last_live_bytes = live;

  // Exclude ephemeral YoungHumongous buffers from the headroom multiplier so
  // short-lived streaming arrays do not inflate the soft heap target.
  size_t old_humongous = (_humongous_bytes > _young_humongous_bytes)
                         ? (_humongous_bytes - _young_humongous_bytes) : 0;
  size_t stable_live = _survivor_bytes + _old_bytes + old_humongous;

  size_t headroom = compute_tapered_headroom(stable_live);
  size_t target = live + headroom;
  target = MAX2(target, TinyMinSoftTargetBytes);
  target = MIN2(target, max_capacity());

  size_t avail_headroom = (target > live) ? (target - live) : _region_bytes;
  uint effective_young_pct = TinyYoungPercent;
  if (FLAG_IS_DEFAULT(TinyYoungPercent)) {
    // Hold 2x observed survival + 5% margin as copy reserve (at least 10%),
    // letting low-survival workloads use up to 90% of the exact same soft target.
    uint reserve_pct = (uint)(2.0 * _young_surv_pct_ewma + 5.999);
    reserve_pct = MAX2(reserve_pct, 10u);
    uint learned_pct = (reserve_pct < 100u) ? (100u - reserve_pct) : TinyYoungPercent;
    effective_young_pct = clamp(learned_pct, TinyYoungPercent, 90u);
  }

  size_t young_budget = (avail_headroom * effective_young_pct) / 100;
  size_t floor_young = (GCTimeRatio <= 4)
                       ? MIN2(TinyMinSoftTargetBytes, (size_t)(2 * M))
                       : MIN2(TinyMinSoftTargetBytes, (size_t)(4 * M));
  size_t min_young = MAX2((size_t)TinyEdenCushionRegions * _region_bytes, floor_young);
  young_budget = MAX2(young_budget, min_young) + _adaptive_eden_extra_bytes;

  // Always preserve learned copy reserve of remaining capacity under tight -Xmx
  // so Young GC does not exhaust free regions and hit promotion failure.
  if (max_capacity() > live) {
    size_t max_safe_young = MAX2(_region_bytes,
                                 ((max_capacity() - live) * effective_young_pct) / 100);
    if (is_cpu_circuit_breaker_active()) {
      // Stretch young_budget up toward max_safe_young (avoiding 2M micro-young thrashing
      // when live >= soft_target), while capping extra expansion at 32 MiB.
      size_t cb_young_cap = MAX2(young_budget, (size_t)(32 * M));
      young_budget = MIN2(max_safe_young, cb_young_cap);
    } else {
      young_budget = MIN2(young_budget, max_safe_young);
    }
  } else {
    young_budget = _region_bytes;
  }
  _young_budget_bytes = young_budget;
  _soft_target_bytes = MAX2(target, MIN2(max_capacity(), live + young_budget));
  _young_allocated_bytes.store_relaxed(0);
}

void TinyHeap::update_old_pacing() {
  // Called ONLY after an Old/Full GC when _old_bytes + _humongous_bytes reflects
  // the true marked live tenured set (all dead Old and OldHumongous freed).
  size_t true_tenured_live = _old_bytes + _humongous_bytes;
  _last_old_live_bytes = true_tenured_live;

  size_t trigger = true_tenured_live + compute_tapered_headroom(true_tenured_live);
  trigger = MAX2(trigger, TinyMinSoftTargetBytes * 2);

  const bool breaker = is_cpu_circuit_breaker_active();
  size_t cap_limit = (max_capacity() * (breaker ? 93 : 85)) / 100;
  if (true_tenured_live < cap_limit) {
    trigger = MIN2(trigger, cap_limit);
    if (breaker) {
      size_t rem = (max_capacity() > true_tenured_live) ? (max_capacity() - true_tenured_live) : 0;
      size_t stretched = MIN2(cap_limit, true_tenured_live + MAX2((rem * 3) / 4, (size_t)(4 * M)));
      trigger = MAX2(trigger, stretched);
    }
  } else {
    // Near-full tight -Xmx: allow at least half (or 3/4 under circuit breaker)
    // of remaining headroom (or 4 MB) of tenured growth before another Old GC.
    size_t rem = (max_capacity() > true_tenured_live) ? (max_capacity() - true_tenured_live) : 0;
    size_t grow = breaker ? ((rem * 3) / 4) : (rem / 2);
    trigger = MIN2(max_capacity(), true_tenured_live + MAX2(grow, (size_t)(4 * M)));
  }
  _old_gc_trigger_bytes = trigger;
}

bool TinyHeap::should_trigger_old_gc() const {
  size_t old_humongous = (_humongous_bytes > _young_humongous_bytes)
                         ? (_humongous_bytes - _young_humongous_bytes) : 0;
  size_t tenured = _old_bytes + old_humongous;
  if (tenured >= _old_gc_trigger_bytes) {
    return true;
  }
  // Safety net only when tenured itself grew materially near MaxHeapSize.
  size_t safety_pct = is_cpu_circuit_breaker_active() ? 95 : 92;
  if (tenured >= (max_capacity() * safety_pct) / 100 &&
      tenured > _last_old_live_bytes + (2 * M)) {
    return true;
  }
  return false;
}

void TinyHeap::gc_prologue() {
  ensure_parsability(true /* retire_tlabs */);
  reclaim_pending_os_returns_at_safepoint();
  _current_eden.store_relaxed(nullptr);
}

void TinyHeap::gc_epilogue() {
#ifdef COMPILER2
  assert(DerivedPointerTable::is_empty(), "derived pointer present");
#endif
  resize_all_tlabs();
  MetaspaceCounters::update_performance_counters();
  MemoryService::track_memory_usage();
}

HeapWord* TinyHeap::satisfy_failed_allocation(size_t word_size, bool is_tlab) {
  assert(word_size != 0, "precondition");
  const bool is_humongous = (!is_tlab && word_size >= _humongous_threshold_words);
  const uint32_t needed_span = is_humongous
      ? (uint32_t)((word_size + _region_words - 1) / _region_words) : 0;

  bool clear_soft_refs = GCCause::should_clear_all_soft_refs(_gc_cause);

  const jlong pre_gc_soft_clock = java_lang_ref_SoftReference::clock();

  // 1. Try Young GC first (reclaims Eden, Survivor, and dead YoungHumongous spans
  //    without prematurely tenuring surviving YoungHumongous buffers into OldHumongous).
  bool young_ok = do_young_collection(clear_soft_refs);

  struct SafepointSoftClockScope {
    TinyHeap* _h;
    SafepointSoftClockScope(TinyHeap* h, jlong clk) : _h(h) {
      _h->_safepoint_soft_ref_clock = clk;
      _h->_use_safepoint_soft_ref_clock = true;
    }
    ~SafepointSoftClockScope() {
      _h->_use_safepoint_soft_ref_clock = false;
    }
  } soft_clock_scope(this, pre_gc_soft_clock);

  // 2. Escalate to Old/Mixed selective evacuation if promotion failed or tenured grew high.
  bool ran_old_gc = false;
  if (!young_ok || should_trigger_old_gc()) {
    do_old_collection(clear_soft_refs, false /* force_compact */, needed_span);
    ran_old_gc = true;
  }

  // 3. Try satisfying the allocation (allowing budget stretch within MaxHeapSize).
  HeapWord* res = is_humongous
      ? allocate_humongous_locked(word_size, true /* allow_exceed_budget */)
      : allocate_small_locked(word_size, is_tlab, true /* allow_exceed_budget */);
  if (res != nullptr) {
    return res;
  }

  // 4. First fallback: Old/Mixed selective evacuation (if not already run in Step 2).
  if (!ran_old_gc) {
    do_old_collection(clear_soft_refs, false /* force_compact */, needed_span);
    res = is_humongous
        ? allocate_humongous_locked(word_size, true)
        : allocate_small_locked(word_size, is_tlab, true);
    if (res != nullptr) {
      return res;
    }
  }

  // 5. Emergency Tier 2 fallback: clear all soft refs + two-ended Lisp2 full compaction.
  do_old_collection(true /* clear_soft_refs */, true /* force_compact */, needed_span);
  return is_humongous
      ? allocate_humongous_locked(word_size, true)
      : allocate_small_locked(word_size, is_tlab, true);
}

void TinyHeap::collect_at_safepoint(bool full) {
  assert(!GCLocker::is_active(), "precondition");
  bool clear_soft_refs = GCCause::should_clear_all_soft_refs(_gc_cause);
  if (!full) {
    const jlong pre_gc_soft_clock = java_lang_ref_SoftReference::clock();
    if (do_young_collection(clear_soft_refs)) {
      return;
    }
    _safepoint_soft_ref_clock = pre_gc_soft_clock;
    _use_safepoint_soft_ref_clock = true;
    do_old_collection(clear_soft_refs, true /* force_compact */, 0);
    _use_safepoint_soft_ref_clock = false;
    return;
  }
  do_old_collection(clear_soft_refs, true /* force_compact */, 0);
}

void TinyHeap::collect(GCCause::Cause cause) {
  assert(!Heap_lock->owned_by_self(), "caller must not hold Heap_lock");
  uint gc_count_before = 0;
  uint full_gc_count_before = 0;
  {
    MutexLocker ml(Heap_lock);
    gc_count_before = total_collections();
    full_gc_count_before = total_full_collections();
  }
  bool young_only = (cause == GCCause::_wb_young_gc);
  VM_TinyGCCollect op(!young_only, gc_count_before, full_gc_count_before, cause);
  VMThread::execute(&op);
  drain_pending_os_returns();
}

void TinyHeap::do_full_collection(bool clear_all_soft_refs) {
  do_old_collection(clear_all_soft_refs, true /* force_compact */, 0);
}

void TinyHeap::object_iterate(ObjectClosure* cl) {
  auto iterate_region = [&](TinyRegion* r) {
    HeapWord* p = r->parse_start();
    HeapWord* t = r->top();
    while (p < t) {
      oop obj = cast_to_oop(p);
      size_t sz = obj->size();
      cl->do_object(obj);
      p += sz;
    }
  };

  for (int i = 0; i < _eden_regions.length(); i++) {
    iterate_region(&_regions[_eden_regions.at(i)]);
  }
  for (int i = 0; i < _survivor_regions.length(); i++) {
    iterate_region(&_regions[_survivor_regions.at(i)]);
  }
  for (int i = 0; i < _old_regions.length(); i++) {
    iterate_region(&_regions[_old_regions.at(i)]);
  }
  for (int i = 0; i < _humongous_regions.length(); i++) {
    TinyRegion* r = &_regions[_humongous_regions.at(i)];
    cl->do_object(cast_to_oop(r->bottom()));
  }
}

HeapWord* TinyHeap::allocate_loaded_archive_space(size_t word_size) {
  MutexLocker ml(Heap_lock);
  uint32_t num_regs = (uint32_t)((word_size + _region_words - 1) / _region_words);
  if (num_regs == 0 || _low_frontier + num_regs > _high_frontier) {
    return nullptr;
  }

  uint32_t start_idx = _low_frontier;
  if (!commit_low_regions(start_idx + num_regs)) {
    return nullptr;
  }

  HeapWord* base = _regions[start_idx].bottom();
  HeapWord* archive_end = base + word_size;
  for (uint32_t i = 0; i < num_regs; i++) {
    TinyRegion* r = &_regions[start_idx + i];
    r->set_state(TinyRegion::Old);
    r->set_archive(true);
    r->set_first_obj_offset(0);
    r->reset_free_idle_gcs();
    HeapWord* r_top = MIN2(r->end(), archive_end);
    r->set_top(r_top);
    r->set_saved_top(r_top);
    _card_table->clear_range(r->bottom(), r->end());
    _old_regions.append(start_idx + i);
  }

  _archive_start_idx = start_idx;
  _archive_region_count = num_regs;
  _archive_end = archive_end;
  _old_bytes += (size_t)num_regs * _region_bytes;
  return base;
}

void TinyHeap::complete_loaded_archive_space(MemRegion archive_space) {
  assert(_archive_region_count > 0, "precondition");
  for (uint32_t i = 0; i < _archive_region_count; i++) {
    _regions[_archive_start_idx + i].set_first_obj_offset(0);
  }

  HeapWord* p = archive_space.start();
  HeapWord* end = archive_space.end();
  while (p < end) {
    size_t sz = cast_to_oop(p)->size();
    HeapWord* p_end = p + sz;
    _bot->update_for_block(p, p_end);

    uint32_t r_start = region_index_for(p);
    uint32_t r_last  = region_index_for(p_end - 1);
    if (r_last > r_start) {
      for (uint32_t r = r_start + 1; r < r_last; r++) {
        _regions[r].set_first_obj_offset((uint32_t)_region_words);
      }
      TinyRegion* last_r = &_regions[r_last];
      uint32_t off = (p_end < last_r->top())
                     ? (uint32_t)pointer_delta(p_end, last_r->bottom())
                     : (uint32_t)pointer_delta(last_r->top(), last_r->bottom());
      last_r->set_first_obj_offset(off);
    }
    p = p_end;
  }

  update_old_pacing();
  log_info(gc, init)("TinyGC loaded CDS archived heap: %zuK (%u regions at idx %u)",
                     archive_space.byte_size() / K, _archive_region_count, _archive_start_idx);
}

HeapWord* TinyHeap::block_start(const void* addr) const {
  assert(is_in_reserved(addr), "outside reserved heap");
  const TinyRegion* r = region_for(addr);
  if (r->is_humongous()) {
    return _regions[r->humongous_start()].bottom();
  }
  if (addr >= r->top()) {
    return r->top();
  }
  if (r->is_old()) {
    HeapWord* cur = _bot->block_start_reaching_into_card(addr);
    HeapWord* last = cur;
    while (cur <= addr) {
      oop obj = cast_to_oop(cur);
      if (obj->klass_or_null_acquire() == nullptr) {
        return cur;
      }
      last = cur;
      cur += obj->size();
    }
    return last;
  }
  HeapWord* cur = r->bottom();
  HeapWord* last = cur;
  while (cur <= addr) {
    oop obj = cast_to_oop(cur);
    if (obj->klass_or_null_acquire() == nullptr) {
      return cur;
    }
    last = cur;
    cur += obj->size();
  }
  return last;
}

bool TinyHeap::block_is_obj(const HeapWord* addr) const {
  if (!is_in(addr)) {
    return false;
  }
  return block_start(addr) == addr && cast_to_oop(addr)->klass_or_null_acquire() != nullptr;
}

void TinyHeap::pin_object(JavaThread* thread, oop obj) {
  GCLocker::enter(thread);
}

void TinyHeap::unpin_object(JavaThread* thread, oop obj) {
  GCLocker::exit(thread);
}

void TinyHeap::register_nmethod(nmethod* nm) {
  ScavengableNMethods::register_nmethod(nm);
  BarrierSetNMethod* bs_nm = BarrierSet::barrier_set()->barrier_set_nmethod();
  if (bs_nm != nullptr) {
    bs_nm->disarm(nm);
  }
}

void TinyHeap::unregister_nmethod(nmethod* nm) {
  ScavengableNMethods::unregister_nmethod(nm);
}

void TinyHeap::verify_nmethod(nmethod* nm) {
  ScavengableNMethods::verify_nmethod(nm);
}

void TinyHeap::prepare_for_verify() {
  ensure_parsability(false);
}

class TinyVerifyOopClosure : public BasicOopIterateClosure {
  const TinyHeap* _heap;
  const TinyRegion* _containing_reg;
  oop _containing_obj;
  bool _check_card;
  bool _imprecise_humongous_card;

  template <typename T>
  void do_oop_work(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(heap_oop)) {
      return;
    }
    oop target = CompressedOops::decode_not_null(heap_oop);
    guarantee(_heap->is_in(target),
              "Verify failed: field " PTR_FORMAT " in obj " PTR_FORMAT " points outside live heap " PTR_FORMAT,
              p2i(p), p2i(_containing_obj), p2i(target));
    guarantee(oopDesc::is_oop(target),
              "Verify failed: field " PTR_FORMAT " in obj " PTR_FORMAT " points to invalid oop " PTR_FORMAT,
              p2i(p), p2i(_containing_obj), p2i(target));

    if (_check_card && _heap->is_in_young(target)) {
      TinyCardTable* ct = _heap->card_table();
      if (_imprecise_humongous_card) {
        CardTable::CardValue* start_c = ct->byte_for(_containing_reg->bottom());
        CardTable::CardValue* end_c   = ct->byte_for(_containing_reg->top() - 1) + 1;
        guarantee(TinyCardTable::find_first_dirty_card(start_c, end_c) != end_c,
                  "Verify failed: missing dirty card on humongous non-objArray " PTR_FORMAT " -> young " PTR_FORMAT,
                  p2i(_containing_obj), p2i(target));
      } else {
        CardTable::CardValue* field_card = ct->byte_for(p);
        bool dirty = TinyCardTable::is_dirty(field_card);
        if (!dirty && !_containing_obj->is_objArray()) {
          // Mutator card-table barriers on non-objArray objects are imprecise and dirty the object header card.
          CardTable::CardValue* head_card = ct->byte_for(cast_from_oop<void*>(_containing_obj));
          dirty = TinyCardTable::is_dirty(head_card);
        }
        guarantee(dirty,
                  "Verify failed: clean card at field " PTR_FORMAT " in old obj " PTR_FORMAT " -> young " PTR_FORMAT,
                  p2i(p), p2i(_containing_obj), p2i(target));
      }
    }
  }

public:
  TinyVerifyOopClosure(const TinyHeap* heap,
                       const TinyRegion* containing_reg,
                       oop containing_obj,
                       bool check_card,
                       bool imprecise_humongous_card)
    : _heap(heap),
      _containing_reg(containing_reg),
      _containing_obj(containing_obj),
      _check_card(check_card),
      _imprecise_humongous_card(imprecise_humongous_card) {}

  ReferenceIterationMode reference_iteration_mode() override { return DO_FIELDS; }

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

void TinyHeap::verify(VerifyOption option) {
  guarantee(_low_frontier <= _high_frontier && _high_frontier <= _num_regions,
            "Invalid frontiers: low=%u high=%u num=%u", _low_frontier, _high_frontier, _num_regions);

  for (uint32_t i = 0; i < _low_frontier; i++) {
    const TinyRegion& r = _regions[i];
    guarantee(!r.is_humongous() && !r.is_uncommitted() && !r.is_to_survivor(),
              "Invalid region state %u in low half at idx %u", (uint)r.state(), i);
    guarantee(_fast_attr[i] == AttrNotInCSet,
              "Leaked fast_attr %u at low idx %u", (uint)_fast_attr[i], i);
    guarantee(!r.is_noscan() || (r.is_old() && !r.is_archive()),
              "Invalid noscan flag on low idx %u (state=%u, archive=%d)",
              i, (uint)r.state(), r.is_archive());
  }
  for (uint32_t i = _low_frontier; i < _high_frontier; i++) {
    guarantee(_regions[i].is_uncommitted(),
              "Non-uncommitted region in middle gap at idx %u", i);
  }
  for (uint32_t i = _high_frontier; i < _num_regions; i++) {
    const TinyRegion& r = _regions[i];
    guarantee(r.is_free() || r.is_pending_return() || r.is_humongous(),
              "Non-humongous state %u in high half at idx %u", (uint)r.state(), i);
    guarantee(_fast_attr[i] == AttrNotInCSet,
              "Leaked fast_attr %u at high idx %u", (uint)_fast_attr[i], i);
    guarantee(!r.is_noscan(),
              "Invalid noscan flag on high idx %u", i);
  }

  if (_current_old_alloc != nullptr) {
    guarantee(_current_old_alloc->is_old() && !_current_old_alloc->is_noscan() &&
              !_current_old_alloc->is_archive(),
              "Invalid _current_old_alloc region %u", _current_old_alloc->index());
  }
  if (_current_old_noscan_alloc != nullptr) {
    guarantee(_current_old_noscan_alloc->is_old() && _current_old_noscan_alloc->is_noscan() &&
              !_current_old_noscan_alloc->is_archive(),
              "Invalid _current_old_noscan_alloc region %u", _current_old_noscan_alloc->index());
  }

  guarantee(_eden_bytes == (size_t)_eden_regions.length() * _region_bytes, "Eden byte accounting mismatch");
  guarantee(_survivor_bytes == (size_t)_survivor_regions.length() * _region_bytes, "Survivor byte accounting mismatch");
  guarantee(_old_bytes == (size_t)_old_regions.length() * _region_bytes, "Old byte accounting mismatch");

  const bool check_old_to_young_cards = !_promotion_failed;

  auto verify_small_list = [&](const GrowableArrayCHeap<uint32_t, mtGC>& list,
                               TinyRegion::State expected_state,
                               bool is_old_gen) {
    for (int i = 0; i < list.length(); i++) {
      uint32_t idx = list.at(i);
      const TinyRegion* r = &_regions[idx];
      guarantee(r->state() == expected_state,
                "Region %u state %u != expected %u", idx, (uint)r->state(), (uint)expected_state);
      HeapWord* p = r->parse_start();
      HeapWord* t = r->top();
      while (p < t) {
        oop obj = cast_to_oop(p);
        guarantee(oopDesc::is_oop(obj), "Invalid oop " PTR_FORMAT " in region %u", p2i(obj), idx);
        Klass* klass = obj->klass();
        const bool noscan_obj = is_noscan_klass(klass);
        if (r->is_noscan()) {
          guarantee(noscan_obj,
                    "Verify failed: non-noscan object " PTR_FORMAT " (klass=" PTR_FORMAT ") in noscan Old region %u",
                    p2i(obj), p2i(klass), idx);
        }
        size_t sz = obj->size_given_klass(klass);
        HeapWord* limit = r->is_archive() ? _archive_end : t;
        guarantee(p + sz <= limit, "Object " PTR_FORMAT " (sz=%zu) overflows region %u top " PTR_FORMAT,
                  p2i(obj), sz, idx, p2i(limit));
        if (!noscan_obj) {
          TinyVerifyOopClosure vcl(this, r, obj,
                                   is_old_gen && check_old_to_young_cards,
                                   false /* imprecise_humongous_card */);
          OopIteratorClosureDispatch::oop_oop_iterate(&vcl, obj, klass);
        }
        p += sz;
      }
    }
  };

  verify_small_list(_eden_regions, TinyRegion::Eden, false);
  verify_small_list(_survivor_regions, TinyRegion::Survivor, false);
  verify_small_list(_old_regions, TinyRegion::Old, true);

  size_t sum_hum_bytes = 0;
  size_t sum_yhum_bytes = 0;
  for (int i = 0; i < _humongous_regions.length(); i++) {
    uint32_t idx = _humongous_regions.at(i);
    const TinyRegion* sr = &_regions[idx];
    guarantee(sr->is_starts_humongous(), "Expected StartsHumongous at idx %u", idx);
    uint32_t span = sr->humongous_span();
    guarantee(span > 0 && idx + span <= _num_regions, "Invalid humongous span %u at idx %u", span, idx);
    for (uint32_t k = 1; k < span; k++) {
      guarantee(_regions[idx + k].is_continues_humongous() && _regions[idx + k].humongous_start() == idx,
                "Broken ContinuesHumongous chain at idx %u", idx + k);
    }
    size_t span_bytes = (size_t)span * _region_bytes;
    sum_hum_bytes += span_bytes;
    bool young_hum = is_young_humongous(sr);
    if (young_hum) {
      sum_yhum_bytes += span_bytes;
    }

    oop obj = cast_to_oop(sr->bottom());
    guarantee(oopDesc::is_oop(obj), "Invalid humongous oop " PTR_FORMAT " at idx %u", p2i(obj), idx);
    guarantee(sr->bottom() + obj->size() == sr->top(), "Humongous top mismatch at idx %u", idx);
    if (!obj->is_typeArray()) {
      bool check_card = (!young_hum && !sr->fresh_humongous() && check_old_to_young_cards);
      TinyVerifyOopClosure vcl(this, sr, obj, check_card, !obj->is_objArray());
      obj->oop_iterate(&vcl);
    }
  }
  guarantee(sum_hum_bytes == _humongous_bytes, "Humongous byte accounting mismatch");
  guarantee(sum_yhum_bytes == _young_humongous_bytes, "YoungHumongous byte accounting mismatch");
}

void TinyHeap::print_heap_on(outputStream* st) const {
  st->print_cr("TinyHeap: used=%zuK, capacity=%zuK, max=%zuK, regions=%zuK (low=%u, high=%u/%u)",
               used() / K, capacity() / K, max_capacity() / K, _region_bytes / K,
               _low_frontier, _high_frontier, _num_regions);
  st->print_cr("  eden=%zuK (%d), survivor=%zuK (%d), old=%zuK (%d), humongous=%zuK (%d, young=%zuK)",
               _eden_bytes / K, _eden_regions.length(),
               _survivor_bytes / K, _survivor_regions.length(),
               _old_bytes / K, _old_regions.length(),
               _humongous_bytes / K, _humongous_regions.length(),
               _young_humongous_bytes / K);
  st->print_cr("  soft_target=%zuK, young_budget=%zuK, os_returned=%zu/%zu regions",
               _soft_target_bytes / K, _young_budget_bytes / K,
               _os_returned_regions.load_relaxed(), _committed_regions);
}

void TinyHeap::print_gc_on(outputStream* st) const {
  BarrierSet* bs = BarrierSet::barrier_set();
  if (bs != nullptr) {
    bs->print_on(st);
  }
}

bool TinyHeap::print_location(outputStream* st, void* addr) const {
  return BlockLocationPrinter<TinyHeap>::print_location(st, addr);
}
