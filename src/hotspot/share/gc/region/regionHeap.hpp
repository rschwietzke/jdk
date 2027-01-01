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

#ifndef SHARE_GC_REGION_REGIONHEAP_HPP
#define SHARE_GC_REGION_REGIONHEAP_HPP

#include "gc/region/regionBlockOffsetTable.hpp"
#include "gc/region/regionCardTable.hpp"
#include "gc/region/regionManager.hpp"
#include "gc/region/regionMarkBitMap.hpp"
#include "gc/shared/collectedHeap.hpp"
#include "gc/shared/gcTimer.hpp"
#include "gc/shared/gcTrace.hpp"
#include "gc/shared/referenceProcessor.hpp"
#include "gc/shared/workerThread.hpp"
#include "runtime/atomic.hpp"
#include "services/memoryManager.hpp"
#include "utilities/growableArray.hpp"

class RegionMemoryPool;
class RegionYoungCollector;
class RegionIdleDisclaimTask;

class RegionGCTracer : public OldGCTracer, public CHeapObj<mtGC> {
public:
  RegionGCTracer() : OldGCTracer(Region) {}
};

class RegionYoungGCTracer : public YoungGCTracer, public CHeapObj<mtGC> {
public:
  RegionYoungGCTracer() : YoungGCTracer(Region) {}
};

class RegionIsAliveClosure : public BoolObjectClosure {
  const RegionMarkBitMap* _bitmap;

public:
  explicit RegionIsAliveClosure(const RegionMarkBitMap* bitmap) : _bitmap(bitmap) {}
  bool do_object_b(oop obj) override {
    return _bitmap->is_marked(obj);
  }
};

class RegionIsScavengableClosure : public BoolObjectClosure {
public:
  bool do_object_b(oop obj) override;
};

class RegionYoungIsAliveClosure : public BoolObjectClosure {
public:
  bool do_object_b(oop obj) override;
};

// RegionHeap: Region-based collector built on CardTableBarrierSet with
// zero compiler changes, zero background GC threads, flexible Small/Medium/Large
// region sizes, generational Young regions, on-demand mark bitmap, and immediate
// MADV_DONTNEED OS memory return.
class RegionHeap : public CollectedHeap {
  friend class VMStructs;
  friend class RegionCollector;
  friend class RegionYoungCollector;

private:
  RegionManager          _region_manager;
  RegionCardTable*       _card_table;
  RegionBlockOffsetTable _bot;
  RegionMarkBitMap       _mark_bitmap;
  WorkerThreads*         _workers;

  AlwaysTrueClosure          _always_true_closure;
  RegionIsAliveClosure       _is_alive_closure;
  RegionIsScavengableClosure _is_scavengable;
  RegionYoungIsAliveClosure  _young_is_alive_closure;
  ReferenceProcessor*        _ref_processor;
  ReferenceProcessor*        _young_ref_processor;

  STWGCTimer             _gc_timer;
  RegionGCTracer         _gc_tracer;
  RegionYoungGCTracer    _young_gc_tracer;

  GCMemoryManager        _memory_manager;
  RegionMemoryPool*      _pool;

  // Current active allocation regions (lock-free bump-pointer fast path).
  Atomic<RegionDesc*>    _current_small_region;
  Atomic<RegionDesc*>    _current_medium_region;

  // Reusable card-aligned Old promotion target regions across Minor GCs.
  GrowableArrayCHeap<RegionDesc*, mtGC> _reusable_old_small;
  GrowableArrayCHeap<RegionDesc*, mtGC> _reusable_old_medium;

  // Size class boundaries in HeapWords.
  size_t                 _small_object_limit_words;
  size_t                 _medium_object_limit_words;
  size_t                 _max_tlab_size;

  // Adaptive GC triggering & generational footprint tracking.
  Atomic<size_t>         _used_bytes;
  Atomic<size_t>         _young_bytes;
  Atomic<size_t>         _old_bytes;
  Atomic<size_t>         _allocated_bytes_since_gc;
  Atomic<size_t>         _allocated_bytes_since_full_gc;
  size_t                 _last_live_bytes;
  size_t                 _last_old_live_bytes;
  size_t                 _gc_trigger_bytes;
  size_t                 _young_trigger_bytes;
  size_t                 _old_trigger_bytes;

  // Live OS / container memory-pressure adaptation (allows safe zero--Xmx operation).
  uint                   _effective_headroom_percent;
  uint                   _effective_compact_threshold_percent;
  size_t                 _dynamic_young_max_bytes;
  size_t                 _dynamic_soft_max_bytes;

  // Survival-rate & allocation-rate driven Young autotune.
  jlong                  _last_minor_gc_ns;
  size_t                 _autotune_young_bytes;

  // Periodic idle memory return registered on HotSpot's existing WatcherThread
  // (zero extra GC threads).
  RegionIdleDisclaimTask* _idle_disclaim_task;

