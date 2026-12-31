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

#ifndef SHARE_GC_REGION_REGIONBLOCKOFFSETTABLE_HPP
#define SHARE_GC_REGION_REGIONBLOCKOFFSETTABLE_HPP

#include "gc/shared/blockOffsetTable.hpp"
#include "gc/shared/cardTable.hpp"
#include "memory/memRegion.hpp"
#include "memory/virtualspace.hpp"
#include "utilities/align.hpp"
#include "utilities/globalDefinitions.hpp"

class RegionDesc;

// Block Offset Table (BOT) for RegionGC Old Small/Medium regions.
// Stores 1 byte per 512-byte card (0.195% overhead), committed and shrunk
// in lockstep with RegionManager's high-water committed granules.
// Mutators never allocate into Old Small/Medium regions, so BOT updates only
// occur during STW pauses (Minor GC promotion, pinned-Young in-place promotion,
// and Full GC sweep/compaction), with zero concurrent synchronization overhead.
class RegionBlockOffsetTable {
  MemRegion    _reserved;
  VirtualSpace _vs;
  uint8_t*     _offset_base;

  static size_t compute_size(size_t committed_bytes);

  inline uint8_t* entry_for_addr(const void* const p) const {
    assert(_reserved.contains(p), "BOT out of bounds: " PTR_FORMAT, p2i(p));
    return &_offset_base[uintptr_t(p) >> CardTable::card_shift()];
  }

  inline HeapWord* addr_for_entry(const uint8_t* const p) const {
    size_t delta = p - _offset_base;
    HeapWord* result = (HeapWord*)(delta << CardTable::card_shift());
    assert(_reserved.contains(result), "BOT entry out of bounds: " PTR_FORMAT, p2i(result));
    return result;
  }

  static inline HeapWord* align_up_by_card_size(HeapWord* const addr) {
    return align_up(addr, CardTable::card_size());
  }

  void update_for_block_work(HeapWord* blk_start, HeapWord* blk_end);
  DEBUG_ONLY(void verify_for_block(HeapWord* blk_start, HeapWord* blk_end) const;)

public:
  RegionBlockOffsetTable();

  void initialize(MemRegion reserved);
  void resize(size_t committed_bytes);

  static inline bool is_crossing_card_boundary(HeapWord* const obj_start,
                                               HeapWord* const obj_end) {
    HeapWord* cur_card_boundary = align_up_by_card_size(obj_start);
    return obj_end > cur_card_boundary;
  }

  // Update BOT entries for a single object/block [blk_start, blk_end).
  inline void update_for_block(HeapWord* blk_start, HeapWord* blk_end) {
    if (is_crossing_card_boundary(blk_start, blk_end)) {
      update_for_block_work(blk_start, blk_end);
    }
  }

  // Rebuild BOT entries for all objects in an Old Small/Medium region [bottom, top).
  void rebuild_for_region(RegionDesc* r);

  // Return the start of the block reaching into the card containing `addr`.
  HeapWord* block_start_reaching_into_card(const void* addr) const;

  // Return the exact start of the object containing `addr`.
  HeapWord* block_start(const void* addr) const;

  // Verify BOT integrity across an Old Small/Medium region.
  void verify_region(RegionDesc* r) const;
};

#endif // SHARE_GC_REGION_REGIONBLOCKOFFSETTABLE_HPP
