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

#ifndef SHARE_GC_TINY_TINY_GLOBALS_HPP
#define SHARE_GC_TINY_TINY_GLOBALS_HPP

#include "runtime/globals_shared.hpp"

//
// Defines all globals flags used by TinyGC (-XX:+UseTinyGC).
//

#define GC_TINY_FLAGS(develop,                                              \
                      develop_pd,                                           \
                      product,                                              \
                      product_pd,                                           \
                      range,                                                \
                      constraint)                                           \
                                                                            \
  product(size_t, TinyRegionSize, 128 * K, EXPERIMENTAL,                    \
          "Size of a TinyGC heap region in bytes (power of two, 64K..1M).") \
          range(64 * K, 1 * M)                                              \
                                                                            \
  product(size_t, TinyMaxHeapSize, (size_t)4 * G, EXPERIMENTAL,             \
          "Default virtual heap ceiling for TinyGC when -Xmx is not set "   \
          "(clamped to available physical/cgroup memory).")                 \
          range(4 * M, (size_t)32 * G)                                      \
                                                                            \
  product(size_t, TinyMinSoftTargetBytes, 4 * M, EXPERIMENTAL,              \
          "Minimum live-set-driven soft heap target in bytes.")             \
          range(1 * M, (size_t)1 * G)                                       \
                                                                            \
  product(uint, TinyHeapHeadroomPercent, 100, EXPERIMENTAL,                 \
          "Headroom percentage above live bytes for soft GC target "        \
          "(100 means target = 2x live set).")                              \
          range(20, 1000)                                                   \
                                                                            \
  product(uint, TinyYoungPercent, 75, EXPERIMENTAL,                         \
          "Percentage of soft headroom budget allocated to young+humongous "\
          "before triggering a young GC.")                                  \
          range(10, 95)                                                     \
                                                                            \
  product(uint, TinyEdenCushionRegions, 16, EXPERIMENTAL,                   \
          "Number of warm free low-end regions retained across GCs "        \
          "without returning to OS (0 = return all freed regions).")        \
          range(0, 1024)                                                    \
                                                                            \
  product(uint, TinyHumongousCushionRegions, 64, EXPERIMENTAL,              \
          "Number of warm free high-end humongous regions retained across " \
          "GCs without returning to OS (0 = return all freed humongous).")  \
          range(0, 4096)                                                    \
                                                                            \
  product(uint, TinyHumongousTenuringThreshold, 4, EXPERIMENTAL,            \
          "Number of young GCs a typeArray humongous span survives before " \
          "zero-copy promotion to OldHumongous.")                           \
          range(1, 15)                                                      \
                                                                            \
  product(uint, TinyMixedLiveThresholdPercent, 70, EXPERIMENTAL,            \
          "Evacuate Old regions whose live occupancy is below this "        \
          "percentage during an Old/Mixed collection.")                     \
          range(10, 100)                                                    \
                                                                            \
  product(uint, TinyMaxTenuringThreshold, 4, EXPERIMENTAL,                  \
          "Maximum survivor age before promoting small objects to Old.")    \
          range(1, 15)                                                      \
                                                                            \
  product(bool, TinyReturnMemoryToOS, true, EXPERIMENTAL,                   \
          "Eagerly return freed regions outside the cushion to the OS "     \
          "via madvise(MADV_DONTNEED) at the end of GC.")                   \
                                                                            \
  product(uint, TinyGCCpuCircuitBreakerPercent, 50, EXPERIMENTAL,           \
          "GC CPU percentage threshold above which TinyGC activates its "   \
          "tight-heap circuit breaker to suppress low-ROI Old GC "          \
          "thrashing (0 disables).")                                        \
          range(0, 99)                                                      \
                                                                            \
  product(uintx, TinyIdleReclaimIntervalMs, 5000, EXPERIMENTAL,             \
          "Idle time in milliseconds before TinyGC returns warm free "      \
          "regions and runs a one-shot idle collection to shrink RSS "      \
          "(0 disables).")                                                  \
          range(0, NOT_LP64(max_uintx) LP64_ONLY(max_jlong / 1000000))

#endif // SHARE_GC_TINY_TINY_GLOBALS_HPP
