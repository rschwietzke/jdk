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

#include "gc/liny/linyArguments.hpp"
#include "gc/liny/linyHeap.hpp"
#include "gc/shared/cardTable.hpp"
#include "gc/shared/fullGCForwarding.hpp"
#include "gc/shared/gcArguments.hpp"
#include "gc/shared/gc_globals.hpp"
#include "logging/log.hpp"
#include "runtime/arguments.hpp"
#include "runtime/globals.hpp"
#include "runtime/globals_extension.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"
#include "utilities/powerOfTwo.hpp"

static size_t compute_liny_heap_alignment() {
  size_t alignment = MAX2((size_t)CardTable::ct_max_alignment_constraint(), LinyRegionSize);
  if (UseLargePages) {
    alignment = lcm(os::large_page_size(), alignment);
  }
  return alignment;
}

void LinyArguments::initialize_alignments() {
  CardTable::initialize_card_size();

  if (!is_power_of_2(LinyRegionSize)) {
    size_t rounded = round_up_power_of_2(LinyRegionSize);
    rounded = clamp(rounded, (size_t)(64 * K), (size_t)(1 * M));
    log_warning(gc, ergo)("LinyRegionSize (%zu) is not a power of 2; adjusting to %zu",
                          LinyRegionSize, rounded);
    FLAG_SET_ERGO(LinyRegionSize, rounded);
  }

  SpaceAlignment = LinyRegionSize;
  HeapAlignment  = compute_liny_heap_alignment();
}

void LinyArguments::set_heap_size() {
  // Native-app sizing: when -Xmx is omitted, reserve up to the zero-based
  // compressed-oops ceiling (~30 GiB on x86_64), clamped to physical/cgroup
  // RAM (and optional LinyMaxHeapSize) while starting with only ~2 MiB committed.
  const physical_memory_size_type avail_mem = os::physical_memory();
  const size_t align = conservative_max_heap_alignment();

  if (FLAG_IS_DEFAULT(MaxHeapSize)) {
    uint64_t ceiling_u64 = (uint64_t)avail_mem;
    if (LinyMaxHeapSize > 0) {
      ceiling_u64 = MIN2(ceiling_u64, (uint64_t)LinyMaxHeapSize);
    }

#ifdef _LP64
    if (UseCompressedOops) {
      uintptr_t max_coop_heap = Arguments::max_heap_for_compressed_oops();
      if (max_coop_heap > HeapBaseMinAddress) {
        max_coop_heap -= HeapBaseMinAddress;
      }
      ceiling_u64 = MIN2(ceiling_u64, (uint64_t)max_coop_heap);
    }
#endif

    size_t ceiling = limit_heap_by_allocatable_memory((size_t)ceiling_u64);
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
    log_debug(gc, heap)("LinyGC ergonomic virtual ceiling (MaxHeapSize): %zuM", ceiling / M);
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

void LinyArguments::initialize() {
  GCArguments::initialize();
  assert(UseLinyGC, "Sanity");

  // LinyGC supports full STW class unloading during Major/Full GC; disable
  // concurrent-mark class unloading flag since LinyGC has no concurrent mark.
  FLAG_SET_ERGO(ClassUnloadingWithConcurrentMark, false);

  // Tighter Metaspace free ratios (adopted from LeanGC) so unloaded classes
  // return Metaspace chunks promptly without bloating RSS.
  if (FLAG_IS_DEFAULT(MinMetaspaceFreeRatio)) {
    FLAG_SET_ERGO(MinMetaspaceFreeRatio, MIN2(10u, (uint)MaxMetaspaceFreeRatio));
  }
  if (FLAG_IS_DEFAULT(MaxMetaspaceFreeRatio)) {
    FLAG_SET_ERGO(MaxMetaspaceFreeRatio, MAX2(20u, (uint)MinMetaspaceFreeRatio));
  }

  if (FLAG_IS_DEFAULT(MaxTenuringThreshold)) {
    FLAG_SET_ERGO(MaxTenuringThreshold, LinyMaxTenuringThreshold);
  }

  // Standard HotSpot -XX:GCTimeRatio dial: target GC CPU = 100 / (1 + GCTimeRatio).
  // Default 19 -> 5.0% GC CPU. Lower values (e.g. 9 -> 10%, 4 -> 20%, 1 -> 50%)
  // trade more GC CPU for tighter memory while preserving small warm cushions.
  if (FLAG_IS_DEFAULT(GCTimeRatio)) {
    FLAG_SET_DEFAULT(GCTimeRatio, 19);
  } else if (GCTimeRatio < 19) {
    if (FLAG_IS_DEFAULT(LinyHeapHeadroomPercent)) {
      uint scaled_headroom = 30 + (70 * GCTimeRatio) / 19;
      FLAG_SET_ERGO(LinyHeapHeadroomPercent, scaled_headroom);
    }
    if (GCTimeRatio <= 4) {
      if (FLAG_IS_DEFAULT(LinyEdenCushionRegions)) {
        FLAG_SET_ERGO(LinyEdenCushionRegions, 4);
      }
      if (FLAG_IS_DEFAULT(LinyHumongousCushionRegions)) {
        FLAG_SET_ERGO(LinyHumongousCushionRegions, GCTimeRatio <= 1 ? 8 : 16);
      }
      if (FLAG_IS_DEFAULT(LinyMixedLiveThresholdPercent)) {
        FLAG_SET_ERGO(LinyMixedLiveThresholdPercent, GCTimeRatio <= 1 ? 85 : 80);
      }
    }
  }

  FullGCForwarding::initialize_flags(MaxHeapSize);
}

size_t LinyArguments::conservative_max_heap_alignment() {
  return compute_liny_heap_alignment();
}

CollectedHeap* LinyArguments::create_heap() {
  return new LinyHeap();
}
