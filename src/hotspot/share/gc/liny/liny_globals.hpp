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

#ifndef SHARE_GC_LINY_LINY_GLOBALS_HPP
#define SHARE_GC_LINY_LINY_GLOBALS_HPP

#include "runtime/globals_shared.hpp"

//
// Defines all globals flags used by LinyGC (-XX:+UseLinyGC).
//

#define GC_LINY_FLAGS(develop,                                              \
                      develop_pd,                                           \
                      product,                                              \
                      product_pd,                                           \
                      range,                                                \
                      constraint)                                           \
                                                                            \
  product(size_t, LinyRegionSize, 128 * K,                                  \
          "Size of a LinyGC heap region in bytes (power of two, 64K..1M).") \
          range(64 * K, 1 * M)                                              \
                                                                            \
  product(size_t, LinyMaxHeapSize, 0,                                       \
          "Optional default virtual heap ceiling for LinyGC when -Xmx is "  \
          "not set (0 = auto up to compressed-oops limit, clamped to "      \
          "available physical/cgroup memory).")                             \
          range(0, (size_t)64 * G)                                          \
                                                                            \
  product(size_t, LinyMinSoftTargetBytes, 4 * M, MANAGEABLE,                \
          "Minimum live-set-driven soft heap target in bytes.")             \
          range(1 * M, (size_t)1 * G)                                       \
                                                                            \
  product(uint, LinyHeapHeadroomPercent, 100, MANAGEABLE,                   \
          "Headroom percentage above live bytes for soft GC target "        \
          "(100 means target = 2x live set up to 32 MB, tapering above).")  \
          range(10, 1000)                                                   \
                                                                            \
  product(uint, LinyYoungPercent, 75, MANAGEABLE,                           \
          "Percentage of soft headroom budget allocated to young+humongous "\
          "before triggering a young GC.")                                  \
          range(10, 95)                                                     \
                                                                            \
  product(uint, LinyEdenCushionRegions, 16, MANAGEABLE,                     \
          "Number of warm free low-end regions retained across GCs "        \
          "without returning to OS (0 = return all freed regions).")        \
          range(0, 1024)                                                    \
                                                                            \
  product(uint, LinyHumongousCushionRegions, 64, MANAGEABLE,                \
          "Number of warm free high-end humongous regions retained across " \
          "GCs without returning to OS (0 = return all freed humongous).")  \
          range(0, 4096)                                                    \
                                                                            \
  product(uint, LinyHumongousTenuringThreshold, 4,                          \
          "Number of young GCs a typeArray humongous span survives before " \
          "zero-copy promotion to OldHumongous.")                           \
          range(1, 15)                                                      \
                                                                            \
  product(uint, LinyMixedLiveThresholdPercent, 70, MANAGEABLE,              \
          "Evacuate Old regions whose live occupancy is below this "        \
          "percentage during an Old/Mixed collection.")                     \
          range(10, 100)                                                    \
                                                                            \
  product(uint, LinyMaxTenuringThreshold, 4,                                \
          "Maximum survivor age before promoting small objects to Old.")    \
          range(1, 15)                                                      \
                                                                            \
  product(bool, LinyReturnMemoryToOS, true, MANAGEABLE,                     \
          "Eagerly return freed regions outside the cushion to the OS "     \
          "at the end of GC.")                                              \
                                                                            \
  product(bool, LinyParallelMajorGC, true,                                  \
          "Use parallel worker threads for LinyGC Major/Full GC marking "   \
          "and pointer adjustment.")                                        \
                                                                            \
  product(uint, LinyParallelGCThreads, 0,                                   \
          "Number of worker threads for LinyParallelMajorGC "               \
          "(0 = auto, capped at 4).")                                       \
          range(0, INT_MAX)                                                 \
                                                                            \
  product(uint, LinyPeriodicIdleGCIntervalMs, 2000, MANAGEABLE,             \
          "Idle interval in ms before automatic spike reclaim, cushion "    \
          "drain, and native C-heap trim (0 = off).")                       \
          range(0, max_jint)

#endif // SHARE_GC_LINY_LINY_GLOBALS_HPP
