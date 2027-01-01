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

#include "classfile/classLoaderData.inline.hpp"
#include "classfile/classLoaderDataGraph.hpp"
#include "classfile/systemDictionary.hpp"
#include "code/codeCache.hpp"
#include "compiler/oopMap.hpp"
#include "gc/lean/leanBlockOffsetTable.hpp"
#include "gc/lean/leanCardTable.hpp"
#include "gc/lean/leanFullGC.hpp"
#include "gc/lean/leanHeap.hpp"
#include "gc/shared/classUnloadingContext.hpp"
#include "gc/shared/collectedHeap.inline.hpp"
#include "gc/shared/continuationGCSupport.inline.hpp"
#include "gc/shared/fullGCForwarding.inline.hpp"
#include "gc/shared/gc_globals.hpp"
#include "gc/shared/gcTimer.hpp"
#include "gc/shared/gcTrace.hpp"
#include "gc/shared/gcTraceTime.inline.hpp"
#include "gc/shared/oopStorageSet.inline.hpp"
#include "gc/shared/oopStorageSetParState.inline.hpp"
#include "gc/shared/partialArraySplitter.inline.hpp"
#include "gc/shared/partialArrayState.hpp"
#include "gc/shared/preservedMarks.inline.hpp"
#include "gc/shared/referenceProcessorPhaseTimes.hpp"
#include "gc/shared/space.hpp"
#include "gc/shared/taskqueue.inline.hpp"
#include "gc/shared/taskTerminator.hpp"
#include "gc/shared/weakProcessor.inline.hpp"
#include "gc/shared/workerThread.hpp"
#include "logging/log.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/memoryReserver.hpp"
#include "memory/metaspaceUtils.hpp"
#include "memory/padded.hpp"
#include "memory/resourceArea.hpp"
#include "memory/universe.hpp"
#include "memory/virtualspace.hpp"
#include "oops/access.inline.hpp"
#include "oops/compressedOops.inline.hpp"
#include "oops/markWord.hpp"
#include "oops/objArrayKlass.inline.hpp"
#include "oops/oop.inline.hpp"
#include "oops/refArrayOop.inline.hpp"
#include "runtime/arguments.hpp"
#include "runtime/atomic.hpp"
#include "runtime/atomicAccess.hpp"
#include "runtime/os.hpp"
#include "runtime/prefetch.inline.hpp"
#include "runtime/threads.hpp"
#include "utilities/align.hpp"
#include "utilities/checkedCast.hpp"
#include "utilities/copy.hpp"
#include "utilities/count_trailing_zeros.hpp"
#include "utilities/growableArray.hpp"
#include "utilities/stack.inline.hpp"

#include <string.h>
#if defined(AMD64) && defined(__SSE2__)
#include <emmintrin.h>
#endif

static inline markWord lean_prototype_mark_for_klass(Klass* k) {
  if (UseCompactObjectHeaders || Arguments::is_valhalla_enabled()) {
    return k->prototype_header();
  } else {
    return markWord::prototype();
  }
}

Stack<oop, mtGC>             LeanFullGC::_marking_stack;
Stack<ObjArrayTask, mtGC>    LeanFullGC::_objarray_stack;
PreservedMarksSet            LeanFullGC::_preserved_marks_set(false /* in_c_heap */);
size_t                       LeanFullGC::_live_words = 0;

AlwaysTrueClosure            LeanFullGC::_always_true_closure;
ReferenceProcessor*          LeanFullGC::_ref_processor = nullptr;
STWGCTimer*                  LeanFullGC::_gc_timer = nullptr;
SerialOldTracer*             LeanFullGC::_gc_tracer = nullptr;

WorkerThreads*               LeanFullGC::_workers = nullptr;
uint                         LeanFullGC::_max_workers = 1;
LeanMarkTaskQueueSet*        LeanFullGC::_task_queues = nullptr;
LeanMarkTaskQueue**          LeanFullGC::_worker_queues = nullptr;
PartialArraySplitter*        LeanFullGC::_worker_splitters = nullptr;
size_t*                      LeanFullGC::_worker_live_words = nullptr;

LeanGreenTeaMarkState*       LeanFullGC::_green_tea = nullptr;
LeanPageQueueSet*            LeanFullGC::_page_queues = nullptr;
bool                         LeanFullGC::_serial_green_tea_active = false;

LeanFullGC::FollowRootClosure  LeanFullGC::follow_root_closure;
LeanFullGC::FollowStackClosure LeanFullGC::follow_stack_closure;
LeanFullGC::IsAliveClosure     LeanFullGC::is_alive;
LeanFullGC::KeepAliveClosure   LeanFullGC::keep_alive;

LeanMarkAndPushClosure   LeanFullGC::mark_and_push_closure(ClassLoaderData::_claim_stw_fullgc_mark);
CLDToOopClosure          LeanFullGC::follow_cld_closure(&mark_and_push_closure, ClassLoaderData::_claim_stw_fullgc_mark);
LeanAdjustPointerClosure LeanFullGC::adjust_pointer_closure;
CLDToOopClosure          LeanFullGC::adjust_cld_closure(&adjust_pointer_closure, ClassLoaderData::_claim_stw_fullgc_adjust);

// ---------------------------------------------------------------------------
// Transient Green Tea 8 KiB Page-FIFO Marking (F7 / 2B)
// ---------------------------------------------------------------------------

class LeanPageQueue : public CHeapObj<mtGC> {
public:
  static constexpr uint RingSize = 4096;
  static constexpr uint RingMask = RingSize - 1;
  static_assert(is_power_of_2(RingSize), "RingSize must be power of two");

  enum class PopResult : uint {
    Empty     = 0,
    Contended = 1,
    Success   = 2
  };

private:
  DEFINE_PAD_MINUS_SIZE(0, DEFAULT_PADDING_SIZE, 0);
  Atomic<uint64_t> _head; // Consumer/thief head (FIFO oldest), CAS-incremented
  DEFINE_PAD_MINUS_SIZE(1, DEFAULT_PADDING_SIZE, sizeof(Atomic<uint64_t>));
  Atomic<uint64_t> _tail; // Owner-only producer tail, release-stored
  DEFINE_PAD_MINUS_SIZE(2, DEFAULT_PADDING_SIZE, sizeof(Atomic<uint64_t>));

  // Owner-only FIFO circular overflow buffer (lazily allocated, freed after Phase 1).
  uint32_t*        _overflow_buf;
  uint32_t         _overflow_cap;
  uint32_t         _overflow_head;
  uint32_t         _overflow_tail;
  Atomic<uint32_t> _overflow_size;

  // Atomic<uint32_t> avoids C++ data race on benign speculative thief reads.
  Atomic<uint32_t> _ring[RingSize];

  void push_overflow(uint32_t page_id) {
    uint32_t cnt = _overflow_size.load_relaxed();
    if (cnt == _overflow_cap) {
      uint32_t new_cap = (_overflow_cap == 0) ? RingSize : (_overflow_cap * 2u);
      guarantee(new_cap > _overflow_cap, "LeanPageQueue overflow capacity exhausted");
      uint32_t* new_buf = NEW_C_HEAP_ARRAY(uint32_t, new_cap, mtGC);
      if (cnt > 0) {
        uint32_t first = MIN2(cnt, _overflow_cap - _overflow_head);
        memcpy(new_buf, _overflow_buf + _overflow_head, first * sizeof(uint32_t));
        if (cnt > first) {
          memcpy(new_buf + first, _overflow_buf, (cnt - first) * sizeof(uint32_t));
        }
      }
      if (_overflow_buf != nullptr) {
        FREE_C_HEAP_ARRAY(_overflow_buf);
      }
      _overflow_buf  = new_buf;
      _overflow_cap  = new_cap;
      _overflow_head = 0;
      _overflow_tail = cnt;
    }
    _overflow_buf[_overflow_tail] = page_id;
    _overflow_tail = (_overflow_tail + 1u) & (_overflow_cap - 1u);
    _overflow_size.release_store(cnt + 1u);
  }

  void refill_ring_from_overflow() {
    uint32_t ovf = _overflow_size.load_relaxed();
    if (ovf == 0) {
      return;
    }
    uint64_t t = _tail.load_relaxed();
    uint64_t h = _head.load_acquire();
    uint32_t moved = 0;
    while (ovf > 0 && (t - h) < RingSize) {
      uint32_t page_id = _overflow_buf[_overflow_head];
      _overflow_head = (_overflow_head + 1u) & (_overflow_cap - 1u);
      _ring[t & RingMask].store_relaxed(page_id);
      t++;
      ovf--;
      moved++;
    }
    if (moved > 0) {
      // Publish new _tail BEFORE decrementing _overflow_size so size() never sees a transient 0.
      _tail.release_store(t);
      _overflow_size.release_store(ovf);
    }
  }

public:
  LeanPageQueue()
    : _head(0),
      _tail(0),
      _overflow_buf(nullptr),
      _overflow_cap(0),
      _overflow_head(0),
      _overflow_tail(0),
      _overflow_size(0) {}

  ~LeanPageQueue() {
    if (_overflow_buf != nullptr) {
      FREE_C_HEAP_ARRAY(_overflow_buf);
    }
  }

  // Owner-only push (strict FIFO: if overflow is non-empty, keep appending to overflow).
  inline void push(uint32_t page_id) {
    if (_overflow_size.load_relaxed() == 0) {
      uint64_t t = _tail.load_relaxed();
      uint64_t h = _head.load_acquire();
      if ((t - h) < RingSize) {
        _ring[t & RingMask].store_relaxed(page_id);
        _tail.release_store(t + 1);
        return;
      }
    }
    push_overflow(page_id);
  }

  // Owner-only FIFO pop (competes with thieves on _head via CAS).
  inline bool pop_local(uint32_t& out) {
    if (_overflow_size.load_relaxed() > 0) {
      refill_ring_from_overflow();
    }
    while (true) {
      uint64_t h = _head.load_acquire();
      uint64_t t = _tail.load_relaxed(); // Owner is sole writer of _tail
      if (h >= t) {
        if (_overflow_size.load_relaxed() > 0) {
          refill_ring_from_overflow();
          continue;
        }
        return false;
      }
      uint32_t val = _ring[h & RingMask].load_relaxed();
      if (_head.compare_set(h, h + 1, memory_order_conservative)) {
        out = val;
        return true;
      }
    }
  }

