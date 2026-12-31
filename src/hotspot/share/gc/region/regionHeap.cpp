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

#include "gc/region/regionCollector.hpp"
#include "gc/region/regionHeap.inline.hpp"
#include "gc/region/regionMemoryPool.hpp"
#include "gc/region/regionVMOperations.hpp"
#include "gc/shared/cardTableBarrierSet.hpp"
#include "gc/shared/fullGCForwarding.hpp"
#include "gc/shared/gc_globals.hpp"
#include "gc/shared/gcLocker.hpp"
#include "gc/shared/gcLogPrecious.hpp"
#include "gc/shared/locationPrinter.inline.hpp"
#include "logging/log.hpp"
#include "memory/metaspaceUtils.hpp"
#include "memory/universe.hpp"
#include "oops/oop.inline.hpp"
#include "runtime/atomicAccess.hpp"
#include "runtime/init.hpp"
#include "runtime/mutexLocker.hpp"
#include "runtime/os.hpp"
#include "runtime/safepoint.hpp"
#include "runtime/vmThread.hpp"
#include "services/memoryService.hpp"
#include "utilities/align.hpp"
#include "utilities/ostream.hpp"

RegionHeap::RegionHeap() :
    _region_manager(),
    _card_table(nullptr),
    _mark_bitmap(),
    _workers(nullptr),
    _always_true_closure(),
    _is_alive_closure(&_mark_bitmap),
    _ref_processor(nullptr),
    _gc_timer(),
    _gc_tracer(),
    _memory_manager("RegionGC"),
    _pool(nullptr),
    _current_small_region(nullptr),
    _current_medium_region(nullptr),
    _small_object_limit_words(0),
    _medium_object_limit_words(0),
    _max_tlab_size(0),
    _used_bytes(0),
    _allocated_bytes_since_gc(0),
    _last_live_bytes(0),
    _gc_trigger_bytes(0) {
}

RegionHeap* RegionHeap::heap() {
  return named_heap<RegionHeap>(CollectedHeap::Region);
}

jint RegionHeap::initialize() {
  size_t align = HeapAlignment;
  size_t max_byte_size = align_up(MaxHeapSize, align);

  ReservedHeapSpace heap_rs = Universe::reserve_heap(max_byte_size, align);
  if (!heap_rs.is_reserved()) {
    vm_exit_during_initialization("RegionGC: Could not reserve heap space");
    return JNI_ENOMEM;
  }

  initialize_reserved_region(heap_rs);

  os::trace_page_sizes("Heap",
                       MinHeapSize,
                       max_byte_size,
                       heap_rs.base(),
                       heap_rs.size(),
                       heap_rs.page_size());

  // Initialize CardTable and install standard CardTableBarrierSet (zero compiler changes).
  _card_table = new RegionCardTable(_reserved);
  _card_table->initialize(_reserved.start(), _reserved.end());
  BarrierSet::set_barrier_set(new CardTableBarrierSet(_card_table));

  // Initialize on-demand mark bitmap and region manager.
  _mark_bitmap.initialize(_reserved);
  _region_manager.initialize(heap_rs, _card_table, &_mark_bitmap);

  FullGCForwarding::initialize(_reserved);

  // STW pause worker pool (zero concurrent background threads).
  _workers = new WorkerThreads("GC Thread", ParallelGCThreads);
  if (_workers == nullptr) {
    return JNI_ENOMEM;
  }
  _workers->initialize_workers();

  // Compute object size class boundaries and TLAB limits.
  _small_object_limit_words  = RegionSmallObjectLimit / HeapWordSize;
  _medium_object_limit_words = RegionMediumObjectLimit / HeapWordSize;
  _max_tlab_size = MIN2(CollectedHeap::max_tlab_size(),
                        align_object_size(_small_object_limit_words));

  // Initial trigger before first GC: honor InitialHeapSize / SoftMaxHeapSize / MinTrigger.
  size_t init_trigger = MAX2<size_t>(RegionGCMinTriggerBytes,
                                     MIN2<size_t>(InitialHeapSize, effective_soft_max_bytes()));
  // Avoid waiting too long on large default InitialHeapSize when RSS efficiency matters.
  size_t capped_init = MIN2<size_t>(init_trigger, MAX2<size_t>(32 * M, RegionGCMinTriggerBytes));
  _gc_trigger_bytes = MIN2(capped_init, effective_soft_max_bytes());

  log_info_p(gc, init)("RegionGC initialized: Granule=%zuK Small=%zuK(<=%zuK) Medium=%zuK(<=%zuK) Large>%zuK Max=%zuM SoftMax=%zuM Workers=%u Disclaim=%s",
                       RegionGranuleSize / K,
                       RegionSmallSize / K,
                       RegionSmallObjectLimit / K,
                       RegionMediumSize / K,
                       RegionMediumObjectLimit / K,
                       RegionMediumObjectLimit / K,
                       max_byte_size / M,
                       effective_soft_max_bytes() / M,
                       ParallelGCThreads,
                       BOOL_TO_STR(RegionGCDisclaimImmediate));

  return JNI_OK;
}

