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

#include "gc/region/regionManager.hpp"
#include "gc/shared/gc_globals.hpp"
#include "logging/log.hpp"
#include "memory/allocation.inline.hpp"
#include "memory/memoryReserver.hpp"
#include "runtime/java.hpp"
#include "runtime/mutexLocker.hpp"
#include "runtime/os.hpp"
#include "utilities/align.hpp"
#include "utilities/bitMap.inline.hpp"
#include "utilities/powerOfTwo.hpp"

uint32_t RegionManager::current_time_sec() {
  return (uint32_t)((uint64_t)os::javaTimeNanos() / 1000000000ULL);
}

RegionManager::RegionManager() :
    _reserved(),
    _page_size(0),
    _granule_bytes(0),
    _granule_words(0),
    _log_granule_bytes(0),
    _small_granules(0),
    _medium_granules(0),
    _max_granules(0),
    _committed_granules(0),
    _active_granules(0),
    _disclaimed_granules(0),
    _lowest_free_hint(0),
    _granules_vs(),
    _granules(nullptr),
    _free_map(mtGC),
    _disclaimed_map(mtGC),
    _region_lock(nullptr),
    _card_table(nullptr),
    _mark_bitmap(nullptr),
    _bot(nullptr),
    _num_small_regions(0),
    _num_medium_regions(0),
    _num_large_regions(0) {
}

RegionManager::~RegionManager() {
  delete _region_lock;
  _region_lock = nullptr;
  _granules_vs.release();
  _granules = nullptr;
}

void RegionManager::initialize(ReservedHeapSpace heap_rs,
                               RegionCardTable* card_table,
                               RegionMarkBitMap* mark_bitmap,
                               RegionBlockOffsetTable* bot) {
  _reserved = MemRegion((HeapWord*)heap_rs.base(), heap_rs.size() / HeapWordSize);
  _page_size = heap_rs.page_size();
  _card_table = card_table;
  _mark_bitmap = mark_bitmap;
  _bot = bot;

  // Strictly below Mutex::nosafepoint (used by GC worker alloc/target locks) and
  // above NmtVirtualMemory_lock (service - 4), so WatcherThread PeriodicTask and
  // mutators/GC never hit lock-rank inversions.
  _region_lock = new Mutex(static_cast<Mutex::Rank>(Mutex::nosafepoint - 1),
                           "RegionGC_Manager_lock");

  _granule_bytes = RegionGranuleSize;
  _granule_words = _granule_bytes / HeapWordSize;
  _log_granule_bytes = log2i_exact(_granule_bytes);

  _small_granules  = (uint32_t)(RegionSmallSize >> _log_granule_bytes);
  _medium_granules = (uint32_t)(RegionMediumSize >> _log_granule_bytes);

  assert(is_aligned(_reserved.byte_size(), _granule_bytes), "Heap size must be granule-aligned");
  _max_granules = (uint32_t)(_reserved.byte_size() >> _log_granule_bytes);

  // Reserve virtual space for RegionDesc array with 0 bytes committed at startup
  // so large virtual reservations (e.g. zero--Xmx mode) consume 0 RSS for unused granules.
  size_t desc_reserve_bytes = os::align_up_vm_allocation_granularity((size_t)_max_granules * sizeof(RegionDesc));
  ReservedSpace desc_rs = MemoryReserver::reserve(desc_reserve_bytes, mtGC);
  if (!desc_rs.is_reserved()) {
    vm_exit_during_initialization("RegionGC: Could not reserve space for region descriptor table");
  }
  const bool ok = _granules_vs.initialize(desc_rs, 0 /* committed_size */);
  assert(ok, "VirtualSpace::initialize with 0 committed_size must succeed");
  _granules = reinterpret_cast<RegionDesc*>(_granules_vs.low_boundary());

  _free_map.reinitialize(_max_granules);
  _disclaimed_map.reinitialize(_max_granules);

  _committed_granules = 0;
  _active_granules = 0;
  _disclaimed_granules = 0;
  _lowest_free_hint = 0;
}

uint32_t RegionManager::find_free_run(uint32_t count) const {
  if (count == 0 || count > _committed_granules) {
    return InvalidGranule;
  }

  size_t limit = _committed_granules;
  size_t pos = _lowest_free_hint;
  while (pos + count <= limit) {
    size_t run_start = _free_map.find_first_set_bit(pos, limit);
    if (run_start + count > limit) {
      return InvalidGranule;
    }
    size_t run_end = _free_map.find_first_clear_bit(run_start, run_start + count);
    if (run_end - run_start >= count) {
      return (uint32_t)run_start;
    }
    pos = run_end + 1;
  }
  return InvalidGranule;
}