  // Single-threaded serial FIFO pop (no CAS needed when no thieves exist).
  inline bool pop_local_serial(uint32_t& out) {
    if (_overflow_size.load_relaxed() > 0) {
      refill_ring_from_overflow();
    }
    uint64_t h = _head.load_relaxed();
    uint64_t t = _tail.load_relaxed();
    if (h >= t) {
      return false;
    }
    out = _ring[h & RingMask].load_relaxed();
    _head.store_relaxed(h + 1);
    return true;
  }

  // Thief FIFO steal (from head).
  inline PopResult steal_one(uint32_t& out) {
    uint64_t h = _head.load_acquire();
    uint64_t t = _tail.load_acquire();
    if (h >= t) {
      return PopResult::Empty;
    }
    uint32_t val = _ring[h & RingMask].load_relaxed();
    if (_head.compare_set(h, h + 1, memory_order_conservative)) {
      out = val;
      return PopResult::Success;
    }
    return PopResult::Contended;
  }

  inline uint size() const {
    uint32_t ovf = _overflow_size.load_acquire();
    uint64_t t   = _tail.load_acquire();
    uint64_t h   = _head.load_acquire();
    uint64_t ring_sz = (t > h) ? (t - h) : 0;
    uint64_t total = ring_sz + ovf;
    return (total > UINT_MAX) ? UINT_MAX : (uint)total;
  }

  inline bool is_empty() const {
    return (_head.load_acquire() >= _tail.load_relaxed()) &&
           (_overflow_size.load_relaxed() == 0);
  }

  void assert_empty() const {
    assert(_head.load_relaxed() == _tail.load_relaxed(), "LeanPageQueue ring not empty");
    assert(_overflow_size.load_relaxed() == 0, "LeanPageQueue overflow not empty");
  }

  void reset_and_free_overflow() {
    assert_empty();
    _head.store_relaxed(0);
    _tail.store_relaxed(0);
    if (_overflow_buf != nullptr) {
      FREE_C_HEAP_ARRAY(_overflow_buf);
      _overflow_buf  = nullptr;
      _overflow_cap  = 0;
      _overflow_head = 0;
      _overflow_tail = 0;
      _overflow_size.store_relaxed(0);
    }
  }
};

class LeanPageQueueSet : public TaskQueueSetSuperImpl<mtGC> {
  uint            _n;
  LeanPageQueue** _queues;

public:
  explicit LeanPageQueueSet(uint n) : _n(n) {
    _queues = NEW_C_HEAP_ARRAY(LeanPageQueue*, n, mtGC);
    for (uint i = 0; i < n; ++i) {
      _queues[i] = new LeanPageQueue();
    }
  }

  ~LeanPageQueueSet() {
    for (uint i = 0; i < _n; ++i) {
      delete _queues[i];
    }
    FREE_C_HEAP_ARRAY(_queues);
  }

  LeanPageQueue* queue(uint i) const {
    assert(i < _n, "index out of range");
    return _queues[i];
  }

  bool steal(uint worker_id, uint32_t& page_id) {
    if (_n <= 1) {
      return false;
    }
    const uint max_rounds = 2;
    for (uint round = 0; round < max_rounds; ++round) {
      bool saw_contended = false;
      for (uint offset = 1; offset < _n; ++offset) {
        uint victim = (worker_id + offset) % _n;
        LeanPageQueue::PopResult res = _queues[victim]->steal_one(page_id);
        if (res == LeanPageQueue::PopResult::Success) {
          return true;
        }
        if (res == LeanPageQueue::PopResult::Contended) {
          saw_contended = true;
        }
      }
      if (!saw_contended) {
        break;
      }
    }
    return false;
  }

  DEBUG_ONLY(void assert_empty() const override {
    for (uint i = 0; i < _n; ++i) {
      _queues[i]->assert_empty();
    }
  })

  uint tasks() const override {
    uint total = 0;
    for (uint i = 0; i < _n; ++i) {
      uint sz = _queues[i]->size();
      total = (UINT_MAX - total < sz) ? UINT_MAX : (total + sz);
    }
    return total;
  }

  void reset_and_free_overflow() {
    for (uint i = 0; i < _n; ++i) {
      _queues[i]->reset_and_free_overflow();
    }
  }
};

class LeanCompositeTaskQueueSet : public TaskQueueSetSuper {
  LeanMarkTaskQueueSet* _obj_queues;
  LeanPageQueueSet*     _page_queues;

public:
  LeanCompositeTaskQueueSet(LeanMarkTaskQueueSet* obj_queues, LeanPageQueueSet* page_queues)
    : _obj_queues(obj_queues), _page_queues(page_queues) {}

  DEBUG_ONLY(void assert_empty() const override {
    _obj_queues->assert_empty();
    if (_page_queues != nullptr) {
      _page_queues->assert_empty();
    }
  })

  uint tasks() const override {
    uint n = _obj_queues->tasks();
    if (_page_queues != nullptr) {
      uint p = _page_queues->tasks();
      return (UINT_MAX - n < p) ? UINT_MAX : (n + p);
    }
    return n;
  }
};

class LeanGreenTeaMarkState : public CHeapObj<mtGC> {
  static constexpr uint      LogPageSize          = 13;                               // 8 KiB pages
  static constexpr size_t    PageSize             = (size_t)1 << LogPageSize;         // 8192 bytes
  static constexpr size_t    PageWords            = PageSize / HeapWordSize;          // 1024 words (LP64)
  static constexpr uint      GrayWordsPerPage     = (uint)(PageWords / 64);           // 16 uint64_t = 128 B
  static constexpr size_t    GreenTeaMinHeapBytes = 16 * M;                           // Activate >= 16 MiB
  static constexpr uintptr_t HasBitsFlag          = (uintptr_t)1;
  static_assert((PageWords % 64) == 0, "PageWords must be multiple of 64");

  VirtualSpace        _bitmap_vs;
  VirtualSpace        _state_vs;
  uintptr_t           _heap_base;
  volatile uint64_t*  _gray_bits;
  volatile uintptr_t* _page_state;
  uint32_t            _max_pages;
  size_t              _active_bytes;
  uint32_t            _num_pages;
  size_t              _bm_active_bytes;
  size_t              _ps_active_bytes;
  bool                _available;

public:
  LeanGreenTeaMarkState()
    : _bitmap_vs(),
      _state_vs(),
      _heap_base(0),
      _gray_bits(nullptr),
      _page_state(nullptr),
      _max_pages(0),
      _active_bytes(0),
      _num_pages(0),
      _bm_active_bytes(0),
      _ps_active_bytes(0),
      _available(false) {}

  void initialize(MemRegion reserved) {
    if (!LeanGreenTeaMark) {
      return;
    }
    const size_t max_pages = align_up(reserved.byte_size(), PageSize) >> LogPageSize;
    if (max_pages == 0 || max_pages > (size_t)UINT32_MAX) {
      return;
    }

    const size_t page_sz = os::vm_page_size();
    const size_t gran    = os::vm_allocation_granularity();
    const size_t bm_res_bytes = align_up(max_pages * GrayWordsPerPage * sizeof(uint64_t), gran);
    const size_t ps_res_bytes = align_up(max_pages * sizeof(uintptr_t), gran);

    // Explicit 4-arg reserve with os::vm_page_size() so UseLargePages cannot pin pages.
    ReservedSpace bm_rs = MemoryReserver::reserve(bm_res_bytes, gran, page_sz, mtGC);
    if (!bm_rs.is_reserved()) {
      log_info(gc, init)("LeanGC Green Tea Mark: disabled (could not reserve %zuM gray bitmap)", bm_res_bytes / M);
      return;
    }
    ReservedSpace ps_rs = MemoryReserver::reserve(ps_res_bytes, gran, page_sz, mtGC);
    if (!ps_rs.is_reserved()) {
      MemoryReserver::release(bm_rs);
      log_info(gc, init)("LeanGC Green Tea Mark: disabled (could not reserve %zuM page state)", ps_res_bytes / M);
      return;
    }
    if (!_bitmap_vs.initialize_with_granularity(bm_rs, 0, page_sz)) {
      _bitmap_vs.release();
      MemoryReserver::release(bm_rs);
      MemoryReserver::release(ps_rs);
      return;
    }
    if (!_state_vs.initialize_with_granularity(ps_rs, 0, page_sz)) {
      _state_vs.release();
      _bitmap_vs.release();
      MemoryReserver::release(bm_rs);
      MemoryReserver::release(ps_rs);
      return;
    }

    _heap_base  = (uintptr_t)reserved.start();
    _max_pages  = (uint32_t)max_pages;
    _gray_bits  = (volatile uint64_t*)_bitmap_vs.low_boundary();
    _page_state = (volatile uintptr_t*)_state_vs.low_boundary();
    _available  = true;
  }

  bool begin_marking(LeanHeap* heap) {
    if (!LeanGreenTeaMark || !_available) {
      return false;
    }
    HeapWord* base = heap->mark_span_base();
    HeapWord* end  = heap->mark_span_end();
    assert((uintptr_t)base == _heap_base, "heap base mismatch");
    assert(is_aligned(base, PageSize), "heap base must be 8 KiB aligned");
    assert(end >= base && end <= heap->reserved_region().end(), "active end out of bounds");

    const size_t active_bytes = align_up(pointer_delta((const char*)end, (const char*)base, 1), PageSize);
    if (active_bytes < GreenTeaMinHeapBytes) {
      return false;
    }
    const uint32_t num_pages = checked_cast<uint32_t>(active_bytes >> LogPageSize);
    assert(num_pages <= _max_pages, "num_pages exceeds reserved");

    const size_t bm_needed = os::align_up_vm_page_size((size_t)num_pages * GrayWordsPerPage * sizeof(uint64_t));
    const size_t ps_needed = os::align_up_vm_page_size((size_t)num_pages * sizeof(uintptr_t));

    if (bm_needed > _bitmap_vs.committed_size()) {
      if (!_bitmap_vs.expand_by(bm_needed - _bitmap_vs.committed_size())) {
        log_debug(gc, marking)("Green Tea Mark: gray_bitmap commit failed (%zuK), falling back", bm_needed / K);
        return false;
      }
    }
    if (ps_needed > _state_vs.committed_size()) {
      if (!_state_vs.expand_by(ps_needed - _state_vs.committed_size())) {
        log_debug(gc, marking)("Green Tea Mark: page_state commit failed (%zuK), falling back", ps_needed / K);
        if (!_bitmap_vs.special() && _bitmap_vs.committed_size() > 0) {
          os::disclaim_memory(_bitmap_vs.low(), _bitmap_vs.committed_size());
        }
        return false;
      }
    }

    _active_bytes    = active_bytes;
    _num_pages       = num_pages;
    _bm_active_bytes = bm_needed;
    _ps_active_bytes = ps_needed;
    log_debug(gc, marking)("Green Tea Mark: enabled (span=%zuK, pages=%u, bitmap=%zuK, state=%zuK)",
                           active_bytes / K, num_pages, bm_needed / K, ps_needed / K);
    return true;
  }

