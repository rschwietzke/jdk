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

#include "gc/lean/leanHeap.hpp"
#include "gc/lean/leanMemoryPool.hpp"

LeanMemoryPool::LeanMemoryPool(LeanHeap* heap, const char* name, bool is_nursery) :
  CollectedMemoryPool(name,
                      is_nursery ? heap->nursery_capacity() : heap->old_capacity(),
                      is_nursery ? heap->nursery_max_capacity() : heap->old_max_capacity(),
                      !is_nursery),
  _heap(heap),
  _is_nursery(is_nursery) {}

size_t LeanMemoryPool::committed_in_bytes() {
  return _is_nursery ? _heap->nursery_capacity() : _heap->old_capacity();
}

size_t LeanMemoryPool::used_in_bytes() {
  return _is_nursery ? _heap->nursery_used() : _heap->old_used();
}

size_t LeanMemoryPool::max_size() const {
  return _is_nursery ? _heap->nursery_max_capacity() : _heap->old_max_capacity();
}

MemoryUsage LeanMemoryPool::get_memory_usage() {
  size_t initial_sz = initial_size();
  size_t max_sz     = max_size();
  size_t used       = used_in_bytes();
  size_t committed  = committed_in_bytes();
  return MemoryUsage(initial_sz, used, committed, max_sz);
}