void RegionHeap::initialize_serviceability() {
  _pool = new RegionMemoryPool(this);
  _memory_manager.add_pool(_pool);
}

void RegionHeap::post_initialize() {
  CollectedHeap::post_initialize();
  // ReferenceProcessor depends on statics initialized in CollectedHeap::post_initialize().
  _ref_processor = new ReferenceProcessor(&_always_true_closure,
                                          ParallelGCThreads,
                                          ParallelGCThreads,
                                          false /* concurrent_discovery */,
                                          &_is_alive_closure);
}

GrowableArray<GCMemoryManager*> RegionHeap::memory_managers() {
  GrowableArray<GCMemoryManager*> managers(1);
  managers.append(&_memory_manager);
  return managers;
}

GrowableArray<MemoryPool*> RegionHeap::memory_pools() {
  GrowableArray<MemoryPool*> pools(1);
  pools.append(_pool);
  return pools;
}

size_t RegionHeap::capacity() const {
  size_t cap = _region_manager.resident_capacity_bytes();
  size_t u = used();
  return MIN2(MAX2(cap, u), max_capacity());
}

bool RegionHeap::is_in(const void* p) const {
  if (!_reserved.contains(p)) {
    return false;
  }
  uint32_t idx = _region_manager.addr_to_granule(p);
  if (idx >= _region_manager.committed_granules()) {
    return false;
  }
  RegionDesc* head = _region_manager.head_region_for(p);
  return head->is_head() && head->is_allocated(p);
}

size_t RegionHeap::effective_soft_max_bytes() const {
  size_t soft_max = AtomicAccess::load(&SoftMaxHeapSize);
  if (soft_max == 0) {
    return max_capacity();
  }
  return clamp(soft_max, MinHeapSize, max_capacity());
}

bool RegionHeap::should_trigger_gc_locked(size_t extra_bytes) const {
  // Never trigger GC before VM initialization completes.
  if (!is_init_completed()) {
    return false;
  }
  size_t active_after = _region_manager.active_bytes() + extra_bytes;
  if (active_after > effective_soft_max_bytes()) {
    return true;
  }
  size_t alloc_since = _allocated_bytes_since_gc.load_relaxed();
  if (_last_live_bytes + alloc_since + extra_bytes > _gc_trigger_bytes) {
    return true;
  }
  return false;
}

HeapWord* RegionHeap::try_allocate_small_fast(size_t word_size) {
  RegionDesc* r = _current_small_region.load_acquire();
  if (r != nullptr) {
    HeapWord* res = r->par_allocate(word_size);
    if (res != nullptr) {
      size_t bytes = word_size * HeapWordSize;
      _used_bytes.add_then_fetch(bytes, memory_order_relaxed);
      _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
      return res;
    }
  }
  return nullptr;
}

HeapWord* RegionHeap::try_allocate_medium_fast(size_t word_size) {
  RegionDesc* r = _current_medium_region.load_acquire();
  if (r != nullptr) {
    HeapWord* res = r->par_allocate(word_size);
    if (res != nullptr) {
      size_t bytes = word_size * HeapWordSize;
      _used_bytes.add_then_fetch(bytes, memory_order_relaxed);
      _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
      return res;
    }
  }
  return nullptr;
}

HeapWord* RegionHeap::allocate_small_locked(size_t word_size, bool respect_trigger) {
  // Retry current region in case another thread installed a new one.
  HeapWord* res = try_allocate_small_fast(word_size);
  if (res != nullptr) {
    return res;
  }

  if (respect_trigger && should_trigger_gc_locked(RegionSmallSize)) {
    return nullptr;
  }

  RegionDesc* r = _region_manager.allocate_small_region();
  if (r == nullptr) {
    return nullptr;
  }

  res = r->par_allocate(word_size);
  assert(res != nullptr, "Fresh Small region must satisfy word_size=%zu", word_size);
  _current_small_region.release_store(r);

  size_t bytes = word_size * HeapWordSize;
  _used_bytes.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
  return res;
}

