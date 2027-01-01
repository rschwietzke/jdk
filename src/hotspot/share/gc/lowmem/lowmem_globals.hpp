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

#ifndef SHARE_GC_LOWMEM_LOWMEM_GLOBALS_HPP
#define SHARE_GC_LOWMEM_LOWMEM_GLOBALS_HPP

#include "runtime/globals_shared.hpp"

//
// Defines all global flags used by LowmemGC.
//

#define GC_LOWMEM_FLAGS(develop,                                            \
                        develop_pd,                                         \
                        product,                                            \
                        product_pd,                                         \
                        range,                                              \
                        constraint)                                         \
                                                                            \
  product(size_t, LowmemGranuleSize, 64 * K,                                \
          "Base granule size in bytes for LowmemGC (power of 2, "           \
          "multiple of OS page size).")                                     \
          range(4 * K, 4 * M)                                               \
                                                                            \
  product(size_t, LowmemSmallSize, 256 * K,                                 \
          "Small region size in bytes for LowmemGC (power of 2, "           \
          "multiple of LowmemGranuleSize).")                                \
          range(16 * K, 16 * M)                                             \
                                                                            \
  product(size_t, LowmemMediumSize, 2 * M,                                  \
          "Medium region size in bytes for LowmemGC (power of 2, "          \
          "multiple of LowmemSmallSize).")                                  \
          range(64 * K, 64 * M)                                             \
                                                                            \
  product(size_t, LowmemSmallObjectLimit, 0,                                \
          "Maximum object size in bytes allocated in Small regions. "       \
          "0 selects LowmemSmallSize / 8 ergonomically.")                   \
          range(0, 8 * M)                                                   \
                                                                            \
  product(size_t, LowmemMediumObjectLimit, 0,                               \
          "Maximum object size in bytes allocated in Medium regions; "      \
          "larger objects are allocated in high-arena Large regions. "      \
          "0 selects LowmemMediumSize / 8 ergonomically.")                  \
          range(0, 32 * M)                                                  \
                                                                            \
  product(uint, LowmemHeadroomPercent, 100, MANAGEABLE,                     \
          "Target free headroom percentage above live set up to 32M "       \
          "(tapers to 35% of this value on live bytes above 32M).")         \
          range(5, 500)                                                     \
                                                                            \
  product(size_t, LowmemMinSoftTargetBytes, 4 * M,                          \
          "Minimum soft heap target in bytes before triggering GC.")        \
          range(512 * K, max_intx)                                          \
                                                                            \
  product(uint, LowmemYoungPercent, 75,                                     \
          "Maximum fraction of available headroom allocated to Young "      \
          "(when left at 75, adapts dynamically from observed survival).")  \
          range(10, 95)                                                     \
                                                                            \
  product(size_t, LowmemYoungSizeMin, 4 * M,                                \
          "Minimum Young generation allocation budget in bytes.")           \
          range(512 * K, max_intx)                                          \
                                                                            \
  product(size_t, LowmemYoungSizeMax, 0,                                    \
          "Maximum Young generation allocation budget in bytes. "           \
          "0 selects an ergonomic cap bounded by SoftMaxHeapSize.")         \
          range(0, max_intx)                                                \
                                                                            \
  product(uint, LowmemMaxTenuringThreshold, 4,                              \
          "Maximum survival age before Small Young objects promote to Old.")\
          range(1, 15)                                                      \
                                                                            \
  product(uint, LowmemLargeTenuringThreshold, 4,                            \
          "Number of Minor GCs a primitive Young Large array survives "     \
          "before tenuring to Old (zero-copy eager reclaim while Young).")  \
          range(1, 15)                                                      \
                                                                            \
  product(uint, LowmemCompactThresholdPercent, 75, MANAGEABLE,              \
          "Live occupancy percentage below which Small/Medium Old regions " \
          "are eligible for Tier 1 selective evacuation.")                  \
          range(0, 100)                                                     \
                                                                            \
  product(uint, LowmemMaxCompactPercent, 100,                               \
          "Maximum percentage of fragmented candidate regions to evacuate " \
          "in a single Tier 1 Full GC pause.")                              \
          range(1, 100)                                                     \
                                                                            \
  product(bool, LowmemCompactTailRegions, true,                             \
          "Bias Tier 1 selective compaction toward high-address low-arena " \
          "regions so the committed frontier can shrink.")                  \
                                                                            \
  product(uint, LowmemOldReclaimAllocRatio, 4,                              \
          "Trigger a Full GC to reclaim dead Old objects once cumulative "  \
          "allocations since last Full GC exceed this multiple of Old.")    \
          range(1, 100)                                                     \
                                                                            \
  product(bool, LowmemReturnMemoryToOS, true,                               \
          "Return freed regions, Large object tails, and post-GC mark "     \
          "bitmaps to the OS via coalesced MADV_DONTNEED and uncommit.")    \
                                                                            \
  product(uint, LowmemWarmDisclaimDelayMs, 10000, MANAGEABLE,               \
          "Delay in ms before idle warm free granules are disclaimed to OS.")\
          range(0, max_jint)                                                \
                                                                            \
  product(uint, LowmemIdleGCIntervalMs, 5000, MANAGEABLE,                   \
          "Milliseconds of zero-GC idleness before running a single idle "  \
          "Full GC + uncommit + native C-heap trim. 0 disables idle GC.")   \
          range(0, max_jint)                                                \
                                                                            \
  product(bool, LowmemTrimNativeHeap, true,                                 \
          "Call os::trim_native_heap() (malloc_trim) outside safepoints "   \
          "after Full GC shrinks or idle collections.")                     \

// end of GC_LOWMEM_FLAGS

#endif // SHARE_GC_LOWMEM_LOWMEM_GLOBALS_HPP