  void end_marking(LeanPageQueueSet* page_queues) {
    DEBUG_ONLY(page_queues->assert_empty();)
    page_queues->reset_and_free_overflow();

#ifdef ASSERT
    for (uint32_t p = 0; p < _num_pages; ++p) {
      assert(AtomicAccess::load(&_page_state[p]) == 0,
             "Green Tea page_state[%u] not zero after Phase 1: " PTR_FORMAT,
             p, AtomicAccess::load(&_page_state[p]));
    }
    const size_t total_gray_words = (size_t)_num_pages * GrayWordsPerPage;
    for (size_t i = 0; i < total_gray_words; ++i) {
      assert(AtomicAccess::load(&_gray_bits[i]) == 0,
             "Green Tea gray_bits[%zu] not zero after Phase 1: " UINT64_FORMAT_X,
             i, AtomicAccess::load(&_gray_bits[i]));
    }
#endif

    if (!_bitmap_vs.special() && _bm_active_bytes > 0) {
      os::disclaim_memory(_bitmap_vs.low(), _bm_active_bytes);
    }
    if (!_state_vs.special() && _ps_active_bytes > 0) {
      os::disclaim_memory(_state_vs.low(), _ps_active_bytes);
    }

    const size_t bm_keep = os::align_up_vm_page_size(MAX2((size_t)(4 * M), _bm_active_bytes * 2));
    if (_bitmap_vs.committed_size() > bm_keep) {
      _bitmap_vs.shrink_by(_bitmap_vs.committed_size() - bm_keep);
    }
    const size_t ps_keep = os::align_up_vm_page_size(MAX2((size_t)(256 * K), _ps_active_bytes * 2));
    if (_state_vs.committed_size() > ps_keep) {
      _state_vs.shrink_by(_state_vs.committed_size() - ps_keep);
    }

    log_trace(gc, marking)("Green Tea Mark: disclaimed bitmap=%zuK, state=%zuK",
                           _bm_active_bytes / K, _ps_active_bytes / K);
    _active_bytes    = 0;
    _num_pages       = 0;
    _bm_active_bytes = 0;
    _ps_active_bytes = 0;
  }

  // Parallel producer: called ONLY by the unique cas_set_mark winner for non-typeArray, non-large-array `obj`.
  inline void enqueue_object(oop obj, LeanPageQueue* pq) {
    const uintptr_t raw = cast_from_oop<uintptr_t>(obj);
    assert((raw & HasBitsFlag) == 0, "oop must be aligned: " PTR_FORMAT, raw);
    assert(raw >= _heap_base && (raw - _heap_base) < _active_bytes,
           "oop " PTR_FORMAT " out of active range [" PTR_FORMAT ", " PTR_FORMAT ")",
           raw, _heap_base, _heap_base + _active_bytes);

    const uintptr_t offset  = raw - _heap_base;
    const uint32_t  page_id = (uint32_t)(offset >> LogPageSize);
    volatile uintptr_t* state_ptr = &_page_state[page_id];

    // Fast path (sparse page): try IDLE (0) -> QUEUED_REP_ONLY (raw).
    uintptr_t cur = AtomicAccess::cmpxchg(state_ptr, (uintptr_t)0, raw, memory_order_conservative);
    if (cur == 0) {
      pq->push(page_id);
      return;
    }

    // Slow path (multi-object page): set gray bit FIRST with full seq_cst barrier.
    const size_t word_in_page = (offset & (PageSize - 1)) >> LogHeapWordSize;
    volatile uint64_t* gray_word = &_gray_bits[(size_t)page_id * GrayWordsPerPage + (word_in_page >> 6)];
    const uint64_t bit_mask = (uint64_t)1 << (word_in_page & 63);
    AtomicAccess::fetch_then_or(gray_word, bit_mask, memory_order_conservative);

    cur = AtomicAccess::load_acquire(state_ptr);
    while (true) {
      if ((cur & HasBitsFlag) != 0) {
        return;
      }
      if (cur == 0) {
        uintptr_t prev = AtomicAccess::cmpxchg(state_ptr, (uintptr_t)0, HasBitsFlag, memory_order_conservative);
        if (prev == 0) {
          pq->push(page_id);
          return;
        }
        cur = prev;
      } else {
        uintptr_t prev = AtomicAccess::cmpxchg(state_ptr, cur, cur | HasBitsFlag, memory_order_conservative);
        if (prev == cur) {
          return;
        }
        cur = prev;
      }
    }
  }

  // Parallel consumer: scan a popped or stolen page.
  template <typename ScanFn>
  inline void scan_page(uint32_t page_id, ScanFn&& scan_fn) {
    assert(page_id < _num_pages, "page_id %u out of range %u", page_id, _num_pages);
    volatile uintptr_t* state_ptr = &_page_state[page_id];

    const uintptr_t st = AtomicAccess::xchg(state_ptr, (uintptr_t)0, memory_order_conservative);
    assert(st != 0, "queued page %u must have non-zero state", page_id);

    oop rep = cast_to_oop((void*)(st & ~HasBitsFlag));
    if (rep != nullptr) {
      scan_fn(rep);
    }

    if ((st & HasBitsFlag) != 0) {
      const uintptr_t page_base = _heap_base + ((uintptr_t)page_id << LogPageSize);
      volatile uint64_t* gray_row = &_gray_bits[(size_t)page_id * GrayWordsPerPage];
      for (uint w = 0; w < GrayWordsPerPage; ++w) {
        if (AtomicAccess::load(&gray_row[w]) == 0) {
          continue;
        }
        uint64_t bits = AtomicAccess::xchg(&gray_row[w], (uint64_t)0, memory_order_conservative);
        while (bits != 0) {
          const uint b = count_trailing_zeros(bits);
          bits &= (bits - 1);
          oop obj = cast_to_oop((HeapWord*)(page_base + ((((size_t)w) << 6) + b) * HeapWordSize));
          scan_fn(obj);
        }
      }
    }
  }

  // Single-threaded serial producer (zero atomics).
  inline void enqueue_object_serial(oop obj, LeanPageQueue* pq) {
    const uintptr_t raw = cast_from_oop<uintptr_t>(obj);
    assert((raw & HasBitsFlag) == 0, "oop must be aligned: " PTR_FORMAT, raw);
    assert(raw >= _heap_base && (raw - _heap_base) < _active_bytes,
           "oop " PTR_FORMAT " out of active range [" PTR_FORMAT ", " PTR_FORMAT ")",
           raw, _heap_base, _heap_base + _active_bytes);

    const uintptr_t offset  = raw - _heap_base;
    const uint32_t  page_id = (uint32_t)(offset >> LogPageSize);
    uintptr_t cur = _page_state[page_id];
    if (cur == 0) {
      _page_state[page_id] = raw;
      pq->push(page_id);
      return;
    }
    const size_t word_in_page = (offset & (PageSize - 1)) >> LogHeapWordSize;
    _gray_bits[(size_t)page_id * GrayWordsPerPage + (word_in_page >> 6)] |=
      ((uint64_t)1 << (word_in_page & 63));
    _page_state[page_id] = cur | HasBitsFlag;
  }

  // Single-threaded serial consumer (zero atomics).
  template <typename ScanFn>
  inline void scan_page_serial(uint32_t page_id, ScanFn&& scan_fn) {
    assert(page_id < _num_pages, "page_id %u out of range %u", page_id, _num_pages);
    uintptr_t st = _page_state[page_id];
    assert(st != 0, "queued page %u must have non-zero state", page_id);
    _page_state[page_id] = 0;

    oop rep = cast_to_oop((void*)(st & ~HasBitsFlag));
    if (rep != nullptr) {
      scan_fn(rep);
    }

    if ((st & HasBitsFlag) != 0) {
      const uintptr_t page_base = _heap_base + ((uintptr_t)page_id << LogPageSize);
      volatile uint64_t* gray_row = &_gray_bits[(size_t)page_id * GrayWordsPerPage];
      for (uint w = 0; w < GrayWordsPerPage; ++w) {
        uint64_t bits = gray_row[w];
        if (bits != 0) {
          gray_row[w] = 0;
          while (bits != 0) {
            const uint b = count_trailing_zeros(bits);
            bits &= (bits - 1);
            oop obj = cast_to_oop((HeapWord*)(page_base + ((((size_t)w) << 6) + b) * HeapWordSize));
            scan_fn(obj);
          }
        }
      }
    }
  }
};

LeanPageQueue* LeanFullGC::worker_page_queue(uint id) {
  return (_page_queues != nullptr) ? _page_queues->queue(id) : nullptr;
}

// ---------------------------------------------------------------------------
// Vectorized / Batched refArrayOop Scanning Helpers (F9 / 2D)
// ---------------------------------------------------------------------------

template <typename MarkClosure>
static inline void lean_scan_ref_array_range(refArrayOop array,
                                             size_t start,
                                             size_t end,
                                             MarkClosure* cl) {
  assert(start <= end, "invalid range: %zu > %zu", start, end);
  assert(end <= (size_t)array->length(), "out of bounds: %zu > %d", end, array->length());

  if (UseCompressedOops) {
    narrowOop* const base = reinterpret_cast<narrowOop*>(array->base());
    narrowOop* p = base + start;
    narrowOop* const end_p = base + end;

#if defined(AMD64) && defined(__SSE2__)
    const __m128i zero = _mm_setzero_si128();
    auto scan_vec = [&](const __m128i v, narrowOop* base_v) {
      uint32_t mask = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi32(v, zero))) ^ 0xFFFFu;
      while (mask != 0) {
        const uint lane = count_trailing_zeros(mask) >> 2;
        mask &= ~(0xFu << (lane << 2));
        narrowOop heap_oop = RawAccess<>::oop_load(base_v + lane);
        oop obj = CompressedOops::decode_not_null(heap_oop);
        cl->enqueue_prefetch(obj);
      }
    };

    for (; p + 16 <= end_p; p += 16) {
      Prefetch::read(p, 256);
      const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 0));
      const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 4));
      const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 8));
      const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 12));
      const __m128i v_any = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
      if (_mm_movemask_epi8(_mm_cmpeq_epi32(v_any, zero)) == 0xFFFF) {
        continue;
      }
      scan_vec(v0, p + 0);
      scan_vec(v1, p + 4);
      scan_vec(v2, p + 8);
      scan_vec(v3, p + 12);
    }
