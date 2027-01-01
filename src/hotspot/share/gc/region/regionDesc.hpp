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

#ifndef SHARE_GC_REGION_REGIONDESC_HPP
#define SHARE_GC_REGION_REGIONDESC_HPP

#include "memory/memRegion.hpp"
#include "runtime/atomic.hpp"
#include "utilities/globalDefinitions.hpp"

// Descriptor for each granule in RegionGC.
// Head granules hold full region metadata (Small, Medium, or Large);
// continuation granules point back to their head via _head_index.
class RegionDesc {
public:
  enum State : uint8_t {
    Free         = 0,
    Small        = 1,
    Medium       = 2,
    Large        = 3,
    Continuation = 4
  };

  // Generation tag retained in RegionDesc to support generational Young
  // regions in a future milestone without changing region layout.
  enum Generation : uint8_t {
    Old   = 0,
    Young = 1
  };

private:
  HeapWord*         _bottom;
  HeapWord*         _end;
  HeapWord*         _saved_top;
  Atomic<HeapWord*> _top;
  Atomic<size_t>    _live_bytes;
  Atomic<size_t>    _pin_count;
  uint32_t          _index;
  uint32_t          _head_index;
  uint32_t          _num_granules;
  uint32_t          _free_time_sec;
  State             _state;
  Generation        _generation;
  bool              _compacting;
  bool              _evac_target;
  bool              _in_young_cset;

public:
  void init_free(uint32_t index, HeapWord* bottom, size_t granule_words) {
    _bottom        = bottom;
    _end           = bottom + granule_words;
    _saved_top     = bottom;
    _top.store_relaxed(bottom);
    _live_bytes.store_relaxed(0);
    _pin_count.store_relaxed(0);
    _index         = index;
    _head_index    = index;
    _num_granules  = 1;
    _free_time_sec = 0;
    _state         = Free;
    _generation    = Old;
    _compacting    = false;
    _evac_target   = false;
    _in_young_cset = false;
  }

  void init_head(State state, Generation gen, uint32_t num_granules,
                 HeapWord* bottom, HeapWord* end) {
    assert(state == Small || state == Medium || state == Large, "must be head state");
    _bottom        = bottom;
    _end           = end;
    _saved_top     = bottom;
    _top.store_relaxed(bottom);
    _live_bytes.store_relaxed(0);
    _pin_count.store_relaxed(0);
    _head_index    = _index;
    _num_granules  = num_granules;
    _free_time_sec = 0;
    _state         = state;
    _generation    = gen;
    _compacting    = false;
    _evac_target   = false;
    _in_young_cset = false;
  }

  void init_continuation(uint32_t head_index, HeapWord* bottom, size_t granule_words) {
    _bottom        = bottom;
    _end           = bottom + granule_words;
    _saved_top     = bottom;
    _top.store_relaxed(bottom);
    _live_bytes.store_relaxed(0);
    _pin_count.store_relaxed(0);
    _head_index    = head_index;
    _num_granules  = 0;
    _free_time_sec = 0;
    _state         = Continuation;
    _generation    = Old;
    _compacting    = false;
    _evac_target   = false;
    _in_young_cset = false;
  }

  uint32_t index() const        { return _index; }
  uint32_t head_index() const   { return _head_index; }
  uint32_t num_granules() const { return _num_granules; }
  uint32_t free_time_sec() const { return _free_time_sec; }
  void set_free_time_sec(uint32_t s) { _free_time_sec = s; }

  State state() const           { return _state; }
  bool is_free() const          { return _state == Free; }
  bool is_small() const         { return _state == Small; }
  bool is_medium() const        { return _state == Medium; }
  bool is_large() const         { return _state == Large; }
  bool is_continuation() const  { return _state == Continuation; }
  bool is_head() const          { return _state == Small || _state == Medium || _state == Large; }

  Generation generation() const { return _generation; }
  bool is_young() const         { return _generation == Young; }
  bool is_old() const           { return _generation == Old; }
  void set_generation(Generation g) { _generation = g; }

