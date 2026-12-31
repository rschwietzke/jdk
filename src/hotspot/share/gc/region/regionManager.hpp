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

#ifndef SHARE_GC_REGION_REGIONMANAGER_HPP
#define SHARE_GC_REGION_REGIONMANAGER_HPP

#include "gc/region/regionBlockOffsetTable.hpp"
#include "gc/region/regionCardTable.hpp"
#include "gc/region/regionDesc.hpp"
#include "gc/region/regionMarkBitMap.hpp"
#include "memory/memRegion.hpp"
#include "memory/virtualspace.hpp"
#include "runtime/mutex.hpp"
#include "utilities/bitMap.hpp"

// Manages the reserved virtual heap as a contiguous array of uniform granules
// (RegionGranuleSize), supporting variable-size Small, Medium, and Large regions,
// lowest-address-first extent allocation, warm-Eden page reuse with periodic idle
// MADV_DONTNEED disclaiming, and high-water OS uncommit.
class RegionManager {
public:
  static constexpr uint32_t InvalidGranule = UINT32_MAX;

private:
  MemRegion          _reserved;
  size_t             _page_size;
  size_t             _granule_bytes;
  size_t             _granule_words;
  uint               _log_granule_bytes;

  uint32_t           _small_granules;
  uint32_t           _medium_granules;

  uint32_t           _max_granules;
  uint32_t           _committed_granules;   // High-water mark of OS-committed granules
  uint32_t           _active_granules;      // Granules belonging to active Small/Medium/Large regions
  uint32_t           _disclaimed_granules;  // Free committed granules disclaimed via MADV_DONTNEED
  uint32_t           _lowest_free_hint;

  VirtualSpace       _granules_vs;          // Demand-paged backing for _granules (0 RSS for uncommitted tail)
  RegionDesc*        _granules;             // Array of length _max_granules (committed up to _committed_granules)
  CHeapBitMap        _free_map;             // 1 = free committed granule, 0 = active or uncommitted
  CHeapBitMap        _disclaimed_map;       // 1 = disclaimed (0 RSS)
  Mutex*             _region_lock;          // Synchronizes mutators/GC with WatcherThread idle disclaim

  RegionCardTable*        _card_table;
  RegionMarkBitMap*       _mark_bitmap;
  RegionBlockOffsetTable* _bot;

  uint32_t           _num_small_regions;
  uint32_t           _num_medium_regions;
  uint32_t           _num_large_regions;

  static uint32_t current_time_sec();

  // Find lowest-address contiguous run of `count` free granules in [0, _committed_granules).
  uint32_t find_free_run(uint32_t count) const;

  // Commit additional granules beyond _committed_granules. Returns false if OOM/limit.
  bool expand_committed_to(uint32_t target_granules);

  // Disclaim physical pages of a byte range (page-aligned interior).
  void disclaim_byte_range(HeapWord* start, HeapWord* end);

public:
  RegionManager();
  ~RegionManager();

  void initialize(ReservedHeapSpace heap_rs,
                  RegionCardTable* card_table,
                  RegionMarkBitMap* mark_bitmap,
                  RegionBlockOffsetTable* bot);

  // Allocate a contiguous region of `num_granules` granules.
  // Caller must hold Heap_lock (or be at a safepoint).
  RegionDesc* allocate_region(RegionDesc::State state,
                              uint32_t num_granules,
                              RegionDesc::Generation gen = RegionDesc::Old);

  RegionDesc* allocate_small_region(RegionDesc::Generation gen = RegionDesc::Old) {
    return allocate_region(RegionDesc::Small, _small_granules, gen);
  }

  RegionDesc* allocate_medium_region(RegionDesc::Generation gen = RegionDesc::Old) {
    return allocate_region(RegionDesc::Medium, _medium_granules, gen);
  }

  RegionDesc* allocate_large_region(size_t word_size, RegionDesc::Generation gen = RegionDesc::Old);

