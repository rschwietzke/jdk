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

#ifndef SHARE_GC_LOWMEM_LOWMEMHEAP_HPP
#define SHARE_GC_LOWMEM_LOWMEMHEAP_HPP

#include "gc/lowmem/lowmemBlockOffsetTable.hpp"
#include "gc/lowmem/lowmemCardTable.hpp"
#include "gc/lowmem/lowmemMarkBitMap.hpp"
#include "gc/lowmem/lowmemRegionManager.hpp"
#include "gc/shared/collectedHeap.hpp"
#include "gc/shared/gcTimer.hpp"
#include "gc/shared/gcTrace.hpp"
#include "gc/shared/referenceProcessor.hpp"
#include "gc/shared/workerThread.hpp"
#include "runtime/atomic.hpp"
#include "services/memoryManager.hpp"
#include "utilities/growableArray.hpp"

class LowmemMemoryPool;
class LowmemServiceThread;
class LowmemYoungCollector;
class LowmemFullCollector;

class LowmemGCTracer : public OldGCTracer, public CHeapObj<mtGC> {
public:
  LowmemGCTracer() : OldGCTracer(LowmemOld) {}
};

class LowmemYoungGCTracer : public YoungGCTracer, public CHeapObj<mtGC> {
public:
  LowmemYoungGCTracer() : YoungGCTracer(LowmemYoung) {}
};

class LowmemIsAliveClosure : public BoolObjectClosure {
  const LowmemMarkBitMap* _bitmap;

public:
  explicit LowmemIsAliveClosure(const LowmemMarkBitMap* bitmap) : _bitmap(bitmap) {}
  bool do_object_b(oop obj) override {
    return _bitmap->is_marked(obj);
  }
};

class LowmemIsScavengableClosure : public BoolObjectClosure {
public:
  bool do_object_b(oop obj) override;
};

class LowmemYoungIsAliveClosure : public BoolObjectClosure {
public:
  bool do_object_b(oop obj) override;
};

// LowmemHeap: Synthesis of RegionGC, TinyGC, and LeanGC:
// - Parallel STW Minor + Full GC built on CardTableBarrierSet (zero JIT edits)
// - Two-ended 64 KB granule topology: Low arena (CDS/Small/Medium) + High arena (Large)
// - Eager zero-copy YoungLarge reclaim (primitive & objArray) with untouched card pages
// - Two-tier Full GC: parallel selective sparse evacuation + deadlock-free two-ended sliding fallback
// - L1 biased _fast_attr table, 8-slot prefetch rings, 32-byte unrolled card scanner
// - Live OS memory-pressure sensing, tapered headroom, -XX:GCTimeRatio dial, custom SoftRef policy
// - Sleeping LowmemServiceThread for warm idle disclaim, true-idle Full GC, and malloc_trim
class LowmemHeap : public CollectedHeap {
  friend class VMStructs;
  friend class LowmemYoungCollector;
  friend class LowmemFullCollector;
  friend class LowmemServiceThread;

private:
  LowmemRegionManager    _region_manager;
  LowmemCardTable*       _card_table;
  LowmemBlockOffsetTable _bot;
  LowmemMarkBitMap       _mark_bitmap;
  WorkerThreads*         _workers;

  AlwaysTrueClosure          _always_true_closure;
  LowmemIsAliveClosure       _is_alive_closure;
  LowmemIsScavengableClosure _is_scavengable;
  LowmemYoungIsAliveClosure  _young_is_alive_closure;
  ReferenceProcessor*        _ref_processor;
  ReferenceProcessor*        _young_ref_processor;

  STWGCTimer             _gc_timer;
  LowmemGCTracer         _gc_tracer;
  LowmemYoungGCTracer    _young_gc_tracer;

  GCMemoryManager        _young_memory_manager;
  GCMemoryManager        _old_memory_manager;
  LowmemMemoryPool*      _young_pool;
  LowmemMemoryPool*      _old_pool;

  // Current active allocation regions (lock-free bump-pointer fast path).
  Atomic<LowmemRegionDesc*> _current_small_region;
  Atomic<LowmemRegionDesc*> _current_medium_region;

  // Reusable card-aligned Old promotion target regions across Minor GCs.
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> _reusable_old_small;
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC> _reusable_old_medium;

  // CDS archive span tracking (low arena prefix).
  uint32_t               _archive_start_granule;
  uint32_t               _archive_region_count;
  HeapWord*              _archive_end;

  // Size class boundaries in HeapWords.
  size_t                 _small_object_limit_words;
  size_t                 _medium_object_limit_words;
  size_t                 _max_tlab_size;

