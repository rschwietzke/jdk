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

#include "gc/lowmem/lowmemMarkBitMap.hpp"
#include "gc/shared/gc_globals.hpp"
#include "logging/log.hpp"
#include "memory/memoryReserver.hpp"
#include "nmt/memTracker.hpp"
#include "runtime/java.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"

size_t LowmemMarkBitMap::bytes_for_heap_bytes(size_t heap_bytes) const {
  if (heap_bytes == 0) {
    return 0;
  }
  size_t raw = align_up(heap_bytes, MarkBitMap::heap_map_factor()) / MarkBitMap::heap_map_factor();
  return MIN2(align_up(raw, _page_size), _rs.size());
}

void LowmemMarkBitMap::initialize(MemRegion whole_heap) {
  _page_size = os::vm_page_size();
  size_t bitmap_size = align_up(MarkBitMap::compute_size(whole_heap.byte_size()), _page_size);
  size_t rs_align = MAX2(_page_size, os::vm_allocation_granularity());

  _rs = MemoryReserver::reserve(bitmap_size, rs_align, _page_size, mtGC);
  if (!_rs.is_reserved()) {
    vm_exit_during_initialization("LowmemGC: Could not reserve mark bitmap");
  }
  MemTracker::record_virtual_memory_tag(_rs, mtGC);

  MemRegion storage((HeapWord*)_rs.base(), _rs.size() / HeapWordSize);
  _bitmap.initialize(whole_heap, storage);
  _low_committed_bytes = 0;
  _high_committed_bytes = 0;
  _dirty = false;
}

void LowmemMarkBitMap::prepare_for_mark(size_t low_heap_bytes, size_t high_heap_bytes) {
  size_t desired_low  = bytes_for_heap_bytes(low_heap_bytes);
  size_t desired_high = bytes_for_heap_bytes(high_heap_bytes);

  // Prevent low and high ranges from overlapping in the bitmap.
  if (desired_low + desired_high > _rs.size()) {
    desired_low = _rs.size();
    desired_high = 0;
  }

  // Expand low end if needed.
  size_t max_low = _rs.size() - _high_committed_bytes;
  if (desired_low > max_low) {
    // Merge into full commitment.
    size_t gap = max_low - _low_committed_bytes;
    if (gap > 0) {
      os::commit_memory_or_exit(_rs.base() + _low_committed_bytes, gap, _page_size,
                                !ExecMem, "LowmemGC mark bitmap merge");
    }
    _low_committed_bytes = _rs.size();
    _high_committed_bytes = 0;
  } else {
    if (desired_low > _low_committed_bytes) {
      size_t delta = desired_low - _low_committed_bytes;
      os::commit_memory_or_exit(_rs.base() + _low_committed_bytes, delta, _page_size,
                                !ExecMem, "LowmemGC mark bitmap low expand");
      _low_committed_bytes = desired_low;
    }
    size_t max_high = _rs.size() - _low_committed_bytes;
    size_t clamped_high = MIN2(desired_high, max_high);
    if (clamped_high > _high_committed_bytes) {
      size_t delta = clamped_high - _high_committed_bytes;
      char* start = _rs.base() + _rs.size() - clamped_high;
      os::commit_memory_or_exit(start, delta, _page_size, !ExecMem,
                                "LowmemGC mark bitmap high expand");
      _high_committed_bytes = clamped_high;
    }
  }

  if (_dirty) {
    if (_low_committed_bytes > 0) {
      memset(_rs.base(), 0, _low_committed_bytes);
    }
    if (_high_committed_bytes > 0) {
      memset(_rs.base() + _rs.size() - _high_committed_bytes, 0, _high_committed_bytes);
    }
  }
  _dirty = true;
}

void LowmemMarkBitMap::shrink_committed(size_t low_heap_bytes, size_t high_heap_bytes) {
  size_t desired_low  = bytes_for_heap_bytes(low_heap_bytes);
  size_t desired_high = bytes_for_heap_bytes(high_heap_bytes);

  if (desired_low + desired_high >= _rs.size()) {
    return;
  }

  // If previously merged (_low == _rs.size(), _high == 0), split cleanly.
  if (_low_committed_bytes == _rs.size() && _high_committed_bytes == 0) {
    size_t mid_start = desired_low;
    size_t mid_end = _rs.size() - desired_high;
    if (mid_end > mid_start) {
      os::uncommit_memory(_rs.base() + mid_start, mid_end - mid_start, !ExecMem);
      _low_committed_bytes = desired_low;
      _high_committed_bytes = desired_high;
    }
    return;
  }

  if (desired_low < _low_committed_bytes) {
    size_t delta = _low_committed_bytes - desired_low;
    os::uncommit_memory(_rs.base() + desired_low, delta, !ExecMem);
    _low_committed_bytes = desired_low;
  }
  if (desired_high < _high_committed_bytes) {
    size_t delta = _high_committed_bytes - desired_high;
    char* start = _rs.base() + _rs.size() - _high_committed_bytes;
    os::uncommit_memory(start, delta, !ExecMem);
    _high_committed_bytes = desired_high;
  }
}

void LowmemMarkBitMap::disclaim_after_gc() {
  if (_low_committed_bytes == 0 && _high_committed_bytes == 0) {
    _dirty = false;
    return;
  }

  if (LowmemReturnMemoryToOS) {
    if (_low_committed_bytes > 0) {
      os::disclaim_memory(_rs.base(), _low_committed_bytes);
    }
    if (_high_committed_bytes > 0) {
      os::disclaim_memory(_rs.base() + _rs.size() - _high_committed_bytes, _high_committed_bytes);
    }
#ifdef LINUX
    _dirty = false;
    log_debug(gc, heap)("LowmemGC disclaimed mark bitmap: low=%zuK high=%zuK",
                        _low_committed_bytes / K, _high_committed_bytes / K);
    return;
#endif
  }

  if (_low_committed_bytes > 0) {
    memset(_rs.base(), 0, _low_committed_bytes);
  }
  if (_high_committed_bytes > 0) {
    memset(_rs.base() + _rs.size() - _high_committed_bytes, 0, _high_committed_bytes);
  }
  _dirty = false;
}