  // Allocation & trigger helpers.
  void update_os_memory_pressure();
  size_t effective_soft_max_bytes() const;
  size_t compute_young_trigger_bytes(size_t old_live) const;
  bool should_trigger_minor_gc_locked(size_t extra_bytes) const;
  bool should_trigger_full_gc_locked(size_t extra_bytes) const;
  bool should_trigger_gc_locked(size_t extra_bytes, bool is_young_alloc) const;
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
  RegionHeap();

  static RegionHeap* heap();

  Name kind() const override { return CollectedHeap::Region; }
  const char* name() const override { return "Region"; }

  jint initialize() override;
  void initialize_serviceability() override;
  void post_initialize() override;

  GrowableArray<GCMemoryManager*> memory_managers() override;
  GrowableArray<MemoryPool*> memory_pools() override;

  size_t max_capacity() const override { return _region_manager.max_capacity_bytes(); }
  size_t capacity()     const override;
  size_t used()         const override { return _used_bytes.load_relaxed(); }

  bool is_in(const void* p) const override;
  inline bool is_in_reserved(const void* p) const { return _reserved.contains(p); }
  inline bool is_in_young(const void* p) const;
  inline bool is_in_young_cset(const void* p) const;

  bool requires_barriers(stackChunkOop obj) const override;

  // Allocation
  HeapWord* mem_allocate(size_t size) override;
  HeapWord* allocate_new_tlab(size_t min_size,
                              size_t requested_size,
                              size_t* actual_size) override;

  size_t tlab_capacity()         const override { return MAX2(capacity(), _young_trigger_bytes); }
  size_t tlab_used()             const override { return used(); }
  size_t max_tlab_size()         const override { return _max_tlab_size; }
  size_t unsafe_max_tlab_alloc() const override { return _max_tlab_size * HeapWordSize; }

  // Collection entry points
  void collect(GCCause::Cause cause) override;
  void do_full_collection(bool clear_all_soft_refs) override;

  // Safepoint callbacks (invoked by VM operations)
  HeapWord* satisfy_failed_allocation(size_t word_size, bool is_tlab);
  void collect_at_safepoint(bool clear_all_soft_refs);
  bool collect_minor_at_safepoint();
  bool should_clear_all_soft_refs() const;

  // Update trigger budgets and accounting after GC.
  void update_after_full_gc(size_t live_bytes);
  void update_after_minor_gc(size_t survived_young_bytes, size_t promoted_old_bytes, size_t old_bytes_total);

  // Reusable card-aligned Old target regions for Minor GC promotion.
  GrowableArrayCHeap<RegionDesc*, mtGC>* reusable_old_small()  { return &_reusable_old_small; }
  GrowableArrayCHeap<RegionDesc*, mtGC>* reusable_old_medium() { return &_reusable_old_medium; }
  void clear_reusable_old_regions() {
    _reusable_old_small.clear();
    _reusable_old_medium.clear();
  }

  // Pinning support (per-region pin count; pinned regions are never compacted/evacuated).
  void pin_object(JavaThread* thread, oop obj) override;
  void unpin_object(JavaThread* thread, oop obj) override;

  // Heap walking
  void object_iterate(ObjectClosure* cl) override;

  // Workers (STW pause workers only; zero concurrent background threads)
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
  RegionManager* region_manager() { return &_region_manager; }
  const RegionManager* region_manager() const { return &_region_manager; }
  RegionBlockOffsetTable* bot() { return &_bot; }
  const RegionBlockOffsetTable* bot() const { return &_bot; }
  RegionMarkBitMap* mark_bitmap() { return &_mark_bitmap; }
  RegionCardTable* card_table() const { return _card_table; }
  ReferenceProcessor* ref_processor() const { return _ref_processor; }
  ReferenceProcessor* young_ref_processor() const { return _young_ref_processor; }
  RegionIsAliveClosure* is_alive_closure() { return &_is_alive_closure; }
  STWGCTimer* gc_timer() { return &_gc_timer; }
  RegionGCTracer* gc_tracer() { return &_gc_tracer; }
  RegionYoungGCTracer* young_gc_tracer() { return &_young_gc_tracer; }
  GCMemoryManager* gc_memory_manager() { return &_memory_manager; }
  uint effective_compact_threshold_percent() const { return _effective_compact_threshold_percent; }
  bool is_under_os_memory_pressure() const { return _dynamic_young_max_bytes != SIZE_MAX; }
  uint32_t warm_young_granules_budget() const;
  uint32_t warm_full_gc_granules_budget() const;
  void idle_disclaim_tick();

  void clear_active_alloc_regions() {
    _current_small_region.store_relaxed(nullptr);
    _current_medium_region.store_relaxed(nullptr);
  }
};

#endif // SHARE_GC_REGION_REGIONHEAP_HPP
