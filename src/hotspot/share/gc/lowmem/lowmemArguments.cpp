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

#include "gc/lowmem/lowmemArguments.hpp"
#include "gc/lowmem/lowmemHeap.hpp"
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

static size_t compute_lowmem_heap_alignment() {
  size_t alignment = CardTable::ct_max_alignment_constraint();
  size_t min_granule = MAX2<size_t>(LowmemGranuleSize, (size_t)os::vm_page_size());
  alignment = lcm(alignment, round_up_power_of_2(min_granule));
  alignment = lcm(alignment, round_up_power_of_2(MAX2<size_t>(LowmemMediumSize, min_granule)));
  return alignment;
}

void LowmemArguments::initialize_alignments() {
  CardTable::initialize_card_size();

  // Disable LargePages if large page size exceeds granule size so 64K commits
  // and 4K MADV_DONTNEED tail disclaims remain exact and crash-free.
  if (UseLargePages && os::large_page_size() > LowmemGranuleSize) {
    warning("LowmemGC: Disabling UseLargePages because large page size (%zuK) "
            "exceeds LowmemGranuleSize (%zuK)",
            os::large_page_size() / K, LowmemGranuleSize / K);
    FLAG_SET_ERGO(UseLargePages, false);
  }

  size_t page_sz = os::vm_page_size();
  size_t granule = LowmemGranuleSize;
  if (!is_power_of_2(granule) || granule < page_sz) {
    granule = round_up_power_of_2(MAX2(granule, page_sz));
    FLAG_SET_ERGO(LowmemGranuleSize, granule);
  }

  size_t small_sz = LowmemSmallSize;
  if (!is_power_of_2(small_sz) || small_sz < granule) {
    small_sz = round_up_power_of_2(MAX2(small_sz, granule));
    FLAG_SET_ERGO(LowmemSmallSize, small_sz);
  }

  size_t med_sz = LowmemMediumSize;
  if (!is_power_of_2(med_sz) || med_sz < small_sz) {
    med_sz = round_up_power_of_2(MAX2(med_sz, small_sz));
    FLAG_SET_ERGO(LowmemMediumSize, med_sz);
  }

  SpaceAlignment = granule;
  HeapAlignment = compute_lowmem_heap_alignment();
}

void LowmemArguments::set_heap_size() {
  // Zero--Xmx / Zero--Xms machine-aware auto-sizing (from RegionGC):
  // - Virtual address reservation costs 0 RSS (all metadata is demand-paged).
  // - Reserve up to 75% of physical/container RAM (keeping CompressedOops intact)
  //   when neither -Xmx nor *RAMPercentage flags are set.
  // - Floor MinHeapSize & InitialHeapSize to 2M when -Xms is unset so idle heaps
  //   can shrink all the way down.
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
    log_debug(gc, heap)("LowmemGC ergonomic MaxHeapSize=%zuM (75%% of %zuM physical/container RAM)",
                        MaxHeapSize / M, (size_t)(phys_mem / M));
  } else {
    GCArguments::set_heap_size();
  }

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

