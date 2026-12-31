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