  // Consistent generational byte accounting.
  Atomic<size_t>         _young_used_bytes;
  Atomic<size_t>         _young_large_bytes;
  Atomic<size_t>         _old_used_bytes;
  Atomic<size_t>         _allocated_bytes_since_gc;
  Atomic<size_t>         _allocated_bytes_since_full_gc;

  size_t                 _last_old_live_bytes;    // Live bytes in Old after last Full GC
  size_t                 _old_promoted_since_full; // Bytes promoted/allocated in Old since last Full GC
  size_t                 _soft_target_bytes;
  size_t                 _young_trigger_bytes;
  size_t                 _old_trigger_bytes;

  // Live OS / container memory-pressure adaptation.
  uint                   _effective_headroom_percent;
  uint                   _effective_compact_threshold_percent;
  size_t                 _dynamic_young_max_bytes;
  size_t                 _dynamic_soft_max_bytes;

  // Adaptive Young ergonomics (survival EWMA + GCTimeRatio CPU dial + rate autotune).
  double                 _young_surv_pct_ewma;
  double                 _gc_cpu_ewma_pct;
  size_t                 _adaptive_eden_extra_bytes;
  uint                   _tenuring_threshold;
  uint                   _periodic_reclaim_backoff;
  jlong                  _last_gc_end_ns;
  jlong                  _last_minor_gc_ns;

  // Background service thread for idle warm disclaim, true-idle Full GC, & malloc_trim.
  LowmemServiceThread*   _service_thread;
  Atomic<jlong>          _last_activity_ns;
  Atomic<bool>           _idle_gc_done;
  Atomic<bool>           _trim_native_requested;
  jlong                  _last_trim_ns;

  // Ergonomics & trigger helpers.
  void update_os_memory_pressure();
  size_t compute_tapered_headroom(size_t live_bytes) const;
  size_t effective_soft_max_bytes() const;
  void recompute_pacing();
  void update_gc_cpu_pacing(jlong pause_ns);
  bool should_trigger_minor_gc_locked(size_t extra_bytes) const;
  bool should_trigger_full_gc_locked(size_t extra_bytes) const;
  bool should_trigger_gc_locked(size_t extra_bytes, bool is_young_alloc) const;

  void note_allocation_activity();
  void wake_service_thread();

  // Allocation helpers.
  HeapWord* try_allocate_small_fast(size_t word_size);
  HeapWord* try_allocate_tlab_fast(size_t min_words, size_t max_words, size_t* actual_words);
  HeapWord* try_allocate_medium_fast(size_t word_size);
  HeapWord* allocate_small_locked(size_t word_size, bool respect_trigger);
  HeapWord* allocate_medium_locked(size_t word_size, bool respect_trigger);
  HeapWord* allocate_large_locked(size_t word_size, bool respect_trigger);
  HeapWord* allocate_no_gc(size_t word_size, bool is_tlab, bool respect_trigger);
  HeapWord* allocate_work(size_t word_size, bool is_tlab);

  void print_tracing_info() const override {}
  void stop() override;

public:
  LowmemHeap();

  static LowmemHeap* heap();

  Name kind() const override { return CollectedHeap::Lowmem; }
  const char* name() const override { return "Lowmem"; }

  jint initialize() override;
  void initialize_serviceability() override;
  void post_initialize() override;

  GrowableArray<GCMemoryManager*> memory_managers() override;
  GrowableArray<MemoryPool*> memory_pools() override;

  size_t max_capacity() const override { return _region_manager.max_capacity_bytes(); }
  size_t capacity()     const override;
  size_t used()         const override { return young_used_bytes() + old_used_bytes(); }
  size_t young_used_bytes() const {
    return _young_used_bytes.load_relaxed() + _young_large_bytes.load_relaxed();
  }
  size_t old_used_bytes()   const { return _old_used_bytes.load_relaxed(); }
  size_t young_capacity_bytes() const { return MAX2(young_used_bytes(), _young_trigger_bytes); }
  size_t soft_target_bytes() const { return _soft_target_bytes; }

  bool is_in(const void* p) const override;
  inline bool is_in_reserved(const void* p) const { return _reserved.contains(p); }
  inline bool is_in_young(const void* p) const;
  inline bool is_in_young_cset(const void* p) const;
  inline bool is_in_young_large(const void* p) const;

  bool requires_barriers(stackChunkOop obj) const override;

  // Allocation
  HeapWord* mem_allocate(size_t size) override;
  HeapWord* allocate_new_tlab(size_t min_size,
                              size_t requested_size,
                              size_t* actual_size) override;

  size_t tlab_capacity()         const override { return MAX2(capacity(), _young_trigger_bytes); }
  size_t tlab_used()             const override { return young_used_bytes(); }
  size_t max_tlab_size()         const override { return _max_tlab_size; }
  size_t unsafe_max_tlab_alloc() const override { return _max_tlab_size * HeapWordSize; }

