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

#ifndef SHARE_GC_TINY_TINYREGION_HPP
#define SHARE_GC_TINY_TINYREGION_HPP

#include "gc/shared/blockOffsetTable.hpp"
#include "gc/shared/cardTable.hpp"
#include "memory/allocation.hpp"
#include "memory/memRegion.hpp"
#include "oops/oop.hpp"
#include "runtime/atomic.hpp"
#include "utilities/align.hpp"
#include "utilities/globalDefinitions.hpp"

// Lazy-committed Block Offset Table for TinyGC low-end Old regions.
// Humongous regions (at the high end) never need BOT entries because
// block_start jumps directly to the StartsHumongous region bottom.
class TinyBlockOffsetTable : public CHeapObj<mtGC> {
private:
  MemRegion _reserved;
  size_t    _page_size;
  size_t    _byte_size;
  uint8_t*  _array;
  uint8_t*  _offset_base;
  uint8_t*  _committed_end;

  uint8_t* entry_for_addr(const void* p) const {
    return &_offset_base[uintptr_t(p) >> CardTable::card_shift()];
  }

  HeapWord* addr_for_entry(const uint8_t* p) const {
    size_t delta = (size_t)(p - _offset_base);
    return (HeapWord*)(delta << CardTable::card_shift());
  }

  static HeapWord* align_up_by_card_size(HeapWord* addr) {
    return align_up(addr, CardTable::card_size());
  }

  void update_for_block_work(HeapWord* blk_start, HeapWord* blk_end);

public:
  explicit TinyBlockOffsetTable(MemRegion reserved);

  void initialize();
  void ensure_committed_low(HeapWord* end_addr);

  static bool is_crossing_card_boundary(HeapWord* obj_start, HeapWord* obj_end) {
    return obj_end > align_up_by_card_size(obj_start);
  }

  void update_for_block(HeapWord* blk_start, HeapWord* blk_end) {
    HeapWord* const cur_card_boundary = align_up_by_card_size(blk_start);
    if (blk_end > cur_card_boundary) {
      uint8_t* const offset_card = entry_for_addr(cur_card_boundary);
      *offset_card = (uint8_t)pointer_delta(cur_card_boundary, blk_start);
      uint8_t* const end_card = entry_for_addr(blk_end - 1);
      if (offset_card != end_card) {
        update_for_block_work(blk_start, blk_end);
      }
    }
  }

  HeapWord* block_start_reaching_into_card(const void* addr) const;
};

// Fixed-size heap region descriptor (default 128 KB).
// Small regions (Eden/Survivor/Old) allocate bottom-up from index 0;
// Humongous spans allocate top-down from num_regions - 1.
class TinyRegion {
public:
  enum State : uint8_t {
    Uncommitted = 0,
    Free,
    PendingReturn,     // Queued for post-safepoint madvise(MADV_DONTNEED)
    Eden,
    Survivor,          // Active from-space survivor
    ToSurvivor,        // Destination survivor during evacuation
    Old,
    StartsHumongous,
    ContinuesHumongous
  };

private:
  HeapWord*        _bottom;
  HeapWord*        _end;
  Atomic<HeapWord*> _top;
  HeapWord*        _saved_top;          // Scan watermark during evacuation
  uint32_t         _index;
  uint32_t         _humongous_start;    // StartsHumongous region index
  uint32_t         _humongous_span;     // Number of regions in humongous span
  uint32_t         _live_words;         // Populated during STW mark
  uint32_t         _first_obj_offset;   // Word offset of first object starting in this region (CDS straddle support)
  Atomic<State>    _state;
  uint8_t          _age;                // For YoungHumongous tenuring
  uint8_t          _free_idle_gcs;      // Consecutive GCs spent Free without reuse
  bool             _in_cset;            // Selected for evacuation in current GC
  bool             _young_humongous_alive; // Referenced during Young GC
  bool             _fresh_humongous;    // True until first GC classifies this humongous span
  bool             _is_objarray_humongous; // Cached !obj->is_typeArray() for StartsHumongous
  bool             _os_returned;        // True if MADV_DONTNEED already issued
  bool             _is_archive;         // Part of loaded CDS archived heap prefix
  bool             _is_noscan;          // Old region containing exclusively pointer-free objects
  bool             _has_marked_noscan;  // At least one object marked in this noscan region during Old mark

public:
  void init(uint32_t index, HeapWord* bottom, HeapWord* end) {
    _bottom = bottom;
    _end = end;
    _top.store_relaxed(bottom);
    _saved_top = bottom;
    _index = index;
    _humongous_start = index;
    _humongous_span = 0;
    _live_words = 0;
    _first_obj_offset = 0;
    _state.store_relaxed(Uncommitted);
    _age = 0;
    _free_idle_gcs = 0;
    _in_cset = false;
    _young_humongous_alive = false;
    _fresh_humongous = false;
    _is_objarray_humongous = false;
    _os_returned = false;
    _is_archive = false;
    _is_noscan = false;
    _has_marked_noscan = false;
  }

  HeapWord* bottom() const       { return _bottom; }
  HeapWord* end() const          { return _end; }
  HeapWord* top() const          { return _top.load_relaxed(); }
  void set_top(HeapWord* t)      { _top.store_relaxed(t); }

