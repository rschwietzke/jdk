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

#ifndef SHARE_GC_LINY_LINYMARKBITMAP_HPP
#define SHARE_GC_LINY_LINYMARKBITMAP_HPP

#include "memory/allocation.hpp"
#include "memory/memRegion.hpp"
#include "oops/oop.hpp"
#include "utilities/bitMap.inline.hpp"
#include "utilities/globalDefinitions.hpp"

// Lazy-committed mark bitmap (1 bit per HeapWord = 1/64 of heap).
// Supports both serial mark() and lock-free atomic par_mark() for parallel
// Major GC marking. Released back to OS post-safepoint (0 bytes steady-state RSS).
class LinyMarkBitMap : public CHeapObj<mtGC> {
private:
  MemRegion  _covered;
  size_t     _page_size;
  size_t     _byte_size;
  char*      _base;
  char*      _low_committed_end;
  char*      _high_committed_start;
  BitMapView _bm;

  size_t addr_to_bit(const HeapWord* addr) const {
    return pointer_delta(addr, _covered.start());
  }

  HeapWord* bit_to_addr(size_t bit) const {
    return _covered.start() + bit;
  }

public:
  explicit LinyMarkBitMap(MemRegion covered);

  void initialize();

  // Lazily commit bitmap pages covering [start, low_end) and [high_start, end).
  void ensure_committed(HeapWord* low_end, HeapWord* high_start);

  // Zeroes all committed bitmap pages and returns physical RAM to the OS.
  void clear_and_release();

  bool is_marked(const HeapWord* addr) const {
    return _bm.at(addr_to_bit(addr));
  }

  bool is_marked(oop obj) const {
    return is_marked(cast_from_oop<HeapWord*>(obj));
  }

  // Serial marking (single-threaded Major GC).
  bool mark(oop obj) {
    size_t bit = addr_to_bit(cast_from_oop<HeapWord*>(obj));
    if (_bm.at(bit)) {
      return false;
    }
    _bm.set_bit(bit);
    return true;
  }

  // Lock-free atomic marking (parallel Major GC).
  bool par_mark(oop obj) {
    size_t bit = addr_to_bit(cast_from_oop<HeapWord*>(obj));
    if (_bm.par_at(bit, memory_order_relaxed)) {
      return false;
    }
    return _bm.par_set_bit(bit, memory_order_relaxed);
  }

  HeapWord* get_next_marked_addr(const HeapWord* start, const HeapWord* limit) const {
    size_t l_bit = addr_to_bit(start);
    size_t r_bit = addr_to_bit(limit);
    size_t next = _bm.find_first_set_bit(l_bit, r_bit);
    return bit_to_addr(next);
  }
};

#endif // SHARE_GC_LINY_LINYMARKBITMAP_HPP
