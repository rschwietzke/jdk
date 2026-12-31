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

#include "gc/lean/leanCardTable.hpp"
#include "gc/lean/leanHeap.hpp"
#include "memory/iterator.inline.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/prefetch.inline.hpp"

#include <string.h>

CardTable::CardValue* LeanCardTable::find_first_dirty_card(CardValue* const start_card,
                                                           CardValue* const end_card) {
  for (CardValue* cur = start_card; cur < end_card; ++cur) {
    if (is_dirty(cur)) {
      return cur;
    }
  }
  return end_card;
}

template<typename Func>
CardTable::CardValue* LeanCardTable::find_first_clean_card(CardValue* const start_card,
                                                           CardValue* const end_card,
                                                           Func& object_start) {
  for (CardValue* cur = start_card; cur < end_card; ) {
    if (is_dirty(cur)) {
      cur++;
      continue;
    }

    HeapWord* addr = addr_for(cur);
    HeapWord* obj_start_addr = object_start(addr);

    if (obj_start_addr == addr) {
      return cur;
    }

    oop obj = cast_to_oop(obj_start_addr);
    if (obj->is_objArray()) {
      return cur;
    }

    CardValue* obj_final_card = byte_for(obj_start_addr + obj->size() - 1);
    if (is_clean(obj_final_card)) {
      return obj_final_card;
    }
    cur = obj_final_card + 1;
  }
  return end_card;
}

static void scan_old_obj_with_limit(oop obj,
                                    OopIterateClosure* cl,
                                    HeapWord* start,
                                    HeapWord* end) {
  if (!obj->is_typeArray()) {
    if (PrefetchScanIntervalInBytes >= 0) {
      Prefetch::write(start, PrefetchScanIntervalInBytes);
    }
    obj->oop_iterate(cl, MemRegion(start, end));
  }
}

void LeanCardTable::scan_old_to_young_refs(LeanHeap* heap, MemRegion mr, OopIterateClosure* cl) {
  if (mr.is_empty()) {
    return;
  }

  struct {
    HeapWord* start_addr;
    HeapWord* end_addr;
  } cached_obj { nullptr, mr.start() };

  auto object_start = [&](const HeapWord* const addr) {
    if (addr < cached_obj.end_addr) {
      return cached_obj.start_addr;
    }
    HeapWord* result = heap->old_block_start(addr);
    cached_obj.start_addr = result;
    cached_obj.end_addr = result + cast_to_oop(result)->size();
    return result;
  };

  CardValue* const start_card = byte_for(mr.start());
  CardValue* const end_card = byte_for(mr.last()) + 1;

  for (CardValue* cur_card = start_card; cur_card < end_card; ) {
    CardValue* const dirty_l = find_first_dirty_card(cur_card, end_card);
    if (dirty_l == end_card) {
      return;
    }

    HeapWord* const addr_l = addr_for(dirty_l);
    HeapWord* obj_addr = object_start(addr_l);

    CardValue* const dirty_r = find_first_clean_card(dirty_l + 1, end_card, object_start);
    HeapWord* const addr_r = (dirty_r == end_card) ? mr.end() : addr_for(dirty_r);

    // Clear the scanned dirty cards; LeanMinorOldScanClosure re-dirties any
    // card whose evacuated target remains in young (To-space).
    memset(dirty_l, clean_card_val(), pointer_delta(dirty_r, dirty_l, sizeof(CardValue)));

    while (true) {
      oop obj = cast_to_oop(obj_addr);
      const bool is_obj_array = obj->is_objArray();
      HeapWord* const obj_end_addr = obj_addr + obj->size();

      if (is_obj_array) {
        scan_old_obj_with_limit(obj, cl, addr_l, addr_r);
      } else {
        scan_old_obj_with_limit(obj, cl, addr_l, obj_end_addr);
      }

      if (obj_end_addr >= addr_r) {
        cur_card = dirty_r + 1;
        break;
      }
      obj_addr = obj_end_addr;
    }
  }
}
