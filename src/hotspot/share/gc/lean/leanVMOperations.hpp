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

#ifndef SHARE_GC_LEAN_LEANVMOPERATIONS_HPP
#define SHARE_GC_LEAN_LEANVMOPERATIONS_HPP

#include "gc/lean/leanHeap.hpp"
#include "gc/shared/gcVMOperations.hpp"

class VM_LeanCollectForAllocation : public VM_CollectForAllocation {
private:
  bool _tlab;
public:
  VM_LeanCollectForAllocation(size_t word_size,
                              bool tlab,
                              uint gc_count_before)
    : VM_CollectForAllocation(word_size, gc_count_before, GCCause::_allocation_failure),
      _tlab(tlab) {
    assert(word_size != 0, "An allocation should always be requested.");
  }
  VMOp_Type type() const override { return VMOp_LeanCollectForAllocation; }
  void doit() override;
};

class VM_LeanGCCollect : public VM_GC_Collect_Operation {
public:
  VM_LeanGCCollect(bool full,
                   uint gc_count_before,
                   uint full_gc_count_before,
                   GCCause::Cause gc_cause)
    : VM_GC_Collect_Operation(gc_count_before, gc_cause, full_gc_count_before, full) {}

  VMOp_Type type() const override { return VMOp_LeanGCCollect; }
  void doit() override;
};

// Idle full-collection VM operation safe to submit from a ConcurrentGCThread
// (skips cleanly at safepoint if GCLocker is active or another GC already ran).
class VM_LeanIdleCollect : public VM_Heap_Sync_Operation {
private:
  uint _gc_count_before;
  bool _executed;
public:
  explicit VM_LeanIdleCollect(uint gc_count_before)
    : _gc_count_before(gc_count_before), _executed(false) {}

  VMOp_Type type() const override { return VMOp_LeanGCCollect; }
  bool doit_prologue() override;
  void doit() override;
  void doit_epilogue() override;
  bool executed() const { return _executed; }
};

#endif // SHARE_GC_LEAN_LEANVMOPERATIONS_HPP
