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

#include "gc/lowmem/lowmemHeap.hpp"
#include "gc/lowmem/lowmemVMOperations.hpp"
#include "gc/shared/gcCause.hpp"
#include "gc/shared/gcId.hpp"
#include "runtime/interfaceSupport.inline.hpp"
#include "runtime/mutexLocker.hpp"
#include "interpreter/oopMapCache.hpp"
#include "runtime/vmThread.hpp"

void VM_LowmemCollectForAllocation::doit() {
  LowmemHeap* heap = LowmemHeap::heap();
  GCCauseSetter gccs(heap, _gc_cause);
  _result = heap->satisfy_failed_allocation(_word_size, _tlab);
  assert(heap->is_in_or_null(_result), "result not in heap");
}

void VM_LowmemGCCollect::doit() {
  LowmemHeap* heap = LowmemHeap::heap();
  GCCauseSetter gccs(heap, _gc_cause);
  if (_gc_cause == GCCause::_wb_young_gc) {
    if (!heap->collect_minor_at_safepoint()) {
      heap->collect_full_at_safepoint(false /* clear_soft */, false /* force_compact */, 0);
    }
  } else {
    bool force_compact = (_gc_cause == GCCause::_java_lang_system_gc ||
                          _gc_cause == GCCause::_wb_full_gc ||
                          _gc_cause == GCCause::_dcmd_gc_run);
    heap->collect_full_at_safepoint(heap->should_clear_all_soft_refs(), force_compact, 0);
  }
}

bool VM_LowmemIdleCollect::doit_prologue() {
  Heap_lock->lock();
  return true;
}

void VM_LowmemIdleCollect::doit() {
  LowmemHeap* heap = LowmemHeap::heap();
  if (VM_Exit::vm_exited() || heap->total_collections() != _gc_count_before) {
    return;
  }
  GCCauseSetter gccs(heap, GCCause::_lowmem_idle_collection);
  heap->do_idle_full_collection();
  _executed = true;
}

void VM_LowmemIdleCollect::doit_epilogue() {
  Heap_lock->unlock();
  if (_executed) {
    OopMapCache::try_trigger_cleanup();
  }
}
