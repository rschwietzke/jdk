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

#include "gc/region/regionHeap.hpp"
#include "gc/region/regionVMOperations.hpp"

void VM_RegionCollectForAllocation::doit() {
  RegionHeap* heap = RegionHeap::heap();
  GCCauseSetter gccs(heap, _gc_cause);
  _result = heap->satisfy_failed_allocation(_word_size, _is_tlab);
  assert(_result == nullptr || heap->is_in(_result), "Result must be null or in heap");
}

void VM_RegionGCCollect::doit() {
  RegionHeap* heap = RegionHeap::heap();
  GCCauseSetter gccs(heap, _gc_cause);
  if (_gc_cause == GCCause::_wb_young_gc && RegionGCGenerational) {
    heap->collect_minor_at_safepoint();
    return;
  }
  bool clear_soft_refs = heap->should_clear_all_soft_refs();
  heap->collect_at_safepoint(clear_soft_refs);
}
