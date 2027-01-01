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

#ifndef SHARE_GC_LOWMEM_LOWMEMREGION_HPP
#define SHARE_GC_LOWMEM_LOWMEMREGION_HPP

#include "memory/allocation.hpp"
#include "runtime/atomic.hpp"
#include "utilities/align.hpp"
#include "utilities/globalDefinitions.hpp"

// Fast 1-byte per granule attribute stored in L1-resident biased array
// (from TinyGC): avoids touching 72-byte region descriptors in hot GC loops.
enum LowmemFastAttr : uint8_t {
  LowmemAttrNotInCSet   = 0,
  LowmemAttrInCSet      = 1,
  LowmemAttrToSurvivor  = 2,
  LowmemAttrYoungLarge  = 3
};

// Per-granule metadata descriptor for LowmemGC.
// Multi-granule regions (Small = 4x64K, Medium = 32x64K, Large = Nx64K) store
// region state in the head granule; trailing granules are Continuation entries
// with _head_index pointing back to the head for O(1) address-to-region lookup.
class LowmemRegionDesc {
public:
  enum SizeClass : uint8_t {
    Free         = 0,
    Small        = 1,
    Medium       = 2,
    Large        = 3,
    Continuation = 4
  };

  enum Generation : uint8_t {
    Old   = 0,
    Young = 1
  };

  static constexpr uint32_t InvalidIndex = UINT32_MAX;

private:
  HeapWord*         _bottom;
  HeapWord*         _end;
  Atomic<HeapWord*> _top;
  HeapWord*         _saved_top;
  Atomic<size_t>    _live_bytes;
  uint32_t          _index;
  uint32_t          _head_index;
  uint32_t          _num_granules;
  uint32_t          _first_obj_offset; // Word offset of first object starting here (CDS archive)
  Atomic<uint32_t>  _pin_count;
  uint64_t          _freed_time_ns;

  SizeClass         _size_class;
  Generation        _generation;
  uint8_t           _age;              // YoungLarge tenuring counter
  bool              _in_cset;
  bool              _is_archive;
  bool              _fresh_large;      // True until Large object classified on first GC
  bool              _is_large_ptr;     // Cached !obj->is_typeArray() for Large regions
  Atomic<uint8_t>   _large_marked;     // YoungLarge liveness mark during Minor GC

public:
  void init_as_free(uint32_t index, HeapWord* bottom, size_t granule_words) {
    _bottom           = bottom;
    _end              = bottom + granule_words;
    _top.store_relaxed(bottom);
    _saved_top        = bottom;
    _live_bytes.store_relaxed(0);
    _index            = index;
    _head_index       = index;
    _num_granules     = 1;
    _first_obj_offset = 0;
    _pin_count.store_relaxed(0);
    _freed_time_ns    = 0;
    _size_class       = Free;
    _generation       = Old;
    _age              = 0;
    _in_cset          = false;
    _is_archive       = false;
    _fresh_large      = false;
    _is_large_ptr     = false;
    _large_marked.store_relaxed(0);
  }

  void init_as_head(SizeClass sc, Generation gen, uint32_t num_granules, size_t granule_words) {
    assert(sc == Small || sc == Medium || sc == Large, "invalid head class");
    assert(num_granules >= 1, "must span at least one granule");
    _end              = _bottom + (size_t)num_granules * granule_words;
    _top.store_relaxed(_bottom);
    _saved_top        = _bottom;
    _live_bytes.store_relaxed(0);
    _head_index       = _index;
    _num_granules     = num_granules;
    _first_obj_offset = 0;
    _pin_count.store_relaxed(0);
    _freed_time_ns    = 0;
    _size_class       = sc;
    _generation       = gen;
    _age              = 0;
    _in_cset          = false;
    _is_archive       = false;
    _fresh_large      = (sc == Large);
    _is_large_ptr     = false;
    _large_marked.store_relaxed(0);
  }

  void init_as_continuation(uint32_t head_index, size_t granule_words) {
    _end              = _bottom + granule_words;
    _top.store_relaxed(_bottom);
    _saved_top        = _bottom;
    _live_bytes.store_relaxed(0);
    _head_index       = head_index;
    _num_granules     = 0;
    _first_obj_offset = 0;
    _pin_count.store_relaxed(0);
    _freed_time_ns    = 0;
    _size_class       = Continuation;
    _generation       = Old;
    _age              = 0;
    _in_cset          = false;
    _is_archive       = false;
    _fresh_large      = false;
    _is_large_ptr     = false;
    _large_marked.store_relaxed(0);
  }

  HeapWord* bottom() const { return _bottom; }
  HeapWord* end()    const { return _end; }
  HeapWord* top()    const { return _top.load_relaxed(); }
  HeapWord* top_acquire() const { return _top.load_acquire(); }
  void set_top(HeapWord* t) { _top.store_relaxed(t); }
  void set_top_release(HeapWord* t) { _top.release_store(t); }

  HeapWord* saved_top() const { return _saved_top; }
  void set_saved_top(HeapWord* t) { _saved_top = t; }

  HeapWord* parse_start() const { return _bottom + _first_obj_offset; }
  uint32_t first_obj_offset() const { return _first_obj_offset; }
  void set_first_obj_offset(uint32_t off) { _first_obj_offset = off; }

  uint32_t index() const { return _index; }
  uint32_t head_index() const { return _head_index; }
  uint32_t num_granules() const { return _num_granules; }

