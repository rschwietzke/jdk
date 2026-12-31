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

#ifndef SHARE_GC_REGION_REGIONYOUNGCOLLECTOR_HPP
#define SHARE_GC_REGION_REGIONYOUNGCOLLECTOR_HPP

#include "gc/region/regionDesc.hpp"
#include "memory/allocation.hpp"
#include "utilities/growableArray.hpp"

class RegionHeap;

// Parallel stop-the-world Minor GC for RegionGC generational Young regions.
// Uses CardTableBarrierSet dirty cards + RegionBlockOffsetTable for Old->Young
// root scanning, parallel evacuating copy to Young To-Survivor or Old regions,
// and immediate MADV_DONTNEED reclamation of all Eden + From-Survivor regions.
class RegionYoungCollector : public StackObj {
  RegionHeap* _heap;

  GrowableArrayCHeap<RegionDesc*, mtGC> _from_young_regions;
  GrowableArrayCHeap<RegionDesc*, mtGC> _old_regions;

public:
  explicit RegionYoungCollector(RegionHeap* heap);

  // Attempt a parallel Minor GC. Returns true if Minor GC ran and completed,
  // or false if there are no collectible Young regions or insufficient free
  // granules for guaranteed evacuation (caller should fall back to Full GC).
  bool collect();
};

#endif // SHARE_GC_REGION_REGIONYOUNGCOLLECTOR_HPP
