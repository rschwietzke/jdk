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

#ifndef SHARE_GC_REGION_REGIONMARKBITMAP_HPP
#define SHARE_GC_REGION_REGIONMARKBITMAP_HPP

#include "gc/shared/markBitMap.inline.hpp"
#include "memory/memRegion.hpp"
#include "memory/virtualspace.hpp"

// On-demand mark bitmap for RegionGC.
// Commits pages strictly up to the committed heap high-water mark,
// uncommits trailing pages when the heap shrinks, and immediately
// disclaims the entire committed bitmap via MADV_DONTNEED after every GC
// cycle so mark bitmap RSS drops to 0 between collections.
class RegionMarkBitMap {
  ReservedSpace _rs;
  MarkBitMap    _bitmap;
  size_t        _page_size;
  size_t        _committed_bytes;
  bool          _dirty;

  size_t bytes_for_heap_bytes(size_t heap_bytes) const;

public:
  RegionMarkBitMap() : _rs(), _bitmap(), _page_size(0), _committed_bytes(0), _dirty(false) {}

  void initialize(MemRegion whole_heap);

  // Sync committed bitmap range with heap high-water mark.
  void resize_committed(size_t heap_committed_bytes);

  // Prepare bitmap for a new marking cycle (guaranteed zeroed).
  void prepare_for_mark(size_t heap_committed_bytes);

  // Disclaim bitmap physical pages immediately after GC finishes.
  void disclaim_after_gc();

  MarkBitMap* bitmap() { return &_bitmap; }
  const MarkBitMap* bitmap() const { return &_bitmap; }

  bool par_mark(oop obj)   { return _bitmap.par_mark(obj); }
  bool is_marked(oop obj) const { return _bitmap.is_marked(obj); }
  bool is_marked(HeapWord* addr) const { return _bitmap.is_marked(addr); }
  HeapWord* get_next_marked_addr(const HeapWord* addr, HeapWord* limit) const {
    return _bitmap.get_next_marked_addr(addr, limit);
  }

  size_t committed_bytes() const { return _committed_bytes; }
};

#endif // SHARE_GC_REGION_REGIONMARKBITMAP_HPP