#else
    for (; p + 8 <= end_p; p += 8) {
      Prefetch::read(p, 256);
      uint64_t w0, w1, w2, w3;
      memcpy(&w0, p + 0, sizeof(uint64_t));
      memcpy(&w1, p + 2, sizeof(uint64_t));
      memcpy(&w2, p + 4, sizeof(uint64_t));
      memcpy(&w3, p + 6, sizeof(uint64_t));
      if ((w0 | w1 | w2 | w3) == 0) {
        continue;
      }
      const uint64_t words[4] = { w0, w1, w2, w3 };
      for (int wi = 0; wi < 4; ++wi) {
        if (words[wi] != 0) {
          narrowOop* const base_w = p + (wi * 2);
          narrowOop n0 = RawAccess<>::oop_load(base_w + 0);
          if (!CompressedOops::is_null(n0)) {
            cl->enqueue_prefetch(CompressedOops::decode_not_null(n0));
          }
          narrowOop n1 = RawAccess<>::oop_load(base_w + 1);
          if (!CompressedOops::is_null(n1)) {
            cl->enqueue_prefetch(CompressedOops::decode_not_null(n1));
          }
        }
      }
    }
#endif

    // Scalar tail (handles odd/unaligned start/end and small arrays)
    for (; p < end_p; ++p) {
      narrowOop heap_oop = RawAccess<>::oop_load(p);
      if (!CompressedOops::is_null(heap_oop)) {
        cl->enqueue_prefetch(CompressedOops::decode_not_null(heap_oop));
      }
    }
  } else {
    oop* const base = reinterpret_cast<oop*>(array->base());
    oop* p = base + start;
    oop* const end_p = base + end;

    for (; p + 4 <= end_p; p += 4) {
      Prefetch::read(p, 256);
      oop o0 = RawAccess<>::oop_load(p + 0);
      oop o1 = RawAccess<>::oop_load(p + 1);
      oop o2 = RawAccess<>::oop_load(p + 2);
      oop o3 = RawAccess<>::oop_load(p + 3);
      uintptr_t any = cast_from_oop<uintptr_t>(o0) | cast_from_oop<uintptr_t>(o1) |
                      cast_from_oop<uintptr_t>(o2) | cast_from_oop<uintptr_t>(o3);
      if (any == 0) {
        continue;
      }
      if (o0 != nullptr) { cl->enqueue_prefetch(o0); }
      if (o1 != nullptr) { cl->enqueue_prefetch(o1); }
      if (o2 != nullptr) { cl->enqueue_prefetch(o2); }
      if (o3 != nullptr) { cl->enqueue_prefetch(o3); }
    }

    for (; p < end_p; ++p) {
      oop obj = RawAccess<>::oop_load(p);
      if (obj != nullptr) {
        cl->enqueue_prefetch(obj);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// Serial & Parallel Reference Processing Proxy Tasks
// ---------------------------------------------------------------------------

class LeanRefProcProxyTask : public RefProcProxyTask {
  BoolObjectClosure& _is_alive;
  OopClosure&        _keep_alive;
  VoidClosure&       _complete_gc;
public:
  LeanRefProcProxyTask(BoolObjectClosure& is_alive, OopClosure& keep_alive, VoidClosure& complete_gc)
    : RefProcProxyTask("LeanRefProcProxyTask", 1),
      _is_alive(is_alive),
      _keep_alive(keep_alive),
      _complete_gc(complete_gc) {}

  void work(uint worker_id) override {
    BarrierEnqueueDiscoveredFieldClosure enqueue;
    _rp_task->rp_work(worker_id, &_is_alive, &_keep_alive, &enqueue, &_complete_gc);
  }
};

class LeanParallelMarkClosure : public ClaimMetadataVisitingOopIterateClosure {
  static constexpr uint PrefetchRingSize = 8;
  static constexpr uint PrefetchRingMask = PrefetchRingSize - 1;

  uint                   _worker_id;
  uint                   _n_workers;
  LeanMarkTaskQueue*     _queue;
  PartialArraySplitter*  _splitter;
  PreservedMarks*        _preserved_marks;
  LeanGreenTeaMarkState* _green_tea;
  LeanPageQueue*         _page_queue;
  size_t                 _live_words;
  oopDesc*               _pf_ring[PrefetchRingSize];
  uint                   _pf_idx;
  uint                   _pf_count;

  static inline size_t calc_array_stride(size_t array_len, uint n_workers) {
    const size_t stride = (array_len + n_workers - 1) / n_workers;
    return clamp(stride, (size_t)ArrayMarkingMinStride, (size_t)ObjArrayMarkingStride);
  }

public:
  LeanParallelMarkClosure(uint worker_id,
                          uint n_workers,
                          ReferenceDiscoverer* rd,
                          bool use_green_tea)
    : ClaimMetadataVisitingOopIterateClosure(ClassLoaderData::_claim_stw_fullgc_mark, rd),
      _worker_id(worker_id),
      _n_workers(n_workers),
      _queue(LeanFullGC::worker_queue(worker_id)),
      _splitter(LeanFullGC::worker_splitter(worker_id)),
      _preserved_marks(LeanFullGC::preserved_marks_set()->get(worker_id)),
      _green_tea(use_green_tea ? LeanFullGC::green_tea() : nullptr),
      _page_queue(use_green_tea ? LeanFullGC::worker_page_queue(worker_id) : nullptr),
      _live_words(0),
      _pf_ring{},
      _pf_idx(0),
      _pf_count(0) {}

  ~LeanParallelMarkClosure() {
    assert(_pf_count == 0, "prefetch ring must be drained: %u remaining", _pf_count);
  }

  inline void mark_and_push_obj(oop obj) {
    markWord cur = obj->mark();
    if (cur.is_marked()) {
      return;
    }
    Klass* k = obj->klass();
    markWord new_mark = lean_prototype_mark_for_klass(k).set_marked();
    do {
      markWord prev = obj->cas_set_mark(new_mark, cur, memory_order_relaxed);
      if (prev == cur) {
        _live_words += obj->size_given_klass(k);
        if (obj->mark_must_be_preserved(cur)) {
          _preserved_marks->push_always(obj, cur);
        }
        // Primitive arrays have no oop fields and immortal bootstrap klasses:
        // mark and account in-place without touching any work queue.
        if (k->is_typeArray_klass()) {
          return;
        }
        ContinuationGCSupport::transform_stack_chunk(obj);
        if (_green_tea != nullptr) {
          // Delegate large arrays with oops to LeanMarkTaskQueue so PartialArraySplitter
          // parallelizes them across workers; small arrays stay in Green Tea page FIFO.
          if (obj->is_array_with_oops() &&
              ((objArrayOop)obj)->length() > (int)ArrayMarkingMinStride) {
            _queue->push(ScannerTask(obj));
          } else {
            _green_tea->enqueue_object(obj, _page_queue);
          }
        } else {
          _queue->push(ScannerTask(obj));
        }
        return;
      }
      cur = prev;
    } while (!cur.is_marked());
  }

  inline void enqueue_prefetch(oop obj) {
    assert(obj != nullptr, "must be non-null");
    oopDesc* raw = cast_from_oop<oopDesc*>(obj);
    Prefetch::read(raw, 0);
    oopDesc* ready = _pf_ring[_pf_idx];
    _pf_ring[_pf_idx] = raw;
    _pf_idx = (_pf_idx + 1) & PrefetchRingMask;
    if (ready != nullptr) {
      mark_and_push_obj(cast_to_oop(ready));
    } else {
      _pf_count++;
    }
  }

  void drain_prefetch_ring() {
    if (_pf_count == 0) {
      return;
    }
    for (uint i = 0; i < PrefetchRingSize; ++i) {
      uint slot = (_pf_idx + i) & PrefetchRingMask;
      oopDesc* raw = _pf_ring[slot];
      if (raw != nullptr) {
        _pf_ring[slot] = nullptr;
        _pf_count--;
        mark_and_push_obj(cast_to_oop(raw));
      }
    }
    assert(_pf_count == 0, "prefetch ring count mismatch: %u", _pf_count);
    _pf_idx = 0;
  }

  // Direct mark bypassing prefetch ring: required by ParKeepAliveClosure so
  // ReferenceProcessor REF_SOFT -> REF_WEAK is_alive queries see marked state immediately.
  template <typename T>
  inline void mark_and_push_direct(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(heap_oop)) {
      oop obj = CompressedOops::decode_not_null(heap_oop);
      mark_and_push_obj(obj);
    }
  }

  template <typename T>
  inline void do_oop_work(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(heap_oop)) {
      oop obj = CompressedOops::decode_not_null(heap_oop);
      enqueue_prefetch(obj);
    }
  }

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }

  inline void process_array_chunk(objArrayOop array, size_t start, size_t end) {
    if (start < end) {
      if (array->is_refArray()) {
        lean_scan_ref_array_range(oop_cast<refArrayOop>(array), start, end, this);
      } else {
        array->oop_iterate_elements_range(this, checked_cast<int>(start), checked_cast<int>(end));
      }
    }
  }

  inline void scan_object(oop obj) {
    assert(obj->is_gc_marked(), "should be marked");
    if (obj->is_array_with_oops()) {
      objArrayOop array = (objArrayOop)obj;
      do_klass(array->klass());
      const int len = array->length();
      if (len > 0) {
        if ((size_t)len <= (size_t)ArrayMarkingMinStride) {
          process_array_chunk(array, 0, (size_t)len);
        } else {
          const size_t stride = calc_array_stride((size_t)len, _n_workers);
          PartialArraySplitter::Claim chunk =
            _splitter->start(_queue, array, (size_t)len, stride);
          process_array_chunk(chunk._array, chunk._start, chunk._end);
        }
      }
    } else {
      // Pass concrete `this` so HotSpot Devirtualizer inlines do_oop_work.
      obj->oop_iterate(this);
    }
  }

  inline void scan_page(uint32_t page_id) {
    assert(_green_tea != nullptr, "Green Tea must be active");
    _green_tea->scan_page(page_id, [this](oop obj) { this->scan_object(obj); });
  }

  inline void dispatch_task(const ScannerTask& task, bool stolen) {
    if (task.is_partial_array_state()) {
      PartialArraySplitter::Claim claim =
        _splitter->claim(task.to_partial_array_state(), _queue, stolen);
      process_array_chunk(claim._array, claim._start, claim._end);
      return;
    }
    scan_object(task.to_oop());
  }

  void drain_local() {
    while (true) {
      // 1. Drain large-array / PartialArrayState tasks first (high fan-out work).
      ScannerTask task;
      while (_queue->pop_overflow(task)) {
        if (!_queue->try_push_to_taskqueue(task)) {
          dispatch_task(task, false);
        }
      }
      while (_queue->pop_local(task)) {
        dispatch_task(task, false);
      }
      if (!_queue->is_empty()) {
        continue;
      }

      // 2. Drain local Green Tea page queue in FIFO order.
      if (_page_queue != nullptr) {
        uint32_t page_id;
        while (_page_queue->pop_local(page_id)) {
          scan_page(page_id);
          if (!_queue->is_empty()) {
            break; // Immediately split any newly discovered large arrays
          }
        }
        if (!_queue->is_empty() || !_page_queue->is_empty()) {
          continue;
        }
      }

      // 3. Flush 2A prefetch ring; flushing can push new pages/tasks, so re-loop!
      if (_pf_count > 0) {
        drain_prefetch_ring();
        continue;
      }
      break;
    }
    assert(_pf_count == 0, "prefetch ring must be empty");
    assert(_queue->is_empty(), "task queue must be empty");
    assert(_page_queue == nullptr || _page_queue->is_empty(), "page queue must be empty");
  }

  void drain_and_steal(LeanMarkTaskQueueSet* obj_qset,
                       LeanPageQueueSet* page_qset,
                       TaskTerminator* terminator) {
    while (true) {
      drain_local();
      if (page_qset != nullptr) {
        uint32_t stolen_page;
        if (page_qset->steal(_worker_id, stolen_page)) {
          scan_page(stolen_page);
          continue;
        }
      }
      ScannerTask stolen;
      if (obj_qset->steal(_worker_id, stolen)) {
        dispatch_task(stolen, true);
        continue;
      }
      if (terminator == nullptr || terminator->offer_termination()) {
        break;
      }
    }
  }

  void flush_live_words() {
    if (_live_words > 0) {
      LeanFullGC::add_worker_live_words(_worker_id, _live_words);
      _live_words = 0;
    }
  }
};

