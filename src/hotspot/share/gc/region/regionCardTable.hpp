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

#ifndef SHARE_GC_REGION_REGIONCARDTABLE_HPP
#define SHARE_GC_REGION_REGIONCARDTABLE_HPP

#include "gc/shared/cardTable.hpp"
#include "utilities/align.hpp"

class RegionCardTable : public CardTable {
public:
  explicit RegionCardTable(MemRegion whole_heap) : CardTable(whole_heap) {}

  bool is_in_young(const void* p) const override;

  static inline bool is_dirty(const CardValue* card) {
    return *card == dirty_card_val();
  }

  static inline bool is_clean(const CardValue* card) {
    return *card == clean_card_val();
  }

  inline bool is_dirty_for_addr(const void* p) const {
    return is_dirty(byte_for_const(p));
  }

  inline void mark_card_dirty(const void* p) {
    CardValue* card = byte_for(p);
    if (*card != dirty_card_val()) {
      *card = dirty_card_val();
    }
  }

  inline void clear_region(HeapWord* start, HeapWord* end) {
    if (start < end) {
      clear_MemRegion(MemRegion(start, end));
    }
  }

  inline void dirty_region(HeapWord* start, HeapWord* end) {
    if (start < end) {
      dirty_MemRegion(MemRegion(start, end));
    }
  }

  static inline void clear_cards(CardValue* start, CardValue* end) {
    if (start < end) {
      memset(start, clean_card_val(), pointer_delta(end, start, sizeof(CardValue)));
    }
  }

  // Word-at-a-time scan to quickly skip long runs of clean cards.
  static CardValue* find_first_dirty_card(CardValue* start_card, CardValue* end_card);
};

#endif // SHARE_GC_REGION_REGIONCARDTABLE_HPP
