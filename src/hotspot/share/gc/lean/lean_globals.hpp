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
 */

#ifndef SHARE_GC_LEAN_LEAN_GLOBALS_HPP
#define SHARE_GC_LEAN_LEAN_GLOBALS_HPP

#include "runtime/globals_shared.hpp"

#define GC_LEAN_FLAGS(develop,                                              \
                      develop_pd,                                           \
                      product,                                              \
                      product_pd,                                           \
                      range,                                                \
                      constraint)                                           \
                                                                            \
  product(uint, LeanHeadroomPercent, 20, MANAGEABLE,                        \
          "Target free headroom in old space after Full GC as a "           \
          "percentage of live bytes.")                                      \
          range(1, 100)                                                     \
                                                                            \
  product(size_t, LeanMinHeadroomSize, 512 * K, MANAGEABLE,                 \
          "Minimum old-space headroom kept committed after Full GC.")       \
          range(64 * K, max_intx)                                           \
                                                                            \
  product(size_t, LeanMaxHeadroomSize, 32 * M, MANAGEABLE,                  \
          "Maximum old-space headroom kept committed after Full GC.")       \
          range(64 * K, max_intx)                                           \
                                                                            \
  product(size_t, LeanNurseryMinSize, 512 * K,                              \
          "Minimum committed nursery size.")                                \
          range(64 * K, max_intx)                                           \
                                                                            \
  product(size_t, LeanNurseryMaxSize, 4 * M,                                \
          "Maximum reserved and committed nursery size.")                   \
          range(64 * K, max_intx)                                           \
                                                                            \
  product(uint, LeanNurseryPercent, 5,                                      \
          "Target nursery size as a percentage of live old-space bytes.")   \
          range(1, 50)                                                      \
                                                                            \
  product(uint, LeanPeriodicFullGCIntervalMs, 1000, MANAGEABLE,             \
          "Minimum interval in ms before a periodic Full GC reclaims "      \
          "dead old-space spikes during low-promotion workloads (0=off).")  \
          range(0, max_jint)                                                \
                                                                            \
  product(uint, LeanDensePrefixPercent, 2,                                  \
          "Allowed dead space percentage in old-space dense prefix "        \
          "during non-emergency Full GC.")                                  \
          range(0, 20)                                                      \
                                                                            \
  product(bool, LeanParallelFullGC, true,                                   \
          "Use parallel worker threads for LeanGC Full GC marking and "     \
          "pointer adjustment.")                                            \
                                                                            \
  product(uint, LeanParallelGCThreads, 0,                                   \
          "Number of worker threads for LeanParallelFullGC "                \
          "(0 = auto, capped at 4).")                                       \
          range(0, INT_MAX)                                                 \
                                                                            \
  product(uint, LeanMaxGCCPUPercent, 50, MANAGEABLE,                        \
          "Maximum sustained GC CPU percentage before the thrash guard "    \
          "overrides soft memory limits (GOMEMLIMIT-style circuit breaker).")\
          range(10, 95)                                                     \
                                                                            \
  product(size_t, LeanMaxAdaptiveHeadroomSize, 128 * M, MANAGEABLE,         \
          "Maximum temporary old-space adaptive headroom when GCTimeRatio " \
          "pressure is high and host memory is plentiful.")                 \
          range(64 * K, max_intx)                                           \
                                                                            \
  product(bool, LeanGreenTeaMark, true,                                     \
          "Use transient 8 KiB page-FIFO Green Tea marking during Full GC " \
          "Phase 1 when active heap >= 16 MiB (disclaimed after Phase 1).")

#endif // SHARE_GC_LEAN_LEAN_GLOBALS_HPP
