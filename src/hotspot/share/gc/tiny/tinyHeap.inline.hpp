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

#ifndef SHARE_GC_TINY_TINYHEAP_INLINE_HPP
#define SHARE_GC_TINY_TINYHEAP_INLINE_HPP

#include "gc/tiny/tinyHeap.hpp"
#include "gc/tiny/tiny_globals.hpp"
#include "oops/instanceKlass.hpp"
#include "oops/oop.inline.hpp"

inline bool TinyHeap::is_in_reserved(const void* addr) const {
  return _reserved.contains(addr);
}

inline uint32_t TinyHeap::region_index_for(const void* addr) const {
  assert(is_in_reserved(addr), "addr " PTR_FORMAT " not in reserved heap", p2i(addr));
  return (uint32_t)(pointer_delta((const char*)addr, (const char*)_reserved.start(), 1) >> _region_shift);
}

inline TinyRegion* TinyHeap::region_for(const void* addr) const {
  return &_regions[region_index_for(addr)];
}

inline TinyRegion* TinyHeap::region_at(uint32_t idx) const {
  assert(idx < _num_regions, "region index out of bounds: %u >= %u", idx, _num_regions);
  return &_regions[idx];
}

inline uint8_t TinyHeap::fast_attr_for(const void* addr) const {
  assert(is_in_reserved(addr), "addr " PTR_FORMAT " not in reserved heap", p2i(addr));
  return _fast_attr_biased[uintptr_t(addr) >> _region_shift];
}

inline bool TinyHeap::is_young_humongous(const TinyRegion* start_r) const {
  assert(start_r->is_starts_humongous(), "precondition");
  if (start_r->age() >= TinyHumongousTenuringThreshold) {
    return false;
  }
  if (start_r->fresh_humongous()) {
    // Freshly allocated (age 0): both primitive and objArray humongous are eligible
    // for zero-copy eager Young GC reclaim without touching object payloads.
    return true;
  }
  return !start_r->is_objarray_humongous();
}

inline bool TinyHeap::is_in_young(const void* p) const {
  if (!is_in_reserved(p)) {
    return false;
  }
  const TinyRegion* r = region_for(p);
  if (r->is_young_small()) {
    return true;
  }
  if (r->is_humongous()) {
    const TinyRegion* start_r = region_at(r->humongous_start());
    return is_young_humongous(start_r);
  }
  return false;
}

inline HeapWord* TinyHeap::allocate_in_to_survivor(size_t word_size) {
  if (_current_survivor_alloc != nullptr) {
    HeapWord* res = _current_survivor_alloc->allocate(word_size);
    if (res != nullptr) {
      return res;
    }
  }
  return allocate_in_to_survivor_slow(word_size);
}

inline bool TinyHeap::is_noscan_klass(Klass* k) {
  if (k->is_typeArray_klass()) {
    return true;
  }
  return k->kind() == Klass::InstanceKlassKind &&
         InstanceKlass::cast(k)->nonstatic_oop_map_count() == 0;
}

inline HeapWord* TinyHeap::allocate_in_old(size_t word_size) {
  if (_current_old_alloc != nullptr) {
    HeapWord* res = _current_old_alloc->allocate(word_size);
    if (res != nullptr) {
      _bot->update_for_block(res, res + word_size);
      return res;
    }
  }
  return allocate_in_old_slow(word_size);
}

inline HeapWord* TinyHeap::allocate_in_old_noscan(size_t word_size) {
  if (_current_old_noscan_alloc != nullptr) {
    HeapWord* res = _current_old_noscan_alloc->allocate(word_size);
    if (res != nullptr) {
      _bot->update_for_block(res, res + word_size);
      return res;
    }
  }
  return allocate_in_old_noscan_slow(word_size);
}

#endif // SHARE_GC_TINY_TINYHEAP_INLINE_HPP
