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

#ifndef SHARE_GC_TINY_TINYCARDTABLE_HPP
#define SHARE_GC_TINY_TINYCARDTABLE_HPP

#include "gc/shared/cardTable.hpp"
#include "memory/memRegion.hpp"
#include "oops/oop.hpp"
#include "utilities/align.hpp"

class TinyCardTable : public CardTable {
  friend class VMStructs;

private:
  // Two monotonic commit frontiers inside [_byte_map, _byte_map + _byte_map_size)
  // matching the two-ended heap layout (small regions grow up, humongous grow down).
  // Keeps the card table in at most 3 VMAs regardless of region count.
  CardValue* _low_committed_end;
  CardValue* _high_committed_start;

public:
  explicit TinyCardTable(MemRegion whole_heap);

  void initialize_tiny();

  // Lazily commit card table OS pages for the low (small) or high (humongous) frontier.
  void ensure_committed_low(HeapWord* end_addr);
  void ensure_committed_high(HeapWord* start_addr);

  static bool is_clean(const CardValue* v) { return *v == clean_card_val(); }
  static bool is_dirty(const CardValue* v) { return !is_clean(v); }

  void inline_write_ref_field_gc(void* field) {
    *byte_for(field) = dirty_card_val();
  }

  void clear_range(HeapWord* start, HeapWord* end);
  void dirty_range(HeapWord* start, HeapWord* end);

  // 32-byte (4-word) unrolled scan for first dirty card in [start_card, end_card).
  static inline CardValue* find_first_dirty_card(CardValue* start_card, CardValue* end_card) {
    using Word = uintptr_t;
    const Word clean_row = (Word)clean_card_row_val();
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

    while (cur + 4 * sizeof(Word) <= end_card) {
      const Word* wp = reinterpret_cast<const Word*>(cur);
      if (((wp[0] ^ clean_row) | (wp[1] ^ clean_row) |
           (wp[2] ^ clean_row) | (wp[3] ^ clean_row)) != 0) {
        break;
      }
      cur += 4 * sizeof(Word);
    }

    while (cur + sizeof(Word) <= end_card) {
      if (*reinterpret_cast<const Word*>(cur) != clean_row) {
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

  bool is_in_young(const void* p) const override;
};

#endif // SHARE_GC_TINY_TINYCARDTABLE_HPP
