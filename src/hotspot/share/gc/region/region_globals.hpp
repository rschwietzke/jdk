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

#ifndef SHARE_GC_REGION_REGION_GLOBALS_HPP
#define SHARE_GC_REGION_REGION_GLOBALS_HPP

#include "runtime/globals_shared.hpp"

//
// Defines all global flags used by RegionGC.
//

#define GC_REGION_FLAGS(develop,                                            \
                        develop_pd,                                         \
                        product,                                            \
                        product_pd,                                         \
                        range,                                              \
                        constraint)                                         \
                                                                            \
  product(size_t, RegionGranuleSize, 64 * K, EXPERIMENTAL,                  \
          "Base granule size in bytes for RegionGC (power of 2, "           \
          "multiple of OS page size).")                                     \
          range(4 * K, 4 * M)                                               \
                                                                            \
  product(size_t, RegionSmallSize, 256 * K, EXPERIMENTAL,                   \
          "Small region size in bytes for RegionGC (power of 2, "           \
          "multiple of RegionGranuleSize).")                                \
          range(16 * K, 16 * M)                                             \
                                                                            \
  product(size_t, RegionMediumSize, 2 * M, EXPERIMENTAL,                    \
          "Medium region size in bytes for RegionGC (power of 2, "          \
          "multiple of RegionSmallSize).")                                  \
          range(64 * K, 64 * M)                                             \
                                                                            \
  product(size_t, RegionSmallObjectLimit, 0, EXPERIMENTAL,                  \
          "Maximum object size in bytes allocated in Small regions. "       \
          "0 selects RegionSmallSize / 8 ergonomically.")                   \
          range(0, 8 * M)                                                   \
                                                                            \
  product(size_t, RegionMediumObjectLimit, 0, EXPERIMENTAL,                 \
          "Maximum object size in bytes allocated in Medium regions; "      \
          "larger objects are allocated in dedicated Large regions. "       \
          "0 selects RegionMediumSize / 8 ergonomically.")                  \
          range(0, 32 * M)                                                  \
                                                                            \
  product(uint, RegionGCHeadroomPercent, 35, EXPERIMENTAL,                  \
          "Target free headroom percentage above live set before "          \
          "triggering a RegionGC collection.")                              \
          range(5, 500)                                                     \
                                                                            \
  product(size_t, RegionGCMinTriggerBytes, 4 * M, EXPERIMENTAL,             \
          "Minimum allocation headroom in bytes before triggering a "       \
          "RegionGC collection.")                                           \
          range(256 * K, max_intx)                                          \
                                                                            \
  product(uint, RegionGCCompactThresholdPercent, 75, EXPERIMENTAL,          \
          "Live occupancy percentage below which Small/Medium regions "     \
          "are eligible for selective compaction.")                         \
          range(0, 100)                                                     \
                                                                            \
  product(uint, RegionGCMaxCompactPercent, 100, EXPERIMENTAL,               \
          "Maximum percentage of fragmented candidate regions to compact "  \
          "in a single GC pause.")                                          \
          range(1, 100)                                                     \
                                                                            \
  product(bool, RegionGCDisclaimImmediate, true, EXPERIMENTAL,              \
          "Immediately disclaim freed regions, Large object tails, and "    \
          "the post-cycle mark bitmap back to the OS via MADV_DONTNEED.")   \
                                                                            \
  product(bool, RegionGCCompactTailRegions, true, EXPERIMENTAL,             \
          "Bias selective compaction toward high-address regions so the "   \
          "committed high-water mark can shrink.")                          \
                                                                            \
  product(bool, RegionGCGenerational, true, EXPERIMENTAL,                   \
          "Enable generational Young regions with fast parallel Minor GC "  \
          "using CardTableBarrierSet.")                                     \
                                                                            \
  product(size_t, RegionGCYoungSizeMin, 8 * M, EXPERIMENTAL,                \
          "Minimum Young generation allocation budget in bytes before "     \
          "triggering a Minor GC.")                                         \
          range(1 * M, max_intx)                                            \
                                                                            \
  product(size_t, RegionGCYoungSizeMax, 0, EXPERIMENTAL,                    \
          "Maximum Young generation allocation budget in bytes. "           \
          "0 selects an ergonomic cap bounded by SoftMaxHeapSize.")         \
          range(0, max_intx)                                                \
                                                                            \
  product(uint, RegionGCYoungPercent, 25, EXPERIMENTAL,                     \
          "Target Young generation budget as a percentage of live Old "     \
          "set size (clamped between Min and Max Young size).")             \
          range(5, 200)                                                     \
                                                                            \
  product(uint, RegionGCTenuringThreshold, 2, EXPERIMENTAL,                 \
          "Survival age threshold at which Young objects are promoted "     \
          "to Old regions during Minor GC.")                                \
          range(1, 15)                                                      \
                                                                            \
  product(uint, RegionGCOldReclaimAllocRatio, 4, EXPERIMENTAL,              \
          "Trigger a Full GC to reclaim dead Old objects once cumulative "  \
          "allocations since the last Full GC exceed this multiple of "     \
          "Old bytes (minimum 64M).")                                       \
          range(1, 100)

// end of GC_REGION_FLAGS

#endif // SHARE_GC_REGION_REGION_GLOBALS_HPP
