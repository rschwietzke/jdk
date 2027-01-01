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

#ifndef SHARE_GC_TINY_TINYMARKBITMAP_HPP
#define SHARE_GC_TINY_TINYMARKBITMAP_HPP

#include "memory/allocation.hpp"
#include "memory/memRegion.hpp"
#include "oops/oop.hpp"
#include "utilities/bitMap.hpp"
#include "utilities/globalDefinitions.hpp"

// Lazy-committed mark bitmap (1 bit per HeapWord = 1/64 of heap).
// Short-lived applications that never trigger an Old/Full GC pay 0 bytes RSS.
// After an Old/Full GC completes, clear_and_release() returns its pages to
// the OS via madvise(MADV_DONTNEED) so steady-state RSS drops back to 0.
class TinyMarkBitMap : public CHeapObj<mtGC> {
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
  static constexpr uint   SUBPAGE_SHIFT     = 13; // 8 KiB
  static constexpr size_t SUBPAGE_WORDS     = ((size_t)1 << SUBPAGE_SHIFT) / HeapWordSize; // 1024 on LP64
  static constexpr uint   WORDS_PER_SUBPAGE = (uint)(SUBPAGE_WORDS / BitsPerWord);          // 16 on LP64

  explicit TinyMarkBitMap(MemRegion covered);

  void initialize();

  // Lazily commit bitmap pages covering [start, low_end) and [high_start, end).
  void ensure_committed(HeapWord* low_end, HeapWord* high_start);

  // Lazily commit bitmap pages covering only [start, low_end) (0 high-end RSS).
  void ensure_committed_low(HeapWord* low_end) {
    ensure_committed(low_end, _covered.end());
  }

  // Zeroes all committed bitmap pages and returns physical RAM to the OS.
  void clear_and_release();

  bool is_marked(const HeapWord* addr) const {
    return _bm.at(addr_to_bit(addr));
  }

  bool is_marked(oop obj) const {
    return is_marked(cast_from_oop<HeapWord*>(obj));
  }

  bool mark(const HeapWord* addr) {
    size_t bit = addr_to_bit(addr);
    if (_bm.at(bit)) {
      return false;
    }
    _bm.set_bit(bit);
    return true;
  }

  bool mark(oop obj) {
    return mark(cast_from_oop<HeapWord*>(obj));
  }

  void set_bit_at(const HeapWord* addr) {
    _bm.set_bit(addr_to_bit(addr));
  }

  BitMap::bm_word_t* word_ptr_for_subpage(uint32_t pg) const {
    BitMap::bm_word_t* p = reinterpret_cast<BitMap::bm_word_t*>(_base) + (size_t)pg * WORDS_PER_SUBPAGE;
    // On _mark_bitmap, if _low_committed_end == _high_committed_start (frontiers met or
    // shared a 4 KiB OS page), pages above _low_committed_end are already committed via the high side.
    assert((char*)(p + WORDS_PER_SUBPAGE) <= _low_committed_end ||
           (_low_committed_end == _high_committed_start && (char*)(p + WORDS_PER_SUBPAGE) <= _base + _byte_size),
           "subpage %u bitmap words out of committed range", pg);
    return p;
  }

  BitMap::bm_word_t* word_addr_for(const HeapWord* addr) const {
    size_t bit = addr_to_bit(addr);
    return reinterpret_cast<BitMap::bm_word_t*>(_base) + (bit >> LogBitsPerWord);
  }

  BitMap::bm_word_t* word_addr_for(oop obj) const {
    return word_addr_for(cast_from_oop<HeapWord*>(obj));
  }

  HeapWord* get_next_marked_addr(const HeapWord* start, const HeapWord* limit) const {
    size_t l_bit = addr_to_bit(start);
    size_t r_bit = addr_to_bit(limit);
    size_t next = _bm.find_first_set_bit(l_bit, r_bit);
    return bit_to_addr(next);
  }
};

#endif // SHARE_GC_TINY_TINYMARKBITMAP_HPP