void LowmemArguments::initialize() {
  GCArguments::initialize();
  assert(UseLowmemGC, "Sanity");

  if (FLAG_IS_DEFAULT(ParallelGCThreads)) {
    FLAG_SET_DEFAULT(ParallelGCThreads, WorkerPolicy::parallel_worker_threads());
  }
  if (ParallelGCThreads == 0) {
    FLAG_SET_ERGO(ParallelGCThreads, 1);
  }

  // Ergonomic object size class limits (default 12.5% max internal fragmentation).
  if (LowmemSmallObjectLimit == 0) {
    size_t limit = MAX2<size_t>(LowmemSmallSize / 8, 4 * K);
    FLAG_SET_ERGO(LowmemSmallObjectLimit, align_down(limit, MinObjAlignmentInBytes));
  } else if (LowmemSmallObjectLimit > LowmemSmallSize / 2) {
    FLAG_SET_ERGO(LowmemSmallObjectLimit, align_down(LowmemSmallSize / 2, MinObjAlignmentInBytes));
  }

  if (LowmemMediumObjectLimit == 0) {
    size_t limit = MAX2<size_t>(LowmemMediumSize / 8, LowmemSmallObjectLimit);
    FLAG_SET_ERGO(LowmemMediumObjectLimit, align_down(limit, MinObjAlignmentInBytes));
  } else if (LowmemMediumObjectLimit < LowmemSmallObjectLimit) {
    FLAG_SET_ERGO(LowmemMediumObjectLimit, LowmemSmallObjectLimit);
  } else if (LowmemMediumObjectLimit > LowmemMediumSize / 2) {
    FLAG_SET_ERGO(LowmemMediumObjectLimit, align_down(LowmemMediumSize / 2, MinObjAlignmentInBytes));
  }

  if (FLAG_IS_DEFAULT(SoftMaxHeapSize)) {
    FLAG_SET_ERGO(SoftMaxHeapSize, MaxHeapSize);
  }

  // Wire standard -XX:GCTimeRatio as unified memory-vs-CPU dial (from TinyGC):
  // Default 19 => 5% GC CPU target. Lower values tighten headroom and compaction.
  if (FLAG_IS_DEFAULT(GCTimeRatio)) {
    FLAG_SET_ERGO(GCTimeRatio, 19);
  } else if (GCTimeRatio < 19) {
    if (FLAG_IS_DEFAULT(LowmemHeadroomPercent)) {
      uint tightened = 30 + (uint)((70 * GCTimeRatio) / 19);
      FLAG_SET_ERGO(LowmemHeadroomPercent, tightened);
    }
    if (GCTimeRatio <= 4 && FLAG_IS_DEFAULT(LowmemCompactThresholdPercent)) {
      FLAG_SET_ERGO(LowmemCompactThresholdPercent, GCTimeRatio <= 1 ? 85 : 80);
    }
  }

  // Map standard -XX:MaxTenuringThreshold when explicitly provided.
  if (!FLAG_IS_DEFAULT(MaxTenuringThreshold) && FLAG_IS_DEFAULT(LowmemMaxTenuringThreshold)) {
    uint tt = (uint)clamp<uintx>(MaxTenuringThreshold, 1, 15);
    FLAG_SET_ERGO(LowmemMaxTenuringThreshold, tt);
  } else if (FLAG_IS_DEFAULT(MaxTenuringThreshold)) {
    FLAG_SET_ERGO(MaxTenuringThreshold, LowmemMaxTenuringThreshold);
  }

  // Tighter ergonomic Metaspace free ratios (from LeanGC) to minimize non-heap RSS.
  if (FLAG_IS_DEFAULT(MinMetaspaceFreeRatio)) {
    FLAG_SET_ERGO(MinMetaspaceFreeRatio, 10);
  }
  if (FLAG_IS_DEFAULT(MaxMetaspaceFreeRatio)) {
    FLAG_SET_ERGO(MaxMetaspaceFreeRatio, 20);
  }

  // Scale Young/Soft floor smoothly on small heaps.
  size_t ergo_floor = clamp<size_t>(MaxHeapSize / 16, 2 * M, 8 * M);
  ergo_floor = align_up(ergo_floor, LowmemSmallSize);
  if (FLAG_IS_DEFAULT(LowmemYoungSizeMin)) {
    FLAG_SET_ERGO(LowmemYoungSizeMin, MIN2(ergo_floor, MaxHeapSize / 4));
  }
  if (FLAG_IS_DEFAULT(LowmemMinSoftTargetBytes)) {
    FLAG_SET_ERGO(LowmemMinSoftTargetBytes, MIN2(ergo_floor, MaxHeapSize / 4));
  }

  if (UseStringDeduplication) {
    vm_exit_during_initialization("LowmemGC does not support -XX:+UseStringDeduplication");
  }

  FullGCForwarding::initialize_flags(MaxHeapSize);
}

size_t LowmemArguments::conservative_max_heap_alignment() {
  return compute_lowmem_heap_alignment();
}

CollectedHeap* LowmemArguments::create_heap() {
  return new LowmemHeap();
}
