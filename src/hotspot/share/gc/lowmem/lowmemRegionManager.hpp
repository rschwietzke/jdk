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

#ifndef SHARE_GC_LOWMEM_LOWMEMREGIONMANAGER_HPP
#define SHARE_GC_LOWMEM_LOWMEMREGIONMANAGER_HPP

#include "gc/lowmem/lowmemRegion.hpp"
#include "memory/memRegion.hpp"
#include "memory/reservedSpace.hpp"
#include "runtime/atomic.hpp"
#include "runtime/mutex.hpp"
#include "utilities/bitMap.hpp"
#include "utilities/growableArray.hpp"

class LowmemBlockOffsetTable;
class LowmemCardTable;
class LowmemMarkBitMap;

struct LowmemDisclaimRun {
  uint32_t start_granule;
  uint32_t count;
};

// Two-ended granule manager for LowmemGC:
//
//   Low Arena [0, _low_committed)     -> grows UP   (CDS archive, Small 256K, Medium 2M)
//   Middle Gap [_low, _high)          -> UNCOMMITTED (0 bytes RSS)
//   High Arena [_high, _max_granules) -> grows DOWN (Large Nx64K objects, 4K tail disclaim)
//
// Combines RegionGC's flexible granule/size-class allocator and immediate tail
// disclaim with TinyGC's two-ended zero-fragmentation layout, L1 _fast_attr
// table, warm-first best-fit search, and post-safepoint coalesced madvise, plus
// race-free _in_flight_disclaim_granules accounting and synchronized metadata uncommit.
class LowmemRegionManager {
private:
  MemRegion               _reserved;
  ReservedSpace           _granules_rs;
  LowmemRegionDesc*       _granules;
  size_t                  _granules_low_committed_bytes;
  size_t                  _granules_high_committed_bytes;

  // L1-resident 1-byte per granule biased attribute table (from TinyGC).
  uint8_t*                _fast_attr;
  uint8_t*                _fast_attr_biased;

  LowmemCardTable*        _card_table;
  LowmemBlockOffsetTable* _bot;
  LowmemMarkBitMap*       _mark_bitmap;

  size_t                  _page_size;
  size_t                  _granule_bytes;
  size_t                  _granule_words;
  uint                    _log_granule_bytes;
  uint32_t                _small_granules;
  uint32_t                _medium_granules;
  uint32_t                _max_granules;

  // Two-ended committed frontiers (acquire/release for lock-free readers).
  Atomic<uint32_t>        _low_committed_granules;
  Atomic<uint32_t>        _high_committed_granules;

  uint32_t                _active_low_granules;
  uint32_t                _active_high_granules;
  uint32_t                _disclaimed_low_granules;
  uint32_t                _disclaimed_high_granules;
  uint32_t                _queued_disclaim_granules;
  Atomic<uint32_t>        _in_flight_disclaim_granules;
  uint32_t                _low_free_hint;

  CHeapBitMap             _free_map;
  CHeapBitMap             _disclaimed_map;
  CHeapBitMap             _pending_disclaim_map;

  GrowableArrayCHeap<LowmemDisclaimRun, mtGC> _pending_disclaim_runs;
  Atomic<bool>            _pending_bitmap_disclaim;

  Mutex*                  _region_lock;

  bool ensure_granule_descs_low(uint32_t new_low);
  bool ensure_granule_descs_high(uint32_t new_high);
  void shrink_granule_descs(uint32_t new_low, uint32_t new_high);

  bool expand_low_to_locked(uint32_t target_low);
  bool expand_high_to_locked(uint32_t target_high);

  uint32_t find_low_free_run_locked(uint32_t num_granules, bool warm_only);
  uint32_t find_high_best_fit_locked(uint32_t num_granules, bool warm_only);
  bool rescue_queued_pending_locked(bool high_arena);

  void claim_granules_locked(uint32_t start, uint32_t count, bool is_high);
  void disclaim_byte_range(char* start, char* end);
  void update_low_free_hint_locked(uint32_t freed_idx);

public:
  LowmemRegionManager();
  ~LowmemRegionManager();

