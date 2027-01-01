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

#include "gc/liny/linyMarkBitMap.hpp"
#include "memory/memoryReserver.hpp"
#include "nmt/memTracker.hpp"
#include "runtime/java.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"
#ifdef LINUX
#include <sys/mman.h>
#endif

LinyMarkBitMap::LinyMarkBitMap(MemRegion covered)
  : _covered(covered),
    _page_size(os::vm_page_size()),
    _byte_size(0),
    _base(nullptr),
    _low_committed_end(nullptr),
    _high_committed_start(nullptr),
    _bm() {}

void LinyMarkBitMap::initialize() {
  size_t num_bits = _covered.word_size();
  size_t num_bytes = BitMap::calc_size_in_words(num_bits) * sizeof(BitMap::bm_word_t);
  size_t gran = MAX2(_page_size, os::vm_allocation_granularity());
  _byte_size = align_up(num_bytes, gran);

  ReservedSpace rs = MemoryReserver::reserve(_byte_size, gran, _page_size, mtGC);
  if (!rs.is_reserved()) {
    vm_exit_during_initialization("Could not reserve enough space for LinyGC mark bitmap");
  }
  MemTracker::record_virtual_memory_tag(rs, mtGC);

  _base = rs.base();
  _low_committed_end = _base;
  _high_committed_start = _base + _byte_size;
  _bm = BitMapView((BitMap::bm_word_t*)_base, num_bits);
}

void LinyMarkBitMap::ensure_committed(HeapWord* low_end, HeapWord* high_start) {
  // Low range: [_covered.start(), low_end)
  if (low_end > _covered.start()) {
    size_t bits = addr_to_bit(low_end);
    size_t bytes = align_up((bits + BitsPerByte - 1) / BitsPerByte, _page_size);
    char* needed = MIN2(_base + bytes, _high_committed_start);
    if (needed > _low_committed_end) {
      size_t delta = (size_t)(needed - _low_committed_end);
      os::commit_memory_or_exit(_low_committed_end, delta, _page_size, !ExecMem,
                                "LinyGC mark bitmap low commit");
      _low_committed_end = needed;
    }
  }

  // High range: [high_start, _covered.end())
  if (high_start < _covered.end()) {
    size_t start_bit = addr_to_bit(high_start);
    size_t start_byte = align_down(start_bit / BitsPerByte, _page_size);
    char* needed = MAX2(_base + start_byte, _low_committed_end);
    if (needed < _high_committed_start) {
      size_t delta = (size_t)(_high_committed_start - needed);
      os::commit_memory_or_exit(needed, delta, _page_size, !ExecMem,
                                "LinyGC mark bitmap high commit");
      _high_committed_start = needed;
    }
  }
}

static void zero_and_release_pages(char* start, size_t len) {
  if (len == 0) {
    return;
  }
#ifdef LINUX
  if (::madvise(start, len, MADV_DONTNEED) == 0) {
    return;
  }
#endif
  memset(start, 0, len);
}

void LinyMarkBitMap::clear_and_release() {
  if (_low_committed_end > _base) {
    zero_and_release_pages(_base, (size_t)(_low_committed_end - _base));
  }
  if (_high_committed_start < _base + _byte_size) {
    zero_and_release_pages(_high_committed_start,
                           (size_t)((_base + _byte_size) - _high_committed_start));
  }
}
