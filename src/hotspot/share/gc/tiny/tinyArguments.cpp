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

#include "gc/shared/cardTable.hpp"
#include "gc/shared/fullGCForwarding.hpp"
#include "gc/shared/gcArguments.hpp"
#include "gc/shared/gc_globals.hpp"
#include "gc/tiny/tinyArguments.hpp"
#include "gc/tiny/tinyHeap.hpp"
#include "logging/log.hpp"
#include "runtime/arguments.hpp"
#include "runtime/globals.hpp"
#include "runtime/globals_extension.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"
#include "utilities/powerOfTwo.hpp"

static size_t compute_tiny_heap_alignment() {
  size_t alignment = MAX2((size_t)CardTable::ct_max_alignment_constraint(), TinyRegionSize);
  if (UseLargePages) {
    alignment = lcm(os::large_page_size(), alignment);
  }
  return alignment;
}

void TinyArguments::initialize_alignments() {
  CardTable::initialize_card_size();

  if (!is_power_of_2(TinyRegionSize)) {
    size_t rounded = round_up_power_of_2(TinyRegionSize);
    rounded = clamp(rounded, (size_t)(64 * K), (size_t)(1 * M));
    log_warning(gc, ergo)("TinyRegionSize (%zu) is not a power of 2; adjusting to %zu",
                          TinyRegionSize, rounded);
    FLAG_SET_ERGO(TinyRegionSize, rounded);
  }

  SpaceAlignment = TinyRegionSize;
  HeapAlignment  = compute_tiny_heap_alignment();
}

void TinyArguments::set_heap_size() {
  // Native-app sizing: when the user does not pass -Xmx or -Xms, reserve a
  // generous virtual ceiling (default 4 GB, clamped to physical/cgroup RAM and
  // compressed-oop limits) without forcing a large initial heap floor.
  const physical_memory_size_type avail_mem = os::physical_memory();
  const size_t align = conservative_max_heap_alignment();

  if (FLAG_IS_DEFAULT(MaxHeapSize)) {
    size_t ceiling = (size_t)MIN2((uint64_t)avail_mem, (uint64_t)TinyMaxHeapSize);
    ceiling = limit_heap_by_allocatable_memory(ceiling);

#ifdef _LP64
    if (UseCompressedOops) {
      uintptr_t max_coop_heap = Arguments::max_heap_for_compressed_oops();
      if (max_coop_heap > HeapBaseMinAddress) {
        max_coop_heap -= HeapBaseMinAddress;
      }
      if (ceiling > max_coop_heap) {
        ceiling = max_coop_heap;
      }
    }
#endif

    ceiling = align_down(ceiling, align);
    if (ceiling < align * 2) {
      ceiling = align * 2;
    }

    if (!FLAG_IS_DEFAULT(InitialHeapSize)) {
      ceiling = MAX2(ceiling, align_up(InitialHeapSize, align));
    } else if (!FLAG_IS_DEFAULT(MinHeapSize)) {
      ceiling = MAX2(ceiling, align_up(MinHeapSize, align));
    }

    FLAG_SET_ERGO(MaxHeapSize, ceiling);
    log_debug(gc, heap)("TinyGC ergonomic virtual ceiling (MaxHeapSize): %zuM", ceiling / M);
  }

  if (InitialHeapSize == 0) {
    size_t init_bytes = MIN2(MaxHeapSize, MAX2(align, (size_t)(2 * M)));
    init_bytes = MAX2(init_bytes, MinHeapSize);
    init_bytes = MIN2(init_bytes, MaxHeapSize);
    FLAG_SET_ERGO(InitialHeapSize, init_bytes);
  }

  if (MinHeapSize == 0) {
    FLAG_SET_ERGO(MinHeapSize, MIN2(InitialHeapSize, align));
  }
}

void TinyArguments::initialize() {
  GCArguments::initialize();
  assert(UseTinyGC, "Sanity");

  // Disable class unloading (all CLDs stay strong; CodeCache still flushes
  // not-entrant and cold nmethods during Old/Full GC).
  if (!FLAG_IS_DEFAULT(ClassUnloading) && ClassUnloading) {
    log_warning(gc, ergo)("TinyGC does not support class unloading; disabling ClassUnloading");
  }
  FLAG_SET_ERGO(ClassUnloading, false);
  FLAG_SET_ERGO(ClassUnloadingWithConcurrentMark, false);

  if (FLAG_IS_DEFAULT(MaxTenuringThreshold)) {
    FLAG_SET_ERGO(MaxTenuringThreshold, TinyMaxTenuringThreshold);
  }

  // Standard HotSpot -XX:GCTimeRatio dial: target GC CPU = 100 / (1 + GCTimeRatio).
  // Default 19 -> 5.0% GC CPU. Lower values (e.g. 9 -> 10%, 4 -> 20%, 1 -> 50%)
  // trade more GC CPU for tighter memory while preserving small warm cushions.
  if (FLAG_IS_DEFAULT(GCTimeRatio)) {
    FLAG_SET_DEFAULT(GCTimeRatio, 19);
  } else if (GCTimeRatio < 19) {
    if (FLAG_IS_DEFAULT(TinyHeapHeadroomPercent)) {
      uint scaled_headroom = 30 + (70 * GCTimeRatio) / 19;
      FLAG_SET_ERGO(TinyHeapHeadroomPercent, scaled_headroom);
    }
    if (GCTimeRatio <= 4) {
      if (FLAG_IS_DEFAULT(TinyEdenCushionRegions)) {
        FLAG_SET_ERGO(TinyEdenCushionRegions, 4);
      }
      if (FLAG_IS_DEFAULT(TinyHumongousCushionRegions)) {
        FLAG_SET_ERGO(TinyHumongousCushionRegions, GCTimeRatio <= 1 ? 8 : 16);
      }
      if (FLAG_IS_DEFAULT(TinyMixedLiveThresholdPercent)) {
        FLAG_SET_ERGO(TinyMixedLiveThresholdPercent, GCTimeRatio <= 1 ? 85 : 80);
      }
    }
  }

  FullGCForwarding::initialize_flags(MaxHeapSize);
}

size_t TinyArguments::conservative_max_heap_alignment() {
  return compute_tiny_heap_alignment();
}

CollectedHeap* TinyArguments::create_heap() {
  return new TinyHeap();
}
