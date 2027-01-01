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

#ifndef SHARE_GC_LOWMEM_LOWMEMMARKBITMAP_HPP
#define SHARE_GC_LOWMEM_LOWMEMMARKBITMAP_HPP

#include "gc/shared/markBitMap.inline.hpp"
#include "memory/memRegion.hpp"
#include "memory/reservedSpace.hpp"
#include "oops/oop.hpp"

// Two-ended on-demand MarkBitMap for LowmemGC Full GCs:
// - Commits low and high ends independently (0 bytes for uncommitted middle gap).
// - Disclaims via MADV_DONTNEED after Full GC (0 bytes steady-state RSS).
// - On Linux, relies on MADV_DONTNEED zero-fill guarantee to skip memset.
class LowmemMarkBitMap {
private:
  ReservedSpace _rs;
  MarkBitMap    _bitmap;
  size_t        _page_size;
  size_t        _low_committed_bytes;
  size_t        _high_committed_bytes; // committed bytes from end of _rs downward
  bool          _dirty;

  size_t bytes_for_heap_bytes(size_t heap_bytes) const;

public:
  LowmemMarkBitMap() :
      _rs(),
      _bitmap(),
      _page_size(0),
      _low_committed_bytes(0),
      _high_committed_bytes(0),
      _dirty(false) {}

  void initialize(MemRegion whole_heap);

  void prepare_for_mark(size_t low_heap_bytes, size_t high_heap_bytes);
  void shrink_committed(size_t low_heap_bytes, size_t high_heap_bytes);
  void disclaim_after_gc();

  inline bool par_mark(oop obj) {
    return _bitmap.par_mark(obj);
  }

  inline bool is_marked(oop obj) const {
    return _bitmap.is_marked(obj);
  }

  inline HeapWord* get_next_marked_addr(const HeapWord* addr, HeapWord* const limit) const {
    return _bitmap.get_next_marked_addr(addr, limit);
  }

  size_t committed_bytes() const { return _low_committed_bytes + _high_committed_bytes; }
};

#endif // SHARE_GC_LOWMEM_LOWMEMMARKBITMAP_HPP