class LeanParallelRefProcProxyTask : public RefProcProxyTask {
  class ParKeepAliveClosure : public OopClosure {
    LeanParallelMarkClosure* _mark_cl;
  public:
    explicit ParKeepAliveClosure(LeanParallelMarkClosure* mark_cl) : _mark_cl(mark_cl) {}
    template <typename T>
    void do_oop_work(T* p) {
      _mark_cl->mark_and_push_direct(p);
    }
    void do_oop(oop* p) override       { do_oop_work(p); }
    void do_oop(narrowOop* p) override { do_oop_work(p); }
  };

  class ParCompleteGCClosure : public VoidClosure {
    LeanParallelMarkClosure* _mark_cl;
    LeanPageQueueSet*        _page_qset;
    TaskTerminator*          _terminator;
  public:
    ParCompleteGCClosure(LeanParallelMarkClosure* mark_cl,
                         LeanPageQueueSet* page_qset,
                         TaskTerminator* terminator)
      : _mark_cl(mark_cl), _page_qset(page_qset), _terminator(terminator) {}
    void do_void() override {
      if (_terminator != nullptr) {
        _mark_cl->drain_and_steal(LeanFullGC::task_queues(), _page_qset, _terminator);
      } else {
        _mark_cl->drain_local();
      }
    }
  };

  bool              _use_green_tea;
  LeanPageQueueSet* _page_qset;
  TaskTerminator    _terminator;

public:
  LeanParallelRefProcProxyTask(uint max_workers,
                               bool use_green_tea,
                               LeanCompositeTaskQueueSet* composite_qset)
    : RefProcProxyTask("LeanParallelRefProcProxyTask", max_workers),
      _use_green_tea(use_green_tea),
      _page_qset(use_green_tea ? LeanFullGC::page_queues() : nullptr),
      _terminator(max_workers, composite_qset) {}

  void prepare_run_task_hook() override {
    if (_tm == RefProcThreadModel::Multi) {
      _terminator.reset_for_reuse(_queue_count);
    }
  }

  void work(uint worker_id) override {
    ResourceMark rm;
    LeanParallelMarkClosure mark_cl(worker_id, _max_workers, LeanFullGC::ref_processor(), _use_green_tea);
    ParKeepAliveClosure keep_alive(&mark_cl);
    TaskTerminator* term = (_tm == RefProcThreadModel::Multi) ? &_terminator : nullptr;
    ParCompleteGCClosure complete_gc(&mark_cl, _page_qset, term);
    BarrierEnqueueDiscoveredFieldClosure enqueue;
    _rp_task->rp_work(worker_id, &LeanFullGC::is_alive, &keep_alive, &enqueue, &complete_gc);
    mark_cl.flush_live_words();
  }
};

// ---------------------------------------------------------------------------
// Parallel Phase 1 Mark Task
// ---------------------------------------------------------------------------

class LeanParallelMarkTask : public WorkerTask {
  uint                                      _n_workers;
  bool                                      _use_green_tea;
  LeanPageQueueSet*                         _page_qset;
  OopStorageSetStrongParState<false, false> _strong_roots_par_state;
  TaskTerminator                            _terminator;
public:
  LeanParallelMarkTask(uint n_workers,
                       bool use_green_tea,
                       LeanCompositeTaskQueueSet* composite_qset)
    : WorkerTask("Lean Parallel Mark"),
      _n_workers(n_workers),
      _use_green_tea(use_green_tea),
      _page_qset(use_green_tea ? LeanFullGC::page_queues() : nullptr),
      _strong_roots_par_state(),
      _terminator(n_workers, composite_qset) {}

  void work(uint worker_id) override {
    ResourceMark rm;
    LeanParallelMarkClosure mark_cl(worker_id, _n_workers, LeanFullGC::ref_processor(), _use_green_tea);
    CLDToOopClosure cld_cl(&mark_cl, ClassLoaderData::_claim_stw_fullgc_mark);
    MarkingNMethodClosure mark_code_cl(&mark_cl);

    // 1. Strong CLDs (parallel-safe via atomic CLD claim)
    ClassLoaderDataGraph::always_strong_cld_do(&cld_cl);

    // 2. Java threads and active nmethods (parallel-safe via ThreadsClaimTokenScope)
    Threads::possibly_parallel_oops_do(true, &mark_cl, &mark_code_cl);

    // 3. VM strong OopStorage roots (parallel-safe)
    _strong_roots_par_state.oops_do(&mark_cl);

    // Drain local queues/ring and steal work until all workers terminate.
    mark_cl.drain_and_steal(LeanFullGC::task_queues(), _page_qset, &_terminator);
    mark_cl.flush_live_words();
  }
};

// ---------------------------------------------------------------------------
// Phase 3 Vectorized / Batched refArrayOop Pointer Adjustment Helpers (F9 / 2D)
// ---------------------------------------------------------------------------

template <typename T>
struct LeanAdjustPrefetchRing {
  static constexpr uint RingSize = 8;
  static constexpr uint RingMask = RingSize - 1;

  struct Entry {
    T*       slot;
    oopDesc* target;
  };

  Entry _ring[RingSize];
  uint  _idx;
  uint  _count;

  LeanAdjustPrefetchRing() : _ring{}, _idx(0), _count(0) {}

  ~LeanAdjustPrefetchRing() {
    assert(_count == 0, "adjust prefetch ring must be drained: %u remaining", _count);
  }

  static inline void adjust_one(T* slot, oopDesc* raw_target) {
    oop obj = cast_to_oop(raw_target);
    if (FullGCForwarding::is_forwarded(obj)) {
      oop new_obj = FullGCForwarding::forwardee(obj);
      RawAccess<IS_NOT_NULL>::oop_store(slot, new_obj);
    }
  }

  inline void push(T* slot, oop target) {
    assert(target != nullptr, "must be non-null");
    oopDesc* raw = cast_from_oop<oopDesc*>(target);
    Prefetch::read(raw, 0);
    Entry ready = _ring[_idx];
    _ring[_idx] = { slot, raw };
    _idx = (_idx + 1) & RingMask;
    if (ready.slot != nullptr) {
      adjust_one(ready.slot, ready.target);
    } else {
      _count++;
    }
  }

  inline void drain() {
    if (_count == 0) {
      return;
    }
    for (uint i = 0; i < RingSize; ++i) {
      uint slot_idx = (_idx + i) & RingMask;
      Entry e = _ring[slot_idx];
      if (e.slot != nullptr) {
        _ring[slot_idx].slot = nullptr;
        _ring[slot_idx].target = nullptr;
        _count--;
        adjust_one(e.slot, e.target);
      }
    }
    assert(_count == 0, "adjust prefetch ring count mismatch: %u", _count);
    _idx = 0;
  }
};

static inline void lean_adjust_ref_array(refArrayOop array,
                                         LeanAdjustPrefetchRing<narrowOop>& ring) {
  const int len = array->length();
  if (len == 0) {
    return;
  }
  narrowOop* p = reinterpret_cast<narrowOop*>(array->base());
  narrowOop* const end_p = p + len;

#if defined(AMD64) && defined(__SSE2__)
  const __m128i zero = _mm_setzero_si128();
  auto scan_vec = [&](const __m128i v, narrowOop* base_v) {
    uint32_t mask = static_cast<uint32_t>(_mm_movemask_epi8(_mm_cmpeq_epi32(v, zero))) ^ 0xFFFFu;
    while (mask != 0) {
      const uint lane = count_trailing_zeros(mask) >> 2;
      mask &= ~(0xFu << (lane << 2));
      narrowOop* const elem_addr = base_v + lane;
      narrowOop heap_oop = RawAccess<>::oop_load(elem_addr);
      ring.push(elem_addr, CompressedOops::decode_not_null(heap_oop));
    }
  };

  for (; p + 16 <= end_p; p += 16) {
    Prefetch::read(p, 256);
    const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 0));
    const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 4));
    const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 8));
    const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p + 12));
    const __m128i v_any = _mm_or_si128(_mm_or_si128(v0, v1), _mm_or_si128(v2, v3));
    if (_mm_movemask_epi8(_mm_cmpeq_epi32(v_any, zero)) == 0xFFFF) {
      continue;
    }
    scan_vec(v0, p + 0);
    scan_vec(v1, p + 4);
    scan_vec(v2, p + 8);
    scan_vec(v3, p + 12);
  }