  void initialize(ReservedSpace heap_rs,
                  LowmemCardTable* card_table,
                  LowmemBlockOffsetTable* bot,
                  LowmemMarkBitMap* mark_bitmap);

  // Geometry
  size_t   granule_bytes()     const { return _granule_bytes; }
  size_t   granule_words()     const { return _granule_words; }
  uint     log_granule_bytes() const { return _log_granule_bytes; }
  uint32_t small_granules()    const { return _small_granules; }
  uint32_t medium_granules()   const { return _medium_granules; }
  size_t   small_bytes()       const { return (size_t)_small_granules * _granule_bytes; }
  size_t   medium_bytes()      const { return (size_t)_medium_granules * _granule_bytes; }
  uint32_t max_granules()      const { return _max_granules; }

  uint32_t low_committed_granules()  const { return _low_committed_granules.load_acquire(); }
  uint32_t high_committed_granules() const { return _high_committed_granules.load_acquire(); }
  uint32_t high_committed_count()    const { return _max_granules - high_committed_granules(); }
  uint32_t total_committed_granules() const { return low_committed_granules() + high_committed_count(); }
  uint32_t uncommitted_middle_granules() const {
    uint32_t lo = low_committed_granules();
    uint32_t hi = high_committed_granules();
    return (hi > lo) ? (hi - lo) : 0;
  }

  uint32_t active_granules() const { return _active_low_granules + _active_high_granules; }
  uint32_t disclaimed_granules() const { return _disclaimed_low_granules + _disclaimed_high_granules; }
  uint32_t in_flight_disclaim_granules() const { return _in_flight_disclaim_granules.load_acquire(); }

  uint32_t available_granules() const {
    uint32_t used = _active_low_granules + _active_high_granules + in_flight_disclaim_granules();
    return (_max_granules > used) ? (_max_granules - used) : 0;
  }

  size_t max_capacity_bytes() const { return (size_t)_max_granules * _granule_bytes; }
  size_t committed_capacity_bytes() const { return (size_t)total_committed_granules() * _granule_bytes; }
  size_t low_committed_bytes() const { return (size_t)low_committed_granules() * _granule_bytes; }
  size_t high_committed_bytes() const { return (size_t)high_committed_count() * _granule_bytes; }
  size_t resident_capacity_bytes() const {
    uint32_t comm = total_committed_granules();
    uint32_t disc = _disclaimed_low_granules + _disclaimed_high_granules;
    return (comm > disc) ? ((size_t)(comm - disc) * _granule_bytes) : 0;
  }

  // O(1) address / granule helpers
  inline uint32_t addr_to_granule(const void* addr) const {
    assert(_reserved.contains(addr), "addr " PTR_FORMAT " outside heap", p2i(addr));
    return (uint32_t)(pointer_delta((const char*)addr, (const char*)_reserved.start(), 1) >> _log_granule_bytes);
  }

  inline HeapWord* granule_to_addr(uint32_t idx) const {
    return _reserved.start() + (size_t)idx * _granule_words;
  }

  inline bool is_granule_committed(uint32_t idx) const {
    return idx < low_committed_granules() || idx >= high_committed_granules();
  }

  inline LowmemRegionDesc* granule_at(uint32_t idx) const {
    assert(idx < _max_granules, "index out of bounds: %u >= %u", idx, _max_granules);
    return &_granules[idx];
  }

  inline LowmemRegionDesc* head_region_for(const void* addr) const {
    uint32_t idx = addr_to_granule(addr);
    assert(is_granule_committed(idx), "uncommitted granule %u", idx);
    uint32_t head = _granules[idx].head_index();
    return &_granules[head];
  }

  // L1-resident biased 1-byte attribute table (2 instructions on hot path).
  inline LowmemFastAttr fast_attr_for(const void* addr) const {
    return (LowmemFastAttr)_fast_attr_biased[uintptr_t(addr) >> _log_granule_bytes];
  }

