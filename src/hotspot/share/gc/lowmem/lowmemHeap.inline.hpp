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

#ifndef SHARE_GC_LOWMEM_LOWMEMHEAP_INLINE_HPP
#define SHARE_GC_LOWMEM_LOWMEMHEAP_INLINE_HPP

#include "gc/lowmem/lowmemHeap.hpp"

inline bool LowmemHeap::is_in_young(const void* p) const {
  if (!is_in_reserved(p)) {
    return false;
  }
  uint32_t idx = _region_manager.addr_to_granule(p);
  if (!_region_manager.is_granule_committed(idx)) {
    return false;
  }
  const LowmemRegionDesc* head = _region_manager.head_region_for(p);
  return head->is_allocated() && head->is_young();
}

inline bool LowmemHeap::is_in_young_cset(const void* p) const {
  if (!is_in_reserved(p)) {
    return false;
  }
  return _region_manager.fast_attr_for(p) == LowmemAttrInCSet;
}

inline bool LowmemHeap::is_in_young_large(const void* p) const {
  if (!is_in_reserved(p)) {
    return false;
  }
  return _region_manager.fast_attr_for(p) == LowmemAttrYoungLarge;
}

#endif // SHARE_GC_LOWMEM_LOWMEMHEAP_INLINE_HPP
