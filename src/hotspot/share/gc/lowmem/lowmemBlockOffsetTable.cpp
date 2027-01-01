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

#include "gc/lowmem/lowmemBlockOffsetTable.hpp"
#include "gc/lowmem/lowmemRegion.hpp"
#include "logging/log.hpp"
#include "memory/memoryReserver.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/java.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"

LowmemBlockOffsetTable::LowmemBlockOffsetTable() :
    _reserved(),
    _vs(),
    _offset_base(nullptr) {}

size_t LowmemBlockOffsetTable::compute_size(size_t committed_bytes) {
  if (committed_bytes == 0) {
    return 0;
  }
  assert(is_aligned(committed_bytes, CardTable::card_size()), "must be card-aligned");
  size_t num_slots = committed_bytes >> CardTable::card_shift();
  return os::align_up_vm_page_size(num_slots);
}

void LowmemBlockOffsetTable::initialize(MemRegion reserved) {
  _reserved = reserved;
  size_t total_size = os::align_up_vm_allocation_granularity(reserved.byte_size() >> CardTable::card_shift());

  ReservedSpace rs = MemoryReserver::reserve(total_size, mtGC);
  if (!rs.is_reserved()) {
    vm_exit_during_initialization("LowmemGC: Could not reserve space for block offset table");
  }

  const bool ok = _vs.initialize(rs, 0 /* committed_size */);
  assert(ok, "Should never fail when committed_size is 0");

  _offset_base = (uint8_t*)(_vs.low_boundary() - (uintptr_t(reserved.start()) >> CardTable::card_shift()));
}

bool LowmemBlockOffsetTable::resize(size_t low_committed_bytes) {
  assert(low_committed_bytes <= _reserved.byte_size(), "Resize larger than reserved");
  size_t new_size = MIN2(compute_size(low_committed_bytes), _vs.reserved_size());
  size_t old_size = _vs.committed_size();

  if (new_size > old_size) {
    size_t delta = os::align_up_vm_page_size(new_size - old_size);
    if (delta > 0 && !_vs.expand_by(delta)) {
      return false;
    }
  } else if (new_size < old_size) {
    size_t delta = os::align_down_vm_page_size(old_size - new_size);
    if (delta > 0) {
      _vs.shrink_by(delta);
    }
  }
  return true;
}

static void lowmem_bot_fill_range(uint8_t* start, uint8_t* end, uint8_t value) {
  memset(start, value, pointer_delta(end, start, sizeof(uint8_t)) + 1);
}

void LowmemBlockOffsetTable::update_for_block_work(HeapWord* blk_start, HeapWord* blk_end) {
  HeapWord* const cur_card_boundary = align_up_by_card_size(blk_start);
  uint8_t* const offset_card = entry_for_addr(cur_card_boundary);

  *offset_card = checked_cast<uint8_t>(pointer_delta(cur_card_boundary, blk_start));

  uint8_t* const end_card = entry_for_addr(blk_end - 1);
  assert(offset_card <= end_card, "inv");

  if (offset_card != end_card) {
    uint8_t* start_card_for_region = offset_card + 1;
    for (uint i = 0; i < BOTConstants::N_powers; i++) {
      uint8_t* reach = offset_card + BOTConstants::power_to_cards_back(i + 1) - 1;
      uint8_t value = checked_cast<uint8_t>(CardTable::card_size_in_words() + i);

      lowmem_bot_fill_range(start_card_for_region, MIN2(reach, end_card), value);
      start_card_for_region = reach + 1;

      if (reach >= end_card) {
        break;
      }
    }
    assert(start_card_for_region > end_card, "Sanity check");
  }

  DEBUG_ONLY(verify_for_block(blk_start, blk_end);)
}

void LowmemBlockOffsetTable::rebuild_for_region(LowmemRegionDesc* r) {
  assert(r->is_small() || r->is_medium(), "BOT only needed for Small/Medium regions");
  HeapWord* cur = r->parse_start();
  HeapWord* limit = r->top();
  while (cur < limit) {
    oop obj = cast_to_oop(cur);
    size_t sz = obj->size();
    update_for_block(cur, cur + sz);
    cur += sz;
  }
  assert(cur == limit, "BOT rebuild overshoot");
}

HeapWord* LowmemBlockOffsetTable::block_start_reaching_into_card(const void* addr) const {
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

HeapWord* LowmemBlockOffsetTable::block_start(const void* addr) const {
  HeapWord* q = block_start_reaching_into_card(addr);
  HeapWord* n = q + cast_to_oop(q)->size();
  while (n <= (const HeapWord*)addr) {
    q = n;
    n = q + cast_to_oop(q)->size();
  }
  return q;
}

#ifdef ASSERT
void LowmemBlockOffsetTable::verify_for_block(HeapWord* blk_start, HeapWord* blk_end) const {
  assert(is_crossing_card_boundary(blk_start, blk_end), "precondition");

  uint8_t* start_card = entry_for_addr(align_up_by_card_size(blk_start));
  uint8_t* end_card = entry_for_addr(blk_end - 1);
  assert(*start_card < CardTable::card_size_in_words(), "offset card");

  for (uint8_t* i = start_card + 1; i <= end_card; ++i) {
    const uint8_t* prev  = i - 1;
    const uint8_t* value = i;
    if (*prev != *value) {
      assert(*value >= *prev, "monotonic");
      size_t n_cards_back = BOTConstants::entry_to_cards_back(*value);
      assert(start_card == (i - n_cards_back), "inv");
    }
  }
}
#endif

void LowmemBlockOffsetTable::verify_region(LowmemRegionDesc* r) const {
  if (!r->is_small() && !r->is_medium()) {
    return;
  }
  HeapWord* bottom = r->bottom();
  HeapWord* limit  = r->top();
  if (bottom == limit) {
    return;
  }
  for (HeapWord* card_addr = bottom; card_addr < limit; card_addr += CardTable::card_size_in_words()) {
    HeapWord* start = block_start(card_addr);
    guarantee(start <= card_addr && (r->is_archive() || start >= bottom),
              "LowmemGC BOT verify: start " PTR_FORMAT " out of range for card " PTR_FORMAT " in region [%p, %p)",
              p2i(start), p2i(card_addr), bottom, limit);
    oop obj = cast_to_oop(start);
    guarantee(oopDesc::is_oop(obj), "LowmemGC BOT verify: invalid oop at " PTR_FORMAT, p2i(start));
    HeapWord* end = start + obj->size();
    guarantee(end > card_addr && (r->is_archive() || end <= limit),
              "LowmemGC BOT verify: obj [" PTR_FORMAT ", " PTR_FORMAT ") does not cover card " PTR_FORMAT,
              p2i(start), p2i(end), p2i(card_addr));
  }
}