  inline void set_region_fast_attr(LowmemRegionDesc* r, LowmemFastAttr attr) {
    memset(_fast_attr + r->index(), (uint8_t)attr, r->num_granules());
  }

  inline void clear_region_fast_attr(LowmemRegionDesc* r) {
    memset(_fast_attr + r->index(), (uint8_t)LowmemAttrNotInCSet, r->num_granules());
  }

  // Region allocation (returns nullptr on exhaustion / commit failure; never aborts).
  LowmemRegionDesc* allocate_small_region(LowmemRegionDesc::Generation gen);
  LowmemRegionDesc* allocate_medium_region(LowmemRegionDesc::Generation gen);
  LowmemRegionDesc* allocate_large_region(size_t word_size, LowmemRegionDesc::Generation gen);
  LowmemRegionDesc* allocate_archive_small_region_at(uint32_t start_granule);
  bool commit_initial_low(size_t initial_bytes);

  // Contiguous availability checks (preventing external fragmentation crashes).
  uint32_t count_contiguous_low_runs(uint32_t run_len) const;
  bool has_contiguous_high_run(uint32_t run_len) const;

  // Immediate tail page disclaim for Large objects and trimmed Old regions.
  void disclaim_tail_pages(LowmemRegionDesc* r);

  // Free regions in batch with warm-reuse budget and optional post-safepoint madvise.
  void free_regions_batched(const GrowableArrayView<LowmemRegionDesc*>& regions,
                            uint32_t keep_warm_low_granules,
                            uint32_t keep_warm_high_granules,
                            bool queue_post_safepoint);

  // Direct single-region free at safepoint (used by Tier 2 sliding compaction).
  void free_region_at_safepoint(LowmemRegionDesc* r, bool disclaim_now);

  // Reclaim all non-in-flight queued pending-disclaim granules at safepoint start.
  void reclaim_queued_pending_at_safepoint();

  // Queue mark bitmap for post-safepoint disclaim.
  void schedule_bitmap_disclaim() { _pending_bitmap_disclaim.release_store(true); }
  bool has_pending_disclaim() const {
    return _pending_bitmap_disclaim.load_acquire() || _queued_disclaim_granules > 0;
  }

  // Drain queued madvise runs outside safepoint (uses ThreadBlockInVM on JavaThread).
  void drain_pending_disclaim(bool allow_safepoint_block);

  // Idle warm granule disclaimer called by LowmemServiceThread.
  uint32_t disclaim_expired_warm_granules(uint64_t max_age_ns, uint32_t max_granules_per_tick);

  // Disclaim all warm free granules synchronously at safepoint (System.gc / idle GC / OS pressure).
  void disclaim_all_warm_granules_at_safepoint();

  // Uncommit disclaimed free suffixes on BOTH low and high frontiers + metadata.
  bool shrink_committed_frontiers(size_t min_heap_bytes);

  // Tier 2 compaction helpers (safepoint only).
  void reassign_granule_range_as_head(uint32_t start, uint32_t count,
                                      LowmemRegionDesc::SizeClass sc,
                                      LowmemRegionDesc::Generation gen);

  // Iterate all allocated head regions across both arenas.
  template <typename Closure>
  void regions_do(Closure& cl) const {
    uint32_t low_lim = low_committed_granules();
    uint32_t idx = 0;
    while (idx < low_lim) {
      LowmemRegionDesc* r = &_granules[idx];
      if (r->is_allocated()) {
        cl(r);
        idx += r->num_granules();
      } else {
        idx++;
      }
    }
    uint32_t hi = high_committed_granules();
    idx = hi;
    while (idx < _max_granules) {
      LowmemRegionDesc* r = &_granules[idx];
      if (r->is_allocated()) {
        cl(r);
        idx += r->num_granules();
      } else {
        idx++;
      }
    }
  }
};

#endif // SHARE_GC_LOWMEM_LOWMEMREGIONMANAGER_HPP
