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

#include "gc/tiny/tinyCardTable.hpp"
#include "gc/tiny/tinyHeap.inline.hpp"
#include "logging/log.hpp"
#include "memory/memoryReserver.hpp"
#include "nmt/memTracker.hpp"
#include "runtime/java.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"

TinyCardTable::TinyCardTable(MemRegion whole_heap)
  : CardTable(whole_heap),
    _low_committed_end(nullptr),
    _high_committed_start(nullptr) {}

void TinyCardTable::initialize_tiny() {
  size_t num_cards = cards_required(_whole_heap.word_size());
  size_t num_bytes = num_cards * sizeof(CardValue);
  const size_t rs_align = MAX2(_page_size, os::vm_allocation_granularity());
  _byte_map_size = align_up(num_bytes, rs_align);

  ReservedSpace rs = MemoryReserver::reserve(_byte_map_size, rs_align, _page_size, mtGC);
  if (!rs.is_reserved()) {
    vm_exit_during_initialization("Could not reserve enough space for TinyGC card table");
  }

  MemTracker::record_virtual_memory_tag(rs, mtGC);
  os::trace_page_sizes("Card Table", num_bytes, num_bytes, rs.base(), rs.size(), _page_size);

  _byte_map = (CardValue*)rs.base();
  _byte_map_base = _byte_map - (uintptr_t(_whole_heap.start()) >> _card_shift);

  _low_committed_end = _byte_map;
  _high_committed_start = _byte_map + _byte_map_size;

  // Mark the whole heap as covered[0] so CardTable::dirty_MemRegion assertions hold.
  _covered[0] = _whole_heap;
  _covered[1] = MemRegion(_whole_heap.end(), (size_t)0);

  log_debug(gc, init)("TinyCardTable reserved %zuK (0K committed)", _byte_map_size / K);
}

void TinyCardTable::ensure_committed_low(HeapWord* end_addr) {
  if (end_addr <= _whole_heap.start()) {
    return;
  }
  CardValue* needed = (CardValue*)align_up(byte_after(end_addr - 1), _page_size);
  needed = MIN2(needed, _high_committed_start);
  if (needed <= _low_committed_end) {
    return;
  }
  size_t bytes = pointer_delta(needed, _low_committed_end, sizeof(CardValue));
  os::commit_memory_or_exit((char*)_low_committed_end, bytes, _page_size, !ExecMem,
                            "TinyGC card table low expansion");
  memset(_low_committed_end, clean_card_val(), bytes);
  _low_committed_end = needed;
}

void TinyCardTable::ensure_committed_high(HeapWord* start_addr) {
  if (start_addr >= _whole_heap.end()) {
    return;
  }
  CardValue* needed = (CardValue*)align_down(byte_for(start_addr), _page_size);
  needed = MAX2(needed, _low_committed_end);
  if (needed >= _high_committed_start) {
    return;
  }
  size_t bytes = pointer_delta(_high_committed_start, needed, sizeof(CardValue));
  // Commit without touching pages: typeArray humongous spans never touch their
  // card bytes, so those pages stay 0 bytes physical RSS on Linux.
  os::commit_memory_or_exit((char*)needed, bytes, _page_size, !ExecMem,
                            "TinyGC card table high expansion");
  _high_committed_start = needed;
}

void TinyCardTable::clear_range(HeapWord* start, HeapWord* end) {
  if (start >= end) {
    return;
  }
  CardValue* c_start = byte_for(start);
  CardValue* c_end = byte_after(end - 1);
  memset(c_start, clean_card_val(), pointer_delta(c_end, c_start, sizeof(CardValue)));
}

void TinyCardTable::dirty_range(HeapWord* start, HeapWord* end) {
  if (start >= end) {
    return;
  }
  CardValue* c_start = byte_for(start);
  CardValue* c_end = byte_after(end - 1);
  memset(c_start, dirty_card_val(), pointer_delta(c_end, c_start, sizeof(CardValue)));
}

CardTable::CardValue* TinyCardTable::find_first_dirty_card(CardValue* start_card,
                                                           CardValue* end_card) {
  using Word = uintptr_t;
  CardValue* cur = start_card;

  while (!is_aligned(cur, sizeof(Word))) {
    if (cur >= end_card) {
      return end_card;
    }
    if (is_dirty(cur)) {
      return cur;
    }
    ++cur;
  }

  while (cur + sizeof(Word) <= end_card) {
    if (*reinterpret_cast<const Word*>(cur) != (Word)clean_card_row_val()) {
      break;
    }
    cur += sizeof(Word);
  }

  for (; cur < end_card; ++cur) {
    if (is_dirty(cur)) {
      return cur;
    }
  }
  return end_card;
}

bool TinyCardTable::is_in_young(const void* p) const {
  return TinyHeap::heap()->is_in_young(p);
}
