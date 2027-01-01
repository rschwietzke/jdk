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

#ifndef SHARE_GC_LINY_LINYVMOPERATIONS_HPP
#define SHARE_GC_LINY_LINYVMOPERATIONS_HPP

#include "gc/liny/linyHeap.hpp"
#include "gc/shared/gcVMOperations.hpp"

class VM_LinyCollectForAllocation : public VM_CollectForAllocation {
private:
  bool _tlab;

public:
  VM_LinyCollectForAllocation(size_t word_size,
                              bool tlab,
                              uint gc_count_before)
    : VM_CollectForAllocation(word_size, gc_count_before, GCCause::_allocation_failure),
      _tlab(tlab) {
    assert(word_size != 0, "An allocation should always be requested");
  }

  VMOp_Type type() const override { return VMOp_LinyCollectForAllocation; }
  void doit() override;
};

class VM_LinyGCCollect : public VM_GC_Collect_Operation {
public:
  VM_LinyGCCollect(bool full,
                   uint gc_count_before,
                   uint full_gc_count_before,
                   GCCause::Cause gc_cause)
    : VM_GC_Collect_Operation(gc_count_before, gc_cause, full_gc_count_before, full) {}

  VMOp_Type type() const override { return VMOp_LinyGCCollect; }
  void doit() override;
};

// Idle collection VM operation safe to submit from LinyServiceThread
// (skips cleanly at safepoint if GCLocker is active or another GC already ran).
class VM_LinyIdleCollect : public VM_Heap_Sync_Operation {
private:
  uint _gc_count_before;
  bool _is_idle;
  bool _executed;

public:
  explicit VM_LinyIdleCollect(uint gc_count_before, bool is_idle = true)
    : _gc_count_before(gc_count_before), _is_idle(is_idle), _executed(false) {}

  VMOp_Type type() const override { return VMOp_LinyGCCollect; }
  bool doit_prologue() override;
  void doit() override;
  void doit_epilogue() override;
  bool executed() const { return _executed; }
};

#endif // SHARE_GC_LINY_LINYVMOPERATIONS_HPP