  // Free a head region and immediately disclaim its physical pages to the OS.
  // Caller must hold Heap_lock or be at a safepoint.
  void free_region(RegionDesc* r);

  // Free a batch of head regions. Retains up to `keep_warm_granules` of the
  // lowest-address free granules warm for zero-page-fault Eden reuse, and
  // immediately disclaims all excess warm granules with coalesced MADV_DONTNEED.
  void free_regions_batched(RegionDesc* const* regions, int count, uint32_t keep_warm_granules = 0);

  // Immediately disclaim all warm (free, not-yet-disclaimed) granules (safepoint).
  size_t disclaim_all_warm_granules();

  // Non-blocking periodic idle cleanup (called from WatcherThread PeriodicTask):
  // disclaims warm free granules older than `max_age_sec` outside the lock.
  size_t disclaim_expired_warm_granules(uint32_t max_age_sec);

  // Disclaim unused trailing OS pages of a region above its `top` pointer.
  void disclaim_tail_pages(RegionDesc* r);

  // Uncommit any free suffix at the top of the committed range (safepoint only).
  size_t shrink_committed_tail();

  // Granule/region lookup (O(1) shift).
  inline uint32_t addr_to_granule(const void* p) const {
    assert(_reserved.contains(p), "Address " PTR_FORMAT " outside heap", p2i(p));
    return (uint32_t)(pointer_delta((const char*)p, (const char*)_reserved.start(), 1) >> _log_granule_bytes);
  }

  inline RegionDesc* granule_at(uint32_t idx) const {
    assert(idx < _max_granules, "Granule index %u out of range %u", idx, _max_granules);
    return &_granules[idx];
  }

  inline RegionDesc* head_region_for(const void* p) const {
    uint32_t idx = addr_to_granule(p);
    RegionDesc* g = &_granules[idx];
    return &_granules[g->head_index()];
  }

  inline HeapWord* granule_bottom(uint32_t idx) const {
    return _reserved.start() + ((size_t)idx * _granule_words);
  }

  // Geometry getters
  MemRegion reserved() const           { return _reserved; }
  size_t granule_bytes() const         { return _granule_bytes; }
  size_t granule_words() const         { return _granule_words; }
  uint32_t small_granules() const      { return _small_granules; }
  uint32_t medium_granules() const     { return _medium_granules; }
  uint32_t max_granules() const        { return _max_granules; }
  uint32_t committed_granules() const  { return _committed_granules; }
  uint32_t active_granules() const     { return _active_granules; }
  uint32_t disclaimed_granules() const { return _disclaimed_granules; }
  uint32_t available_granules() const  { return _max_granules - _active_granules; }

  size_t max_capacity_bytes() const    { return _reserved.byte_size(); }
  size_t committed_bytes() const       { return (size_t)_committed_granules * _granule_bytes; }
  size_t active_bytes() const          { return (size_t)_active_granules * _granule_bytes; }
  size_t resident_capacity_bytes() const {
    uint32_t committed = _committed_granules;
    uint32_t disclaimed = _disclaimed_granules;
    uint32_t resident = (committed > disclaimed) ? (committed - disclaimed) : 0;
    return (size_t)resident * _granule_bytes;
  }

  uint32_t num_small_regions() const   { return _num_small_regions; }
  uint32_t num_medium_regions() const  { return _num_medium_regions; }
  uint32_t num_large_regions() const   { return _num_large_regions; }

  // Iterate over all active head regions in [0, _committed_granules).
  template <typename Closure>
  void active_regions_do(Closure& cl) const {
    uint32_t i = 0;
    while (i < _committed_granules) {
      RegionDesc* r = &_granules[i];
      if (r->is_head()) {
        uint32_t step = r->num_granules();
        cl(r);
        i += step;
      } else {
        i++;
      }
    }
  }
};

#endif // SHARE_GC_REGION_REGIONMANAGER_HPP
