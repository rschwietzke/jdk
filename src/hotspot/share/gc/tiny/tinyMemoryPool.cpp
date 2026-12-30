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

#include "gc/tiny/tinyHeap.hpp"
#include "gc/tiny/tinyMemoryPool.hpp"

TinyMemoryPool::TinyMemoryPool(TinyHeap* heap)
  : CollectedMemoryPool("Tiny Heap",
                        heap->capacity(),
                        heap->max_capacity(),
                        false /* support_usage_threshold */),
    _heap(heap) {}

size_t TinyMemoryPool::committed_in_bytes() {
  return _heap->capacity();
}

size_t TinyMemoryPool::used_in_bytes() {
  return _heap->used();
}

size_t TinyMemoryPool::max_size() const {
  return _heap->max_capacity();
}

MemoryUsage TinyMemoryPool::get_memory_usage() {
  size_t init_sz = initial_size();
  size_t max_sz  = max_size();
  size_t used    = used_in_bytes();
  size_t comm    = committed_in_bytes();
  return MemoryUsage(init_sz, used, comm, max_sz);
}
