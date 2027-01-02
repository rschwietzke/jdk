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

#ifndef SHARE_GC_LEAN_LEANHEAP_HPP
#define SHARE_GC_LEAN_LEANHEAP_HPP

#include "gc/lean/leanBlockOffsetTable.hpp"
#include "gc/lean/leanCardTable.hpp"
#include "gc/shared/collectedHeap.hpp"
#include "gc/shared/referenceProcessor.hpp"
#include "gc/shared/space.hpp"
#include "memory/virtualspace.hpp"
#include "runtime/atomic.hpp"
#include "services/memoryManager.hpp"

class LeanMemoryPool;
class LeanServiceThread;
class STWGCTimer;
class WorkerThreads;

// Young generation layout inside _young_reserved:
//   [ surv0 (fixed) | surv1 (fixed) | eden (dynamic, commits/uncommits at high end) ]
//
// 1-age survivor policy (encoded purely by address, zero markWord age bits):
//   - Live objects in eden -> evacuate to _to_space (spill to _old_space if full).
//   - Live objects in _from_space (already survived 1 minor GC) -> promote to _old_space.
//   - Because survivors sit at fixed low offsets, eden can always expand/shrink/uncommit
//     freely after every minor and full GC regardless of survivor swap state.

class LeanHeap : public CollectedHeap {
  friend class LeanFullGC;

private:
  MemRegion             _young_reserved;
  MemRegion             _old_reserved;

  VirtualSpace          _young_vs;
  VirtualSpace          _old_vs;

  ContiguousSpace*      _surv0_space;
  ContiguousSpace*      _surv1_space;
  ContiguousSpace*      _from_space;
  ContiguousSpace*      _to_space;
  ContiguousSpace*      _eden_space;
  ContiguousSpace*      _old_space;

  size_t                _survivor_bytes;
  size_t                _eden_min_bytes;
  size_t                _eden_max_bytes;
  size_t                _eden_target_bytes;

  LeanCardTable*        _card_table;
  LeanBlockOffsetTable* _old_bot;
  WorkerThreads*        _workers;
  LeanServiceThread*    _service_thread;

  SpanSubjectToDiscoveryClosure _young_ref_discoverer;
  ReferenceProcessor*   _young_ref_processor;
  STWGCTimer*           _minor_gc_timer;

  GCMemoryManager*      _minor_manager;
  GCMemoryManager*      _full_manager;
  LeanMemoryPool*       _nursery_pool;
  LeanMemoryPool*       _old_pool;

  jlong                 _last_full_gc_time_ns;
  jlong                 _last_minor_gc_time_ns;
  jlong                 _last_periodic_check_ns;
  jlong                 _last_native_trim_ns;
  Atomic<jlong>         _last_gc_activity_ns;
  Atomic<bool>          _idle_gc_done;
  Atomic<bool>          _trim_native_requested;
  uint                  _minor_gcs_since_full_gc;
  size_t                _commit_granularity;
  size_t                _old_gc_threshold;
  size_t                _old_used_at_periodic_check;

  // F8 (2C): GCTimeRatio / SoftMaxHeapSize / GC CPU thrash guard state
  jlong                 _last_gc_end_ns;
  jlong                 _minor_gc_time_ns_since_full;
  jlong                 _gc_cpu_debt_ns;
  double                _gc_cpu_ewma;
  double                _adaptive_headroom_mult;
  Atomic<size_t>        _last_seen_soft_max_heap_size;
  jlong                 _last_full_gc_duration_ns;
  jlong                 _last_headroom_decay_ns;

  static constexpr jlong GcCpuBucketMaxNs = 2 * NANOSECS_PER_SEC;

  size_t align_commit(size_t bytes) const;
  size_t humongous_threshold_bytes() const {
    return _eden_max_bytes / 2;
  }
  size_t compute_base_eden_bytes(size_t old_live_bytes) const;
  size_t compute_desired_old_bytes(size_t old_live_bytes,
                                   size_t extra_needed_bytes,
                                   bool snap_to_base) const;
  void update_gc_cpu_bucket(jlong gc_start_ns, jlong gc_end_ns);
  void record_minor_gc_timing(jlong gc_start_ns, jlong gc_end_ns);
  void record_full_gc_timing(jlong gc_start_ns, jlong gc_end_ns,
                             bool is_idle, bool is_explicit);
  double live_gc_cpu_frac(jlong now_ns) const;
  void decay_adaptive_headroom_after_minor_gc(jlong now_ns);
  void update_adaptive_headroom_mult(bool snap_to_base);
  bool is_thrash_guard_active() const;

  bool resize_eden_to(size_t target_eden_bytes);
  void adapt_eden_after_minor_gc(jlong now_ns);
  void reset_eden_after_full_gc(size_t old_live_bytes);

