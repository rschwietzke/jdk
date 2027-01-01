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

#include "gc/liny/linyHeap.inline.hpp"
#include "gc/liny/linyVMOperations.hpp"
#include "gc/shared/gcLocker.hpp"
#include "memory/universe.hpp"
#include "runtime/java.hpp"
#include "runtime/mutexLocker.hpp"

void VM_LinyCollectForAllocation::doit() {
  LinyHeap* heap = LinyHeap::heap();
  GCCauseSetter gccs(heap, _gc_cause);
  _result = heap->satisfy_failed_allocation(_word_size, _tlab);
  assert(_result == nullptr || heap->is_in_reserved(_result), "result not in heap");

  if (_result == nullptr && !_tlab && !is_vm_created()) {
    heap->oom_at_safepoint_during_initialization();
  }
}

void VM_LinyGCCollect::doit() {
  LinyHeap* heap = LinyHeap::heap();
  GCCauseSetter gccs(heap, _gc_cause);
  heap->collect_at_safepoint(_full);
}

bool VM_LinyIdleCollect::doit_prologue() {
  VM_Heap_Sync_Operation::doit_prologue();
  uint cur_count = _is_idle ? Universe::heap()->total_collections()
                            : Universe::heap()->total_full_collections();
  if (CollectedHeap::is_shutting_down() || cur_count != _gc_count_before) {
    Heap_lock->unlock();
    return false;
  }
  return true;
}

void VM_LinyIdleCollect::doit() {
  if (GCLocker::is_active()) {
    return;
  }
  LinyHeap* heap = LinyHeap::heap();
  GCCauseSetter gccs(heap, GCCause::_liny_periodic_collection);
  heap->do_idle_collection(_is_idle);
  _executed = true;
}

void VM_LinyIdleCollect::doit_epilogue() {
  if (Universe::has_reference_pending_list()) {
    Heap_lock->notify_all();
  }
  VM_Heap_Sync_Operation::doit_epilogue();
}
