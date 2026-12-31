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

#ifndef SHARE_GC_LEAN_LEANCARDTABLE_HPP
#define SHARE_GC_LEAN_LEANCARDTABLE_HPP

#include "gc/shared/cardTable.hpp"
#include "memory/iterator.hpp"
#include "memory/memRegion.hpp"

class LeanHeap;

class LeanCardTable : public CardTable {
  HeapWord* _old_start;

  static CardValue* find_first_dirty_card(CardValue* start_card, CardValue* end_card);

  template<typename Func>
  CardValue* find_first_clean_card(CardValue* start_card,
                                   CardValue* end_card,
                                   Func& object_start);

public:
  LeanCardTable(MemRegion whole_heap, HeapWord* old_start)
    : CardTable(whole_heap), _old_start(old_start) {}

  static bool is_clean(const CardValue* const v) {
    return *v == clean_card_val();
  }

  static bool is_dirty(const CardValue* const v) {
    return !is_clean(v);
  }

  bool is_in_young(const void* p) const override {
    return p >= _whole_heap.start() && p < _old_start;
  }

  void inline_write_ref_field_gc(void* field) {
    *byte_for(field) = dirty_card_val();
  }

  void scan_old_to_young_refs(LeanHeap* heap, MemRegion mr, OopIterateClosure* cl);
};

#endif // SHARE_GC_LEAN_LEANCARDTABLE_HPP
