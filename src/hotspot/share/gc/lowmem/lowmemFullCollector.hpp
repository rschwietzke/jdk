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

#ifndef SHARE_GC_LOWMEM_LOWMEMFULLCOLLECTOR_HPP
#define SHARE_GC_LOWMEM_LOWMEMFULLCOLLECTOR_HPP

#include "gc/lowmem/lowmemRegion.hpp"
#include "memory/allocation.hpp"
#include "utilities/growableArray.hpp"

class LowmemHeap;

// Two-tier parallel STW Full GC for LowmemGC:
//
// Phase 1 (Common):
//   - Parallel work-stealing Mark with 8-slot deferred-header prefetch ring,
//     in-place typeArray marking, live-byte coalescing cache, parallel
//     work-stealing ReferenceProcessor, WeakProcessor, and Class/Code Unloading.
//   - Zero-copy immediate sweep of 100%-dead Small, Medium, and Large regions.
//
// Tier 1 (Default when copy reserve suffices):
//   - In-place promotion of dense Young regions (>= compact threshold).
//   - Selective sparse Old evacuation with tail-region compaction bias and
//     low-ROI skip gate.
//   - Parallel disjoint evacuation + L1 _fast_attr filtered parallel fixup.
//
// Tier 2 (Deadlock-free fallback for System.gc, Idle GC, OOM, or fragmentation):
//   - Two-ended sliding compaction (Small bottom-up, Medium bottom-up, Large
//     top-down) skipping CDS archive, pinned regions, and >=95% dense prefixes,
//     with parallel Phase 3 pointer fixup and zero extra free-space requirement.
//
// Phase 5 (Common):
//   - Synchronized two-ended frontier uncommit (heap + metadata), post-safepoint
//     mark bitmap disclaim, and Metaspace/native-trim notifications.
class LowmemFullCollector : public StackObj {
  LowmemHeap* _heap;

  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> _cset_regions;
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> _kept_regions;
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> _live_large_regions;
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> _target_regions;

  void phase1_mark(bool clear_all_soft_refs, uint num_workers);
  void sweep_completely_dead(bool disclaim_now);
  void fill_gaps_and_trim_kept_region(LowmemRegionDesc* r);
  void rebuild_kept_regions_parallel(const GrowableArrayCHeap<LowmemRegionDesc*, mtGC>& regions,
                                     uint num_workers);

  // Returns true if Tier 1 handled collection; false if caller must run Tier 2.
  bool try_tier1_selective_evac(bool clear_all_soft_refs,
                                uint32_t needed_large_granules,
                                uint num_workers);
  void do_tier2_sliding_compact(bool clear_all_soft_refs,
                                bool is_idle,
                                uint num_workers);

public:
  explicit LowmemFullCollector(LowmemHeap* heap);

  void collect(bool clear_all_soft_refs,
               bool force_compact,
               uint32_t needed_large_granules,
               bool is_idle);
};

#endif // SHARE_GC_LOWMEM_LOWMEMFULLCOLLECTOR_HPP
