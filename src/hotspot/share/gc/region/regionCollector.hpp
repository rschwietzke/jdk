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

#ifndef SHARE_GC_REGION_REGIONCOLLECTOR_HPP
#define SHARE_GC_REGION_REGIONCOLLECTOR_HPP

#include "gc/region/regionDesc.hpp"
#include "memory/allocation.hpp"
#include "utilities/growableArray.hpp"

class RegionHeap;

// Stop-the-world parallel mark, zero-copy sweep, selective disjoint evacuation,
// and immediate OS memory disclaiming collector for RegionGC.
class RegionCollector : public StackObj {
  RegionHeap* _heap;

  GrowableArrayCHeap<RegionDesc*, mtGC> _kept_regions;
  GrowableArrayCHeap<RegionDesc*, mtGC> _large_regions;
  GrowableArrayCHeap<RegionDesc*, mtGC> _cset_regions;
  GrowableArrayCHeap<RegionDesc*, mtGC> _target_regions;

  uint32_t _freed_small;
  uint32_t _freed_medium;
  uint32_t _freed_large;
  size_t   _evacuated_bytes;

  void phase1_mark(bool clear_all_soft_refs, uint num_workers);
  void phase2_sweep_and_select_cset(bool clear_all_soft_refs, uint num_workers);
  void phase3_evacuate(uint num_workers);
  void phase4_adjust_pointers(uint num_workers);
  void phase5_reclaim_and_disclaim();

public:
  explicit RegionCollector(RegionHeap* heap);
  void collect(bool clear_all_soft_refs);
};

#endif // SHARE_GC_REGION_REGIONCOLLECTOR_HPP
