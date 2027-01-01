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

#include "gc/lowmem/lowmemCardTable.hpp"
#include "gc/lowmem/lowmemHeap.inline.hpp"
#include "logging/log.hpp"
#include "memory/memoryReserver.hpp"
#include "nmt/memTracker.hpp"
#include "runtime/java.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"

LowmemCardTable::LowmemCardTable(MemRegion whole_heap)
  : CardTable(whole_heap),
    _low_committed_end(nullptr),
    _high_committed_start(nullptr) {}

void LowmemCardTable::initialize_lowmem() {
  size_t num_cards = cards_required(_whole_heap.word_size());
  size_t num_bytes = num_cards * sizeof(CardValue);
  const size_t rs_align = MAX2(_page_size, os::vm_allocation_granularity());
  _byte_map_size = align_up(num_bytes, rs_align);

  ReservedSpace rs = MemoryReserver::reserve(_byte_map_size, rs_align, _page_size, mtGC);
  if (!rs.is_reserved()) {
    vm_exit_during_initialization("LowmemGC: Could not reserve space for card table");
  }

  MemTracker::record_virtual_memory_tag(rs, mtGC);
  os::trace_page_sizes("Card Table", num_bytes, num_bytes, rs.base(), rs.size(), _page_size);

  _byte_map = (CardValue*)rs.base();
  _byte_map_base = _byte_map - (uintptr_t(_whole_heap.start()) >> _card_shift);

  _low_committed_end = _byte_map;
  _high_committed_start = _byte_map + _byte_map_size;

  _covered[0] = _whole_heap;
  _covered[1] = MemRegion(_whole_heap.end(), (size_t)0);

  log_debug(gc, init)("LowmemCardTable reserved %zuK (0K committed)", _byte_map_size / K);
}

bool LowmemCardTable::ensure_committed_low(HeapWord* end_addr) {
  if (end_addr <= _whole_heap.start()) {
    return true;
  }
  CardValue* needed = (CardValue*)align_up(byte_after(end_addr - 1), _page_size);
  needed = MIN2(needed, _high_committed_start);
  if (needed <= _low_committed_end) {
    return true;
  }
  size_t bytes = pointer_delta(needed, _low_committed_end, sizeof(CardValue));
  if (!os::commit_memory((char*)_low_committed_end, bytes, _page_size, !ExecMem)) {
    return false;
  }
  memset(_low_committed_end, clean_card_val(), bytes);
  _low_committed_end = needed;
  return true;
}

bool LowmemCardTable::ensure_committed_high(HeapWord* start_addr) {
  if (start_addr >= _whole_heap.end()) {
    return true;
  }
  CardValue* needed = (CardValue*)align_down(byte_for(start_addr), _page_size);
  needed = MAX2(needed, _low_committed_end);
  if (needed >= _high_committed_start) {
    return true;
  }
  size_t bytes = pointer_delta(_high_committed_start, needed, sizeof(CardValue));
  // Commit without touching pages: primitive Large arrays never dirty or clear
  // their cards, keeping card pages at 0 bytes physical RSS.
  if (!os::commit_memory((char*)needed, bytes, _page_size, !ExecMem)) {
    return false;
  }
  _high_committed_start = needed;
  return true;
}

void LowmemCardTable::shrink_low_to(HeapWord* end_addr) {
  CardValue* keep_end = (end_addr <= _whole_heap.start())
                        ? _byte_map
                        : (CardValue*)align_up(byte_after(end_addr - 1), _page_size);
  keep_end = MIN2(keep_end, _low_committed_end);
  if (keep_end >= _low_committed_end) {
    return;
  }
  // Never uncommit pages overlapping with high-committed region.
  CardValue* uncommit_end = MIN2(_low_committed_end, _high_committed_start);
  if (keep_end < uncommit_end) {
    size_t bytes = pointer_delta(uncommit_end, keep_end, sizeof(CardValue));
    os::uncommit_memory((char*)keep_end, bytes, !ExecMem);
    _low_committed_end = keep_end;
  }
}

void LowmemCardTable::shrink_high_to(HeapWord* start_addr) {
  CardValue* keep_start = (start_addr >= _whole_heap.end())
                          ? (_byte_map + _byte_map_size)
                          : (CardValue*)align_down(byte_for(start_addr), _page_size);
  keep_start = MAX2(keep_start, _high_committed_start);
  if (keep_start <= _high_committed_start) {
    return;
  }
  // Never uncommit pages owned by low-committed region.
  CardValue* uncommit_start = MAX2(_high_committed_start, _low_committed_end);
  if (uncommit_start < keep_start) {
    size_t bytes = pointer_delta(keep_start, uncommit_start, sizeof(CardValue));
    os::uncommit_memory((char*)uncommit_start, bytes, !ExecMem);
    _high_committed_start = keep_start;
  }
}

void LowmemCardTable::clear_range(HeapWord* start, HeapWord* end) {
  if (start >= end) {
    return;
  }
  CardValue* c_start = byte_for(start);
  CardValue* c_end = byte_after(end - 1);
  memset(c_start, clean_card_val(), pointer_delta(c_end, c_start, sizeof(CardValue)));
}

void LowmemCardTable::dirty_range(HeapWord* start, HeapWord* end) {
  if (start >= end) {
    return;
  }
  CardValue* c_start = byte_for(start);
  CardValue* c_end = byte_after(end - 1);
  memset(c_start, dirty_card_val(), pointer_delta(c_end, c_start, sizeof(CardValue)));
}

bool LowmemCardTable::is_in_young(const void* p) const {
  return LowmemHeap::heap()->is_in_young(p);
}
