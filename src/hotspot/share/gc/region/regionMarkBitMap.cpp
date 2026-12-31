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

#include "gc/region/regionMarkBitMap.hpp"
#include "gc/shared/gc_globals.hpp"
#include "logging/log.hpp"
#include "memory/memoryReserver.hpp"
#include "nmt/memTracker.hpp"
#include "runtime/java.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"

size_t RegionMarkBitMap::bytes_for_heap_bytes(size_t heap_bytes) const {
  if (heap_bytes == 0) {
    return 0;
  }
  size_t raw = align_up(heap_bytes, MarkBitMap::heap_map_factor()) / MarkBitMap::heap_map_factor();
  return MIN2(align_up(raw, _page_size), _rs.size());
}

void RegionMarkBitMap::initialize(MemRegion whole_heap) {
  _page_size = os::vm_page_size();
  size_t bitmap_size = align_up(MarkBitMap::compute_size(whole_heap.byte_size()), _page_size);
  size_t rs_align = MAX2(_page_size, os::vm_allocation_granularity());

  _rs = MemoryReserver::reserve(bitmap_size, rs_align, _page_size, mtGC);
  if (!_rs.is_reserved()) {
    vm_exit_during_initialization("RegionGC: Could not reserve mark bitmap");
  }
  MemTracker::record_virtual_memory_tag(_rs, mtGC);

  MemRegion storage((HeapWord*)_rs.base(), _rs.size() / HeapWordSize);
  _bitmap.initialize(whole_heap, storage);
  _committed_bytes = 0;
  _dirty = false;
}

void RegionMarkBitMap::resize_committed(size_t heap_committed_bytes) {
  size_t desired = bytes_for_heap_bytes(heap_committed_bytes);
  if (desired == _committed_bytes) {
    return;
  }

  if (desired > _committed_bytes) {
    size_t delta = desired - _committed_bytes;
    os::commit_memory_or_exit(_rs.base() + _committed_bytes,
                              delta,
                              _page_size,
                              !ExecMem,
                              "RegionGC mark bitmap expand");
    _committed_bytes = desired;
  } else {
    size_t delta = _committed_bytes - desired;
    os::uncommit_memory(_rs.base() + desired, delta);
    _committed_bytes = desired;
  }
}

void RegionMarkBitMap::prepare_for_mark(size_t heap_committed_bytes) {
  resize_committed(heap_committed_bytes);
  if (_dirty && _committed_bytes > 0) {
    // Only needed if previous cycle did not disclaim (or on non-Linux).
    memset(_rs.base(), 0, _committed_bytes);
  }
  _dirty = true;
}

void RegionMarkBitMap::disclaim_after_gc() {
  if (_committed_bytes == 0) {
    _dirty = false;
    return;
  }

  if (RegionGCDisclaimImmediate) {
    os::disclaim_memory(_rs.base(), _committed_bytes);
#ifdef LINUX
    // On Linux, madvise(MADV_DONTNEED) on private anonymous memory immediately
    // drops RSS and guarantees zero-filled pages on subsequent demand faults.
    _dirty = false;
    log_debug(gc, heap)("RegionGC disclaimed mark bitmap: %zuK", _committed_bytes / K);
    return;
#endif
  }

  // Fallback when disclaim is disabled or does not guarantee zero-fill.
  memset(_rs.base(), 0, _committed_bytes);
  _dirty = false;
}