bool RegionManager::expand_committed_to(uint32_t target_granules) {
  assert(target_granules > _committed_granules, "precondition");
  if (target_granules > _max_granules) {
    return false;
  }

  // Commit backing pages for new RegionDesc entries first.
  size_t needed_desc_bytes = os::align_up_vm_page_size((size_t)target_granules * sizeof(RegionDesc));
  if (needed_desc_bytes > _granules_vs.committed_size()) {
    size_t desc_delta = needed_desc_bytes - _granules_vs.committed_size();
    if (!_granules_vs.expand_by(desc_delta)) {
      return false;
    }
  }

  // Align commit step to page_size (already satisfied since granule >= page_size).
  size_t old_bytes = (size_t)_committed_granules * _granule_bytes;
  size_t new_bytes = (size_t)target_granules * _granule_bytes;
  size_t delta_bytes = new_bytes - old_bytes;

  char* commit_addr = (char*)_reserved.start() + old_bytes;
  if (!os::commit_memory(commit_addr, delta_bytes, _page_size, !ExecMem)) {
    return false;
  }

  uint32_t old_committed = _committed_granules;
  uint32_t now_sec = current_time_sec();
  for (uint32_t i = old_committed; i < target_granules; i++) {
    _granules[i].init_free(i, granule_bottom(i), _granule_words);
    _granules[i].set_free_time_sec(now_sec);
  }

  // Expand card table, block offset table, and mark bitmap to cover new high-water mark.
  MemRegion new_covered(_reserved.start(), new_bytes / HeapWordSize);
  _card_table->resize_covered_region(new_covered);
  _bot->resize(new_bytes);
  _mark_bitmap->resize_committed(new_bytes);

  _committed_granules = target_granules;
  _free_map.set_range(old_committed, target_granules, BitMap::small_range);
  if (_lowest_free_hint > old_committed) {
    _lowest_free_hint = old_committed;
  }
  return true;
}

RegionDesc* RegionManager::allocate_region(RegionDesc::State state,
                                           uint32_t num_granules,
                                           RegionDesc::Generation gen) {
  assert(num_granules > 0, "must request at least 1 granule");
  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);

  uint32_t start = find_free_run(num_granules);
  if (start == InvalidGranule) {
    // Count trailing free granules right below _committed_granules so we reuse them.
    uint32_t tail_free = 0;
    while (tail_free < num_granules &&
           tail_free < _committed_granules &&
           _free_map.at(_committed_granules - 1 - tail_free)) {
      tail_free++;
    }
    uint32_t need_new = num_granules - tail_free;
    if ((uint64_t)_committed_granules + need_new > _max_granules) {
      return nullptr;
    }
    // Commit in at least 1MB (or needed) chunks to amortize commit syscalls slightly
    // while keeping RSS demand-paged only for touched granules.
    uint32_t min_chunk_granules = (uint32_t)MAX2<size_t>(1, (1 * M) >> _log_granule_bytes);
    uint32_t commit_extra = MAX2(need_new, min_chunk_granules);
    uint32_t target = (uint32_t)MIN2<uint64_t>((uint64_t)_committed_granules + commit_extra, _max_granules);
    uint32_t candidate_start = _committed_granules - tail_free;
    if (!expand_committed_to(target)) {
      // Retry exact size if chunked commit failed under tight OS memory.
      target = _committed_granules + need_new;
      if (!expand_committed_to(target)) {
        return nullptr;
      }
    }
    start = candidate_start;
  }

  uint32_t end = start + num_granules;
  _free_map.clear_range(start, end, BitMap::small_range);

  // Account for any previously disclaimed granules becoming active again.
  for (uint32_t i = start; i < end; i++) {
    if (_disclaimed_map.at(i)) {
      _disclaimed_map.clear_bit(i);
      assert(_disclaimed_granules > 0, "underflow");
      _disclaimed_granules--;
    }
  }

  if (_lowest_free_hint >= start && _lowest_free_hint < end) {
    size_t next_free = _free_map.find_first_set_bit(end, _committed_granules);
    _lowest_free_hint = (uint32_t)next_free;
  }

  HeapWord* bottom = granule_bottom(start);
  HeapWord* region_end = granule_bottom(end);

  RegionDesc* head = &_granules[start];
  head->init_head(state, gen, num_granules, bottom, region_end);
  for (uint32_t i = start + 1; i < end; i++) {
    _granules[i].init_continuation(start, granule_bottom(i), _granule_words);
  }

  _active_granules += num_granules;
  switch (state) {
    case RegionDesc::Small:  _num_small_regions++;  break;
    case RegionDesc::Medium: _num_medium_regions++; break;
    case RegionDesc::Large:  _num_large_regions++;  break;
    default: ShouldNotReachHere();
  }

  return head;
}

