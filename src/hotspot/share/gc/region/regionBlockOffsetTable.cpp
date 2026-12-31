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

#include "gc/region/regionBlockOffsetTable.hpp"
#include "gc/region/regionDesc.hpp"
#include "logging/log.hpp"
#include "memory/memoryReserver.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/java.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"

RegionBlockOffsetTable::RegionBlockOffsetTable() :
    _reserved(),
    _vs(),
    _offset_base(nullptr) {
}

size_t RegionBlockOffsetTable::compute_size(size_t committed_bytes) {
  assert(is_aligned(committed_bytes, CardTable::card_size()), "must be card-aligned");
  size_t num_slots = committed_bytes >> CardTable::card_shift();
  return os::align_up_vm_allocation_granularity(num_slots);
}

void RegionBlockOffsetTable::initialize(MemRegion reserved) {
  _reserved = reserved;
  size_t total_size = compute_size(reserved.byte_size());

  ReservedSpace rs = MemoryReserver::reserve(total_size, mtGC);
  if (!rs.is_reserved()) {
    vm_exit_during_initialization("RegionGC: Could not reserve space for block offset table");
  }

  const bool ok = _vs.initialize(rs, 0 /* committed_size */);
  assert(ok, "Should never fail when committed_size is 0");

  _offset_base = (uint8_t*)(_vs.low_boundary() - (uintptr_t(reserved.start()) >> CardTable::card_shift()));
}

void RegionBlockOffsetTable::resize(size_t committed_bytes) {
  assert(committed_bytes <= _reserved.byte_size(), "Resize larger than reserved");
  size_t new_size = compute_size(committed_bytes);
  size_t old_size = _vs.committed_size();

  if (new_size > old_size) {
    size_t delta = os::align_up_vm_page_size(new_size - old_size);
    if (delta > 0 && !_vs.expand_by(delta)) {
      vm_exit_out_of_memory(delta, OOM_MMAP_ERROR, "RegionGC block offset table expansion");
    }
  } else if (new_size < old_size) {
    size_t delta = os::align_down_vm_page_size(old_size - new_size);
    if (delta > 0) {
      _vs.shrink_by(delta);
    }
  }
}

static void bot_fill_range(uint8_t* start, uint8_t* end, uint8_t value) {
  memset(start, value, pointer_delta(end, start, sizeof(uint8_t)) + 1);
}

void RegionBlockOffsetTable::update_for_block_work(HeapWord* blk_start, HeapWord* blk_end) {
  HeapWord* const cur_card_boundary = align_up_by_card_size(blk_start);
  uint8_t* const offset_card = entry_for_addr(cur_card_boundary);

  // First crossed card holds exact word offset back to blk_start.
  *offset_card = checked_cast<uint8_t>(pointer_delta(cur_card_boundary, blk_start));

  uint8_t* const end_card = entry_for_addr(blk_end - 1);
  assert(offset_card <= end_card, "inv");

  if (offset_card != end_card) {
    uint8_t* start_card_for_region = offset_card + 1;
    for (uint i = 0; i < BOTConstants::N_powers; i++) {
      uint8_t* reach = offset_card + BOTConstants::power_to_cards_back(i + 1) - 1;
      uint8_t value = checked_cast<uint8_t>(CardTable::card_size_in_words() + i);

      bot_fill_range(start_card_for_region, MIN2(reach, end_card), value);
      start_card_for_region = reach + 1;

      if (reach >= end_card) {
        break;
      }
    }
    assert(start_card_for_region > end_card, "Sanity check");
  }

  DEBUG_ONLY(verify_for_block(blk_start, blk_end);)
}

void RegionBlockOffsetTable::rebuild_for_region(RegionDesc* r) {
  assert(r->is_small() || r->is_medium(), "BOT only needed for Small/Medium regions");
  HeapWord* cur = r->bottom();
  HeapWord* limit = r->top();
  while (cur < limit) {
    oop obj = cast_to_oop(cur);
    size_t sz = obj->size();
    update_for_block(cur, cur + sz);
    cur += sz;
  }
  assert(cur == limit, "BOT rebuild overshoot");
}

HeapWord* RegionBlockOffsetTable::block_start_reaching_into_card(const void* addr) const {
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

HeapWord* RegionBlockOffsetTable::block_start(const void* addr) const {
  HeapWord* q = block_start_reaching_into_card(addr);
  HeapWord* n = q + cast_to_oop(q)->size();
  while (n <= (const HeapWord*)addr) {
    q = n;
    n = q + cast_to_oop(q)->size();
  }
  return q;
}

#ifdef ASSERT
void RegionBlockOffsetTable::verify_for_block(HeapWord* blk_start, HeapWord* blk_end) const {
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

void RegionBlockOffsetTable::verify_region(RegionDesc* r) const {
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
    guarantee(start >= bottom && start <= card_addr,
              "RegionGC BOT verify: start " PTR_FORMAT " out of range for card " PTR_FORMAT " in region [%p, %p)",
              p2i(start), p2i(card_addr), bottom, limit);
    oop obj = cast_to_oop(start);
    guarantee(oopDesc::is_oop(obj), "RegionGC BOT verify: invalid oop at " PTR_FORMAT, p2i(start));
    HeapWord* end = start + obj->size();
    guarantee(end > card_addr && end <= limit,
              "RegionGC BOT verify: obj [" PTR_FORMAT ", " PTR_FORMAT ") does not cover card " PTR_FORMAT,
              p2i(start), p2i(end), p2i(card_addr));
  }
}