  // CDS archived heap support (from TinyGC & LeanGC)
  bool can_load_archived_objects() const override { return true; }
  HeapWord* allocate_loaded_archive_space(size_t word_size) override;
  void complete_loaded_archive_space(MemRegion archive_space) override;

  // Collection entry points
  void collect(GCCause::Cause cause) override;
  void do_full_collection(bool clear_all_soft_refs) override;

  // Safepoint callbacks (invoked by VM operations)
  HeapWord* satisfy_failed_allocation(size_t word_size, bool is_tlab);
  bool collect_minor_at_safepoint();
  void collect_full_at_safepoint(bool clear_all_soft_refs,
                                 bool force_compact,
                                 uint32_t needed_large_granules);
  void do_idle_full_collection();
  bool should_clear_all_soft_refs() const;

  // Service thread tick
  void service_tick();
  bool service_can_deep_sleep() const;

  // Post-GC accounting & ergonomics updates
  void update_after_minor_gc(size_t survived_young_small_bytes,
                             size_t survived_young_large_bytes,
                             size_t young_small_before_bytes,
                             size_t promoted_old_bytes,
                             size_t old_used_total_bytes,
                             jlong pause_ns);
  void update_after_full_gc(size_t live_old_bytes,
                            size_t old_used_total_bytes,
                            size_t old_used_before_bytes,
                            bool shrunk_frontiers,
                            bool is_idle_gc,
                            jlong pause_ns);

  // Reusable card-aligned Old promotion target regions across Minor GCs.
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* reusable_old_small()  { return &_reusable_old_small; }
  GrowableArrayCHeap<LowmemRegionDesc*, mtGC>* reusable_old_medium() { return &_reusable_old_medium; }
  void clear_reusable_old_regions() {
    _reusable_old_small.clear();
    _reusable_old_medium.clear();
  }

  // Per-region JNI pinning support (no GCLocker stalls).
  void pin_object(JavaThread* thread, oop obj) override;
  void unpin_object(JavaThread* thread, oop obj) override;

  // Heap walking
  void object_iterate(ObjectClosure* cl) override;

  // Workers & GC threads
  WorkerThreads* workers() const { return _workers; }
  void gc_threads_do(ThreadClosure* tc) const override;

  // NMethod hooks (tracked via ScavengableNMethods for fast Minor GC code root scanning).
  void register_nmethod(nmethod* nm) override;
  void unregister_nmethod(nmethod* nm) override;
  void verify_nmethod(nmethod* nm) override;

  // Verification & printing
  void prepare_for_verify() override;
  void verify(VerifyOption option) override;
  void print_heap_on(outputStream* st) const override;
  void print_gc_on(outputStream* st) const override;
  bool print_location(outputStream* st, void* addr) const override;

  // Internal component accessors
  LowmemRegionManager* region_manager() { return &_region_manager; }
  const LowmemRegionManager* region_manager() const { return &_region_manager; }
  LowmemBlockOffsetTable* bot() { return &_bot; }
  const LowmemBlockOffsetTable* bot() const { return &_bot; }
  LowmemMarkBitMap* mark_bitmap() { return &_mark_bitmap; }
  LowmemCardTable* card_table() const { return _card_table; }
  ReferenceProcessor* ref_processor() const { return _ref_processor; }
  ReferenceProcessor* young_ref_processor() const { return _young_ref_processor; }
  LowmemIsAliveClosure* is_alive_closure() { return &_is_alive_closure; }
  STWGCTimer* gc_timer() { return &_gc_timer; }
  LowmemGCTracer* gc_tracer() { return &_gc_tracer; }
  LowmemYoungGCTracer* young_gc_tracer() { return &_young_gc_tracer; }
  GCMemoryManager* young_memory_manager() { return &_young_memory_manager; }
  GCMemoryManager* old_memory_manager() { return &_old_memory_manager; }

  uint effective_compact_threshold_percent() const { return _effective_compact_threshold_percent; }
  uint effective_tenuring_threshold() const { return _tenuring_threshold; }
  bool is_under_os_memory_pressure() const { return _dynamic_young_max_bytes != SIZE_MAX; }
  uint32_t warm_low_granules_budget(bool is_full_gc) const;
  uint32_t warm_high_granules_budget(bool is_full_gc) const;

  void clear_active_alloc_regions() {
    _current_small_region.store_relaxed(nullptr);
    _current_medium_region.store_relaxed(nullptr);
  }
};

#endif // SHARE_GC_LOWMEM_LOWMEMHEAP_HPP