#else
  for (; p + 8 <= end_p; p += 8) {
    Prefetch::read(p, 256);
    uint64_t w0, w1, w2, w3;
    memcpy(&w0, p + 0, sizeof(uint64_t));
    memcpy(&w1, p + 2, sizeof(uint64_t));
    memcpy(&w2, p + 4, sizeof(uint64_t));
    memcpy(&w3, p + 6, sizeof(uint64_t));
    if ((w0 | w1 | w2 | w3) == 0) {
      continue;
    }
    const uint64_t words[4] = { w0, w1, w2, w3 };
    for (int wi = 0; wi < 4; ++wi) {
      if (words[wi] != 0) {
        narrowOop* const base_w = p + (wi * 2);
        narrowOop n0 = RawAccess<>::oop_load(base_w + 0);
        if (!CompressedOops::is_null(n0)) {
          ring.push(base_w + 0, CompressedOops::decode_not_null(n0));
        }
        narrowOop n1 = RawAccess<>::oop_load(base_w + 1);
        if (!CompressedOops::is_null(n1)) {
          ring.push(base_w + 1, CompressedOops::decode_not_null(n1));
        }
      }
    }
  }
#endif

  for (; p < end_p; ++p) {
    narrowOop heap_oop = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(heap_oop)) {
      ring.push(p, CompressedOops::decode_not_null(heap_oop));
    }
  }
}

static inline void lean_adjust_ref_array(refArrayOop array,
                                         LeanAdjustPrefetchRing<oop>& ring) {
  const int len = array->length();
  if (len == 0) {
    return;
  }
  oop* p = reinterpret_cast<oop*>(array->base());
  oop* const end_p = p + len;

  for (; p + 4 <= end_p; p += 4) {
    Prefetch::read(p, 256);
    oop o0 = RawAccess<>::oop_load(p + 0);
    oop o1 = RawAccess<>::oop_load(p + 1);
    oop o2 = RawAccess<>::oop_load(p + 2);
    oop o3 = RawAccess<>::oop_load(p + 3);
    uintptr_t any = cast_from_oop<uintptr_t>(o0) | cast_from_oop<uintptr_t>(o1) |
                    cast_from_oop<uintptr_t>(o2) | cast_from_oop<uintptr_t>(o3);
    if (any == 0) {
      continue;
    }
    if (o0 != nullptr) { ring.push(p + 0, o0); }
    if (o1 != nullptr) { ring.push(p + 1, o1); }
    if (o2 != nullptr) { ring.push(p + 2, o2); }
    if (o3 != nullptr) { ring.push(p + 3, o3); }
  }

  for (; p < end_p; ++p) {
    oop obj = RawAccess<>::oop_load(p);
    if (obj != nullptr) {
      ring.push(p, obj);
    }
  }
}

// ---------------------------------------------------------------------------
// Compacter (Phase 2 records 256 KiB object-aligned chunks for parallel Phase 3)
// ---------------------------------------------------------------------------

struct LeanPhase3Chunk {
  uint      space_idx;
  HeapWord* start;
  HeapWord* end;
};

class LeanCompacter {
  static constexpr uint num_spaces = 3;
  static constexpr size_t Phase3ChunkWords = (256 * K) / HeapWordSize;

  struct CompactionSpace {
    ContiguousSpace* _space;
    HeapWord*        _compaction_top;
    HeapWord*        _first_dead;

    void init(ContiguousSpace* space) {
      _space = space;
      _compaction_top = space->bottom();
      _first_dead = nullptr;
    }
  };

  CompactionSpace               _spaces[num_spaces];
  uint                          _index;
  LeanBlockOffsetTable*         _old_bot;
  size_t                        _allowed_dead_prefix_words;
  bool                          _dense_prefix_active;
  bool                          _record_chunks;
  GrowableArray<LeanPhase3Chunk>* _chunks;

  HeapWord* alloc(size_t words, HeapWord* orig_addr) {
    while (true) {
      if (words <= pointer_delta(_spaces[_index]._space->end(),
                                 _spaces[_index]._compaction_top)) {
        HeapWord* result = _spaces[_index]._compaction_top;
        _spaces[_index]._compaction_top += words;
        // Unmoved live objects in Old space already have valid BOT entries.
        if (_index == 0 && result != orig_addr) {
          _old_bot->update_for_block(result, result + words);
        }
        return result;
      }
      _index++;
      assert(_index < num_spaces, "compaction overflow");
    }
  }

  static HeapWord* find_next_live_addr(HeapWord* start, HeapWord* end) {
    for (HeapWord* p = start; p < end; ) {
      oop obj = cast_to_oop(p);
      if (obj->is_gc_marked()) {
        return p;
      }
      p += obj->size();
    }
    return end;
  }

  static size_t relocate(HeapWord* addr) {
    oop obj = cast_to_oop(addr);
    oop new_obj = FullGCForwarding::forwardee(obj);
    HeapWord* new_addr = cast_from_oop<HeapWord*>(new_obj);
    assert(addr != new_addr, "inv");
    Klass* k = obj->klass();
    size_t obj_size = obj->size_given_klass(k);
    Copy::aligned_conjoint_words(addr, new_addr, obj_size);
    new_obj->set_mark(lean_prototype_mark_for_klass(k));
    return obj_size;
  }

  bool try_insert_deadspace(uint space_idx, HeapWord* dead_start, HeapWord* dead_end) {
    if (space_idx != 0 || !_dense_prefix_active) {
      return false;
    }
    size_t dead_len = pointer_delta(dead_end, dead_start);
    if (dead_len <= _allowed_dead_prefix_words &&
        dead_len <= CollectedHeap::filler_array_max_size()) {
      _allowed_dead_prefix_words -= dead_len;
      CollectedHeap::fill_with_object(dead_start, dead_len);
      HeapWord* p = dead_start;
      while (p < dead_end) {
        size_t sz = cast_to_oop(p)->size();
        alloc(sz, nullptr /* force BOT update for new filler */);
        p += sz;
      }
      return true;
    }
    _dense_prefix_active = false;
    return false;
  }

public:
  LeanCompacter(LeanHeap* heap,
                size_t live_words,
                bool force_full_compact,
                GrowableArray<LeanPhase3Chunk>* chunks) :
    _index(0),
    _old_bot(heap->old_bot()),
    _allowed_dead_prefix_words(0),
    _dense_prefix_active(false),
    _record_chunks(chunks != nullptr),
    _chunks(chunks) {
    _spaces[0].init(heap->old_space());
    _spaces[1].init(heap->eden_space());
    _spaces[2].init(heap->from_space());

    if (!force_full_compact && LeanDensePrefixPercent > 0) {
      size_t old_cap_words = heap->old_space()->capacity() / HeapWordSize;
      if (old_cap_words > live_words) {
        size_t free_after_live = old_cap_words - live_words;
        size_t pct_budget = (live_words * LeanDensePrefixPercent) / 100;
        _allowed_dead_prefix_words = MIN2(free_after_live, pct_budget);
        _dense_prefix_active = (_allowed_dead_prefix_words > 0);
      }
    }
  }

  HeapWord* first_dead(uint space_idx) const {
    return _spaces[space_idx]._first_dead;
  }

  void phase2_calculate_new_addr() {
    const intx prefetch_interval = PrefetchScanIntervalInBytes;
    for (uint i = 0; i < num_spaces; ++i) {
      ContiguousSpace* space = _spaces[i]._space;
      HeapWord* cur_addr = space->bottom();
      HeapWord* top = space->top();
      bool record_first_dead_done = false;

      HeapWord* chunk_start = cur_addr;
      HeapWord* next_chunk_boundary = cur_addr + Phase3ChunkWords;

      while (cur_addr < top) {
        if (prefetch_interval >= 0) {
          Prefetch::read(cur_addr, prefetch_interval);
        }
        if (_record_chunks && cur_addr >= next_chunk_boundary) {
          _chunks->append({i, chunk_start, cur_addr});
          chunk_start = cur_addr;
          next_chunk_boundary = cur_addr + Phase3ChunkWords;
        }

        oop obj = cast_to_oop(cur_addr);
        Klass* k = obj->klass();
        size_t obj_size = obj->size_given_klass(k);
        if (obj->is_gc_marked()) {
          HeapWord* new_addr = alloc(obj_size, cur_addr);
          if (cur_addr != new_addr) {
            FullGCForwarding::forward_to(obj, cast_to_oop(new_addr));
          } else {
            obj->set_mark(lean_prototype_mark_for_klass(k));
          }
          cur_addr += obj_size;
        } else {
          HeapWord* next_live_addr = find_next_live_addr(cur_addr + obj_size, top);
          if (!try_insert_deadspace(i, cur_addr, next_live_addr)) {
            if (!record_first_dead_done) {
              _spaces[i]._first_dead = cur_addr;
              record_first_dead_done = true;
            }
            *(HeapWord**)cur_addr = next_live_addr;
          }
          cur_addr = next_live_addr;
        }
      }

      if (_record_chunks && chunk_start < top) {
        _chunks->append({i, chunk_start, top});
      }

      if (!record_first_dead_done) {
        _spaces[i]._first_dead = top;
      }
    }
  }

  template <typename T>
  void adjust_range_impl(uint space_idx, HeapWord* start, HeapWord* end) const {
    const intx prefetch_interval = PrefetchScanIntervalInBytes;
    LeanAdjustPrefetchRing<T> ref_ring;
    HeapWord* cur_addr = start;
    HeapWord* const fd = _spaces[space_idx]._first_dead;
    while (cur_addr < end) {
      if (prefetch_interval >= 0) {
        Prefetch::read(cur_addr, prefetch_interval);
      }
      if (cur_addr < fd || cast_to_oop(cur_addr)->is_gc_marked()) {
        oop obj = cast_to_oop(cur_addr);
        Klass* k = obj->klass();
        if (k->is_typeArray_klass()) {
          cur_addr += obj->size_given_klass(k);
        } else if (k->is_refArray_klass()) {
          lean_adjust_ref_array(oop_cast<refArrayOop>(obj), ref_ring);
          cur_addr += obj->size_given_klass(k);
        } else {
          cur_addr += obj->oop_iterate_size(&LeanFullGC::adjust_pointer_closure);
        }
      } else {
        assert(*(HeapWord**)cur_addr > cur_addr, "forward progress");
        cur_addr = *(HeapWord**)cur_addr;
      }
    }
    ref_ring.drain();
  }

  void adjust_range(uint space_idx, HeapWord* start, HeapWord* end) const {
    if (UseCompressedOops) {
      adjust_range_impl<narrowOop>(space_idx, start, end);
    } else {
      adjust_range_impl<oop>(space_idx, start, end);
    }
  }

