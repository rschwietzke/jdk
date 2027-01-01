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
#include "gc/lowmem/lowmemCardTable.hpp"
#include "gc/lowmem/lowmemMarkBitMap.hpp"
#include "gc/lowmem/lowmemRegionManager.hpp"
#include "gc/shared/gc_globals.hpp"
#include "logging/log.hpp"
#include "memory/memoryReserver.hpp"
#include "nmt/memTracker.hpp"
#include "runtime/interfaceSupport.inline.hpp"
#include "runtime/java.hpp"
#include "runtime/javaThread.hpp"
#include "runtime/mutexLocker.hpp"
#include "runtime/os.hpp"
#include "runtime/safepoint.hpp"
#include "utilities/align.hpp"
#include "utilities/bitMap.inline.hpp"
#include "utilities/powerOfTwo.hpp"

static constexpr size_t LowmemExpandChunkBytes = 1 * M;

LowmemRegionManager::LowmemRegionManager() :
    _reserved(),
    _granules_rs(),
    _granules(nullptr),
    _granules_low_committed_bytes(0),
    _granules_high_committed_bytes(0),
    _fast_attr(nullptr),
    _fast_attr_biased(nullptr),
    _card_table(nullptr),
    _bot(nullptr),
    _mark_bitmap(nullptr),
    _page_size(0),
    _granule_bytes(0),
    _granule_words(0),
    _log_granule_bytes(0),
    _small_granules(0),
    _medium_granules(0),
    _max_granules(0),
    _low_committed_granules(0),
    _high_committed_granules(0),
    _active_low_granules(0),
    _active_high_granules(0),
    _disclaimed_low_granules(0),
    _disclaimed_high_granules(0),
    _queued_disclaim_granules(0),
    _in_flight_disclaim_granules(0),
    _low_free_hint(0),
    _free_map(mtGC),
    _disclaimed_map(mtGC),
    _pending_disclaim_map(mtGC),
    _pending_disclaim_runs(32),
    _pending_bitmap_disclaim(false),
    _region_lock(nullptr) {}

LowmemRegionManager::~LowmemRegionManager() {
  if (_fast_attr != nullptr) {
    FREE_C_HEAP_ARRAY(_fast_attr);
    _fast_attr = nullptr;
    _fast_attr_biased = nullptr;
  }
  delete _region_lock;
  _region_lock = nullptr;
}

void LowmemRegionManager::initialize(ReservedSpace heap_rs,
                                     LowmemCardTable* card_table,
                                     LowmemBlockOffsetTable* bot,
                                     LowmemMarkBitMap* mark_bitmap) {
  _card_table = card_table;
  _bot = bot;
  _mark_bitmap = mark_bitmap;

  _page_size = os::vm_page_size();
  _granule_bytes = LowmemGranuleSize;
  _granule_words = _granule_bytes / HeapWordSize;
  _log_granule_bytes = exact_log2(_granule_bytes);
  _small_granules = (uint32_t)(LowmemSmallSize / _granule_bytes);
  _medium_granules = (uint32_t)(LowmemMediumSize / _granule_bytes);

  assert(is_aligned(heap_rs.size(), _granule_bytes), "heap size must be granule-aligned");
  _reserved = MemRegion((HeapWord*)heap_rs.base(), heap_rs.size() / HeapWordSize);
  _max_granules = (uint32_t)(heap_rs.size() >> _log_granule_bytes);

  _low_committed_granules.store_relaxed(0);
  _high_committed_granules.store_relaxed(_max_granules);

  // Reserve descriptor array virtually (two-ended commit/uncommit, 0 B RSS initially).
  size_t desc_bytes = align_up((size_t)_max_granules * sizeof(LowmemRegionDesc), _page_size);
  size_t rs_align = MAX2(_page_size, os::vm_allocation_granularity());
  _granules_rs = MemoryReserver::reserve(desc_bytes, rs_align, _page_size, mtGC);
  if (!_granules_rs.is_reserved()) {
    vm_exit_during_initialization("LowmemGC: Could not reserve granule descriptor table");
  }
  MemTracker::record_virtual_memory_tag(_granules_rs, mtGC);
  _granules = (LowmemRegionDesc*)_granules_rs.base();

  // Biased L1-resident 1-byte per granule attribute array (from TinyGC).
  _fast_attr = NEW_C_HEAP_ARRAY(uint8_t, _max_granules, mtGC);
  memset(_fast_attr, (uint8_t)LowmemAttrNotInCSet, _max_granules);
  _fast_attr_biased = _fast_attr - (uintptr_t(_reserved.start()) >> _log_granule_bytes);

  _free_map.resize(_max_granules);
  _disclaimed_map.resize(_max_granules);
  _pending_disclaim_map.resize(_max_granules);

  // Rank strictly below Mutex::nosafepoint so GC worker locks (nosafepoint)
  // and LowmemServiceThread can acquire _region_lock without rank violations.
  _region_lock = new Mutex(Mutex::nosafepoint - 1, "LowmemRegionManager_lock");

  log_debug(gc, init)("LowmemRegionManager: max=%u granules (%zuM), granule=%zuK, "
                      "small=%zuK (%u g), medium=%zuK (%u g), desc=%zuB/g",
                      _max_granules, max_capacity_bytes() / M, _granule_bytes / K,
                      small_bytes() / K, _small_granules,
                      medium_bytes() / K, _medium_granules,
                      sizeof(LowmemRegionDesc));
}

bool LowmemRegionManager::ensure_granule_descs_low(uint32_t new_low) {
  size_t needed = MIN2(align_up((size_t)new_low * sizeof(LowmemRegionDesc), _page_size),
                       _granules_rs.size());
  size_t max_low = _granules_rs.size() - _granules_high_committed_bytes;
  if (needed > max_low) {
    size_t gap = max_low - _granules_low_committed_bytes;
    if (gap > 0 && !os::commit_memory(_granules_rs.base() + _granules_low_committed_bytes,
                                      gap, _page_size, !ExecMem)) {
      return false;
    }
    _granules_low_committed_bytes = _granules_rs.size();
    _granules_high_committed_bytes = 0;
    return true;
  }
  if (needed > _granules_low_committed_bytes) {
    size_t delta = needed - _granules_low_committed_bytes;
    if (!os::commit_memory(_granules_rs.base() + _granules_low_committed_bytes,
                           delta, _page_size, !ExecMem)) {
      return false;
    }
    _granules_low_committed_bytes = needed;
  }
  return true;
}

