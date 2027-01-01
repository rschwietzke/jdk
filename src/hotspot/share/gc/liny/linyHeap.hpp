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

#ifndef SHARE_GC_LINY_LINYHEAP_HPP
#define SHARE_GC_LINY_LINYHEAP_HPP

#include "gc/liny/linyCardTable.hpp"
#include "gc/liny/linyMarkBitMap.hpp"
#include "gc/liny/linyRegion.hpp"
#include "gc/shared/ageTable.hpp"
#include "gc/shared/collectedHeap.hpp"
#include "gc/shared/gcTimer.hpp"
#include "gc/shared/gcTrace.hpp"
#include "gc/shared/partialArraySplitter.hpp"
#include "gc/shared/referenceProcessor.hpp"
#include "gc/shared/taskqueue.hpp"
#include "memory/reservedSpace.hpp"
#include "runtime/atomic.hpp"
#include "services/memoryManager.hpp"
#include "utilities/growableArray.hpp"
#include "utilities/stack.hpp"

class LinyMemoryPool;
class LinyServiceThread;
class WorkerThreads;

typedef OverflowTaskQueue<ScannerTask, mtGC, 16384>  LinyMarkTaskQueue;
typedef GenericTaskQueueSet<LinyMarkTaskQueue, mtGC> LinyMarkTaskQueueSet;

// LinyHeap: Combines TinyGC's two-ended regional generational architecture,
// zero-copy eager humongous reclamation, 3-tier collection lifecycle, L1
// fast-attribute hot paths, and post-safepoint OS return hysteresis with
// LeanGC's parallel Major GC marking & pointer adjustment, full class
// unloading, true-idle shrink + native C-heap trimming, and manageable flags.
//
// Virtual address layout (<= 3 VMAs, zero VMA splitting on Linux):
//
//   low_base                                                           high_end
//   +-------------------------+--------------------+--------------------------+
//   | Small regions (grow up) |  Uncommitted gap   | Humongous (grow down)    |
//   | Eden / Survivor / Old   |    (PROT_NONE)     | Starts/ContinuesHumongous|
//   +-------------------------+--------------------+--------------------------+
//   0                     _low_frontier        _high_frontier      _num_regions
class LinyHeap : public CollectedHeap {
  friend class VMStructs;
  friend class LinyYoungGC;
  friend class LinyOldGC;

private:
  // Region geometry
  size_t     _region_bytes;
  size_t     _region_words;
  uint       _region_shift;
  size_t     _humongous_threshold_words;
  uint32_t   _num_regions;

  // Monotonic two-ended commit frontiers: 0 <= _low_frontier <= _high_frontier <= _num_regions
  uint32_t   _low_frontier;
  uint32_t   _high_frontier;

  // Optional CDS archived heap contiguous span in Old regions
  uint32_t   _archive_start_idx;
  uint32_t   _archive_region_count;
  HeapWord*  _archive_end;

  // Region descriptor array (length _num_regions, lazily faulted zero pages)
  LinyRegion* _regions;

  // Compact 1-byte-per-region biased fast-test array for Young/Old hot loops (lazily faulted).
  uint8_t*    _fast_attr;
  uint8_t*    _fast_attr_biased;

  // Active allocation region for Eden (accessed lock-free by mutators via CAS)
  Atomic<LinyRegion*> _current_eden;

  // Current Old destination region during evacuation / promotion
  LinyRegion* _current_old_alloc;

  // Current ToSurvivor destination region during young evacuation
  LinyRegion* _current_survivor_alloc;

  // Monotonic scan cursors during Young GC (O(newly evacuated) instead of O(depth * all Old))
  LinyRegion* _young_pre_old_alloc;
  int         _young_surv_scan_idx;
  int         _young_old_scan_idx;
  int         _young_hum_objarr_scan_idx;

  // Region index lists (maintained under Heap_lock or at safepoint)
  GrowableArrayCHeap<uint32_t, mtGC> _eden_regions;
  GrowableArrayCHeap<uint32_t, mtGC> _survivor_regions;
  GrowableArrayCHeap<uint32_t, mtGC> _to_survivor_regions;
  GrowableArrayCHeap<uint32_t, mtGC> _old_regions;
  GrowableArrayCHeap<uint32_t, mtGC> _humongous_regions; // StartsHumongous indices
  GrowableArrayCHeap<uint32_t, mtGC> _young_hum_objarr_queue; // Live young objArray humongous to scan in Young GC