HeapWord* RegionHeap::allocate_medium_locked(size_t word_size, bool respect_trigger) {
  HeapWord* res = try_allocate_medium_fast(word_size);
  if (res != nullptr) {
    return res;
  }

  if (respect_trigger && should_trigger_gc_locked(RegionMediumSize)) {
    return nullptr;
  }

  RegionDesc* r = _region_manager.allocate_medium_region();
  if (r == nullptr) {
    return nullptr;
  }

  res = r->par_allocate(word_size);
  assert(res != nullptr, "Fresh Medium region must satisfy word_size=%zu", word_size);
  _current_medium_region.release_store(r);

  size_t bytes = word_size * HeapWordSize;
  _used_bytes.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
  return res;
}

HeapWord* RegionHeap::allocate_large_locked(size_t word_size, bool respect_trigger) {
  size_t bytes = word_size * HeapWordSize;
  size_t span_bytes = align_up(bytes, _region_manager.granule_bytes());

  if (respect_trigger && should_trigger_gc_locked(span_bytes)) {
    return nullptr;
  }

  RegionDesc* r = _region_manager.allocate_large_region(word_size);
  if (r == nullptr) {
    return nullptr;
  }

  _used_bytes.add_then_fetch(bytes, memory_order_relaxed);
  _allocated_bytes_since_gc.add_then_fetch(bytes, memory_order_relaxed);
  return r->bottom();
}

HeapWord* RegionHeap::allocate_no_gc(size_t word_size, bool is_tlab, bool respect_trigger) {
  if (is_tlab || word_size <= _small_object_limit_words) {
    HeapWord* res = try_allocate_small_fast(word_size);
    if (res != nullptr) {
      return res;
    }
    if (SafepointSynchronize::is_at_safepoint()) {
      return allocate_small_locked(word_size, respect_trigger);
    }
    MutexLocker ml(Heap_lock);
    return allocate_small_locked(word_size, respect_trigger);
  }

  if (word_size <= _medium_object_limit_words) {
    HeapWord* res = try_allocate_medium_fast(word_size);
    if (res != nullptr) {
      return res;
    }
    if (SafepointSynchronize::is_at_safepoint()) {
      return allocate_medium_locked(word_size, respect_trigger);
    }
    MutexLocker ml(Heap_lock);
    return allocate_medium_locked(word_size, respect_trigger);
  }

  if (SafepointSynchronize::is_at_safepoint()) {
    return allocate_large_locked(word_size, respect_trigger);
  }
  MutexLocker ml(Heap_lock);
  return allocate_large_locked(word_size, respect_trigger);
}

HeapWord* RegionHeap::allocate_work(size_t word_size, bool is_tlab) {
  assert(is_object_aligned(word_size), "word_size=%zu must be object-aligned", word_size);

  if (!is_init_completed()) {
    // During bootstrap before safepoints are enabled, bypass soft trigger.
    return allocate_no_gc(word_size, is_tlab, /* respect_trigger */ false);
  }

  for (uint try_count = 1; ; try_count++) {
    HeapWord* res = allocate_no_gc(word_size, is_tlab, /* respect_trigger */ true);
    if (res != nullptr) {
      return res;
    }

    uint gc_count_before;
    {
      MutexLocker ml(Heap_lock);
      // Retry under lock in case a GC completed while waiting for Heap_lock.
      if (is_tlab || word_size <= _small_object_limit_words) {
        res = allocate_small_locked(word_size, /* respect_trigger */ true);
      } else if (word_size <= _medium_object_limit_words) {
        res = allocate_medium_locked(word_size, /* respect_trigger */ true);
      } else {
        res = allocate_large_locked(word_size, /* respect_trigger */ true);
      }
      if (res != nullptr) {
        return res;
      }
      gc_count_before = total_collections();
    }

    VM_RegionCollectForAllocation op(word_size, is_tlab, gc_count_before);
    VMThread::execute(&op);
    if (op.gc_succeeded()) {
      return op.result();
    }

    if ((QueuedAllocationWarningCount > 0) &&
        (try_count % QueuedAllocationWarningCount == 0)) {
      log_warning(gc, ergo)("RegionHeap::allocate_work retries %u times, size=%zu %s",
                            try_count, word_size, is_tlab ? "(TLAB)" : "");
    }
  }
}