  HeapWord* saved_top() const    { return _saved_top; }
  void set_saved_top(HeapWord* t){ _saved_top = t; }

  uint32_t index() const         { return _index; }
  State state() const            { return _state.load_relaxed(); }
  State state_acquire() const    { return _state.load_acquire(); }
  void set_state(State s)        { _state.store_relaxed(s); }
  void release_set_state(State s){ _state.release_store(s); }

  bool is_uncommitted() const    { return state() == Uncommitted; }
  bool is_free() const           { return _state.load_acquire() == Free; }
  bool is_pending_return() const { return state() == PendingReturn; }
  bool is_eden() const           { return state() == Eden; }
  bool is_survivor() const       { return state() == Survivor; }
  bool is_to_survivor() const    { return state() == ToSurvivor; }
  bool is_old() const            { return state() == Old; }
  bool is_starts_humongous() const    { return state() == StartsHumongous; }
  bool is_continues_humongous() const { return state() == ContinuesHumongous; }
  bool is_humongous() const      { State s = state(); return s == StartsHumongous || s == ContinuesHumongous; }
  bool is_young_small() const    { State s = state(); return s == Eden || s == Survivor || s == ToSurvivor; }

  size_t capacity_words() const  { return pointer_delta(_end, _bottom); }
  size_t capacity_bytes() const  { return capacity_words() * HeapWordSize; }
  size_t used_words() const      { return pointer_delta(top(), _bottom); }
  size_t used_bytes() const      { return used_words() * HeapWordSize; }
  size_t free_words() const      { return pointer_delta(_end, top()); }
  bool   is_empty() const        { return top() == _bottom; }

  uint32_t humongous_start() const       { return _humongous_start; }
  void set_humongous_start(uint32_t idx) { _humongous_start = idx; }
  uint32_t humongous_span() const        { return _humongous_span; }
  void set_humongous_span(uint32_t n)    { _humongous_span = n; }

  uint32_t live_words() const            { return _live_words; }
  void set_live_words(uint32_t w)        { _live_words = w; }
  void add_live_words(uint32_t w)        { _live_words += w; }

  uint8_t age() const                    { return _age; }
  void set_age(uint8_t a)                { _age = a; }
  void incr_age()                        { if (_age < 255) _age++; }

  bool in_cset() const                   { return _in_cset; }
  void set_in_cset(bool v)               { _in_cset = v; }

  bool young_humongous_alive() const     { return _young_humongous_alive; }
  void set_young_humongous_alive(bool v) { _young_humongous_alive = v; }

  bool fresh_humongous() const           { return _fresh_humongous; }
  void set_fresh_humongous(bool v)       { _fresh_humongous = v; }

  bool is_objarray_humongous() const     { return _is_objarray_humongous; }
  void set_objarray_humongous(bool v)    { _is_objarray_humongous = v; }

  bool os_returned() const               { return _os_returned; }
  void set_os_returned(bool v)           { _os_returned = v; }

  bool is_archive() const                { return _is_archive; }
  void set_archive(bool v)               { _is_archive = v; }

  bool is_noscan() const                 { return _is_noscan; }
  void set_noscan(bool v)                { _is_noscan = v; }

  bool has_marked_noscan() const         { return _has_marked_noscan; }
  void set_has_marked_noscan(bool v)     { _has_marked_noscan = v; }

  uint32_t first_obj_offset() const      { return _first_obj_offset; }
  void set_first_obj_offset(uint32_t w)  { _first_obj_offset = w; }
  HeapWord* parse_start() const          { return _bottom + _first_obj_offset; }

  uint8_t free_idle_gcs() const          { return _free_idle_gcs; }
  void reset_free_idle_gcs()             { _free_idle_gcs = 0; }
  void incr_free_idle_gcs()              { if (_free_idle_gcs < 255) _free_idle_gcs++; }

  // Single-threaded bump allocation (during GC or under Heap_lock)
  HeapWord* allocate(size_t word_size) {
    HeapWord* obj = top();
    if (pointer_delta(_end, obj) >= word_size) {
      _top.store_relaxed(obj + word_size);
      return obj;
    }
    return nullptr;
  }

  // Lock-free CAS bump allocation (for concurrent mutators in Eden)
  HeapWord* par_allocate(size_t word_size) {
    HeapWord* obj = _top.load_relaxed();
    while (true) {
      if (pointer_delta(_end, obj) < word_size) {
        return nullptr;
      }
      HeapWord* new_top = obj + word_size;
      HeapWord* prev = _top.compare_exchange(obj, new_top);
      if (prev == obj) {
        return obj;
      }
      obj = prev;
    }
  }

  void reset_to_free() {
    _top.store_relaxed(_bottom);
    _saved_top = _bottom;
    _humongous_start = _index;
    _humongous_span = 0;
    _live_words = 0;
    _first_obj_offset = 0;
    _state.store_relaxed(Free);
    _age = 0;
    _free_idle_gcs = 0;
    _in_cset = false;
    _young_humongous_alive = false;
    _fresh_humongous = false;
    _is_objarray_humongous = false;
    _is_archive = false;
    _is_noscan = false;
    _has_marked_noscan = false;
  }
};

static_assert(sizeof(TinyRegion) <= 64, "TinyRegion must fit in a single 64-byte cache line");

#endif // SHARE_GC_TINY_TINYREGION_HPP
