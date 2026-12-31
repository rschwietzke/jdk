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

#include "gc/region/regionArguments.hpp"
#include "gc/region/regionHeap.hpp"
#include "gc/shared/cardTable.hpp"
#include "gc/shared/fullGCForwarding.hpp"
#include "gc/shared/gc_globals.hpp"
#include "gc/shared/workerPolicy.hpp"
#include "logging/log.hpp"
#include "runtime/arguments.hpp"
#include "runtime/globals_extension.hpp"
#include "runtime/java.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"
#include "utilities/powerOfTwo.hpp"

static size_t compute_region_heap_alignment() {
  size_t alignment = CardTable::ct_max_alignment_constraint();
  size_t min_granule = MAX2<size_t>(RegionGranuleSize, (size_t)os::vm_page_size());
  alignment = lcm(alignment, round_up_power_of_2(min_granule));
  alignment = lcm(alignment, round_up_power_of_2(MAX2<size_t>(RegionMediumSize, min_granule)));

  if (UseLargePages) {
    alignment = lcm(os::large_page_size(), alignment);
  }
  return alignment;
}

void RegionArguments::initialize_alignments() {
  CardTable::initialize_card_size();

  // Validate and normalize configurable region sizes before alignment computation.
  size_t page_sz = os::vm_page_size();
  size_t granule = RegionGranuleSize;
  if (!is_power_of_2(granule) || granule < page_sz) {
    granule = round_up_power_of_2(MAX2(granule, page_sz));
    FLAG_SET_ERGO(RegionGranuleSize, granule);
  }

  size_t small_sz = RegionSmallSize;
  if (!is_power_of_2(small_sz) || small_sz < granule) {
    small_sz = round_up_power_of_2(MAX2(small_sz, granule));
    FLAG_SET_ERGO(RegionSmallSize, small_sz);
  }

  size_t med_sz = RegionMediumSize;
  if (!is_power_of_2(med_sz) || med_sz < small_sz) {
    med_sz = round_up_power_of_2(MAX2(med_sz, small_sz));
    FLAG_SET_ERGO(RegionMediumSize, med_sz);
  }

  SpaceAlignment = granule;
  HeapAlignment = compute_region_heap_alignment();
}

void RegionArguments::set_heap_size() {
  // RegionGC is designed to run cleanly without -Xmx or -Xms:
  // - Virtual address space reservation costs 0 RSS (all tables are demand-paged).
  // - When neither -Xmx nor RAMPercentage flags are given, reserve up to 75% of
  //   physical/container memory (keeping CompressedOops intact on large hosts)
  //   instead of HotSpot's legacy 25% cap.
  // - When -Xms is not given, keep MinHeapSize and InitialHeapSize minimal so
  //   RegionGC commits strictly on demand and can shrink all the way back down.
  const bool user_set_ram_pct = !FLAG_IS_DEFAULT(MaxRAMPercentage) ||
                                !FLAG_IS_DEFAULT(MinRAMPercentage) ||
                                !FLAG_IS_DEFAULT(InitialRAMPercentage);
  const bool user_set_min  = !FLAG_IS_DEFAULT(MinHeapSize);
  const bool user_set_init = !FLAG_IS_DEFAULT(InitialHeapSize);

  const physical_memory_size_type phys_mem = os::physical_memory();

  if (FLAG_IS_DEFAULT(MaxHeapSize) && !user_set_ram_pct) {
    uint64_t target_max = (uint64_t)(((double)phys_mem * 75.0) / 100.0);
    size_t reasonable_max = (size_t)MIN2(target_max, (uint64_t)SIZE_MAX);
    reasonable_max = MAX2(reasonable_max, MaxHeapSize);

    if (!FLAG_IS_DEFAULT(ErgoHeapSizeLimit) && ErgoHeapSizeLimit != 0) {
      reasonable_max = MIN2(reasonable_max, ErgoHeapSizeLimit);
    }

    reasonable_max = limit_heap_by_allocatable_memory(reasonable_max);

    if (user_set_init) {
      reasonable_max = MAX2(reasonable_max, InitialHeapSize);
    } else if (user_set_min) {
      reasonable_max = MAX2(reasonable_max, MinHeapSize);
    }

#ifdef _LP64
    if (UseCompressedOops) {
      uintptr_t max_coop_heap = Arguments::max_heap_for_compressed_oops();
      if (HeapBaseMinAddress + MaxHeapSize < max_coop_heap) {
        max_coop_heap -= HeapBaseMinAddress;
      }
      if (reasonable_max > max_coop_heap) {
        reasonable_max = max_coop_heap;
      }
    }
#endif

    FLAG_SET_ERGO(MaxHeapSize, reasonable_max);
    log_debug(gc, heap)("RegionGC ergonomic MaxHeapSize=%zuM (75%% of %zuM physical/container RAM)",
                        MaxHeapSize / M, (size_t)(phys_mem / M));
  } else {
    // User explicitly configured -Xmx or *RAMPercentage: honor standard HotSpot logic.
    GCArguments::set_heap_size();
  }

  // If -Xms / MinHeapSize / InitialHeapSize were not explicitly specified, keep
  // them minimal (aligned up later to HeapAlignment) so idle memory can shrink fully.
  size_t min_floor = MIN2<size_t>(2 * M, MaxHeapSize);
  if (!user_set_min && !user_set_init) {
    FLAG_SET_ERGO(MinHeapSize, min_floor);
    FLAG_SET_ERGO(InitialHeapSize, min_floor);
  } else if (!user_set_min) {
    FLAG_SET_ERGO(MinHeapSize, MIN2(min_floor, InitialHeapSize));
  } else if (!user_set_init) {
    FLAG_SET_ERGO(InitialHeapSize, MIN2(MAX2(min_floor, MinHeapSize), MaxHeapSize));
  }
}