RegionDesc* RegionManager::allocate_large_region(size_t word_size, RegionDesc::Generation gen) {
  size_t byte_size = word_size * HeapWordSize;
  uint32_t num_granules = (uint32_t)(align_up(byte_size, _granule_bytes) >> _log_granule_bytes);
  RegionDesc* r = allocate_region(RegionDesc::Large, num_granules, gen);
  if (r != nullptr) {
    r->set_top(r->bottom() + word_size);
    // Immediately disclaim unused trailing 4KB OS pages of the Large object.
    disclaim_tail_pages(r);
  }
  return r;
}

void RegionManager::disclaim_byte_range(HeapWord* start, HeapWord* end) {
  if (!RegionGCDisclaimImmediate || start >= end) {
    return;
  }
  uintptr_t aligned_start = align_up((uintptr_t)start, _page_size);
  uintptr_t aligned_end   = align_down((uintptr_t)end, _page_size);
  if (aligned_end > aligned_start) {
    os::disclaim_memory((char*)aligned_start, aligned_end - aligned_start);
  }
}

void RegionManager::disclaim_tail_pages(RegionDesc* r) {
  disclaim_byte_range(r->top(), r->end());
}

void RegionManager::free_region(RegionDesc* r) {
  assert(r != nullptr && r->is_head(), "must free head region");
  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);

  uint32_t start = r->index();
  uint32_t count = r->num_granules();
  uint32_t end = start + count;
  HeapWord* bottom = r->bottom();
  HeapWord* region_end = r->end();

  switch (r->state()) {
    case RegionDesc::Small:  _num_small_regions--;  break;
    case RegionDesc::Medium: _num_medium_regions--; break;
    case RegionDesc::Large:  _num_large_regions--;  break;
    default: ShouldNotReachHere();
  }

  uint32_t now_sec = current_time_sec();
  for (uint32_t i = start; i < end; i++) {
    _granules[i].init_free(i, granule_bottom(i), _granule_words);
    _granules[i].set_free_time_sec(now_sec);
  }

  // Keep cards clean for freed regions so freshly allocated Old regions
  // never inherit stale dirty cards from prior Young/Old inhabitants.
  _card_table->clear_region(bottom, region_end);

  _active_granules -= count;
  _free_map.set_range(start, end, BitMap::small_range);
  if (start < _lowest_free_hint) {
    _lowest_free_hint = start;
  }

  if (RegionGCDisclaimImmediate) {
    disclaim_byte_range(bottom, region_end);
    for (uint32_t i = start; i < end; i++) {
      if (!_disclaimed_map.at(i)) {
        _disclaimed_map.set_bit(i);
        _disclaimed_granules++;
      }
    }
  }
}