  HeapWord* bottom() const      { return _bottom; }
  HeapWord* end() const         { return _end; }
  HeapWord* saved_top() const   { return _saved_top; }
  void set_saved_top(HeapWord* t) { _saved_top = t; }
  HeapWord* top() const         { return _top.load_relaxed(); }
  HeapWord* top_acquire() const { return _top.load_acquire(); }
  void set_top(HeapWord* t)     { _top.store_relaxed(t); }

  size_t byte_size() const      { return pointer_delta(_end, _bottom, sizeof(char)); }
  size_t word_size() const      { return pointer_delta(_end, _bottom); }
  size_t used_words() const     { return pointer_delta(top(), _bottom); }
  size_t used_bytes() const     { return used_words() * HeapWordSize; }
  size_t free_words() const     { return pointer_delta(_end, top()); }
  size_t free_bytes() const     { return free_words() * HeapWordSize; }
  bool is_empty() const         { return top() == _bottom; }

  bool contains(const void* p) const {
    return p >= (const void*)_bottom && p < (const void*)_end;
  }

  bool is_allocated(const void* p) const {
    return p >= (const void*)_bottom && p < (const void*)top();
  }

  // Lock-free bump-pointer allocation inside this region.
  HeapWord* par_allocate(size_t word_size) {
    HeapWord* obj = _top.load_relaxed();
    while (pointer_delta(_end, obj) >= word_size) {
      HeapWord* new_top = obj + word_size;
      HeapWord* prev = _top.compare_exchange(obj, new_top);
      if (prev == obj) {
        return obj;
      }
      obj = prev;
    }
    return nullptr;
  }

  // Lock-free variable-size bump-pointer allocation (for TLABs to consume
  // remaining space in the current Small region without wasting tail space).
  HeapWord* par_allocate_at_least(size_t min_words, size_t max_words, size_t* actual_words) {
    HeapWord* obj = _top.load_relaxed();
    while (true) {
      size_t avail = pointer_delta(_end, obj);
      if (avail < min_words) {
        return nullptr;
      }
      size_t take = align_down(MIN2(avail, max_words), MinObjAlignment);
      if (take < min_words) {
        return nullptr;
      }
      HeapWord* new_top = obj + take;
      HeapWord* prev = _top.compare_exchange(obj, new_top);
      if (prev == obj) {
        *actual_words = take;
        return obj;
      }
      obj = prev;
    }
  }

  // Non-atomic bump-pointer allocation (STW GC evacuation only).
  HeapWord* allocate_stw(size_t word_size) {
    HeapWord* obj = _top.load_relaxed();
    if (pointer_delta(_end, obj) >= word_size) {
      _top.store_relaxed(obj + word_size);
      return obj;
    }
    return nullptr;
  }

  size_t live_bytes() const             { return _live_bytes.load_relaxed(); }
  void reset_live_bytes()               { _live_bytes.store_relaxed(0); }
  void set_live_bytes(size_t bytes)     { _live_bytes.store_relaxed(bytes); }
  void add_live_bytes(size_t bytes)     { _live_bytes.add_then_fetch(bytes, memory_order_relaxed); }

  bool is_pinned() const                { return _pin_count.load_relaxed() > 0; }
  void inc_pin_count()                  { _pin_count.add_then_fetch(1u); }
  void dec_pin_count() {
    size_t res = _pin_count.sub_then_fetch(1u);
    (void)res;
    assert(res < (SIZE_MAX / 2), "Pin count underflow");
  }

  bool is_compacting() const            { return _compacting; }
  void set_compacting(bool v)           { _compacting = v; }

  bool is_evac_target() const           { return _evac_target; }
  void set_evac_target(bool v)          { _evac_target = v; }

  bool is_in_young_cset() const         { return _in_young_cset; }
  void set_in_young_cset(bool v)        { _in_young_cset = v; }

  const char* state_name() const {
    switch (_state) {
      case Free:         return "Free";
      case Small:        return "Small";
      case Medium:       return "Medium";
      case Large:        return "Large";
      case Continuation: return "Cont";
      default:           return "?";
    }
  }
};

#endif // SHARE_GC_REGION_REGIONDESC_HPP