void RegionArguments::initialize() {
  GCArguments::initialize();
  assert(UseRegionGC, "Sanity");

  if (FLAG_IS_DEFAULT(ParallelGCThreads)) {
    FLAG_SET_DEFAULT(ParallelGCThreads, WorkerPolicy::parallel_worker_threads());
  }
  if (ParallelGCThreads == 0) {
    FLAG_SET_ERGO(ParallelGCThreads, 1);
  }

  // Ergonomic object size class boundaries (12.5% max internal fragmentation).
  if (RegionSmallObjectLimit == 0) {
    size_t limit = MAX2<size_t>(RegionSmallSize / 8, 4 * K);
    FLAG_SET_ERGO(RegionSmallObjectLimit, align_down(limit, MinObjAlignmentInBytes));
  } else if (RegionSmallObjectLimit > RegionSmallSize / 2) {
    FLAG_SET_ERGO(RegionSmallObjectLimit, align_down(RegionSmallSize / 2, MinObjAlignmentInBytes));
  }

  if (RegionMediumObjectLimit == 0) {
    size_t limit = MAX2<size_t>(RegionMediumSize / 8, RegionSmallObjectLimit);
    FLAG_SET_ERGO(RegionMediumObjectLimit, align_down(limit, MinObjAlignmentInBytes));
  } else if (RegionMediumObjectLimit < RegionSmallObjectLimit) {
    FLAG_SET_ERGO(RegionMediumObjectLimit, RegionSmallObjectLimit);
  } else if (RegionMediumObjectLimit > RegionMediumSize / 2) {
    FLAG_SET_ERGO(RegionMediumObjectLimit, align_down(RegionMediumSize / 2, MinObjAlignmentInBytes));
  }

  // Honor SoftMaxHeapSize default as MaxHeapSize when unspecified.
  if (FLAG_IS_DEFAULT(SoftMaxHeapSize)) {
    FLAG_SET_ERGO(SoftMaxHeapSize, MaxHeapSize);
  }

  // Ergonomic generational sizing: scale Young/Old trigger floor up to 16MB on
  // typical heaps (>=128MB) while staying tight on small heaps.
  if (RegionGCGenerational) {
    size_t ergo_floor = clamp<size_t>(MaxHeapSize / 8, 4 * M, 16 * M);
    ergo_floor = align_up(ergo_floor, RegionGranuleSize);
    if (FLAG_IS_DEFAULT(RegionGCYoungSizeMin)) {
      FLAG_SET_ERGO(RegionGCYoungSizeMin, ergo_floor);
    }
    if (FLAG_IS_DEFAULT(RegionGCMinTriggerBytes)) {
      FLAG_SET_ERGO(RegionGCMinTriggerBytes, ergo_floor);
    }
    if (FLAG_IS_DEFAULT(RegionGCHeadroomPercent)) {
      FLAG_SET_ERGO(RegionGCHeadroomPercent, 50);
    }
    if (!FLAG_IS_DEFAULT(MaxTenuringThreshold) && FLAG_IS_DEFAULT(RegionGCTenuringThreshold)) {
      uint tt = (uint)clamp<uintx>(MaxTenuringThreshold, 1, 15);
      FLAG_SET_ERGO(RegionGCTenuringThreshold, tt);
    }
  }

  // RegionGC does not support StringDedup yet.
  if (UseStringDeduplication) {
    vm_exit_during_initialization("RegionGC does not support -XX:+UseStringDeduplication");
  }

  FullGCForwarding::initialize_flags(MaxHeapSize);
}

size_t RegionArguments::conservative_max_heap_alignment() {
  return compute_region_heap_alignment();
}

CollectedHeap* RegionArguments::create_heap() {
  return new RegionHeap();
}
