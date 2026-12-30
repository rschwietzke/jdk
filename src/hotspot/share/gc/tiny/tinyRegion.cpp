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

#include "gc/tiny/tinyRegion.hpp"
#include "logging/log.hpp"
#include "memory/memoryReserver.hpp"
#include "nmt/memTracker.hpp"
#include "runtime/java.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"
#include "utilities/checkedCast.hpp"

TinyBlockOffsetTable::TinyBlockOffsetTable(MemRegion reserved)
  : _reserved(reserved),
    _page_size(os::vm_page_size()),
    _byte_size(0),
    _array(nullptr),
    _offset_base(nullptr),
    _committed_end(nullptr) {}

void TinyBlockOffsetTable::initialize() {
  size_t num_cards = _reserved.word_size() / CardTable::card_size_in_words();
  size_t gran = MAX2(_page_size, os::vm_allocation_granularity());
  _byte_size = align_up(num_cards, gran);

  ReservedSpace rs = MemoryReserver::reserve(_byte_size, gran, _page_size, mtGC);
  if (!rs.is_reserved()) {
    vm_exit_during_initialization("Could not reserve enough space for TinyGC BOT");
  }
  MemTracker::record_virtual_memory_tag(rs, mtGC);

  _array = (uint8_t*)rs.base();
  _offset_base = _array - (uintptr_t(_reserved.start()) >> CardTable::card_shift());
  _committed_end = _array;
}

void TinyBlockOffsetTable::ensure_committed_low(HeapWord* end_addr) {
  if (end_addr <= _reserved.start()) {
    return;
  }
  uint8_t* needed = (uint8_t*)align_up(entry_for_addr(end_addr - 1) + 1, _page_size);
  uint8_t* limit = _array + _byte_size;
  needed = MIN2(needed, limit);
  if (needed <= _committed_end) {
    return;
  }
  size_t bytes = pointer_delta(needed, _committed_end, sizeof(uint8_t));
  os::commit_memory_or_exit((char*)_committed_end, bytes, _page_size, !ExecMem,
                            "TinyGC BOT expansion");
  _committed_end = needed;
}

static void fill_bot_range(uint8_t* start, uint8_t* end, uint8_t value) {
  memset(start, value, pointer_delta(end, start, sizeof(uint8_t)) + 1);
}

void TinyBlockOffsetTable::update_for_block_work(HeapWord* blk_start, HeapWord* blk_end) {
  HeapWord* const cur_card_boundary = align_up_by_card_size(blk_start);
  uint8_t* const offset_card = entry_for_addr(cur_card_boundary);

  *offset_card = checked_cast<uint8_t>(pointer_delta(cur_card_boundary, blk_start));

  uint8_t* end_card = entry_for_addr(blk_end - 1);
  assert(offset_card <= end_card, "inv");

  if (offset_card != end_card) {
    uint8_t* start_card_for_region = offset_card + 1;
    for (uint i = 0; i < BOTConstants::N_powers; i++) {
      uint8_t* reach = offset_card + BOTConstants::power_to_cards_back(i + 1) - 1;
      uint8_t value = checked_cast<uint8_t>(CardTable::card_size_in_words() + i);
      fill_bot_range(start_card_for_region, MIN2(reach, end_card), value);
      start_card_for_region = reach + 1;
      if (reach >= end_card) {
        break;
      }
    }
  }
}

HeapWord* TinyBlockOffsetTable::block_start_reaching_into_card(const void* addr) const {
  uint8_t* entry = entry_for_addr(addr);
  uint8_t offset = *entry;
  while (offset >= CardTable::card_size_in_words()) {
    size_t n_cards_back = BOTConstants::entry_to_cards_back(offset);
    entry -= n_cards_back;
    offset = *entry;
  }
  HeapWord* q = addr_for_entry(entry);
  return q - offset;
}
