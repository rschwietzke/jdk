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

#ifndef SHARE_GC_LOWMEM_LOWMEMYOUNGCOLLECTOR_HPP
#define SHARE_GC_LOWMEM_LOWMEMYOUNGCOLLECTOR_HPP

#include "gc/lowmem/lowmemRegion.hpp"
#include "memory/allocation.hpp"
#include "utilities/growableArray.hpp"

class LowmemHeap;

// Parallel STW generational Minor GC for LowmemGC:
// - Evacuates Young Small/Medium regions in parallel using work-stealing queues
//   and PartialArraySplitter, with L1 _fast_attr checks, 8-slot PREFETCHW ring,
//   and 32-byte unrolled dirty-card scanning.
// - Reclaims dead Young Large (primitive & objArray) regions in place with zero
//   copying and untouched card pages for primitive Large arrays.
// - Promotes JNI-pinned Young regions in place (transforming StackChunks cleanly).
// - Packs partially-filled Old promotion targets card-aligned for reuse.
class LowmemYoungCollector : public StackObj {
  LowmemHeap* _heap;
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> _from_young_regions;
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> _young_large_regions;
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> _old_regions;

public:
  explicit LowmemYoungCollector(LowmemHeap* heap);

  // Returns true if Minor GC ran, or false if caller should escalate to Full GC.
  bool collect();
};

#endif // SHARE_GC_LOWMEM_LOWMEMYOUNGCOLLECTOR_HPP