  SizeClass size_class() const { return _size_class; }
  bool is_free()         const { return _size_class == Free; }
  bool is_small()        const { return _size_class == Small; }
  bool is_medium()       const { return _size_class == Medium; }
  bool is_large()        const { return _size_class == Large; }
  bool is_continuation() const { return _size_class == Continuation; }
  bool is_allocated()    const { return _size_class == Small || _size_class == Medium || _size_class == Large; }

  Generation generation() const { return _generation; }
  bool is_young() const { return _generation == Young; }
  bool is_old()   const { return _generation == Old; }
  void set_generation(Generation g) { _generation = g; }

  bool is_in_cset() const { return _in_cset; }
  void set_in_cset(bool v) { _in_cset = v; }

  bool is_archive() const { return _is_archive; }
  void set_archive(bool v) { _is_archive = v; }

  uint8_t age() const { return _age; }
  void set_age(uint8_t a) { _age = a; }
  void inc_age() { if (_age < 15) { _age++; } }

  bool is_fresh_large() const { return _fresh_large; }
  void set_fresh_large(bool v) { _fresh_large = v; }

  bool is_large_pointer_bearing() const { return _is_large_ptr; }
  void set_large_pointer_bearing(bool v) { _is_large_ptr = v; }

  bool is_large_marked() const { return _large_marked.load_relaxed() != 0; }
  void clear_large_marked() { _large_marked.store_relaxed(0); }
  bool try_mark_young_large() {
    if (_large_marked.load_relaxed() != 0) {
      return false;
    }
    return _large_marked.compare_set((uint8_t)0, (uint8_t)1, memory_order_relaxed);
  }

  uint64_t freed_time_ns() const { return _freed_time_ns; }
  void set_freed_time_ns(uint64_t ns) { _freed_time_ns = ns; }

  size_t capacity_words() const { return pointer_delta(_end, _bottom); }
  size_t capacity_bytes() const { return capacity_words() * HeapWordSize; }
  size_t used_words()     const { return pointer_delta(top(), _bottom); }
  size_t used_bytes()     const { return used_words() * HeapWordSize; }
  size_t free_words()     const { return pointer_delta(_end, top()); }
  size_t free_bytes()     const { return free_words() * HeapWordSize; }
  bool   is_empty()       const { return top() == _bottom; }

  size_t live_bytes() const { return _live_bytes.load_relaxed(); }
  void reset_live_bytes() { _live_bytes.store_relaxed(0); }
  void set_live_bytes(size_t b) { _live_bytes.store_relaxed(b); }
  void add_live_bytes(size_t b) { _live_bytes.add_then_fetch(b, memory_order_relaxed); }

  uint live_percent() const {
    size_t cap = capacity_bytes();
    if (cap == 0) {
      return 0;
    }
    size_t live = MIN2(live_bytes(), cap);
    return (uint)((live * 100) / cap);
  }

  // Per-region atomic JNI critical pinning (no GCLocker stalls).
  void inc_pin_count() { _pin_count.add_then_fetch((uint32_t)1, memory_order_acq_rel); }
  void dec_pin_count() {
    uint32_t after = _pin_count.sub_then_fetch((uint32_t)1, memory_order_acq_rel);
    assert(after != UINT32_MAX, "LowmemGC pin count underflow");
    (void)after;
  }
  bool is_pinned() const { return _pin_count.load_acquire() > 0; }
  uint32_t pin_count() const { return _pin_count.load_acquire(); }

  // Lock-free bump-pointer allocation (mutator fast path).
  inline HeapWord* par_allocate(size_t word_size) {
    HeapWord* obj = _top.load_relaxed();
    for (;;) {
      if (pointer_delta(_end, obj) < word_size) {
        return nullptr;
      }
      HeapWord* new_top = obj + word_size;
      HeapWord* prev = _top.compare_exchange(obj, new_top, memory_order_relaxed);
      if (prev == obj) {
        return obj;
      }
      obj = prev;
    }
  }

  // Lock-free variable-size TLAB tail-packing allocation (from RegionGC).
  inline HeapWord* par_allocate_at_least(size_t min_words,
                                         size_t max_words,
                                         size_t* actual_words) {
    HeapWord* obj = _top.load_relaxed();
    for (;;) {
      size_t avail = pointer_delta(_end, obj);
      if (avail < min_words) {
        return nullptr;
      }
      size_t alloc_words = align_down(MIN2(avail, max_words), MinObjAlignment);
      if (alloc_words < min_words) {
        return nullptr;
      }
      HeapWord* new_top = obj + alloc_words;
      HeapWord* prev = _top.compare_exchange(obj, new_top, memory_order_relaxed);
      if (prev == obj) {
        *actual_words = alloc_words;
        return obj;
      }
      obj = prev;
    }
  }

  // Single-owner STW bump allocation (for exclusive worker evacuation targets).
  inline HeapWord* allocate_stw(size_t word_size) {
    HeapWord* obj = _top.load_relaxed();
    if (pointer_delta(_end, obj) < word_size) {
      return nullptr;
    }
    _top.store_relaxed(obj + word_size);
    return obj;
  }

  // Revert the last STW bump allocation on forwarding CAS loss.
  inline void undo_allocate_stw(HeapWord* obj, size_t word_size) {
    assert(_top.load_relaxed() == obj + word_size, "undo must match last allocation");
    _top.store_relaxed(obj);
  }
};

#endif // SHARE_GC_LOWMEM_LOWMEMREGION_HPP
