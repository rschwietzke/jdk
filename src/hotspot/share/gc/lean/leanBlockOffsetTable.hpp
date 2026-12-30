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
 */

#ifndef SHARE_GC_LEAN_LEANBLOCKOFFSETTABLE_HPP
#define SHARE_GC_LEAN_LEANBLOCKOFFSETTABLE_HPP

#include "gc/shared/blockOffsetTable.hpp"
#include "gc/shared/cardTable.hpp"
#include "memory/allocation.hpp"
#include "memory/memRegion.hpp"
#include "memory/virtualspace.hpp"
#include "utilities/align.hpp"
#include "utilities/globalDefinitions.hpp"

class LeanBlockOffsetTable : public CHeapObj<mtGC> {
  MemRegion _reserved;
  VirtualSpace _vs;
  uint8_t* _offset_base;

  static size_t compute_size(size_t mem_region_words);

  inline uint8_t* entry_for_addr(const void* const p) const {
    assert(_reserved.contains(p), "out of bounds BOT access");
    return &_offset_base[uintptr_t(p) >> CardTable::card_shift()];
  }

  inline HeapWord* addr_for_entry(const uint8_t* const p) const {
    size_t delta = p - _offset_base;
    HeapWord* result = (HeapWord*)(delta << CardTable::card_shift());
    assert(_reserved.contains(result), "out of bounds BOT entry");
    return result;
  }

  static HeapWord* align_up_by_card_size(HeapWord* const addr) {
    return align_up(addr, CardTable::card_size());
  }

  void update_for_block_work(HeapWord* blk_start, HeapWord* blk_end);

public:
  LeanBlockOffsetTable(MemRegion reserved, size_t init_word_size);

  static bool is_crossing_card_boundary(HeapWord* const obj_start,
                                        HeapWord* const obj_end) {
    return obj_end > align_up_by_card_size(obj_start);
  }

  HeapWord* block_start_reaching_into_card(const void* addr) const;

  void update_for_block(HeapWord* blk_start, HeapWord* blk_end) {
    if (is_crossing_card_boundary(blk_start, blk_end)) {
      update_for_block_work(blk_start, blk_end);
    }
  }

  void resize(size_t new_word_size);
};

#endif // SHARE_GC_LEAN_LEANBLOCKOFFSETTABLE_HPP