  struct PendingReturnBatch {
    uint32_t start_idx;
    uint32_t len;
  };
  GrowableArrayCHeap<PendingReturnBatch, mtGC> _pending_os_returns;
  Mutex* _pending_os_returns_lock;
  bool   _pending_bitmap_release;

  // Accounting (bytes & region counts)
  size_t _eden_bytes;
  size_t _survivor_bytes;
  size_t _old_bytes;
  size_t _humongous_bytes;
  size_t _young_humongous_bytes;
  size_t _committed_regions;
  Atomic<size_t> _os_returned_regions;
  Atomic<size_t> _pending_os_return_regions;

  // Live-set-driven soft pacing (no -Xmx / -Xms required)
  size_t   _last_live_bytes;
  size_t   _last_old_live_bytes;
  size_t   _old_gc_trigger_bytes;
  uint32_t _low_free_hint;       // Lower bound for first Free/PendingReturn region in [0, _low_frontier)
  size_t   _soft_target_bytes;
  size_t   _young_budget_bytes;
  Atomic<size_t> _young_allocated_bytes; // Eden + newly allocated humongous since last GC

  // GC-CPU-adaptive Eden expansion (0..32 MB) for tiny-live / high-alloc workloads
  jlong  _last_gc_end_ns;
  jlong  _last_old_gc_ns;
  double _gc_cpu_ewma_pct;
  size_t _adaptive_eden_extra_bytes;
  double _young_surv_pct_ewma; // Fast-attack / slow-decay Young survival % for copy-reserve sizing

  // Idle shrink, active post-drop Old probe backoff, & native C-heap trim state
  jlong         _old_probe_backoff_ms;
  jlong         _last_native_trim_ns;
  Atomic<jlong> _last_gc_activity_ns;
  Atomic<bool>  _idle_gc_done;
  Atomic<bool>  _trim_native_requested;

  // Survivor aging & dynamic tenuring
  AgeTable _age_table;
  uint     _tenuring_threshold;
  uint32_t _to_survivor_region_limit;
  size_t   _young_promoted_words;

  // Card table, BOT, and lazy mark bitmap
  LinyCardTable*        _card_table;
  LinyBlockOffsetTable* _bot;
  LinyMarkBitMap*       _mark_bitmap;

  // Parallel Young & Major GC worker pool & sleeping service thread
  WorkerThreads*        _workers;
  uint                  _max_workers;
  LinyMarkTaskQueueSet* _mark_task_queues;
  LinyMarkTaskQueue**   _worker_mark_queues;
  PartialArraySplitter* _worker_splitters;
  Mutex*                _gc_alloc_lock;
  LinyServiceThread*    _service_thread;

  // Reference processors (young-only discovery vs full-heap discovery)
  ReferenceProcessor* _young_ref_processor;
  ReferenceProcessor* _full_ref_processor;

  // Serviceability
  GCMemoryManager* _young_manager;
  GCMemoryManager* _old_manager;
  LinyMemoryPool*  _pool;

  // GC timers
  STWGCTimer* _young_timer;
  STWGCTimer* _old_timer;

  // Promotion failure state during Young GC
  Atomic<bool> _promotion_failed;
  Stack<oop, mtGC> _promo_failure_scan_stack;
  bool _promo_failure_drain_in_progress;
  jlong _safepoint_soft_ref_clock;
  bool  _use_safepoint_soft_ref_clock;

  // Internal allocation helpers (caller holds Heap_lock or is at safepoint)
  void recommit_returned_region(LinyRegion* r);
  LinyRegion* allocate_low_region(LinyRegion::State new_state);
  LinyRegion* allocate_humongous_span(uint32_t num_regions, size_t word_size);
  bool commit_low_regions(uint32_t target_frontier);
  bool commit_high_regions(uint32_t target_frontier);

