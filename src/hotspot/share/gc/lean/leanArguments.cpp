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

#include "gc/lean/leanArguments.hpp"
#include "gc/lean/leanHeap.hpp"
#include "gc/shared/cardTable.hpp"
#include "gc/shared/fullGCForwarding.hpp"
#include "gc/shared/gc_globals.hpp"
#include "logging/log.hpp"
#include "runtime/arguments.hpp"
#include "runtime/globals_extension.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"

static size_t compute_lean_heap_alignment() {
  size_t alignment = CardTable::ct_max_alignment_constraint();
  if (UseLargePages) {
    alignment = lcm(os::large_page_size(), alignment);
  }
  return alignment;
}

size_t LeanArguments::conservative_max_heap_alignment() {
  return MAX2((size_t)(64 * K), compute_lean_heap_alignment());
}

void LeanArguments::initialize_alignments() {
  CardTable::initialize_card_size();
  SpaceAlignment = MAX2(os::vm_page_size(), (size_t)(64 * K));
  HeapAlignment = compute_lean_heap_alignment();
}

void LeanArguments::set_heap_size() {
  // Option A: never impose the default 25% MaxRAMPercentage cap and never
  // force a large InitialHeapSize. Reserve up to the compressed-oops virtual
  // limit (~30 GiB zero-based on x86_64) while committing only ~1.5 MiB.
  const size_t align = conservative_max_heap_alignment();

  if (FLAG_IS_DEFAULT(MaxHeapSize)) {
    size_t max_virtual = 0;
#ifdef _LP64
    if (UseCompressedOops) {
      uintptr_t max_coop_heap = Arguments::max_heap_for_compressed_oops();
      if (HeapBaseMinAddress < max_coop_heap) {
        max_coop_heap -= HeapBaseMinAddress;
      }
      max_virtual = (size_t)max_coop_heap;
    } else
#endif
    {
      max_virtual = (size_t)os::physical_memory();
    }

    max_virtual = limit_heap_by_allocatable_memory(max_virtual);
    max_virtual = align_down(max_virtual, align);

    size_t floor_max = MAX3(align_up((size_t)(4 * M), align), InitialHeapSize, MinHeapSize);
    max_virtual = MAX2(max_virtual, floor_max);

    FLAG_SET_ERGO(MaxHeapSize, max_virtual);
    log_trace(gc, heap)("LeanGC ergonomic MaxHeapSize: %zu", MaxHeapSize);
  }

  if (InitialHeapSize == 0) {
    size_t init_sz = MIN2(MaxHeapSize, align_up((size_t)(2 * M), align));
    if (MinHeapSize > 0) {
      init_sz = MAX2(init_sz, MinHeapSize);
    }
    FLAG_SET_ERGO(InitialHeapSize, MIN2(init_sz, MaxHeapSize));
  }

  if (MinHeapSize == 0) {
    FLAG_SET_ERGO(MinHeapSize, MIN2(InitialHeapSize, align_up((size_t)(2 * M), align)));
  }
}

void LeanArguments::initialize() {
  GCArguments::initialize();
  if (FLAG_IS_DEFAULT(GCTimeRatio)) {
    FLAG_SET_ERGO(GCTimeRatio, 9u);
  }
  if (FLAG_IS_DEFAULT(LeanNurseryMaxSize)) {
    uint cpus = os::active_processor_count();
    size_t scaled = (cpus >= 4) ? (10 * M) : ((cpus >= 2) ? (6 * M) : (4 * M));
    FLAG_SET_ERGO(LeanNurseryMaxSize, scaled);
  }
  if (FLAG_IS_DEFAULT(MinMetaspaceFreeRatio)) {
    FLAG_SET_ERGO(MinMetaspaceFreeRatio, MIN2(10u, (uint)MaxMetaspaceFreeRatio));
  }
  if (FLAG_IS_DEFAULT(MaxMetaspaceFreeRatio)) {
    FLAG_SET_ERGO(MaxMetaspaceFreeRatio, MAX2(20u, (uint)MinMetaspaceFreeRatio));
  }
  FullGCForwarding::initialize_flags(MaxHeapSize);
}

CollectedHeap* LeanArguments::create_heap() {
  return new LeanHeap();
}