HeapWord* RegionHeap::mem_allocate(size_t size) {
  return allocate_work(size, /* is_tlab */ false);
}

HeapWord* RegionHeap::allocate_new_tlab(size_t min_size,
                                        size_t requested_size,
                                        size_t* actual_size) {
  size_t size = clamp(requested_size, min_size, _max_tlab_size);
  size = align_up(size, MinObjAlignment);
  if (size > _max_tlab_size) {
    size = align_down(_max_tlab_size, MinObjAlignment);
  }
  if (size < min_size) {
    return nullptr;
  }

  HeapWord* res = allocate_no_gc(size, /* is_tlab */ true, /* respect_trigger */ true);
  if (res != nullptr) {
    *actual_size = size;
    return res;
  }

  // If requested TLAB didn't fit, try smaller TLAB before triggering GC.
  if (min_size < size) {
    size_t min_aligned = align_up(min_size, MinObjAlignment);
    if (min_aligned <= _max_tlab_size) {
      res = allocate_no_gc(min_aligned, /* is_tlab */ true, /* respect_trigger */ true);
      if (res != nullptr) {
        *actual_size = min_aligned;
        return res;
      }
    }
  }

  // Trigger GC and allocate TLAB.
  res = allocate_work(size, /* is_tlab */ true);
  if (res != nullptr) {
    *actual_size = size;
  }
  return res;
}

HeapWord* RegionHeap::satisfy_failed_allocation(size_t word_size, bool is_tlab) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");

  // Retry first in case a preceding GC already freed space.
  HeapWord* res = allocate_no_gc(word_size, is_tlab, /* respect_trigger */ true);
  if (res != nullptr) {
    return res;
  }

  // Run normal STW collection (preserve soft references).
  collect_at_safepoint(/* clear_all_soft_refs */ false);

  res = allocate_no_gc(word_size, is_tlab, /* respect_trigger */ false);
  if (res != nullptr) {
    return res;
  }

  // Still out of space: retry clearing all soft references & maximal compaction.
  collect_at_safepoint(/* clear_all_soft_refs */ true);

  return allocate_no_gc(word_size, is_tlab, /* respect_trigger */ false);
}

void RegionHeap::collect(GCCause::Cause cause) {
  uint gc_count_before;
  uint full_gc_count_before;
  {
    MutexLocker ml(Heap_lock);
    gc_count_before = total_collections();
    full_gc_count_before = total_full_collections();
  }

  VM_RegionGCCollect op(gc_count_before, full_gc_count_before, cause);
  VMThread::execute(&op);
}

void RegionHeap::do_full_collection(bool clear_all_soft_refs) {
  collect_at_safepoint(clear_all_soft_refs);
}

bool RegionHeap::should_clear_all_soft_refs() const {
  return _gc_cause == GCCause::_metadata_GC_clear_soft_refs ||
         _gc_cause == GCCause::_wb_full_gc;
}

void RegionHeap::collect_at_safepoint(bool clear_all_soft_refs) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at safepoint");
  RegionCollector collector(this);
  collector.collect(clear_all_soft_refs);
}

void RegionHeap::update_after_gc(size_t live_bytes) {
  _last_live_bytes = live_bytes;
  _used_bytes.store_relaxed(live_bytes);
  _allocated_bytes_since_gc.store_relaxed(0);

  size_t headroom = (size_t)((double)live_bytes * (double)RegionGCHeadroomPercent / 100.0);
  headroom = MAX2<size_t>(headroom, RegionGCMinTriggerBytes);

  size_t soft_max = effective_soft_max_bytes();
  size_t target = live_bytes + headroom;
  if (target < live_bytes) { // overflow guard
    target = max_capacity();
  }
  // Honor SoftMaxHeapSize, while ensuring at least minimal headroom if live > soft_max
  // to avoid pathological back-to-back GC thrashing.
  if (live_bytes + RegionGCMinTriggerBytes <= soft_max) {
    _gc_trigger_bytes = MIN2(target, soft_max);
  } else {
    _gc_trigger_bytes = MIN2(live_bytes + RegionGCMinTriggerBytes, max_capacity());
  }

  update_capacity_and_used_at_gc();
}

void RegionHeap::pin_object(JavaThread* thread, oop obj) {
  if (obj != nullptr && _reserved.contains(obj)) {
    RegionDesc* r = _region_manager.head_region_for(obj);
    if (r->is_head()) {
      r->inc_pin_count();
    }
  }
}

