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

#include "gc/lean/leanVMOperations.hpp"
#include "runtime/java.hpp"

void VM_LeanCollectForAllocation::doit() {
  LeanHeap* heap = LeanHeap::heap();
  GCCauseSetter gccs(heap, _gc_cause);
  _result = heap->satisfy_failed_allocation(_word_size, _tlab);
  assert(_result == nullptr || heap->is_in_reserved(_result), "result not in heap");

  if (_result == nullptr && !_tlab && !is_vm_created()) {
    heap->oom_at_safepoint_during_initialization();
  }
}

void VM_LeanGCCollect::doit() {
  LeanHeap* heap = LeanHeap::heap();
  GCCauseSetter gccs(heap, _gc_cause);
  heap->collect_at_safepoint(_full);
}