  HeapWord* allocate_small_fast(size_t word_size);
  HeapWord* allocate_small_locked(size_t word_size, bool is_tlab, bool allow_exceed_budget);
  HeapWord* allocate_humongous_locked(size_t word_size, bool allow_exceed_budget);
  HeapWord* mem_allocate_work(size_t word_size, bool is_tlab);

  // Allocation inside Old/Survivor during GC (inline fast path, slow region refill)
  inline HeapWord* allocate_in_to_survivor(size_t word_size);
  inline HeapWord* allocate_in_old(size_t word_size);
  HeapWord* allocate_in_to_survivor_slow(size_t word_size);
  HeapWord* allocate_in_old_slow(size_t word_size);

  // Region lifecycle & OS memory return
  void free_region(LinyRegion* r);
  void free_humongous_span(LinyRegion* start_region);
  void return_free_regions_to_os(bool eager_all, bool drain_cushions = false);
  void drain_pending_os_returns();
  void reclaim_pending_os_returns_at_safepoint();
  bool reclaim_queued_pending_locked(bool high_end);
  void update_gc_cpu_pacing(jlong gc_start_ns, jlong gc_end_ns);
  void recompute_pacing();
  void update_old_pacing();
  bool should_trigger_old_gc() const;

  // Collection entry points (at safepoint)
  bool do_young_collection(bool clear_soft_refs);
  bool do_old_collection(bool clear_soft_refs,
                         bool force_compact,
                         uint32_t needed_humongous_span = 0,
                         bool is_idle = false);
  void do_emergency_compact(bool mark_already_done, bool clear_soft_refs);

  // Young GC helpers
  void scan_dirty_old_and_humongous_cards();
  void scan_dirty_cards_in_old_region(LinyRegion* r, HeapWord* scan_end);
  void scan_dirty_cards_in_objarray_humongous(LinyRegion* r);
  void scan_evacuated_objs();
  oop  copy_to_survivor_or_old(oop old_obj, bool& dst_is_young);
  void handle_promotion_failure(oop old_obj);
  void drain_promo_failure_scan_stack();
  void remove_young_forwarding_pointers();
  void do_young_evacuation_parallel(uint n_workers, int pre_old_count);

  // Old/Full GC helpers
  void mark_live_objects(bool clear_soft_refs);
  void mark_live_objects_serial(bool clear_soft_refs);
  void mark_live_objects_parallel(bool clear_soft_refs);
  void free_completely_dead_regions();

  void gc_prologue();
  void gc_epilogue();

  void print_tracing_info() const override {}
  void stop() override;

public:
  LinyHeap();

  static LinyHeap* heap() {
    return named_heap<LinyHeap>(CollectedHeap::Liny);
  }

  Name kind() const override { return CollectedHeap::Liny; }
  const char* name() const override { return "Liny"; }

  jint initialize() override;
  void post_initialize() override;
  void initialize_serviceability() override;

  // Safepoint coordination for LinyServiceThread post-safepoint OS return drain
  void safepoint_synchronize_begin() override;
  void safepoint_synchronize_end() override;

  void service_tick();
  void do_idle_collection(bool is_idle = true);

  GrowableArray<GCMemoryManager*> memory_managers() override;
  GrowableArray<MemoryPool*> memory_pools() override;

  // Geometry & lookups
  size_t   region_bytes() const  { return _region_bytes; }
  size_t   region_words() const  { return _region_words; }
  uint     region_shift() const  { return _region_shift; }
  uint32_t num_regions() const   { return _num_regions; }
  uint32_t low_frontier() const  { return _low_frontier; }
  uint32_t high_frontier() const { return _high_frontier; }
  size_t   humongous_threshold_words() const { return _humongous_threshold_words; }