void RegionManager::free_regions_batched(RegionDesc* const* regions,
                                         int count,
                                         uint32_t keep_warm_granules) {
  if (count <= 0) {
    return;
  }
  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);

  uint32_t min_idx = _committed_granules;
  uint32_t max_end = 0;
  uint32_t now_sec = current_time_sec();

  for (int k = 0; k < count; k++) {
    RegionDesc* r = regions[k];
    assert(r != nullptr && r->is_head(), "must free head region");
    uint32_t start = r->index();
    uint32_t n = r->num_granules();
    uint32_t end = start + n;
    HeapWord* bottom = r->bottom();
    HeapWord* region_end = r->end();

    switch (r->state()) {
      case RegionDesc::Small:  _num_small_regions--;  break;
      case RegionDesc::Medium: _num_medium_regions--; break;
      case RegionDesc::Large:  _num_large_regions--;  break;
      default: ShouldNotReachHere();
    }

    for (uint32_t i = start; i < end; i++) {
      _granules[i].init_free(i, granule_bottom(i), _granule_words);
      _granules[i].set_free_time_sec(now_sec);
    }

    _card_table->clear_region(bottom, region_end);

    _active_granules -= n;
    _free_map.set_range(start, end, BitMap::small_range);
    if (start < _lowest_free_hint) {
      _lowest_free_hint = start;
    }
    if (start < min_idx) {
      min_idx = start;
    }
    if (end > max_end) {
      max_end = end;
    }
  }

  if (!RegionGCDisclaimImmediate || min_idx >= max_end) {
    return;
  }

  // Fast path: when keeping warm Eden granules for zero-page-fault reuse,
  // check if total warm free granules are already within budget.
  uint32_t total_free = _committed_granules - _active_granules;
  uint32_t warm_free = (total_free > _disclaimed_granules) ? (total_free - _disclaimed_granules) : 0;
  if (keep_warm_granules > 0 && warm_free <= keep_warm_granules) {
    return;
  }

  // Retain the lowest-address `keep_warm_granules` warm free granules (which
  // lowest-address-first allocation will reuse immediately), and coalesce-disclaim
  // every excess warm free granule above that budget.
  uint32_t kept = 0;
  uint32_t scan_start = (keep_warm_granules > 0) ? 0 : min_idx;
  uint32_t scan_end   = (keep_warm_granules > 0) ? _committed_granules : max_end;

  uint32_t i = scan_start;
  while (i < scan_end) {
    if (_free_map.at(i) && !_disclaimed_map.at(i)) {
      if (kept < keep_warm_granules) {
        kept++;
        i++;
        continue;
      }
      uint32_t run_start = i;
      while (i < scan_end && _free_map.at(i) && !_disclaimed_map.at(i)) {
        _disclaimed_map.set_bit(i);
        _disclaimed_granules++;
        i++;
      }
      disclaim_byte_range(granule_bottom(run_start), granule_bottom(i));
    } else {
      i++;
    }
  }
}

size_t RegionManager::disclaim_all_warm_granules() {
  if (!RegionGCDisclaimImmediate) {
    return 0;
  }
  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);

  uint32_t reclaimed_granules = 0;
  uint32_t i = 0;
  while (i < _committed_granules) {
    if (_free_map.at(i) && !_disclaimed_map.at(i)) {
      uint32_t run_start = i;
      while (i < _committed_granules && _free_map.at(i) && !_disclaimed_map.at(i)) {
        _disclaimed_map.set_bit(i);
        _disclaimed_granules++;
        reclaimed_granules++;
        i++;
      }
      disclaim_byte_range(granule_bottom(run_start), granule_bottom(i));
    } else {
      i++;
    }
  }
  return (size_t)reclaimed_granules * _granule_bytes;
}

size_t RegionManager::disclaim_expired_warm_granules(uint32_t max_age_sec) {
  if (!RegionGCDisclaimImmediate || _region_lock == nullptr) {
    return 0;
  }
  // Never block mutators or STW GC pauses from the WatcherThread PeriodicTask.
  if (!_region_lock->try_lock_without_rank_check()) {
    return 0;
  }

  uint32_t total_free = (_committed_granules > _active_granules) ? (_committed_granules - _active_granules) : 0;
  if (total_free <= _disclaimed_granules) {
    _region_lock->unlock();
    return 0;
  }

  uint32_t now_sec = current_time_sec();
  uint32_t total_disclaimed = 0;
  uint32_t pos = 0;

  while (pos < _committed_granules) {
    // Find next contiguous run of expired warm free granules (up to 64MB per chunk).
    uint32_t run_start = InvalidGranule;
    uint32_t run_end = 0;
    const uint32_t max_chunk = (uint32_t)MAX2<size_t>(1, (64 * M) >> _log_granule_bytes);

    while (pos < _committed_granules) {
      if (_free_map.at(pos) && !_disclaimed_map.at(pos) &&
          (uint32_t)(now_sec - _granules[pos].free_time_sec()) >= max_age_sec) {
        run_start = pos;
        run_end = pos;
        while (run_end < _committed_granules &&
               (run_end - run_start) < max_chunk &&
               _free_map.at(run_end) && !_disclaimed_map.at(run_end) &&
               (uint32_t)(now_sec - _granules[run_end].free_time_sec()) >= max_age_sec) {
          run_end++;
        }
        pos = run_end;
        break;
      }
      pos++;
    }

    if (run_start == InvalidGranule) {
      break;
    }

    // Check out [run_start, run_end) by clearing _free_map bits so neither mutators
    // nor shrink_committed_tail() can allocate/uncommit these granules while madvise runs.
    _free_map.clear_range(run_start, run_end, BitMap::small_range);
    if (_lowest_free_hint >= run_start && _lowest_free_hint < run_end) {
      size_t next_free = _free_map.find_first_set_bit(run_end, _committed_granules);
      _lowest_free_hint = (uint32_t)next_free;
    }
    HeapWord* start_addr = granule_bottom(run_start);
    HeapWord* end_addr   = granule_bottom(run_end);

    // Issue madvise(MADV_DONTNEED) completely outside _region_lock!
    _region_lock->unlock();
    disclaim_byte_range(start_addr, end_addr);
    _region_lock->lock_without_safepoint_check();

    // Return granules to _free_map marked as disclaimed.
    for (uint32_t j = run_start; j < run_end; j++) {
      assert(!_disclaimed_map.at(j), "checked-out warm granule must not be disclaimed");
      _disclaimed_map.set_bit(j);
      _disclaimed_granules++;
    }
    _free_map.set_range(run_start, run_end, BitMap::small_range);
    if (run_start < _lowest_free_hint) {
      _lowest_free_hint = run_start;
    }
    total_disclaimed += (run_end - run_start);
  }

  _region_lock->unlock();

  size_t bytes = (size_t)total_disclaimed * _granule_bytes;
  if (bytes > 0) {
    log_debug(gc, heap)("RegionGC idle disclaim returned %zuK to OS (warm free aged >= %us)",
                        bytes / K, max_age_sec);
  }
  return bytes;
}