bool LowmemRegionManager::ensure_granule_descs_high(uint32_t new_high) {
  size_t start_off = align_down((size_t)new_high * sizeof(LowmemRegionDesc), _page_size);
  size_t needed_high = _granules_rs.size() - start_off;
  if (_granules_low_committed_bytes == _granules_rs.size()) {
    return true;
  }
  size_t max_high = _granules_rs.size() - _granules_low_committed_bytes;
  if (needed_high > max_high) {
    size_t gap = max_high - _granules_high_committed_bytes;
    if (gap > 0 && !os::commit_memory(_granules_rs.base() + _granules_low_committed_bytes,
                                      gap, _page_size, !ExecMem)) {
      return false;
    }
    _granules_low_committed_bytes = _granules_rs.size();
    _granules_high_committed_bytes = 0;
    return true;
  }
  if (needed_high > _granules_high_committed_bytes) {
    size_t delta = needed_high - _granules_high_committed_bytes;
    char* start = _granules_rs.base() + _granules_rs.size() - needed_high;
    if (!os::commit_memory(start, delta, _page_size, !ExecMem)) {
      return false;
    }
    _granules_high_committed_bytes = needed_high;
  }
  return true;
}

void LowmemRegionManager::shrink_granule_descs(uint32_t new_low, uint32_t new_high) {
  size_t desired_low = MIN2(align_up((size_t)new_low * sizeof(LowmemRegionDesc), _page_size),
                            _granules_rs.size());
  size_t high_off = align_down((size_t)new_high * sizeof(LowmemRegionDesc), _page_size);
  size_t desired_high = _granules_rs.size() - high_off;

  if (desired_low + desired_high >= _granules_rs.size()) {
    return;
  }

  if (_granules_low_committed_bytes == _granules_rs.size() && _granules_high_committed_bytes == 0) {
    size_t mid_end = _granules_rs.size() - desired_high;
    if (mid_end > desired_low) {
      os::uncommit_memory(_granules_rs.base() + desired_low, mid_end - desired_low, !ExecMem);
      _granules_low_committed_bytes = desired_low;
      _granules_high_committed_bytes = desired_high;
    }
    return;
  }

  if (desired_low < _granules_low_committed_bytes) {
    size_t delta = _granules_low_committed_bytes - desired_low;
    os::uncommit_memory(_granules_rs.base() + desired_low, delta, !ExecMem);
    _granules_low_committed_bytes = desired_low;
  }
  if (desired_high < _granules_high_committed_bytes) {
    size_t delta = _granules_high_committed_bytes - desired_high;
    char* start = _granules_rs.base() + _granules_rs.size() - _granules_high_committed_bytes;
    os::uncommit_memory(start, delta, !ExecMem);
    _granules_high_committed_bytes = desired_high;
  }
}

bool LowmemRegionManager::expand_low_to_locked(uint32_t target_low) {
  uint32_t old_low = _low_committed_granules.load_relaxed();
  uint32_t hi = _high_committed_granules.load_relaxed();
  if (target_low <= old_low) {
    return true;
  }
  if (target_low > hi) {
    return false;
  }

  if (!ensure_granule_descs_low(target_low)) {
    return false;
  }

  char* commit_addr = (char*)granule_to_addr(old_low);
  size_t commit_bytes = (size_t)(target_low - old_low) * _granule_bytes;
  if (!os::commit_memory(commit_addr, commit_bytes, _page_size, !ExecMem)) {
    return false;
  }

  HeapWord* new_low_end = granule_to_addr(target_low);
  if (!_card_table->ensure_committed_low(new_low_end)) {
    os::uncommit_memory(commit_addr, commit_bytes, !ExecMem);
    return false;
  }
  if (!_bot->resize((size_t)target_low * _granule_bytes)) {
    os::uncommit_memory(commit_addr, commit_bytes, !ExecMem);
    return false;
  }

  for (uint32_t i = old_low; i < target_low; i++) {
    _granules[i].init_as_free(i, granule_to_addr(i), _granule_words);
    _free_map.set_bit(i);
    _disclaimed_map.set_bit(i);
    _fast_attr[i] = (uint8_t)LowmemAttrNotInCSet;
  }
  _disclaimed_low_granules += (target_low - old_low);
  _low_committed_granules.release_store(target_low);
  return true;
}

bool LowmemRegionManager::expand_high_to_locked(uint32_t target_high) {
  uint32_t old_high = _high_committed_granules.load_relaxed();
  uint32_t lo = _low_committed_granules.load_relaxed();
  if (target_high >= old_high) {
    return true;
  }
  if (target_high < lo) {
    return false;
  }

  if (!ensure_granule_descs_high(target_high)) {
    return false;
  }

  char* commit_addr = (char*)granule_to_addr(target_high);
  size_t commit_bytes = (size_t)(old_high - target_high) * _granule_bytes;
  if (!os::commit_memory(commit_addr, commit_bytes, _page_size, !ExecMem)) {
    return false;
  }

  if (!_card_table->ensure_committed_high(granule_to_addr(target_high))) {
    os::uncommit_memory(commit_addr, commit_bytes, !ExecMem);
    return false;
  }

  for (uint32_t i = target_high; i < old_high; i++) {
    _granules[i].init_as_free(i, granule_to_addr(i), _granule_words);
    _free_map.set_bit(i);
    _disclaimed_map.set_bit(i);
    _fast_attr[i] = (uint8_t)LowmemAttrNotInCSet;
  }
  _disclaimed_high_granules += (old_high - target_high);
  _high_committed_granules.release_store(target_high);
  return true;
}

