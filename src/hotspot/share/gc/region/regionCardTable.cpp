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

#include "gc/region/regionCardTable.hpp"
#include "gc/region/regionHeap.inline.hpp"

bool RegionCardTable::is_in_young(const void* p) const {
  return RegionHeap::heap()->is_in_young(p);
}

CardTable::CardValue* RegionCardTable::find_first_dirty_card(CardValue* start_card,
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
    Word* cur_word = reinterpret_cast<Word*>(cur);
    if (*cur_word != (Word)clean_card_row_val()) {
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