  bool expand_old_to(size_t target_bytes);
  void shrink_old_to(size_t target_bytes);
  void resize_after_full_gc(size_t extra_needed_bytes, bool snap_to_base);

  HeapWord* allocate_in_old_locked(size_t word_size, bool allow_expand);
  HeapWord* mem_allocate_noexpand(size_t word_size, bool is_tlab, bool heap_lock_held);
  HeapWord* expand_and_allocate_during_init(size_t word_size, bool is_tlab);
  HeapWord* mem_allocate_work(size_t word_size, bool is_tlab);

  bool should_do_minor_gc(size_t word_size, bool is_tlab, bool* out_is_periodic = nullptr);
  void do_minor_collection(bool clear_soft_refs);
  void do_full_collection_internal(bool clear_all_soft_refs,
                                   bool force_full_compact,
                                   size_t extra_needed_bytes,
                                   bool is_idle = false,
                                   bool is_periodic = false);

  void gc_prologue();
  void gc_epilogue();

  void print_tracing_info() const override {}
  void stop() override;

public:
  LeanHeap();

  void service_tick();
  void do_idle_full_collection();

  static LeanHeap* heap();

  Name kind() const override { return CollectedHeap::Lean; }
  const char* name() const override { return "Lean"; }

  jint initialize() override;
  void post_initialize() override;
  void initialize_serviceability() override;

  size_t capacity() const override;
  size_t used() const override;
  size_t max_capacity() const override;

  size_t nursery_capacity() const { return _eden_space->capacity() + _from_space->capacity(); }
  size_t nursery_used() const     { return _eden_space->used() + _from_space->used(); }
  size_t nursery_max_capacity() const { return _eden_max_bytes + _survivor_bytes; }

  size_t old_capacity() const     { return _old_space->capacity(); }
  size_t old_used() const         { return _old_space->used(); }
  size_t old_max_capacity() const { return _old_reserved.byte_size(); }

  MemRegion reserved_region() const { return _reserved; }
  HeapWord* mark_span_base() const  { return _reserved.start(); }
  HeapWord* mark_span_end() const   { return _old_space->top(); }

  ContiguousSpace*      eden_space() const  { return _eden_space; }
  ContiguousSpace*      from_space() const  { return _from_space; }
  ContiguousSpace*      to_space() const    { return _to_space; }
  ContiguousSpace*      old_space() const   { return _old_space; }
  LeanCardTable*        card_table() const  { return _card_table; }
  LeanBlockOffsetTable* old_bot() const     { return _old_bot; }
  WorkerThreads*        workers() const     { return _workers; }

  bool is_in_reserved(const void* p) const { return _reserved.contains(p); }
  bool is_in_young(const void* p) const {
    return (uintptr_t)((const char*)p - (const char*)_young_reserved.start()) < _young_reserved.byte_size();
  }
  bool is_in_eden(const void* p) const     { return _eden_space->is_in_reserved(p); }
  bool is_in(const void* p) const override;

  HeapWord* old_block_start(const void* addr) const;
  oop evacuate_young(oop obj);
  void ensure_old_capacity_for_compaction(size_t live_words);

  HeapWord* mem_allocate(size_t size) override;
  HeapWord* allocate_new_tlab(size_t min_size,
                              size_t requested_size,
                              size_t* actual_size) override;

  size_t tlab_capacity() const override;
  size_t tlab_used() const override;
  size_t max_tlab_size() const override;
  size_t unsafe_max_tlab_alloc() const override;

  HeapWord* satisfy_failed_allocation(size_t word_size, bool is_tlab);
  void collect_at_safepoint(bool full);
  void collect(GCCause::Cause cause) override;
  void do_full_collection(bool clear_all_soft_refs) override;

  bool requires_barriers(stackChunkOop obj) const override { return !is_in_young(obj); }

  void register_nmethod(nmethod* nm) override;
  void unregister_nmethod(nmethod* nm) override;
  void verify_nmethod(nmethod* nm) override;
  void prune_scavengable_nmethods();
  void prune_unlinked_nmethods();

  void object_iterate(ObjectClosure* cl) override;

  void prepare_for_verify() override { ensure_parsability(false); }
  void verify(VerifyOption option) override;

  void print_heap_on(outputStream* st) const override;
  void print_gc_on(outputStream* st) const override;
  bool print_location(outputStream* st, void* addr) const override;
  void gc_threads_do(ThreadClosure* tc) const override;

  GrowableArray<GCMemoryManager*> memory_managers() override;
  GrowableArray<MemoryPool*> memory_pools() override;

  bool can_load_archived_objects() const override { return true; }
  HeapWord* allocate_loaded_archive_space(size_t word_size) override;
  void complete_loaded_archive_space(MemRegion archive_space) override;

  void pin_object(JavaThread* thread, oop obj) override;
  void unpin_object(JavaThread* thread, oop obj) override;
};

#endif // SHARE_GC_LEAN_LEANHEAP_HPP