  // Parallel Young & Major GC accessors
  WorkerThreads*        workers() const                  { return _workers; }
  uint                  max_workers() const              { return _max_workers; }
  LinyMarkTaskQueueSet* mark_task_queues() const         { return _mark_task_queues; }
  LinyMarkTaskQueue*    worker_mark_queue(uint id) const { return _worker_mark_queues[id]; }
  PartialArraySplitter* worker_splitter(uint id) const   { return &_worker_splitters[id]; }
  ReferenceProcessor*   young_ref_processor() const      { return _young_ref_processor; }
  ReferenceProcessor*   full_ref_processor() const       { return _full_ref_processor; }
  uint                  tenuring_threshold() const       { return _tenuring_threshold; }
  bool                  promotion_failed() const         { return _promotion_failed.load_relaxed(); }
  void                  set_promotion_failed()           { _promotion_failed.store_relaxed(true); }
  const GrowableArrayCHeap<uint32_t, mtGC>& old_regions() const       { return _old_regions; }
  const GrowableArrayCHeap<uint32_t, mtGC>& humongous_regions() const { return _humongous_regions; }
  LinyRegion*           par_allocate_to_survivor_region();
  LinyRegion*           par_allocate_old_region();

  // Fast 1-byte-per-region attribute values during Young/Old GC
  enum FastAttr : uint8_t {
    AttrNotInCSet      = 0,
    AttrInCSet         = 1,
    AttrToSurvivor     = 2,
    AttrYoungHumongous = 3
  };

  inline bool is_in_reserved(const void* addr) const;
  inline uint32_t region_index_for(const void* addr) const;
  inline LinyRegion* region_for(const void* addr) const;
  inline LinyRegion* region_at(uint32_t idx) const;
  inline uint8_t fast_attr_for(const void* addr) const;

  inline bool is_young_humongous(const LinyRegion* start_r) const;
  inline bool is_in_young(const void* p) const;
  void enqueue_young_humongous_objarray(uint32_t start_idx) {
    _young_hum_objarr_queue.append(start_idx);
  }

  LinyCardTable* card_table() const { return _card_table; }
  LinyBlockOffsetTable* bot() const { return _bot; }
  LinyMarkBitMap* mark_bitmap() const { return _mark_bitmap; }

  // Capacity & usage
  size_t max_capacity() const override { return _reserved.byte_size(); }
  size_t capacity() const override;
  size_t used() const override;
  size_t soft_target_bytes() const { return _soft_target_bytes; }
  bool   use_safepoint_soft_ref_clock() const { return _use_safepoint_soft_ref_clock; }
  jlong  safepoint_soft_ref_clock() const { return _safepoint_soft_ref_clock; }

  bool is_in(const void* p) const override;
  bool requires_barriers(stackChunkOop obj) const override;

  // Allocation
  HeapWord* mem_allocate(size_t size) override;
  HeapWord* allocate_new_tlab(size_t min_size,
                              size_t requested_size,
                              size_t* actual_size) override;

  size_t tlab_capacity() const override;
  size_t tlab_used() const override;
  size_t max_tlab_size() const override;
  size_t unsafe_max_tlab_alloc() const override;

  // Collection callbacks
  HeapWord* satisfy_failed_allocation(size_t word_size, bool is_tlab);
  void collect_at_safepoint(bool full);
  void collect(GCCause::Cause cause) override;
  void do_full_collection(bool clear_all_soft_refs) override;

  // Object iteration & block parsing
  void object_iterate(ObjectClosure* cl) override;
  HeapWord* block_start(const void* addr) const;
  bool block_is_obj(const HeapWord* addr) const;

  // Pinning (GCLocker)
  void pin_object(JavaThread* thread, oop obj) override;
  void unpin_object(JavaThread* thread, oop obj) override;

  // NMethod hooks
  void register_nmethod(nmethod* nm) override;
  void unregister_nmethod(nmethod* nm) override;
  void verify_nmethod(nmethod* nm) override;

  // CDS archived heap support
  bool can_load_archived_objects() const override { return true; }
  HeapWord* allocate_loaded_archive_space(size_t word_size) override;
  void complete_loaded_archive_space(MemRegion archive_space) override;

  // Verification & printing
  void prepare_for_verify() override;
  void verify(VerifyOption option) override;
  void print_heap_on(outputStream* st) const override;
  void print_gc_on(outputStream* st) const override;
  bool print_location(outputStream* st, void* addr) const override;
  void gc_threads_do(ThreadClosure* tc) const override;
};

#endif // SHARE_GC_LINY_LINYHEAP_HPP