void RegionHeap::unpin_object(JavaThread* thread, oop obj) {
  if (obj != nullptr && _reserved.contains(obj)) {
    RegionDesc* r = _region_manager.head_region_for(obj);
    if (r->is_head()) {
      r->dec_pin_count();
    }
  }
}

void RegionHeap::object_iterate(ObjectClosure* cl) {
  ensure_parsability(false);
  auto visit_region = [&](RegionDesc* r) {
    if (r->is_large()) {
      if (r->top() > r->bottom()) {
        cl->do_object(cast_to_oop(r->bottom()));
      }
    } else {
      HeapWord* cur = r->bottom();
      HeapWord* limit = r->top();
      while (cur < limit) {
        oop obj = cast_to_oop(cur);
        size_t sz = obj->size();
        cl->do_object(obj);
        cur += sz;
      }
    }
  };
  _region_manager.active_regions_do(visit_region);
}

bool RegionHeap::requires_barriers(stackChunkOop obj) const {
  return !is_in_young(obj);
}

void RegionHeap::gc_threads_do(ThreadClosure* tc) const {
  if (_workers != nullptr) {
    _workers->threads_do(tc);
  }
}

void RegionHeap::prepare_for_verify() {
  ensure_parsability(false);
}

class RegionVerifyOopClosure : public BasicOopIterateClosure {
  const RegionHeap* _heap;
public:
  explicit RegionVerifyOopClosure(const RegionHeap* heap) : _heap(heap) {}
  template <typename T>
  void do_oop_work(T* p) {
    T raw = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(raw)) {
      oop obj = CompressedOops::decode_not_null(raw);
      guarantee(_heap->is_in(obj), "RegionGC verify: oop " PTR_FORMAT " at " PTR_FORMAT " not in heap",
                p2i(obj), p2i(p));
      guarantee(oopDesc::is_oop(obj), "RegionGC verify: invalid oop " PTR_FORMAT, p2i(obj));
    }
  }
  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

void RegionHeap::verify(VerifyOption option) {
  ensure_parsability(false);
  RegionVerifyOopClosure cl(this);
  auto verify_region = [&](RegionDesc* r) {
    guarantee(r->is_head(), "expected head region");
    if (r->is_large()) {
      if (r->top() > r->bottom()) {
        oop obj = cast_to_oop(r->bottom());
        guarantee(oopDesc::is_oop(obj), "invalid large oop " PTR_FORMAT, p2i(obj));
        obj->oop_iterate(&cl);
      }
    } else {
      HeapWord* cur = r->bottom();
      HeapWord* limit = r->top();
      while (cur < limit) {
        oop obj = cast_to_oop(cur);
        guarantee(oopDesc::is_oop(obj), "invalid oop " PTR_FORMAT, p2i(obj));
        size_t sz = obj->size();
        obj->oop_iterate(&cl);
        cur += sz;
      }
      guarantee(cur == limit, "region walk overshoot");
    }
  };
  _region_manager.active_regions_do(verify_region);
}

void RegionHeap::print_heap_on(outputStream* st) const {
  st->print_cr("RegionGC heap: used=%zuK capacity=%zuK active=%zuK committed=%zuK max=%zuK",
               used() / K,
               capacity() / K,
               _region_manager.active_bytes() / K,
               _region_manager.committed_bytes() / K,
               max_capacity() / K);
  st->print_cr("  regions: small=%u medium=%u large=%u (granules active=%u disclaimed=%u committed=%u max=%u)",
               _region_manager.num_small_regions(),
               _region_manager.num_medium_regions(),
               _region_manager.num_large_regions(),
               _region_manager.active_granules(),
               _region_manager.disclaimed_granules(),
               _region_manager.committed_granules(),
               _region_manager.max_granules());
  MetaspaceUtils::print_on(st);
}

void RegionHeap::print_gc_on(outputStream* st) const {
  print_heap_on(st);
}

bool RegionHeap::print_location(outputStream* st, void* addr) const {
  if (!_reserved.contains(addr)) {
    return false;
  }
  uint32_t idx = _region_manager.addr_to_granule(addr);
  if (idx < _region_manager.committed_granules()) {
    RegionDesc* r = _region_manager.head_region_for(addr);
    st->print_cr(PTR_FORMAT " is in RegionGC %s region #%u [" PTR_FORMAT ", " PTR_FORMAT ", " PTR_FORMAT ")",
                 p2i(addr), r->state_name(), r->index(),
                 p2i(r->bottom()), p2i(r->top()), p2i(r->end()));
    return true;
  }
  return false;
}