bool LowmemRegionManager::commit_initial_low(size_t initial_bytes) {
  if (initial_bytes == 0) {
    return true;
  }
  uint32_t granules = (uint32_t)MIN2<size_t>(align_up(initial_bytes, _granule_bytes) >> _log_granule_bytes,
                                             _max_granules);
  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
  return expand_low_to_locked(granules);
}

void LowmemRegionManager::update_low_free_hint_locked(uint32_t freed_idx) {
  if (freed_idx < _low_free_hint) {
    _low_free_hint = freed_idx;
  }
}

uint32_t LowmemRegionManager::find_low_free_run_locked(uint32_t num_granules, bool warm_only) {
  uint32_t limit = _low_committed_granules.load_relaxed();
  if (num_granules == 0 || limit < num_granules) {
    return LowmemRegionDesc::InvalidIndex;
  }

  uint32_t cur = _low_free_hint;
  uint32_t first_candidate_hint = limit;
  bool seen_pending = false;

  while (cur + num_granules <= limit) {
    BitMap::idx_t next_free = _free_map.find_first_set_bit(cur, limit);
    if (next_free >= limit) {
      break;
    }
    uint32_t start = (uint32_t)next_free;
    if (first_candidate_hint == limit) {
      first_candidate_hint = start;
    }
    BitMap::idx_t next_used = _free_map.find_first_clear_bit(start, limit);
    uint32_t run_end = (uint32_t)next_used;

    if (run_end - start >= num_granules) {
      if (!warm_only) {
        if (!seen_pending && first_candidate_hint < limit) {
          _low_free_hint = first_candidate_hint;
        }
        return start;
      }
      // Search inside [start, run_end) for a contiguous all-warm subrun.
      uint32_t w = start;
      while (w + num_granules <= run_end) {
        BitMap::idx_t next_warm = _disclaimed_map.find_first_clear_bit(w, run_end);
        if (next_warm >= run_end) {
          break;
        }
        uint32_t ws = (uint32_t)next_warm;
        BitMap::idx_t next_cold = _disclaimed_map.find_first_set_bit(ws, run_end);
        uint32_t we = (uint32_t)next_cold;
        if (we - ws >= num_granules) {
          return ws;
        }
        w = we + 1;
      }
    }
    cur = run_end + 1;
  }

  // Only advance hint if no pending-disclaim low granules exist below it.
  if (!warm_only && _queued_disclaim_granules == 0 && _in_flight_disclaim_granules.load_relaxed() == 0) {
    _low_free_hint = (first_candidate_hint < limit) ? first_candidate_hint : limit;
  }
  return LowmemRegionDesc::InvalidIndex;
}

uint32_t LowmemRegionManager::find_high_best_fit_locked(uint32_t num_granules, bool warm_only) {
  uint32_t hi = _high_committed_granules.load_relaxed();
  if (num_granules == 0 || _max_granules - hi < num_granules) {
    return LowmemRegionDesc::InvalidIndex;
  }

  uint32_t best_start = LowmemRegionDesc::InvalidIndex;
  uint32_t best_len = UINT32_MAX;

  uint32_t cur = hi;
  while (cur + num_granules <= _max_granules) {
    BitMap::idx_t next_free = _free_map.find_first_set_bit(cur, _max_granules);
    if (next_free >= _max_granules) {
      break;
    }
    uint32_t start = (uint32_t)next_free;
    BitMap::idx_t next_used = _free_map.find_first_clear_bit(start, _max_granules);
    uint32_t run_end = (uint32_t)next_used;

    if (run_end - start >= num_granules) {
      if (!warm_only) {
        uint32_t len = run_end - start;
        if (len < best_len) {
          best_len = len;
          // Allocate from the high end of the run to keep lower edge contiguous.
          best_start = run_end - num_granules;
          if (len == num_granules) {
            return best_start;
          }
        }
      } else {
        uint32_t w = start;
        while (w + num_granules <= run_end) {
          BitMap::idx_t next_warm = _disclaimed_map.find_first_clear_bit(w, run_end);
          if (next_warm >= run_end) {
            break;
          }
          uint32_t ws = (uint32_t)next_warm;
          BitMap::idx_t next_cold = _disclaimed_map.find_first_set_bit(ws, run_end);
          uint32_t we = (uint32_t)next_cold;
          uint32_t wlen = we - ws;
          if (wlen >= num_granules && wlen < best_len) {
            best_len = wlen;
            best_start = we - num_granules;
            if (wlen == num_granules) {
              return best_start;
            }
          }
          w = we + 1;
        }
      }
    }
    cur = run_end + 1;
  }
  return best_start;
}

bool LowmemRegionManager::rescue_queued_pending_locked(bool high_arena) {
  if (_pending_disclaim_runs.is_empty()) {
    return false;
  }
  uint32_t low_lim = _low_committed_granules.load_relaxed();
  bool rescued = false;
  int write_idx = 0;
  for (int i = 0; i < _pending_disclaim_runs.length(); i++) {
    LowmemDisclaimRun run = _pending_disclaim_runs.at(i);
    bool run_is_high = (run.start_granule >= low_lim);
    if (run_is_high == high_arena) {
      _pending_disclaim_map.clear_range(run.start_granule, run.start_granule + run.count);
      _free_map.set_range(run.start_granule, run.start_granule + run.count);
      // Still warm (not yet madvise'd), so _disclaimed_map stays clear.
      assert(_queued_disclaim_granules >= run.count, "queued count underflow");
      _queued_disclaim_granules -= run.count;
      if (!high_arena) {
        update_low_free_hint_locked(run.start_granule);
      }
      rescued = true;
    } else {
      _pending_disclaim_runs.at_put(write_idx++, run);
    }
  }
  _pending_disclaim_runs.trunc_to(write_idx);
  return rescued;
}