  void phase3_adjust_pointers_serial() {
    for (uint i = 0; i < num_spaces; ++i) {
      ContiguousSpace* space = _spaces[i]._space;
      adjust_range(i, space->bottom(), space->top());
    }
  }

  void phase4_compact() {
    for (uint i = 0; i < num_spaces; ++i) {
      ContiguousSpace* space = _spaces[i]._space;
      HeapWord* cur_addr = space->bottom();
      HeapWord* top = space->top();

      if (cur_addr < top) {
        if (!FullGCForwarding::is_forwarded(cast_to_oop(cur_addr))) {
          cur_addr = _spaces[i]._first_dead;
        }

        while (cur_addr < top) {
          if (!FullGCForwarding::is_forwarded(cast_to_oop(cur_addr))) {
            cur_addr = *(HeapWord**)cur_addr;
            continue;
          }
          cur_addr += relocate(cur_addr);
        }
      }

      HeapWord* new_top = _spaces[i]._compaction_top;
      space->set_top(new_top);
      if (ZapUnusedHeapArea && new_top < top) {
        space->mangle_unused_area(MemRegion(new_top, top));
      }
    }
  }
};

// ---------------------------------------------------------------------------
// Parallel Phase 3 Adjust Task
// ---------------------------------------------------------------------------

class LeanParallelAdjustTask : public WorkerTask {
  const LeanCompacter*                  _compacter;
  const GrowableArray<LeanPhase3Chunk>* _chunks;
  Atomic<size_t>                        _next_chunk;
  Atomic<bool>                          _code_cache_claimed;
  OopStorageSetStrongParState<false, false> _strong_roots_par_state;
  WeakProcessor::Task                   _weak_proc_task;

public:
  LeanParallelAdjustTask(uint n_workers,
                         const LeanCompacter* compacter,
                         const GrowableArray<LeanPhase3Chunk>* chunks)
    : WorkerTask("Lean Parallel Adjust"),
      _compacter(compacter),
      _chunks(chunks),
      _next_chunk(0),
      _code_cache_claimed(false),
      _strong_roots_par_state(),
      _weak_proc_task(n_workers) {}

  void work(uint worker_id) override {
    ResourceMark rm;

    // 1. Per-worker preserved marks
    LeanFullGC::preserved_marks_set()->get(worker_id)->adjust_during_full_gc();

    // 2. Weak roots in parallel
    {
      AlwaysTrueClosure always_alive;
      _weak_proc_task.work(worker_id, &always_alive, &LeanFullGC::adjust_pointer_closure);
    }

    // 3. CLDs in parallel
    CLDToOopClosure adjust_cld(&LeanFullGC::adjust_pointer_closure, ClassLoaderData::_claim_stw_fullgc_adjust);
    ClassLoaderDataGraph::cld_do(&adjust_cld);

    // 4. Thread stacks in parallel
    Threads::possibly_parallel_oops_do(true, &LeanFullGC::adjust_pointer_closure, nullptr);

    // 5. CodeCache nmethods (claimed once)
    if (_code_cache_claimed.compare_set(false, true)) {
      NMethodToOopClosure nmethod_cl(&LeanFullGC::adjust_pointer_closure, NMethodToOopClosure::FixRelocations);
      CodeCache::nmethods_do(&nmethod_cl);
    }

    // 6. Strong VM OopStorage roots in parallel
    _strong_roots_par_state.oops_do(&LeanFullGC::adjust_pointer_closure);

    // 7. Heap object chunks dynamically load-balanced across workers
    const size_t total = (size_t)_chunks->length();
    while (true) {
      size_t idx = _next_chunk.fetch_then_add(1u);
      if (idx >= total) {
        break;
      }
      const LeanPhase3Chunk& c = _chunks->at((int)idx);
      _compacter->adjust_range(c.space_idx, c.start, c.end);
    }
  }
};

// ---------------------------------------------------------------------------
// LeanFullGC implementation
// ---------------------------------------------------------------------------

void LeanFullGC::initialize(WorkerThreads* workers) {
  _workers = workers;
  _max_workers = (workers != nullptr) ? workers->max_workers() : 1;

  _gc_timer = new STWGCTimer();
  _gc_tracer = new SerialOldTracer();
  _ref_processor = new ReferenceProcessor(&_always_true_closure,
                                          _max_workers /* mt_processing_degree */,
                                          _max_workers /* mt_discovery_degree */);
  mark_and_push_closure.set_ref_discoverer(_ref_processor);

  if (_max_workers > 1) {
    _task_queues = new LeanMarkTaskQueueSet(_max_workers);
    _worker_queues = NEW_C_HEAP_ARRAY(LeanMarkTaskQueue*, _max_workers, mtGC);
    _worker_splitters = NEW_C_HEAP_ARRAY(PartialArraySplitter, _max_workers, mtGC);
    _worker_live_words = NEW_C_HEAP_ARRAY(size_t, _max_workers, mtGC);
    for (uint i = 0; i < _max_workers; ++i) {
      _worker_queues[i] = new LeanMarkTaskQueue();
      _task_queues->register_queue(i, _worker_queues[i]);
      ::new (&_worker_splitters[i]) PartialArraySplitter(_max_workers);
      _worker_live_words[i] = 0;
    }
  }

  if (LeanGreenTeaMark) {
    _green_tea = new LeanGreenTeaMarkState();
    _green_tea->initialize(LeanHeap::heap()->reserved_region());
    _page_queues = new LeanPageQueueSet(_max_workers);
  }
}

void LeanFullGC::mark_object(oop obj, Klass* k) {
  markWord mark = obj->mark();
  _live_words += obj->size_given_klass(k);
  obj->set_mark(lean_prototype_mark_for_klass(k).set_marked());
  if (obj->mark_must_be_preserved(mark)) {
    _preserved_marks_set.get(0)->push_always(obj, mark);
  }
  if (!k->is_typeArray_klass()) {
    ContinuationGCSupport::transform_stack_chunk(obj);
  }
}

inline void LeanFullGC::mark_and_push_obj(oop obj) {
  if (!obj->mark().is_marked()) {
    Klass* k = obj->klass();
    mark_object(obj, k);
    if (!k->is_typeArray_klass()) {
      if (_serial_green_tea_active) {
        if (obj->is_array_with_oops() &&
            ((objArrayOop)obj)->length() > (int)ArrayMarkingMinStride) {
          _marking_stack.push(obj);
        } else {
          _green_tea->enqueue_object_serial(obj, _page_queues->queue(0));
        }
      } else {
        _marking_stack.push(obj);
      }
    }
  }
}

template <class T> void LeanFullGC::mark_and_push_direct(T* p) {
  T heap_oop = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(heap_oop)) {
    oop obj = CompressedOops::decode_not_null(heap_oop);
    mark_and_push_obj(obj);
  }
}

inline void LeanMarkAndPushClosure::enqueue_prefetch(oop obj) {
  assert(obj != nullptr, "must be non-null");
  oopDesc* raw = cast_from_oop<oopDesc*>(obj);
  Prefetch::read(raw, 0);
  oopDesc* ready = _pf_ring[_pf_idx];
  _pf_ring[_pf_idx] = raw;
  _pf_idx = (_pf_idx + 1) & PrefetchRingMask;
  if (ready != nullptr) {
    LeanFullGC::mark_and_push_obj(cast_to_oop(ready));
  } else {
    _pf_count++;
  }
}

bool LeanMarkAndPushClosure::drain_prefetch_ring() {
  if (_pf_count == 0) {
    return false;
  }
  for (uint i = 0; i < PrefetchRingSize; ++i) {
    uint slot = (_pf_idx + i) & PrefetchRingMask;
    oopDesc* raw = _pf_ring[slot];
    if (raw != nullptr) {
      _pf_ring[slot] = nullptr;
      _pf_count--;
      LeanFullGC::mark_and_push_obj(cast_to_oop(raw));
    }
  }
  assert(_pf_count == 0, "serial prefetch ring count mismatch: %u", _pf_count);
  _pf_idx = 0;
  return true;
}

template <typename T>
void LeanMarkAndPushClosure::do_oop_work(T* p) {
  T heap_oop = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(heap_oop)) {
    enqueue_prefetch(CompressedOops::decode_not_null(heap_oop));
  }
}
void LeanMarkAndPushClosure::do_oop(oop* p)       { do_oop_work(p); }
void LeanMarkAndPushClosure::do_oop(narrowOop* p) { do_oop_work(p); }

template <class T> void LeanFullGC::mark_and_push(T* p) {
  mark_and_push_closure.do_oop_work(p);
}

bool LeanFullGC::drain_mark_prefetch_ring() {
  return mark_and_push_closure.drain_prefetch_ring();
}

void LeanFullGC::push_objarray(objArrayOop obj, size_t index) {
  ObjArrayTask task(obj, index);
  _objarray_stack.push(task);
}

void LeanFullGC::follow_array(objArrayOop array) {
  mark_and_push_closure.do_klass(array->klass());
  if (array->length() > 0) {
    push_objarray(array, 0);
  }
}

void LeanFullGC::follow_object(oop obj) {
  assert(obj->is_gc_marked(), "should be marked");
  if (obj->is_array_with_oops()) {
    follow_array((objArrayOop)obj);
  } else {
    obj->oop_iterate(&mark_and_push_closure);
  }
}

void LeanFullGC::follow_array_chunk(objArrayOop array, int index) {
  const int len = array->length();
  const int stride = MIN2(len - index, (int)ObjArrayMarkingStride);
  const int end_index = index + stride;
  if (array->is_refArray()) {
    lean_scan_ref_array_range(oop_cast<refArrayOop>(array),
                              (size_t)index,
                              (size_t)end_index,
                              &mark_and_push_closure);
  } else {
    array->oop_iterate_elements_range(&mark_and_push_closure, index, end_index);
  }
  if (end_index < len) {
    push_objarray(array, (size_t)end_index);
  }
}

void LeanFullGC::follow_stack() {
  LeanPageQueue* pq = _serial_green_tea_active ? _page_queues->queue(0) : nullptr;
  while (true) {
    while (!_marking_stack.is_empty()) {
      oop obj = _marking_stack.pop();
      follow_object(obj);
    }
    if (!_objarray_stack.is_empty()) {
      ObjArrayTask task = _objarray_stack.pop();
      follow_array_chunk(objArrayOop(task.obj()), (int)task.index());
      continue;
    }
    if (pq != nullptr) {
      uint32_t page_id;
      while (pq->pop_local_serial(page_id)) {
        _green_tea->scan_page_serial(page_id, [](oop obj) { LeanFullGC::follow_object(obj); });
        if (!_marking_stack.is_empty() || !_objarray_stack.is_empty()) {
          break;
        }
      }
      if (!_marking_stack.is_empty() || !_objarray_stack.is_empty() || !pq->is_empty()) {
        continue;
      }
    }
    if (!drain_mark_prefetch_ring()) {
      break;
    }
  }
}

