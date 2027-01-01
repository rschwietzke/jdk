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

#ifndef SHARE_GC_LOWMEM_LOWMEMBLOCKOFFSETTABLE_HPP
#define SHARE_GC_LOWMEM_LOWMEMBLOCKOFFSETTABLE_HPP

#include "gc/shared/blockOffsetTable.hpp"
#include "gc/shared/cardTable.hpp"
#include "memory/memRegion.hpp"
#include "memory/virtualspace.hpp"
#include "utilities/align.hpp"
#include "utilities/globalDefinitions.hpp"

class LowmemRegionDesc;

// Low-arena Block Offset Table (1 byte per 512 B card) for Old Small/Medium regions.
// High-arena Large regions never allocate or touch BOT entries.
class LowmemBlockOffsetTable {
private:
  MemRegion    _reserved;
  VirtualSpace _vs;
  uint8_t*     _offset_base;

  static size_t compute_size(size_t committed_bytes);

  inline uint8_t* entry_for_addr(const void* addr) const {
    assert(_reserved.contains(addr), "addr " PTR_FORMAT " outside reserved heap", p2i(addr));
    return _offset_base + (uintptr_t(addr) >> CardTable::card_shift());
  }

  inline HeapWord* addr_for_entry(const uint8_t* entry) const {
    size_t card_index = pointer_delta(entry, (const uint8_t*)_vs.low_boundary(), sizeof(uint8_t));
    return _reserved.start() + (card_index << (CardTable::card_shift() - LogHeapWordSize));
  }

  static inline HeapWord* align_up_by_card_size(HeapWord* addr) {
    return align_up(addr, CardTable::card_size());
  }

  static inline bool is_crossing_card_boundary(HeapWord* blk_start, HeapWord* blk_end) {
    HeapWord* cur_card_boundary = align_up_by_card_size(blk_start);
    return blk_end > cur_card_boundary;
  }

  void update_for_block_work(HeapWord* blk_start, HeapWord* blk_end);

public:
  LowmemBlockOffsetTable();

  void initialize(MemRegion reserved);
  bool resize(size_t low_committed_bytes);

  size_t committed_bytes() const { return _vs.committed_size(); }

  // Inline fast path for common single-card-crossing objects (from TinyGC).
  inline void update_for_block(HeapWord* blk_start, HeapWord* blk_end) {
    HeapWord* cur_card_boundary = align_up_by_card_size(blk_start);
    if (blk_end > cur_card_boundary) {
      if (blk_end <= cur_card_boundary + CardTable::card_size_in_words()) {
        *entry_for_addr(cur_card_boundary) =
            checked_cast<uint8_t>(pointer_delta(cur_card_boundary, blk_start));
      } else {
        update_for_block_work(blk_start, blk_end);
      }
    }
  }

  void rebuild_for_region(LowmemRegionDesc* r);

  HeapWord* block_start_reaching_into_card(const void* addr) const;
  HeapWord* block_start(const void* addr) const;

  void verify_region(LowmemRegionDesc* r) const;

#ifdef ASSERT
  void verify_for_block(HeapWord* blk_start, HeapWord* blk_end) const;
#endif
};

#endif // SHARE_GC_LOWMEM_LOWMEMBLOCKOFFSETTABLE_HPP