void LowmemRegionManager::claim_granules_locked(uint32_t start, uint32_t count, bool is_high) {
  _free_map.clear_range(start, start + count);
  uint32_t disc_cleared = (uint32_t)_disclaimed_map.count_one_bits(start, start + count);
  if (disc_cleared > 0) {
    _disclaimed_map.clear_range(start, start + count);
    if (is_high) {
      assert(_disclaimed_high_granules >= disc_cleared, "underflow");
      _disclaimed_high_granules -= disc_cleared;
    } else {
      assert(_disclaimed_low_granules >= disc_cleared, "underflow");
      _disclaimed_low_granules -= disc_cleared;
    }
  }
  if (is_high) {
    _active_high_granules += count;
  } else {
    _active_low_granules += count;
  }
}

LowmemRegionDesc* LowmemRegionManager::allocate_small_region(LowmemRegionDesc::Generation gen) {
  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
  const uint32_t need = _small_granules;

  uint32_t start = find_low_free_run_locked(need, true /* warm_only */);
  if (start == LowmemRegionDesc::InvalidIndex) {
    start = find_low_free_run_locked(need, false);
  }
  if (start == LowmemRegionDesc::InvalidIndex && rescue_queued_pending_locked(false)) {
    start = find_low_free_run_locked(need, false);
  }
  if (start == LowmemRegionDesc::InvalidIndex) {
    uint32_t old_low = _low_committed_granules.load_relaxed();
    uint32_t trailing_free = 0;
    while (trailing_free < need && old_low > trailing_free &&
           _free_map.at(old_low - 1 - trailing_free)) {
      trailing_free++;
    }
    uint32_t add = need - trailing_free;
    uint32_t chunk = (uint32_t)MAX2<size_t>(add, LowmemExpandChunkBytes >> _log_granule_bytes);
    uint32_t hi = _high_committed_granules.load_relaxed();
    if (old_low + add > hi) {
      return nullptr;
    }
    uint32_t target = MIN2(old_low + chunk, hi);
    if (!expand_low_to_locked(target)) {
      if (target == old_low + add || !expand_low_to_locked(old_low + add)) {
        return nullptr;
      }
    }
    start = old_low - trailing_free;
  }

  claim_granules_locked(start, need, false /* is_high */);
  LowmemRegionDesc* head = &_granules[start];
  head->init_as_head(LowmemRegionDesc::Small, gen, need, _granule_words);
  for (uint32_t i = 1; i < need; i++) {
    _granules[start + i].init_as_continuation(start, _granule_words);
  }
  _card_table->clear_range(head->bottom(), head->end());
  clear_region_fast_attr(head);
  return head;
}

LowmemRegionDesc* LowmemRegionManager::allocate_medium_region(LowmemRegionDesc::Generation gen) {
  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
  const uint32_t need = _medium_granules;

  uint32_t start = find_low_free_run_locked(need, true /* warm_only */);
  if (start == LowmemRegionDesc::InvalidIndex) {
    start = find_low_free_run_locked(need, false);
  }
  if (start == LowmemRegionDesc::InvalidIndex && rescue_queued_pending_locked(false)) {
    start = find_low_free_run_locked(need, false);
  }
  if (start == LowmemRegionDesc::InvalidIndex) {
    uint32_t old_low = _low_committed_granules.load_relaxed();
    uint32_t trailing_free = 0;
    while (trailing_free < need && old_low > trailing_free &&
           _free_map.at(old_low - 1 - trailing_free)) {
      trailing_free++;
    }
    uint32_t add = need - trailing_free;
    uint32_t hi = _high_committed_granules.load_relaxed();
    if (old_low + add > hi) {
      return nullptr;
    }
    if (!expand_low_to_locked(old_low + add)) {
      return nullptr;
    }
    start = old_low - trailing_free;
  }

  claim_granules_locked(start, need, false /* is_high */);
  LowmemRegionDesc* head = &_granules[start];
  head->init_as_head(LowmemRegionDesc::Medium, gen, need, _granule_words);
  for (uint32_t i = 1; i < need; i++) {
    _granules[start + i].init_as_continuation(start, _granule_words);
  }
  _card_table->clear_range(head->bottom(), head->end());
  clear_region_fast_attr(head);
  return head;
}

LowmemRegionDesc* LowmemRegionManager::allocate_large_region(size_t word_size,
                                                             LowmemRegionDesc::Generation gen) {
  size_t obj_bytes = word_size * HeapWordSize;
  uint32_t need = (uint32_t)(align_up(obj_bytes, _granule_bytes) >> _log_granule_bytes);
  if (need == 0 || need > _max_granules) {
    return nullptr;
  }

  LowmemRegionDesc* head = nullptr;
  {
    MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
    uint32_t start = find_high_best_fit_locked(need, true /* warm_only */);
    if (start == LowmemRegionDesc::InvalidIndex) {
      start = find_high_best_fit_locked(need, false);
    }
    if (start == LowmemRegionDesc::InvalidIndex && rescue_queued_pending_locked(true)) {
      start = find_high_best_fit_locked(need, false);
    }
    if (start == LowmemRegionDesc::InvalidIndex) {
      uint32_t old_high = _high_committed_granules.load_relaxed();
      uint32_t leading_free = 0;
      while (leading_free < need && old_high + leading_free < _max_granules &&
             _free_map.at(old_high + leading_free)) {
        leading_free++;
      }
      uint32_t add = need - leading_free;
      uint32_t lo = _low_committed_granules.load_relaxed();
      if (old_high < lo + add) {
        return nullptr;
      }
      if (!expand_high_to_locked(old_high - add)) {
        return nullptr;
      }
      start = old_high - add;
    }

    claim_granules_locked(start, need, true /* is_high */);
    head = &_granules[start];
    head->init_as_head(LowmemRegionDesc::Large, gen, need, _granule_words);
    head->set_top(head->bottom() + word_size);
    for (uint32_t i = 1; i < need; i++) {
      _granules[start + i].init_as_continuation(start, _granule_words);
    }
    clear_region_fast_attr(head);
    // Deliberately do NOT touch high-end card table here: primitive Large arrays
    // keep their card pages at 0 bytes physical RSS.
  }

  // Immediately disclaim unused trailing 4 KB pages above top (from RegionGC).
  disclaim_tail_pages(head);
  return head;
}