size_t RegionManager::shrink_committed_tail() {
  MutexLocker ml(_region_lock, Mutex::_no_safepoint_check_flag);
  if (_committed_granules == 0) {
    return 0;
  }

  // Find highest active, checked-out, or warm (not-yet-disclaimed) granule.
  // Preserving warm free granules ensures shrink_committed_tail() does not
  // immediately uncommit warm Eden pages right after a Minor GC.
  uint32_t high = _committed_granules;
  while (high > 0 && _free_map.at(high - 1) &&
         (!RegionGCDisclaimImmediate || _disclaimed_map.at(high - 1))) {
    high--;
  }

  // Align new committed boundary up to CardTable page granularity (e.g. 2MB for 512B cards)
  // so card table shrink stays page-aligned cleanly.
  size_t ct_align_bytes = CardTable::ct_max_alignment_constraint();
  uint32_t ct_align_granules = (uint32_t)MAX2<size_t>(1, align_up(ct_align_bytes, _granule_bytes) >> _log_granule_bytes);
  uint32_t min_granules = (uint32_t)MIN2<size_t>(align_up(MinHeapSize, _granule_bytes) >> _log_granule_bytes, _max_granules);

  uint32_t new_committed = align_up(MAX2(high, min_granules), ct_align_granules);
  new_committed = MIN2(new_committed, _committed_granules);

  if (new_committed >= _committed_granules) {
    return 0;
  }

  uint32_t shrunk_granules = _committed_granules - new_committed;
  size_t shrunk_bytes = (size_t)shrunk_granules * _granule_bytes;
  size_t new_bytes = (size_t)new_committed * _granule_bytes;

  // Clear free/disclaimed tracking for uncommitted tail.
  for (uint32_t i = new_committed; i < _committed_granules; i++) {
    if (_disclaimed_map.at(i)) {
      _disclaimed_map.clear_bit(i);
      assert(_disclaimed_granules > 0, "underflow");
      _disclaimed_granules--;
    }
  }
  _free_map.clear_range(new_committed, _committed_granules, BitMap::small_range);

  // Shrink card table, block offset table, and mark bitmap first, then uncommit heap tail.
  MemRegion new_covered(_reserved.start(), new_bytes / HeapWordSize);
  _card_table->resize_covered_region(new_covered);
  _bot->resize(new_bytes);
  _mark_bitmap->resize_committed(new_bytes);
  os::uncommit_memory((char*)_reserved.start() + new_bytes, shrunk_bytes);

  _committed_granules = new_committed;

  // Shrink demand-paged RegionDesc backing space to match new committed high-water mark.
  size_t needed_desc_bytes = os::align_up_vm_page_size((size_t)_committed_granules * sizeof(RegionDesc));
  if (_granules_vs.committed_size() > needed_desc_bytes) {
    size_t desc_shrink = os::align_down_vm_page_size(_granules_vs.committed_size() - needed_desc_bytes);
    if (desc_shrink > 0) {
      _granules_vs.shrink_by(desc_shrink);
    }
  }

  if (_lowest_free_hint > _committed_granules) {
    _lowest_free_hint = _committed_granules;
  }

  log_debug(gc, heap)("RegionGC shrunk committed tail by %zuK (committed=%zuK, active=%zuK)",
                      shrunk_bytes / K, committed_bytes() / K, active_bytes() / K);
  return shrunk_bytes;
}
