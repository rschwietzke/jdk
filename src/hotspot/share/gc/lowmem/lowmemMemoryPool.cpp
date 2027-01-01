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
#include "gc/lowmem/lowmemMemoryPool.hpp"

LowmemMemoryPool::LowmemMemoryPool(LowmemHeap* heap, const char* name, bool is_young) :
    CollectedMemoryPool(name,
                        is_young ? 0 : InitialHeapSize,
                        heap->max_capacity(),
                        false /* support_usage_threshold */),
    _heap(heap),
    _is_young(is_young) {}

size_t LowmemMemoryPool::used_in_bytes() {
  return _is_young ? _heap->young_used_bytes() : _heap->old_used_bytes();
}

size_t LowmemMemoryPool::max_size() const {
  return _heap->max_capacity();
}

MemoryUsage LowmemMemoryPool::get_memory_usage() {
  size_t max_sz = max_size();
  size_t init_sz = initial_size();
  size_t used_sz = used_in_bytes();
  size_t committed_sz;
  if (_is_young) {
    committed_sz = MAX2(used_sz, _heap->young_capacity_bytes());
  } else {
    size_t total_cap = _heap->capacity();
    size_t y_cap = _heap->young_capacity_bytes();
    committed_sz = (total_cap > y_cap) ? (total_cap - y_cap) : used_sz;
    committed_sz = MAX2(committed_sz, used_sz);
  }
  committed_sz = MIN2(committed_sz, max_sz);
  used_sz = MIN2(used_sz, committed_sz);
  return MemoryUsage(init_sz, used_sz, committed_sz, max_sz);
}