LowmemRegionDesc* LowmemRegionManager::allocate_archive_small_region_at(uint32_t start_granule) {
  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
  const uint32_t need = _small_granules;
  uint32_t target_low = start_granule + need;
  if (target_low > _high_committed_granules.load_relaxed()) {
    return nullptr;
  }
  if (target_low > _low_committed_granules.load_relaxed()) {
    if (!expand_low_to_locked(target_low)) {
      return nullptr;
    }
  }
  for (uint32_t i = 0; i < need; i++) {
    if (!_free_map.at(start_granule + i)) {
      return nullptr;
    }
  }
  claim_granules_locked(start_granule, need, false /* is_high */);
  LowmemRegionDesc* head = &_granules[start_granule];
  head->init_as_head(LowmemRegionDesc::Small, LowmemRegionDesc::Old, need, _granule_words);
  head->set_archive(true);
  for (uint32_t i = 1; i < need; i++) {
    _granules[start_granule + i].init_as_continuation(start_granule, _granule_words);
  }
  _card_table->clear_range(head->bottom(), head->end());
  clear_region_fast_attr(head);
  return head;
}

uint32_t LowmemRegionManager::count_contiguous_low_runs(uint32_t run_len) const {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");
  if (run_len == 0) {
    return 0;
  }
  uint32_t total = 0;
  uint32_t low_lim = _low_committed_granules.load_relaxed();
  uint32_t cur = 0;
  while (cur + run_len <= low_lim) {
    BitMap::idx_t next_free = _free_map.find_first_set_bit(cur, low_lim);
    if (next_free >= low_lim) {
      break;
    }
    uint32_t start = (uint32_t)next_free;
    BitMap::idx_t next_used = _free_map.find_first_clear_bit(start, low_lim);
    uint32_t run_end = (uint32_t)next_used;
    total += (run_end - start) / run_len;
    cur = run_end + 1;
  }
  // Account for trailing free granules merging with uncommitted middle gap.
  uint32_t trailing = 0;
  while (low_lim > trailing && _free_map.at(low_lim - 1 - trailing)) {
    trailing++;
  }
  uint32_t middle = uncommitted_middle_granules();
  uint32_t rem = trailing % run_len;
  if (rem + middle >= run_len) {
    total += (rem + middle) / run_len;
  } else {
    total += middle / run_len;
  }
  return total;
}

bool LowmemRegionManager::has_contiguous_high_run(uint32_t run_len) const {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");
  if (run_len == 0) {
    return true;
  }
  uint32_t hi = _high_committed_granules.load_relaxed();
  uint32_t cur = hi;
  while (cur + run_len <= _max_granules) {
    BitMap::idx_t next_free = _free_map.find_first_set_bit(cur, _max_granules);
    if (next_free >= _max_granules) {
      break;
    }
    uint32_t start = (uint32_t)next_free;
    BitMap::idx_t next_used = _free_map.find_first_clear_bit(start, _max_granules);
    uint32_t run_end = (uint32_t)next_used;
    if (run_end - start >= run_len) {
      return true;
    }
    cur = run_end + 1;
  }
  uint32_t leading = 0;
  while (hi + leading < _max_granules && _free_map.at(hi + leading)) {
    leading++;
  }
  return (leading + uncommitted_middle_granules()) >= run_len;
}

void LowmemRegionManager::disclaim_byte_range(char* start, char* end) {
  if (!LowmemReturnMemoryToOS) {
    return;
  }
  char* aligned_start = align_up(start, _page_size);
  char* aligned_end   = align_down(end, _page_size);
  if (aligned_end > aligned_start) {
    os::disclaim_memory(aligned_start, pointer_delta(aligned_end, aligned_start, 1));
  }
}

void LowmemRegionManager::disclaim_tail_pages(LowmemRegionDesc* r) {
  if (!LowmemReturnMemoryToOS) {
    return;
  }
  disclaim_byte_range((char*)r->top(), (char*)r->end());
}

void LowmemRegionManager::free_region_at_safepoint(LowmemRegionDesc* r, bool disclaim_now) {
  assert(SafepointSynchronize::is_at_safepoint(), "safepoint only");
  assert(r->is_allocated() && !r->is_archive() && !r->is_pinned(), "cannot free region");

  uint32_t start = r->index();
  uint32_t count = r->num_granules();
  bool is_high = r->is_large();

  if (!is_high || r->is_large_pointer_bearing()) {
    _card_table->clear_range(r->bottom(), r->end());
  }
  clear_region_fast_attr(r);

  uint64_t now_ns = (uint64_t)os::javaTimeNanos();
  for (uint32_t i = 0; i < count; i++) {
    _granules[start + i].init_as_free(start + i, granule_to_addr(start + i), _granule_words);
    _granules[start + i].set_freed_time_ns(now_ns);
  }

  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
  if (is_high) {
    assert(_active_high_granules >= count, "high active underflow");
    _active_high_granules -= count;
  } else {
    assert(_active_low_granules >= count, "low active underflow");
    _active_low_granules -= count;
    update_low_free_hint_locked(start);
  }
  _free_map.set_range(start, start + count);
  if (disclaim_now && LowmemReturnMemoryToOS) {
    disclaim_byte_range((char*)granule_to_addr(start), (char*)granule_to_addr(start + count));
    _disclaimed_map.set_range(start, start + count);
    if (is_high) {
      _disclaimed_high_granules += count;
    } else {
      _disclaimed_low_granules += count;
    }
  }
}