void LeanFullGC::FollowStackClosure::do_void() { follow_stack(); }

template <class T> void LeanFullGC::follow_root(T* p) {
  mark_and_push(p);
}

void LeanFullGC::FollowRootClosure::do_oop(oop* p)       { follow_root(p); }
void LeanFullGC::FollowRootClosure::do_oop(narrowOop* p) { follow_root(p); }

template <class T> void LeanFullGC::adjust_pointer(T* p) {
  T heap_oop = RawAccess<>::oop_load(p);
  if (!CompressedOops::is_null(heap_oop)) {
    oop obj = CompressedOops::decode_not_null(heap_oop);
    if (FullGCForwarding::is_forwarded(obj)) {
      oop new_obj = FullGCForwarding::forwardee(obj);
      RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
    }
  }
}

template <typename T>
void LeanAdjustPointerClosure::do_oop_work(T* p)    { LeanFullGC::adjust_pointer(p); }
void LeanAdjustPointerClosure::do_oop(oop* p)       { do_oop_work(p); }
void LeanAdjustPointerClosure::do_oop(narrowOop* p) { do_oop_work(p); }

bool LeanFullGC::IsAliveClosure::do_object_b(oop p) { return p->is_gc_marked(); }

// KeepAliveClosure MUST bypass the prefetch ring (REF_SOFT -> REF_WEAK is_alive invariant).
template <class T> void LeanFullGC::KeepAliveClosure::do_oop_work(T* p) {
  LeanFullGC::mark_and_push_direct(p);
}
void LeanFullGC::KeepAliveClosure::do_oop(oop* p)       { do_oop_work(p); }
void LeanFullGC::KeepAliveClosure::do_oop(narrowOop* p) { do_oop_work(p); }

void LeanFullGC::phase1_class_unloading() {
  LeanHeap* heap = LeanHeap::heap();
  ClassUnloadingContext* ctx = ClassUnloadingContext::context();
  bool unloading_occurred;
  {
    CodeCache::UnlinkingScope scope(&is_alive);
    unloading_occurred = SystemDictionary::do_unloading(_gc_timer);
    CodeCache::do_unloading(unloading_occurred);
  }
  ctx->purge_nmethods();
  heap->prune_unlinked_nmethods();
  ctx->free_nmethods();
  Klass::clean_weak_klass_links(unloading_occurred);

  _gc_tracer->report_object_count_after_gc(&is_alive, nullptr);
}

void LeanFullGC::phase1_mark_serial(bool clear_all_softrefs) {
  GCTraceTime(Debug, gc, phases) tm("Phase 1: Mark live objects", _gc_timer);

  assert(!mark_and_push_closure.has_pending_prefetch(), "prefetch ring must be empty at entry");
  ClassLoaderDataGraph::verify_claimed_marks_cleared(ClassLoaderData::_claim_stw_fullgc_mark);
  _ref_processor->set_mt_discovery(false);
  _ref_processor->start_discovery(clear_all_softrefs);

  LeanHeap* heap = LeanHeap::heap();
  _serial_green_tea_active = (_green_tea != nullptr) && _green_tea->begin_marking(heap);

  ClassLoaderDataGraph::always_strong_cld_do(&follow_cld_closure);
  {
    NMethodMarkingScope nmethod_marking_scope;
    MarkingNMethodClosure mark_code_closure(&follow_root_closure);
    Threads::oops_do(&follow_root_closure, &mark_code_closure);
  }
  OopStorageSet::strong_oops_do(&follow_root_closure);

  follow_stack();
  assert(!mark_and_push_closure.has_pending_prefetch(), "prefetch ring must be drained before refproc");

  {
    ReferenceProcessorPhaseTimes pt(_gc_timer, _ref_processor->max_num_queues());
    LeanRefProcProxyTask task(is_alive, keep_alive, follow_stack_closure);
    const ReferenceProcessorStats& stats = _ref_processor->process_discovered_references(task, nullptr, pt);
    _gc_tracer->report_gc_reference_stats(stats);
  }

  follow_stack();
  assert(!mark_and_push_closure.has_pending_prefetch(), "prefetch ring must be drained before weakproc");

  if (_serial_green_tea_active) {
    _serial_green_tea_active = false;
    _green_tea->end_marking(_page_queues);
  }

  CodeCache::on_gc_marking_cycle_finish();
  WeakProcessor::weak_oops_do(&is_alive, &do_nothing_cl);
  phase1_class_unloading();
}

void LeanFullGC::phase1_mark_parallel(bool clear_all_softrefs) {
  GCTraceTime(Debug, gc, phases) tm("Phase 1: Mark live objects", _gc_timer);

  uint n_workers = _workers->active_workers();
  for (uint i = 0; i < n_workers; ++i) {
    _worker_live_words[i] = 0;
  }

  ClassLoaderDataGraph::verify_claimed_marks_cleared(ClassLoaderData::_claim_stw_fullgc_mark);
  _ref_processor->set_mt_discovery(true);
  _ref_processor->start_discovery(clear_all_softrefs);

  LeanHeap* heap = LeanHeap::heap();
  const bool use_green_tea = (_green_tea != nullptr) && _green_tea->begin_marking(heap);
  LeanPageQueueSet* page_qset = use_green_tea ? _page_queues : nullptr;
  LeanCompositeTaskQueueSet composite_qset(_task_queues, page_qset);

  {
    NMethodMarkingScope nmethod_marking_scope;
    ThreadsClaimTokenScope threads_claim_scope;
    LeanParallelMarkTask mark_task(n_workers, use_green_tea, &composite_qset);
    _workers->run_task(&mark_task, n_workers);
  }

  {
    ReferenceProcessorPhaseTimes pt(_gc_timer, _ref_processor->max_num_queues());
    LeanParallelRefProcProxyTask task(n_workers, use_green_tea, &composite_qset);
    const ReferenceProcessorStats& stats = _ref_processor->process_discovered_references(task, _workers, pt);
    _gc_tracer->report_gc_reference_stats(stats);
  }

  if (use_green_tea) {
    _green_tea->end_marking(_page_queues);
  }

  CodeCache::on_gc_marking_cycle_finish();
  WeakProcessor::weak_oops_do(_workers, &is_alive, &do_nothing_cl, 1);
  phase1_class_unloading();

  _live_words = 0;
  for (uint i = 0; i < n_workers; ++i) {
    _live_words += _worker_live_words[i];
    _worker_splitters[i].reset();
  }
}

void LeanFullGC::invoke_at_safepoint(bool clear_all_softrefs, bool force_full_compact) {
  assert(SafepointSynchronize::is_at_safepoint(), "must be at a safepoint");

  LeanHeap* heap = LeanHeap::heap();
  heap->trace_heap_before_gc(_gc_tracer);

  MemRegion prev_old_used = heap->old_space()->used_region();

  const bool use_parallel = (_workers != nullptr && _workers->active_workers() > 1);
  const uint n_workers = use_parallel ? _workers->active_workers() : 1;

  _live_words = 0;
  _preserved_marks_set.init(n_workers);

  ClassUnloadingContext ctx(1, false, false);

  if (use_parallel) {
    phase1_mark_parallel(clear_all_softrefs);
  } else {
    phase1_mark_serial(clear_all_softrefs);
  }

  heap->ensure_old_capacity_for_compaction(_live_words);

  ResourceMark rm;
  GrowableArray<LeanPhase3Chunk> chunks;
  LeanCompacter compacter(heap, _live_words, force_full_compact, use_parallel ? &chunks : nullptr);

  {
    GCTraceTime(Debug, gc, phases) tm("Phase 2: Compute new object addresses", _gc_timer);
    compacter.phase2_calculate_new_addr();
  }

#ifdef COMPILER2
  assert(DerivedPointerTable::is_active(), "Sanity");
  DerivedPointerTable::set_active(false);
#endif

  {
    GCTraceTime(Debug, gc, phases) tm("Phase 3: Adjust pointers", _gc_timer);
    ClassLoaderDataGraph::verify_claimed_marks_cleared(ClassLoaderData::_claim_stw_fullgc_adjust);

    if (use_parallel) {
      ThreadsClaimTokenScope threads_claim_scope;
      LeanParallelAdjustTask adjust_task(n_workers, &compacter, &chunks);
      _workers->run_task(&adjust_task, n_workers);
    } else {
      ClassLoaderDataGraph::cld_do(&adjust_cld_closure);
      Threads::oops_do(&adjust_pointer_closure, nullptr);
      NMethodToOopClosure nmethod_cl(&adjust_pointer_closure, NMethodToOopClosure::FixRelocations);
      CodeCache::nmethods_do(&nmethod_cl);
      OopStorageSet::strong_oops_do(&adjust_pointer_closure);
      WeakProcessor::oops_do(&adjust_pointer_closure);
      _preserved_marks_set.get(0)->adjust_during_full_gc();
      compacter.phase3_adjust_pointers_serial();
    }
  }

  {
    GCTraceTime(Debug, gc, phases) tm("Phase 4: Move objects", _gc_timer);
    compacter.phase4_compact();
  }

  ClassLoaderDataGraph::purge(true /* at_safepoint */);
  ClassLoaderDataGraph::clear_claimed_marks();

  _preserved_marks_set.restore(_workers);
  _preserved_marks_set.reclaim();
  _marking_stack.clear(true);
  _objarray_stack.clear(true);

  MemRegion new_old_used = heap->old_space()->used_region();
  if (heap->nursery_used() == 0) {
    MemRegion clear_mr(prev_old_used.start(), MAX2(prev_old_used.end(), new_old_used.end()));
    if (!clear_mr.is_empty()) {
      heap->card_table()->clear_MemRegion(clear_mr);
    }
  } else {
    if (new_old_used.end() < prev_old_used.end()) {
      heap->card_table()->clear_MemRegion(MemRegion(new_old_used.end(), prev_old_used.end()));
    }
    if (!new_old_used.is_empty()) {
      heap->card_table()->dirty_MemRegion(new_old_used);
    }
  }

  heap->prune_scavengable_nmethods();
  Universe::heap()->update_capacity_and_used_at_gc();
  Universe::heap()->record_whole_heap_examined_timestamp();
  heap->trace_heap_after_gc(_gc_tracer);
}