void LowmemRegionManager::free_regions_batched(const GrowableArrayView<LowmemRegionDesc*>& regions,
                                               uint32_t keep_warm_low_granules,
                                               uint32_t keep_warm_high_granules,
                                               bool queue_post_safepoint) {
  assert(SafepointSynchronize::is_at_safepoint(), "safepoint only");
  if (regions.is_empty()) {
    return;
  }

  uint64_t now_ns = (uint64_t)os::javaTimeNanos();
  uint32_t freed_low = 0;
  uint32_t freed_high = 0;

  {
    MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
    for (int i = 0; i < regions.length(); i++) {
      LowmemRegionDesc* r = regions.at(i);
      assert(r->is_allocated() && !r->is_archive() && !r->is_pinned(), "cannot free region");
      uint32_t start = r->index();
      uint32_t count = r->num_granules();
      bool is_high = r->is_large();

      if (!is_high || r->is_large_pointer_bearing()) {
        _card_table->clear_range(r->bottom(), r->end());
      }
      clear_region_fast_attr(r);

      for (uint32_t g = 0; g < count; g++) {
        _granules[start + g].init_as_free(start + g, granule_to_addr(start + g), _granule_words);
        _granules[start + g].set_freed_time_ns(now_ns);
      }

      _free_map.set_range(start, start + count);
      if (is_high) {
        freed_high += count;
      } else {
        freed_low += count;
        update_low_free_hint_locked(start);
      }
    }

    assert(_active_low_granules >= freed_low && _active_high_granules >= freed_high, "active underflow");
    _active_low_granules -= freed_low;
    _active_high_granules -= freed_high;

    if (!LowmemReturnMemoryToOS) {
      return;
    }

    auto process_arena = [&](uint32_t arena_start, uint32_t arena_end,
                             uint32_t keep_warm, bool is_high) {
      if (arena_start >= arena_end) {
        return;
      }
      // Count warm free granules in this arena; keep lowest-index warm in low
      // arena and highest-index warm in high arena; disclaim or queue excess.
      uint32_t warm_seen = 0;
      if (!is_high) {
        uint32_t cur = arena_start;
        while (cur < arena_end) {
          BitMap::idx_t nf = _free_map.find_first_set_bit(cur, arena_end);
          if (nf >= arena_end) break;
          uint32_t s = (uint32_t)nf;
          BitMap::idx_t nu = _free_map.find_first_clear_bit(s, arena_end);
          uint32_t e = (uint32_t)nu;

          // Walk warm subruns in [s, e).
          uint32_t w = s;
          while (w < e) {
            BitMap::idx_t nw = _disclaimed_map.find_first_clear_bit(w, e);
            if (nw >= e) break;
            uint32_t ws = (uint32_t)nw;
            BitMap::idx_t nc = _disclaimed_map.find_first_set_bit(ws, e);
            uint32_t we = (uint32_t)nc;

            uint32_t wlen = we - ws;
            if (warm_seen >= keep_warm) {
              if (queue_post_safepoint) {
                _free_map.clear_range(ws, we);
                _pending_disclaim_map.set_range(ws, we);
                _pending_disclaim_runs.append(LowmemDisclaimRun{ws, wlen});
                _queued_disclaim_granules += wlen;
              } else {
                disclaim_byte_range((char*)granule_to_addr(ws), (char*)granule_to_addr(we));
                _disclaimed_map.set_range(ws, we);
                _disclaimed_low_granules += wlen;
              }
            } else if (warm_seen + wlen > keep_warm) {
              uint32_t skip = keep_warm - warm_seen;
              uint32_t ds = ws + skip;
              uint32_t dlen = we - ds;
              warm_seen = keep_warm;
              if (queue_post_safepoint) {
                _free_map.clear_range(ds, we);
                _pending_disclaim_map.set_range(ds, we);
                _pending_disclaim_runs.append(LowmemDisclaimRun{ds, dlen});
                _queued_disclaim_granules += dlen;
              } else {
                disclaim_byte_range((char*)granule_to_addr(ds), (char*)granule_to_addr(we));
                _disclaimed_map.set_range(ds, we);
                _disclaimed_low_granules += dlen;
              }
            } else {
              warm_seen += wlen;
            }
            w = we;
          }
          cur = e;
        }
      } else {
        // High arena: scan from high end downward to retain highest-index warm runs.
        uint32_t g = arena_end;
        while (g > arena_start) {
          g--;
          if (!_free_map.at(g) || _disclaimed_map.at(g)) {
            continue;
          }
          // Found warm granule; extend run downward.
          uint32_t run_end = g + 1;
          while (g > arena_start && _free_map.at(g - 1) && !_disclaimed_map.at(g - 1)) {
            g--;
          }
          uint32_t run_start = g;
          uint32_t wlen = run_end - run_start;
          if (warm_seen >= keep_warm) {
            if (queue_post_safepoint) {
              _free_map.clear_range(run_start, run_end);
              _pending_disclaim_map.set_range(run_start, run_end);
              _pending_disclaim_runs.append(LowmemDisclaimRun{run_start, wlen});
              _queued_disclaim_granules += wlen;
            } else {
              disclaim_byte_range((char*)granule_to_addr(run_start), (char*)granule_to_addr(run_end));
              _disclaimed_map.set_range(run_start, run_end);
              _disclaimed_high_granules += wlen;
            }
          } else if (warm_seen + wlen > keep_warm) {
            uint32_t keep_here = keep_warm - warm_seen;
            uint32_t de = run_end - keep_here;
            uint32_t dlen = de - run_start;
            warm_seen = keep_warm;
            if (queue_post_safepoint) {
              _free_map.clear_range(run_start, de);
              _pending_disclaim_map.set_range(run_start, de);
              _pending_disclaim_runs.append(LowmemDisclaimRun{run_start, dlen});
              _queued_disclaim_granules += dlen;
            } else {
              disclaim_byte_range((char*)granule_to_addr(run_start), (char*)granule_to_addr(de));
              _disclaimed_map.set_range(run_start, de);
              _disclaimed_high_granules += dlen;
            }
          } else {
            warm_seen += wlen;
          }
        }
      }
    };

    process_arena(0, _low_committed_granules.load_relaxed(), keep_warm_low_granules, false);
    process_arena(_high_committed_granules.load_relaxed(), _max_granules, keep_warm_high_granules, true);
  }
}

void LowmemRegionManager::reclaim_queued_pending_at_safepoint() {
  assert(SafepointSynchronize::is_at_safepoint(), "safepoint only");
  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
  rescue_queued_pending_locked(false);
  rescue_queued_pending_locked(true);
}

void LowmemRegionManager::drain_pending_disclaim(bool allow_safepoint_block) {
  if (!LowmemReturnMemoryToOS) {
    return;
  }

  bool do_bitmap = _pending_bitmap_disclaim.compare_set(true, false, memory_order_acq_rel);

  GrowableArrayCHeap<LowmemDisclaimRun, mtGC> local_runs(16);
  uint32_t moved = 0;
  {
    MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
    if (!_pending_disclaim_runs.is_empty()) {
      for (int i = 0; i < _pending_disclaim_runs.length(); i++) {
        LowmemDisclaimRun run = _pending_disclaim_runs.at(i);
        local_runs.append(run);
        moved += run.count;
      }
      _pending_disclaim_runs.clear();
      assert(_queued_disclaim_granules >= moved, "queued underflow");
      _queued_disclaim_granules -= moved;
      // Track in-flight granules so available_granules() NEVER overcounts them
      // if a safepoint GC runs while we execute madvise inside ThreadBlockInVM!
      _in_flight_disclaim_granules.add_then_fetch(moved, memory_order_acq_rel);
    }
  }

  if (!do_bitmap && local_runs.is_empty()) {
    return;
  }

  auto execute_madvise = [&]() {
    if (do_bitmap) {
      _mark_bitmap->disclaim_after_gc();
    }
    for (int i = 0; i < local_runs.length(); i++) {
      LowmemDisclaimRun run = local_runs.at(i);
      disclaim_byte_range((char*)granule_to_addr(run.start_granule),
                          (char*)granule_to_addr(run.start_granule + run.count));
    }
  };

  // Run madvise in _thread_blocked on JavaThreads so safepoints NEVER stall (TTSP fix!).
  if (allow_safepoint_block && Thread::current()->is_Java_thread()) {
    ThreadBlockInVM tbivm(JavaThread::current());
    execute_madvise();
  } else {
    execute_madvise();
  }

  if (!local_runs.is_empty()) {
    MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
    uint32_t low_lim = _low_committed_granules.load_relaxed();
    for (int i = 0; i < local_runs.length(); i++) {
      LowmemDisclaimRun run = local_runs.at(i);
      uint32_t s = run.start_granule;
      uint32_t e = s + run.count;
      _pending_disclaim_map.clear_range(s, e);
      _free_map.set_range(s, e);
      _disclaimed_map.set_range(s, e);
      if (s < low_lim) {
        _disclaimed_low_granules += run.count;
        update_low_free_hint_locked(s);
      } else {
        _disclaimed_high_granules += run.count;
      }
    }
    _in_flight_disclaim_granules.sub_then_fetch(moved, memory_order_acq_rel);
  }
}

uint32_t LowmemRegionManager::disclaim_expired_warm_granules(uint64_t max_age_ns,
                                                             uint32_t max_granules_per_tick) {
  if (!LowmemReturnMemoryToOS || max_granules_per_tick == 0) {
    return 0;
  }

  GrowableArrayCHeap<LowmemDisclaimRun, mtGC> runs(16);
  uint32_t checked_out = 0;
  uint64_t now_ns = (uint64_t)os::javaTimeNanos();

  {
    if (!_region_lock->try_lock_without_rank_check()) {
      return 0;
    }

    auto collect_expired = [&](uint32_t start_g, uint32_t end_g) {
      uint32_t g = start_g;
      while (g < end_g && checked_out < max_granules_per_tick) {
        if (!_free_map.at(g) || _disclaimed_map.at(g)) {
          g++;
          continue;
        }
        uint64_t freed_ns = _granules[g].freed_time_ns();
        if (max_age_ns > 0 && freed_ns > 0 && now_ns > freed_ns && (now_ns - freed_ns) < max_age_ns) {
          g++;
          continue;
        }
        uint32_t rs = g;
        while (g < end_g && checked_out + (g - rs) < max_granules_per_tick &&
               _free_map.at(g) && !_disclaimed_map.at(g)) {
          uint64_t fn = _granules[g].freed_time_ns();
          if (max_age_ns > 0 && fn > 0 && now_ns > fn && (now_ns - fn) < max_age_ns) {
            break;
          }
          g++;
        }
        uint32_t cnt = g - rs;
        if (cnt > 0) {
          _free_map.clear_range(rs, g);
          runs.append(LowmemDisclaimRun{rs, cnt});
          checked_out += cnt;
        }
      }
    };

    collect_expired(0, _low_committed_granules.load_relaxed());
    collect_expired(_high_committed_granules.load_relaxed(), _max_granules);

    if (checked_out > 0) {
      _in_flight_disclaim_granules.add_then_fetch(checked_out, memory_order_acq_rel);
    }
    _region_lock->unlock();
  }

  if (checked_out == 0) {
    return 0;
  }

  // Perform madvise completely outside _region_lock (safe: _in_flight_disclaim_granules
  // prevents GC from counting checked-out granules as available!).
  for (int i = 0; i < runs.length(); i++) {
    LowmemDisclaimRun run = runs.at(i);
    disclaim_byte_range((char*)granule_to_addr(run.start_granule),
                        (char*)granule_to_addr(run.start_granule + run.count));
  }

  {
    MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
    uint32_t low_lim = _low_committed_granules.load_relaxed();
    for (int i = 0; i < runs.length(); i++) {
      LowmemDisclaimRun run = runs.at(i);
      uint32_t s = run.start_granule;
      uint32_t e = s + run.count;
      _free_map.set_range(s, e);
      _disclaimed_map.set_range(s, e);
      if (s < low_lim) {
        _disclaimed_low_granules += run.count;
        update_low_free_hint_locked(s);
      } else {
        _disclaimed_high_granules += run.count;
      }
    }
    _in_flight_disclaim_granules.sub_then_fetch(checked_out, memory_order_acq_rel);
  }
  return checked_out;
}

void LowmemRegionManager::disclaim_all_warm_granules_at_safepoint() {
  assert(SafepointSynchronize::is_at_safepoint(), "safepoint only");
  if (!LowmemReturnMemoryToOS) {
    return;
  }

  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
  rescue_queued_pending_locked(false);
  rescue_queued_pending_locked(true);

  auto disclaim_range = [&](uint32_t start_g, uint32_t end_g, bool is_high) {
    uint32_t g = start_g;
    while (g < end_g) {
      if (!_free_map.at(g) || _disclaimed_map.at(g)) {
        g++;
        continue;
      }
      uint32_t rs = g;
      while (g < end_g && _free_map.at(g) && !_disclaimed_map.at(g)) {
        g++;
      }
      uint32_t cnt = g - rs;
      disclaim_byte_range((char*)granule_to_addr(rs), (char*)granule_to_addr(g));
      _disclaimed_map.set_range(rs, g);
      if (is_high) {
        _disclaimed_high_granules += cnt;
      } else {
        _disclaimed_low_granules += cnt;
      }
    }
  };

  disclaim_range(0, _low_committed_granules.load_relaxed(), false);
  disclaim_range(_high_committed_granules.load_relaxed(), _max_granules, true);
}

bool LowmemRegionManager::shrink_committed_frontiers(size_t min_heap_bytes) {
  assert(SafepointSynchronize::is_at_safepoint(), "safepoint only");
  if (!LowmemReturnMemoryToOS) {
    return false;
  }
  // Do not uncommit ranges while another thread has checked-out granules in flight.
  if (_in_flight_disclaim_granules.load_acquire() > 0) {
    return false;
  }

  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
  uint32_t old_low  = _low_committed_granules.load_relaxed();
  uint32_t old_high = _high_committed_granules.load_relaxed();

  uint32_t min_total_granules = (uint32_t)(align_up(min_heap_bytes, _granule_bytes) >> _log_granule_bytes);
  uint32_t high_count = _max_granules - old_high;

  // 1. Find lowest safe new_low: keep all active or warm low granules, and respect MinHeapSize.
  uint32_t new_low = old_low;
  while (new_low > 0) {
    uint32_t g = new_low - 1;
    if (!_free_map.at(g) || !_disclaimed_map.at(g)) {
      break;
    }
    if (new_low - 1 + high_count < min_total_granules) {
      break;
    }
    new_low--;
  }

  // 2. Find highest safe new_high: keep all active or warm high granules, and respect MinHeapSize.
  uint32_t new_high = old_high;
  while (new_high < _max_granules) {
    if (!_free_map.at(new_high) || !_disclaimed_map.at(new_high)) {
      break;
    }
    if (new_low + (_max_granules - (new_high + 1)) < min_total_granules) {
      break;
    }
    new_high++;
  }

  bool shrunk = false;

  if (new_low < old_low) {
    uint32_t delta = old_low - new_low;
    char* uncommit_addr = (char*)granule_to_addr(new_low);
    size_t uncommit_bytes = (size_t)delta * _granule_bytes;
    os::uncommit_memory(uncommit_addr, uncommit_bytes, !ExecMem);
    _free_map.clear_range(new_low, old_low);
    _disclaimed_map.clear_range(new_low, old_low);
    assert(_disclaimed_low_granules >= delta, "low disclaimed underflow");
    _disclaimed_low_granules -= delta;
    _low_committed_granules.release_store(new_low);
    if (_low_free_hint > new_low) {
      _low_free_hint = new_low;
    }
    _card_table->shrink_low_to(granule_to_addr(new_low));
    _bot->resize((size_t)new_low * _granule_bytes);
    shrunk = true;
  }

  if (new_high > old_high) {
    uint32_t delta = new_high - old_high;
    char* uncommit_addr = (char*)granule_to_addr(old_high);
    size_t uncommit_bytes = (size_t)delta * _granule_bytes;
    os::uncommit_memory(uncommit_addr, uncommit_bytes, !ExecMem);
    _free_map.clear_range(old_high, new_high);
    _disclaimed_map.clear_range(old_high, new_high);
    assert(_disclaimed_high_granules >= delta, "high disclaimed underflow");
    _disclaimed_high_granules -= delta;
    _high_committed_granules.release_store(new_high);
    _card_table->shrink_high_to(granule_to_addr(new_high));
    shrunk = true;
  }

  if (shrunk) {
    shrink_granule_descs(new_low, new_high);
    _mark_bitmap->shrink_committed((size_t)new_low * _granule_bytes,
                                   (size_t)(_max_granules - new_high) * _granule_bytes);
    log_debug(gc, heap)("LowmemGC shrunk frontiers: low %u->%u (%zuM), high %u->%u (%zuM)",
                        old_low, new_low, ((size_t)new_low * _granule_bytes) / M,
                        old_high, new_high, ((size_t)(_max_granules - new_high) * _granule_bytes) / M);
  }
  return shrunk;
}

void LowmemRegionManager::reassign_granule_range_as_head(uint32_t start, uint32_t count,
                                                         LowmemRegionDesc::SizeClass sc,
                                                         LowmemRegionDesc::Generation gen) {
  assert(SafepointSynchronize::is_at_safepoint(), "safepoint only");
  bool is_high = (sc == LowmemRegionDesc::Large);

  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
  // Claim any currently-free granules in [start, start + count) and update accounting.
  uint32_t newly_active = 0;
  for (uint32_t i = start; i < start + count; i++) {
    if (_free_map.at(i)) {
      _free_map.clear_bit(i);
      newly_active++;
      if (_disclaimed_map.at(i)) {
        _disclaimed_map.clear_bit(i);
        if (is_high) {
          _disclaimed_high_granules--;
        } else {
          _disclaimed_low_granules--;
        }
      }
    }
  }
  if (is_high) {
    _active_high_granules += newly_active;
  } else {
    _active_low_granules += newly_active;
  }

  LowmemRegionDesc* head = &_granules[start];
  head->init_as_head(sc, gen, count, _granule_words);
  for (uint32_t i = 1; i < count; i++) {
    _granules[start + i].init_as_continuation(start, _granule_words);
  }
  clear_region_fast_attr(head);
}
