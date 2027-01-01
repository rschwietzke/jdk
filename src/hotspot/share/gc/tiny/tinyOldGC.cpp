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

#include "classfile/classLoaderData.inline.hpp"
#include "classfile/classLoaderDataGraph.hpp"
#include "code/codeCache.hpp"
#include "code/nmethod.hpp"
#include "compiler/oopMap.hpp"
#include "gc/shared/barrierSet.hpp"
#include "gc/shared/barrierSetNMethod.hpp"
#include "gc/shared/classUnloadingContext.hpp"
#include "gc/shared/collectedHeap.inline.hpp"
#include "gc/shared/continuationGCSupport.inline.hpp"
#include "gc/shared/fullGCForwarding.inline.hpp"
#include "gc/shared/gcId.hpp"
#include "gc/shared/gcTraceTime.inline.hpp"
#include "gc/shared/gcVMOperations.hpp"
#include "gc/shared/isGCActiveMark.hpp"
#include "gc/shared/oopStorageSet.inline.hpp"
#include "gc/shared/preservedMarks.inline.hpp"
#include "gc/shared/referenceProcessorPhaseTimes.hpp"
#include "gc/shared/scavengableNMethods.hpp"
#include "gc/shared/taskqueue.hpp"
#include "gc/shared/weakProcessor.hpp"
#include "gc/tiny/tinyHeap.inline.hpp"
#include "logging/log.hpp"
#include "memory/iterator.inline.hpp"
#include "memory/metaspaceUtils.hpp"
#include "memory/universe.hpp"
#include "oops/access.inline.hpp"
#include "oops/compressedOops.inline.hpp"
#include "oops/flatArrayKlass.hpp"
#include "oops/method.hpp"
#include "oops/objArrayKlass.inline.hpp"
#include "oops/oop.inline.hpp"
#include "oops/refArrayKlass.inline.hpp"
#include "oops/refArrayOop.inline.hpp"
#include "runtime/prefetch.inline.hpp"
#include "runtime/threads.hpp"
#include "runtime/vm_version.hpp"
#include "services/memoryManager.hpp"
#include "services/memoryService.hpp"
#include "utilities/copy.hpp"
#include "utilities/count_trailing_zeros.hpp"
#include "utilities/growableArray.hpp"
#include "utilities/powerOfTwo.hpp"
#include "utilities/stack.inline.hpp"

#if defined(AMD64) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define TINY_HAS_AVX2_TARGET 1
#elif defined(__SSE2__)
#include <emmintrin.h>
#endif

static constexpr int TINY_REFARRAY_INLINE_THRESHOLD = 256;
static constexpr int TINY_REFARRAY_BATCH_CAP        = 32;
static constexpr int TINY_REFARRAY_BATCH_FLUSH      = 24;
static constexpr int TINY_REFARRAY_AVX2_MIN_NARROW  = 16;
static constexpr int TINY_REFARRAY_AVX2_MIN_WIDE    = 8;

class TinyMarkContext {
public:
  static constexpr uint     SUBPAGE_SHIFT       = TinyMarkBitMap::SUBPAGE_SHIFT;      // 13 (8 KiB)
  static constexpr uint     SUBPAGE_WORD_SHIFT  = SUBPAGE_SHIFT - LogHeapWordSize;    // 10 on LP64
  static constexpr size_t   SUBPAGE_WORDS       = (size_t)1 << SUBPAGE_WORD_SHIFT;    // 1024 on LP64
  static constexpr size_t   SUBPAGE_WORD_MASK   = SUBPAGE_WORDS - 1;                  // 0x3FF on LP64
  static constexpr uint16_t SP_QUEUED           = 0x8000u;
  static constexpr uint16_t SP_MULTI            = 0x4000u;
  static constexpr uint16_t SP_OFFSET_MASK      = 0x07FFu;
  static_assert(SUBPAGE_WORD_MASK <= SP_OFFSET_MASK, "sub-page word offset must fit in 11 bits");

  TinyHeap*                 _heap;
  TinyMarkBitMap*           _bitmap;
  TinyMarkBitMap*           _scanned_bitmap;
  HeapWord*                 _heap_base;
  HeapWord*                 _low_end;
  uint32_t                  _num_subpages;
  uint16_t*                 _sp_meta;
  uint32_t*                 _fifo;
  uint32_t                  _fifo_head;
  uint32_t                  _fifo_tail;
  uint32_t                  _fifo_mask;
  Stack<oop, mtGC>          _humongous_stack;
  Stack<ObjArrayTask, mtGC> _objarray_stack;

  explicit TinyMarkContext(TinyHeap* heap)
    : _heap(heap),
      _bitmap(heap->mark_bitmap()),
      _scanned_bitmap(heap->scanned_bitmap()),
      _heap_base(heap->heap_base()),
      _low_end(heap->heap_base() + ((size_t)heap->low_frontier() << (heap->region_shift() - LogHeapWordSize))),
      _num_subpages(heap->low_frontier() << (heap->region_shift() - SUBPAGE_SHIFT)),
      _sp_meta(nullptr),
      _fifo(nullptr),
      _fifo_head(0),
      _fifo_tail(0),
      _fifo_mask(0),
      _humongous_stack(),
      _objarray_stack() {
    if (_num_subpages > 0) {
      _sp_meta = NEW_C_HEAP_ARRAY(uint16_t, _num_subpages, mtGC);
      memset(_sp_meta, 0, (size_t)_num_subpages * sizeof(uint16_t));
      size_t fifo_cap = round_up_power_of_2((size_t)_num_subpages + 1);
      _fifo = NEW_C_HEAP_ARRAY(uint32_t, fifo_cap, mtGC);
      _fifo_mask = (uint32_t)(fifo_cap - 1);
    }
  }

  ~TinyMarkContext() {
    if (_sp_meta != nullptr) {
      FREE_C_HEAP_ARRAY(_sp_meta);
    }
    if (_fifo != nullptr) {
      FREE_C_HEAP_ARRAY(_fifo);
    }
    _humongous_stack.clear(true);
    _objarray_stack.clear(true);
  }

  inline bool fifo_is_empty() const { return _fifo_head == _fifo_tail; }

  inline uint32_t fifo_pop() {
    assert(!fifo_is_empty(), "empty FIFO");
    return _fifo[_fifo_head++ & _fifo_mask];
  }

  inline uint32_t fifo_peek() const {
    assert(!fifo_is_empty(), "empty FIFO");
    return _fifo[_fifo_head & _fifo_mask];
  }

  inline void mark_and_enqueue(oop obj) {
    HeapWord* addr = cast_from_oop<HeapWord*>(obj);
    if (!_bitmap->mark(addr)) {
      return;
    }
    if (_heap->fast_attr_for(addr) == TinyHeap::AttrOldNoScan) {
      _heap->region_for(addr)->set_has_marked_noscan(true);
      return;
    }
    if (addr < _low_end) [[likely]] {
      size_t word_off = pointer_delta(addr, _heap_base);
      uint32_t pg = (uint32_t)(word_off >> SUBPAGE_WORD_SHIFT);
      assert(pg < _num_subpages, "subpage OOB: %u >= %u", pg, _num_subpages);
      uint16_t meta = _sp_meta[pg];
      if ((meta & SP_QUEUED) == 0) {
        _sp_meta[pg] = SP_QUEUED | (uint16_t)(word_off & SUBPAGE_WORD_MASK);
        assert((uint32_t)(_fifo_tail - _fifo_head) < (_fifo_mask + 1u), "FIFO overflow");
        _fifo[_fifo_tail++ & _fifo_mask] = pg;
      } else if ((meta & SP_MULTI) == 0) {
        _sp_meta[pg] = meta | SP_MULTI;
      }
      return;
    }
    // High-end humongous bypass
    TinyRegion* r = _heap->region_for(addr);
    TinyRegion* sr = _heap->region_at(r->humongous_start());
    sr->set_live_words(1);
    if (!sr->fresh_humongous() && !sr->is_objarray_humongous()) {
      return;
    }
    Prefetch::read(cast_from_oop<void*>(obj), 0);
    _humongous_stack.push(obj);
  }

  template <typename T>
  inline void mark_and_push(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (!CompressedOops::is_null(heap_oop)) {
      mark_and_enqueue(CompressedOops::decode_not_null(heap_oop));
    }
  }
};

static inline void flush_mark_batch(TinyMarkContext* ctx, HeapWord* const* batch, int n) {
  TinyMarkBitMap* const bm = ctx->_bitmap;
  for (int k = 0; k < n; k++) {
    Prefetch::write(bm->word_addr_for(batch[k]), 0);
  }
  for (int k = 0; k < n; k++) {
    ctx->mark_and_enqueue(cast_to_oop(batch[k]));
  }
}

#ifdef TINY_HAS_AVX2_TARGET
NOINLINE __attribute__((target("avx2")))
static void avx2_scan_refarray_mark_narrow(TinyMarkContext* ctx, const narrowOop* slots, int len) {
  const uintptr_t coop_base = reinterpret_cast<uintptr_t>(CompressedOops::base());
  const int coop_shift = CompressedOops::shift();
  const __m256i zero = _mm256_setzero_si256();
  HeapWord* batch[TINY_REFARRAY_BATCH_CAP];
  int batch_n = 0;
  int i = 0;

  for (; i + 8 <= len; i += 8) {
    __m256i v  = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(slots + i));
    __m256i eq = _mm256_cmpeq_epi32(v, zero);
    uint32_t mask = static_cast<uint32_t>(~_mm256_movemask_ps(_mm256_castsi256_ps(eq))) & 0xFFu;
    while (mask != 0) {
      unsigned lane = count_trailing_zeros(mask);
      mask &= (mask - 1);
      uint32_t raw = CompressedOops::narrow_oop_value(slots[i + (int)lane]);
      assert(raw != 0, "null lane in non-null mask");
      HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
      assert(is_object_aligned(addr), "unaligned oop: " PTR_FORMAT, p2i(addr));
      assert(ctx->_heap->is_in_reserved(addr), "oop outside heap: " PTR_FORMAT, p2i(addr));
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = addr;
    }
    if (batch_n >= TINY_REFARRAY_BATCH_FLUSH) {
      flush_mark_batch(ctx, batch, batch_n);
      batch_n = 0;
    }
  }
  for (; i < len; i++) {
    uint32_t raw = CompressedOops::narrow_oop_value(slots[i]);
    if (raw != 0) {
      HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
      assert(is_object_aligned(addr), "unaligned oop: " PTR_FORMAT, p2i(addr));
      assert(ctx->_heap->is_in_reserved(addr), "oop outside heap: " PTR_FORMAT, p2i(addr));
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = addr;
    }
  }
  if (batch_n > 0) {
    flush_mark_batch(ctx, batch, batch_n);
  }
}

NOINLINE __attribute__((target("avx2")))
static void avx2_scan_refarray_mark_wide(TinyMarkContext* ctx, oop* slots, int len) {
  static_assert(sizeof(oop) == sizeof(uint64_t), "LP64 wide oop size");
  const __m256i zero = _mm256_setzero_si256();
  HeapWord* batch[TINY_REFARRAY_BATCH_CAP];
  int batch_n = 0;
  int i = 0;

  for (; i + 4 <= len; i += 4) {
    __m256i v  = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(slots + i));
    __m256i eq = _mm256_cmpeq_epi64(v, zero);
    uint32_t mask = static_cast<uint32_t>(~_mm256_movemask_pd(_mm256_castsi256_pd(eq))) & 0xFu;
    while (mask != 0) {
      unsigned lane = count_trailing_zeros(mask);
      mask &= (mask - 1);
      oop o = RawAccess<>::oop_load(slots + i + (int)lane);
      assert(!CompressedOops::is_null(o), "null lane in non-null mask");
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = cast_from_oop<HeapWord*>(o);
    }
    if (batch_n >= TINY_REFARRAY_BATCH_FLUSH) {
      flush_mark_batch(ctx, batch, batch_n);
      batch_n = 0;
    }
  }
  for (; i < len; i++) {
    oop o = RawAccess<>::oop_load(slots + i);
    if (!CompressedOops::is_null(o)) {
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = cast_from_oop<HeapWord*>(o);
    }
  }
  if (batch_n > 0) {
    flush_mark_batch(ctx, batch, batch_n);
  }
}
#endif // TINY_HAS_AVX2_TARGET

static inline void sse2_or_swar_scan_refarray_mark_narrow(TinyMarkContext* ctx, const narrowOop* slots, int len) {
  const uintptr_t coop_base = reinterpret_cast<uintptr_t>(CompressedOops::base());
  const int coop_shift = CompressedOops::shift();
  HeapWord* batch[TINY_REFARRAY_BATCH_CAP];
  int batch_n = 0;
  int i = 0;

#if defined(__SSE2__)
  const __m128i zero = _mm_setzero_si128();
  for (; i + 8 <= len; i += 8) {
    __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(slots + i));
    __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(slots + i + 4));
    uint32_t m0 = static_cast<uint32_t>(~_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(v0, zero)))) & 0xFu;
    uint32_t m1 = static_cast<uint32_t>(~_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(v1, zero)))) & 0xFu;
    uint32_t mask = m0 | (m1 << 4);
    while (mask != 0) {
      unsigned lane = count_trailing_zeros(mask);
      mask &= (mask - 1);
      uint32_t raw = CompressedOops::narrow_oop_value(slots[i + (int)lane]);
      assert(raw != 0, "null lane in non-null mask");
      HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
      assert(is_object_aligned(addr), "unaligned oop: " PTR_FORMAT, p2i(addr));
      assert(ctx->_heap->is_in_reserved(addr), "oop outside heap: " PTR_FORMAT, p2i(addr));
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = addr;
    }
    if (batch_n >= TINY_REFARRAY_BATCH_FLUSH) {
      flush_mark_batch(ctx, batch, batch_n);
      batch_n = 0;
    }
  }
  if (i + 4 <= len) {
    __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(slots + i));
    uint32_t mask = static_cast<uint32_t>(~_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(v0, zero)))) & 0xFu;
    while (mask != 0) {
      unsigned lane = count_trailing_zeros(mask);
      mask &= (mask - 1);
      uint32_t raw = CompressedOops::narrow_oop_value(slots[i + (int)lane]);
      assert(raw != 0, "null lane in non-null mask");
      HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = addr;
    }
    i += 4;
  }
#else
  for (; i + 8 <= len; i += 8) {
    uint64_t w0, w1, w2, w3;
    memcpy(&w0, slots + i,     sizeof(uint64_t));
    memcpy(&w1, slots + i + 2, sizeof(uint64_t));
    memcpy(&w2, slots + i + 4, sizeof(uint64_t));
    memcpy(&w3, slots + i + 6, sizeof(uint64_t));
    if ((w0 | w1 | w2 | w3) == 0) {
      continue;
    }
    for (int k = 0; k < 8; k++) {
      uint32_t raw = CompressedOops::narrow_oop_value(slots[i + k]);
      if (raw != 0) {
        HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
        assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
        batch[batch_n++] = addr;
      }
    }
    if (batch_n >= TINY_REFARRAY_BATCH_FLUSH) {
      flush_mark_batch(ctx, batch, batch_n);
      batch_n = 0;
    }
  }
#endif
  for (; i < len; i++) {
    uint32_t raw = CompressedOops::narrow_oop_value(slots[i]);
    if (raw != 0) {
      HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
      assert(is_object_aligned(addr), "unaligned oop: " PTR_FORMAT, p2i(addr));
      assert(ctx->_heap->is_in_reserved(addr), "oop outside heap: " PTR_FORMAT, p2i(addr));
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = addr;
    }
  }
  if (batch_n > 0) {
    flush_mark_batch(ctx, batch, batch_n);
  }
}

static inline void swar_scan_refarray_mark_wide(TinyMarkContext* ctx, oop* slots, int len) {
  HeapWord* batch[TINY_REFARRAY_BATCH_CAP];
  int batch_n = 0;
  int i = 0;

  for (; i + 4 <= len; i += 4) {
    uint64_t w0, w1, w2, w3;
    memcpy(&w0, slots + i,     sizeof(uint64_t));
    memcpy(&w1, slots + i + 1, sizeof(uint64_t));
    memcpy(&w2, slots + i + 2, sizeof(uint64_t));
    memcpy(&w3, slots + i + 3, sizeof(uint64_t));
    if ((w0 | w1 | w2 | w3) == 0) {
      continue;
    }
    if (w0 != 0) {
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = cast_from_oop<HeapWord*>(RawAccess<>::oop_load(slots + i));
    }
    if (w1 != 0) {
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = cast_from_oop<HeapWord*>(RawAccess<>::oop_load(slots + i + 1));
    }
    if (w2 != 0) {
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = cast_from_oop<HeapWord*>(RawAccess<>::oop_load(slots + i + 2));
    }
    if (w3 != 0) {
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = cast_from_oop<HeapWord*>(RawAccess<>::oop_load(slots + i + 3));
    }
    if (batch_n >= TINY_REFARRAY_BATCH_FLUSH) {
      flush_mark_batch(ctx, batch, batch_n);
      batch_n = 0;
    }
  }
  for (; i < len; i++) {
    oop o = RawAccess<>::oop_load(slots + i);
    if (!CompressedOops::is_null(o)) {
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = cast_from_oop<HeapWord*>(o);
    }
  }
  if (batch_n > 0) {
    flush_mark_batch(ctx, batch, batch_n);
  }
}

static inline void scan_refarray_mark_range(TinyMarkContext* ctx, refArrayOop arr, int beg, int end) {
  const int len = end - beg;
  if (len <= 0) {
    return;
  }
  if (UseCompressedOops) {
    const narrowOop* slots = reinterpret_cast<const narrowOop*>(arr->base()) + beg;
#ifdef TINY_HAS_AVX2_TARGET
    if (len >= TINY_REFARRAY_AVX2_MIN_NARROW && VM_Version::supports_avx2()) {
      avx2_scan_refarray_mark_narrow(ctx, slots, len);
      return;
    }
#endif
    sse2_or_swar_scan_refarray_mark_narrow(ctx, slots, len);
  } else {
    oop* slots = reinterpret_cast<oop*>(arr->base()) + beg;
#ifdef TINY_HAS_AVX2_TARGET
    if (len >= TINY_REFARRAY_AVX2_MIN_WIDE && VM_Version::supports_avx2()) {
      avx2_scan_refarray_mark_wide(ctx, slots, len);
      return;
    }
#endif
    swar_scan_refarray_mark_wide(ctx, slots, len);
  }
}

class TinyMarkOopClosure : public BasicOopIterateClosure {
  TinyMarkContext* _ctx;

  template <typename T>
  void do_oop_work(T* p) {
    _ctx->mark_and_push(p);
  }

public:
  TinyMarkOopClosure(TinyMarkContext* ctx, ReferenceProcessor* rp)
    : BasicOopIterateClosure(rp), _ctx(ctx) {}

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

// Specialized closure used ONLY for stackChunkOop instances so suspended
// compiled frames on parked VirtualThreads mark their nmethods as on-stack
// without paying do_metadata() overhead on normal heap objects.
class TinyStackChunkMarkClosure : public OopIterateClosure {
  TinyMarkContext*       _ctx;
  MarkingNMethodClosure* _mark_code_cl;

  template <typename T>
  void do_oop_work(T* p) {
    _ctx->mark_and_push(p);
  }

public:
  TinyStackChunkMarkClosure(TinyMarkContext* ctx,
                            ReferenceProcessor* rp,
                            MarkingNMethodClosure* mark_code_cl)
    : OopIterateClosure(rp), _ctx(ctx), _mark_code_cl(mark_code_cl) {}

  bool do_metadata() override { return true; }
  void do_klass(Klass*) override {}
  void do_cld(ClassLoaderData*) override {}
  void do_method(Method* m) override { m->record_gc_epoch(); }
  void do_nmethod(nmethod* nm) override { _mark_code_cl->do_nmethod(nm); }

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

class TinyMarkIsAliveClosure : public BoolObjectClosure {
  TinyMarkBitMap* _bitmap;
public:
  explicit TinyMarkIsAliveClosure(TinyMarkBitMap* bm) : _bitmap(bm) {}
  bool do_object_b(oop p) override {
    return _bitmap->is_marked(p);
  }
};

class TinyMarkDrainClosure : public VoidClosure {
  TinyMarkContext*           _ctx;
  TinyMarkOopClosure*        _mark_cl;
  TinyStackChunkMarkClosure* _chunk_mark_cl;

  NOINLINE uint32_t process_stack_chunk_low(oop obj, Klass* klass) {
    ContinuationGCSupport::transform_stack_chunk(obj, klass);
    uint32_t sz = (uint32_t)obj->size_given_klass(klass);
    obj->oop_iterate(_chunk_mark_cl);
    return sz;
  }

  NOINLINE void process_stack_chunk_humongous(oop obj, Klass* klass) {
    ContinuationGCSupport::transform_stack_chunk(obj, klass);
    obj->oop_iterate(_chunk_mark_cl);
  }

  inline uint32_t process_low_object(oop obj) {
    Klass* klass = obj->klass();
    if (klass->is_stack_chunk_instance_klass()) [[unlikely]] {
      return process_stack_chunk_low(obj, klass);
    }

    uint32_t sz = (uint32_t)obj->size_given_klass(klass);
    if (TinyHeap::is_noscan_klass(klass)) {
      return sz;
    }
    if (klass->is_refArray_klass()) {
      refArrayOop arr = oop_cast<refArrayOop>(obj);
      int len = arr->length();
      if (len > 0) {
        if (len <= TINY_REFARRAY_INLINE_THRESHOLD) {
          scan_refarray_mark_range(_ctx, arr, 0, len);
        } else {
          _ctx->_objarray_stack.push(ObjArrayTask(arr, 0));
        }
      }
      return sz;
    }
    if (klass->is_flatArray_klass()) {
      if (FlatArrayKlass::cast(klass)->contains_oops()) {
        objArrayOop arr = oop_cast<objArrayOop>(obj);
        if (arr->length() > 0) {
          _ctx->_objarray_stack.push(ObjArrayTask(arr, 0));
        }
      }
      return sz;
    }
    OopIteratorClosureDispatch::oop_oop_iterate(_mark_cl, obj, klass);
    return sz;
  }

  inline void process_humongous_object(oop obj) {
    Klass* klass = obj->klass();
    if (klass->is_stack_chunk_instance_klass()) [[unlikely]] {
      process_stack_chunk_humongous(obj, klass);
      return;
    }
    if (TinyHeap::is_noscan_klass(klass)) {
      return;
    }
    if (klass->is_refArray_klass()) {
      refArrayOop arr = oop_cast<refArrayOop>(obj);
      if (arr->length() > 0) {
        _ctx->_objarray_stack.push(ObjArrayTask(arr, 0));
      }
      return;
    }
    if (klass->is_flatArray_klass()) {
      if (FlatArrayKlass::cast(klass)->contains_oops()) {
        objArrayOop arr = oop_cast<objArrayOop>(obj);
        if (arr->length() > 0) {
          _ctx->_objarray_stack.push(ObjArrayTask(arr, 0));
        }
      }
      return;
    }
    OopIteratorClosureDispatch::oop_oop_iterate(_mark_cl, obj, klass);
  }

public:
  TinyMarkDrainClosure(TinyMarkContext* ctx,
                       TinyMarkOopClosure* mark_cl,
                       TinyStackChunkMarkClosure* chunk_mark_cl)
    : _ctx(ctx), _mark_cl(mark_cl), _chunk_mark_cl(chunk_mark_cl) {}

  void do_void() override {
    TinyHeap* const heap = _ctx->_heap;
    TinyMarkBitMap* const mark_bm = _ctx->_bitmap;
    TinyMarkBitMap* const scan_bm = _ctx->_scanned_bitmap;
    HeapWord* const heap_base = _ctx->_heap_base;
    uint16_t* const sp_meta = _ctx->_sp_meta;
    const uint subpages_per_reg_shift = heap->region_shift() - TinyMarkContext::SUBPAGE_SHIFT;

    do {
      while (!_ctx->fifo_is_empty()) {
        uint32_t pg = _ctx->fifo_pop();

        // Prefetch next queued sub-page's representative object or bitmap words.
        if (!_ctx->fifo_is_empty()) {
          uint32_t next_pg = _ctx->fifo_peek();
          uint16_t next_meta = sp_meta[next_pg];
          if ((next_meta & TinyMarkContext::SP_MULTI) == 0) {
            HeapWord* next_rep = heap_base +
                                 ((size_t)next_pg << TinyMarkContext::SUBPAGE_WORD_SHIFT) +
                                 (next_meta & TinyMarkContext::SP_OFFSET_MASK);
            Prefetch::read(next_rep, 0);
          } else {
            Prefetch::read(mark_bm->word_ptr_for_subpage(next_pg), 0);
            Prefetch::write(scan_bm->word_ptr_for_subpage(next_pg), 0);
          }
        }

        uint16_t meta = sp_meta[pg];
        // Clear meta BEFORE scanning so self-page marks re-enqueue pg cleanly.
        sp_meta[pg] = 0;

        TinyRegion* r = heap->region_at(pg >> subpages_per_reg_shift);
        HeapWord* pg_base = heap_base + ((size_t)pg << TinyMarkContext::SUBPAGE_WORD_SHIFT);

        if ((meta & TinyMarkContext::SP_MULTI) == 0) {
          // Green Tea representative-object fast path: scan single oop directly.
          HeapWord* rep = pg_base + (meta & TinyMarkContext::SP_OFFSET_MASK);
          assert(!scan_bm->is_marked(rep), "rep must not already be scanned");
          scan_bm->set_bit_at(rep);
          r->add_live_words(process_low_object(cast_to_oop(rep)));
        } else {
          // Dense sub-page path: snapshot gray = mark & ~scanned, commit scanned, scan ascending.
          BitMap::bm_word_t* mw = mark_bm->word_ptr_for_subpage(pg);
          BitMap::bm_word_t* sw = scan_bm->word_ptr_for_subpage(pg);
          BitMap::bm_word_t gray[TinyMarkBitMap::WORDS_PER_SUBPAGE];
          for (uint w = 0; w < TinyMarkBitMap::WORDS_PER_SUBPAGE; w++) {
            BitMap::bm_word_t g = mw[w] & ~sw[w];
            gray[w] = g;
            sw[w] |= g;
          }

          uint32_t pg_live = 0;
          for (uint w = 0; w < TinyMarkBitMap::WORDS_PER_SUBPAGE; w++) {
            BitMap::bm_word_t g = gray[w];
            if (g == 0) {
              continue;
            }
            HeapWord* word_base = pg_base + ((size_t)w << LogBitsPerWord);
            while (g != 0) {
              unsigned bit = count_trailing_zeros(g);
              g &= (g - 1);
              if (g != 0) {
                Prefetch::read(word_base + count_trailing_zeros(g), 0);
              }
              pg_live += process_low_object(cast_to_oop(word_base + bit));
            }
          }
          r->add_live_words(pg_live);
        }
      }

      while (!_ctx->_humongous_stack.is_empty()) {
        oop obj = _ctx->_humongous_stack.pop();
        process_humongous_object(obj);
      }

      if (!_ctx->_objarray_stack.is_empty()) {
        ObjArrayTask task = _ctx->_objarray_stack.pop();
        oop obj = task.obj();
        objArrayOop arr = oop_cast<objArrayOop>(obj);
        int beg = task.index();
        int len = arr->length();
        int stride = MIN2(len - beg, (int)ObjArrayMarkingStride);
        int end = beg + stride;
        if (obj->klass()->is_refArray_klass()) {
          scan_refarray_mark_range(_ctx, oop_cast<refArrayOop>(obj), beg, end);
        } else {
          arr->oop_iterate_elements_range(_mark_cl, beg, end);
        }
        if (end < len) {
          _ctx->_objarray_stack.push(ObjArrayTask(arr, end));
        }
      }
    } while (!_ctx->fifo_is_empty() || !_ctx->_humongous_stack.is_empty() || !_ctx->_objarray_stack.is_empty());
  }
};

class TinyFullRefProcProxyTask : public RefProcProxyTask {
  BoolObjectClosure& _is_alive;
  OopClosure&        _keep_alive;
  VoidClosure&       _complete_gc;

public:
  TinyFullRefProcProxyTask(BoolObjectClosure& is_alive,
                           OopClosure& keep_alive,
                           VoidClosure& complete_gc)
    : RefProcProxyTask("TinyFullRefProcProxyTask", 1),
      _is_alive(is_alive),
      _keep_alive(keep_alive),
      _complete_gc(complete_gc) {}

  void work(uint worker_id) override {
    assert(worker_id < _max_workers, "sanity");
    BarrierEnqueueDiscoveredFieldClosure enqueue;
    _rp_task->rp_work(worker_id, &_is_alive, &_keep_alive, &enqueue, &_complete_gc);
  }
};

template <typename T>
struct AdjustSlotEntry {
  T*        slot;
  HeapWord* target;
};

template <typename T>
static inline void flush_adjust_batch(const AdjustSlotEntry<T>* batch, int n) {
  for (int k = 0; k < n; k++) {
    Prefetch::read(batch[k].target, 0);
  }
  for (int k = 0; k < n; k++) {
    oop target = cast_to_oop(batch[k].target);
    if (FullGCForwarding::is_forwarded(target)) {
      oop new_obj = FullGCForwarding::forwardee(target);
      RawAccess<IS_NOT_NULL>::oop_store(batch[k].slot, new_obj);
    }
  }
}

#ifdef TINY_HAS_AVX2_TARGET
template <bool CheckCSetOnly>
NOINLINE __attribute__((target("avx2")))
static void avx2_adjust_refarray_narrow(narrowOop* slots, int len, const TinyHeap* heap) {
  const uintptr_t coop_base = reinterpret_cast<uintptr_t>(CompressedOops::base());
  const int coop_shift = CompressedOops::shift();
  const uint8_t* const fast_attr_biased = heap->fast_attr_biased();
  const uint region_shift = heap->region_shift();
  const __m256i zero = _mm256_setzero_si256();
  AdjustSlotEntry<narrowOop> batch[TINY_REFARRAY_BATCH_CAP];
  int batch_n = 0;
  int i = 0;

  for (; i + 8 <= len; i += 8) {
    __m256i v  = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(slots + i));
    __m256i eq = _mm256_cmpeq_epi32(v, zero);
    uint32_t mask = static_cast<uint32_t>(~_mm256_movemask_ps(_mm256_castsi256_ps(eq))) & 0xFFu;
    while (mask != 0) {
      unsigned lane = count_trailing_zeros(mask);
      mask &= (mask - 1);
      int idx = i + (int)lane;
      uint32_t raw = CompressedOops::narrow_oop_value(slots[idx]);
      assert(raw != 0, "null lane in non-null mask");
      HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
      assert(heap->is_in_reserved(addr), "oop outside heap: " PTR_FORMAT, p2i(addr));
      if (CheckCSetOnly && fast_attr_biased[reinterpret_cast<uintptr_t>(addr) >> region_shift] != TinyHeap::AttrInCSet) {
        continue;
      }
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = { slots + idx, addr };
    }
    if (batch_n >= TINY_REFARRAY_BATCH_FLUSH) {
      flush_adjust_batch(batch, batch_n);
      batch_n = 0;
    }
  }
  for (; i < len; i++) {
    uint32_t raw = CompressedOops::narrow_oop_value(slots[i]);
    if (raw != 0) {
      HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
      assert(heap->is_in_reserved(addr), "oop outside heap: " PTR_FORMAT, p2i(addr));
      if (CheckCSetOnly && fast_attr_biased[reinterpret_cast<uintptr_t>(addr) >> region_shift] != TinyHeap::AttrInCSet) {
        continue;
      }
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = { slots + i, addr };
    }
  }
  if (batch_n > 0) {
    flush_adjust_batch(batch, batch_n);
  }
}

template <bool CheckCSetOnly>
NOINLINE __attribute__((target("avx2")))
static void avx2_adjust_refarray_wide(oop* slots, int len, const TinyHeap* heap) {
  static_assert(sizeof(oop) == sizeof(uint64_t), "LP64 wide oop size");
  const uint8_t* const fast_attr_biased = heap->fast_attr_biased();
  const uint region_shift = heap->region_shift();
  const __m256i zero = _mm256_setzero_si256();
  AdjustSlotEntry<oop> batch[TINY_REFARRAY_BATCH_CAP];
  int batch_n = 0;
  int i = 0;

  for (; i + 4 <= len; i += 4) {
    __m256i v  = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(slots + i));
    __m256i eq = _mm256_cmpeq_epi64(v, zero);
    uint32_t mask = static_cast<uint32_t>(~_mm256_movemask_pd(_mm256_castsi256_pd(eq))) & 0xFu;
    while (mask != 0) {
      unsigned lane = count_trailing_zeros(mask);
      mask &= (mask - 1);
      int idx = i + (int)lane;
      oop o = RawAccess<>::oop_load(slots + idx);
      assert(!CompressedOops::is_null(o), "null lane in non-null mask");
      HeapWord* addr = cast_from_oop<HeapWord*>(o);
      if (CheckCSetOnly && fast_attr_biased[reinterpret_cast<uintptr_t>(addr) >> region_shift] != TinyHeap::AttrInCSet) {
        continue;
      }
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = { slots + idx, addr };
    }
    if (batch_n >= TINY_REFARRAY_BATCH_FLUSH) {
      flush_adjust_batch(batch, batch_n);
      batch_n = 0;
    }
  }
  for (; i < len; i++) {
    oop o = RawAccess<>::oop_load(slots + i);
    if (!CompressedOops::is_null(o)) {
      HeapWord* addr = cast_from_oop<HeapWord*>(o);
      if (CheckCSetOnly && fast_attr_biased[reinterpret_cast<uintptr_t>(addr) >> region_shift] != TinyHeap::AttrInCSet) {
        continue;
      }
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = { slots + i, addr };
    }
  }
  if (batch_n > 0) {
    flush_adjust_batch(batch, batch_n);
  }
}
#endif // TINY_HAS_AVX2_TARGET

template <bool CheckCSetOnly>
static inline void sse2_or_swar_adjust_refarray_narrow(narrowOop* slots, int len, const TinyHeap* heap) {
  const uintptr_t coop_base = reinterpret_cast<uintptr_t>(CompressedOops::base());
  const int coop_shift = CompressedOops::shift();
  const uint8_t* const fast_attr_biased = heap->fast_attr_biased();
  const uint region_shift = heap->region_shift();
  AdjustSlotEntry<narrowOop> batch[TINY_REFARRAY_BATCH_CAP];
  int batch_n = 0;
  int i = 0;

#if defined(__SSE2__)
  const __m128i zero = _mm_setzero_si128();
  for (; i + 8 <= len; i += 8) {
    __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(slots + i));
    __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(slots + i + 4));
    uint32_t m0 = static_cast<uint32_t>(~_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(v0, zero)))) & 0xFu;
    uint32_t m1 = static_cast<uint32_t>(~_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(v1, zero)))) & 0xFu;
    uint32_t mask = m0 | (m1 << 4);
    while (mask != 0) {
      unsigned lane = count_trailing_zeros(mask);
      mask &= (mask - 1);
      int idx = i + (int)lane;
      uint32_t raw = CompressedOops::narrow_oop_value(slots[idx]);
      assert(raw != 0, "null lane in non-null mask");
      HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
      assert(heap->is_in_reserved(addr), "oop outside heap: " PTR_FORMAT, p2i(addr));
      if (CheckCSetOnly && fast_attr_biased[reinterpret_cast<uintptr_t>(addr) >> region_shift] != TinyHeap::AttrInCSet) {
        continue;
      }
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = { slots + idx, addr };
    }
    if (batch_n >= TINY_REFARRAY_BATCH_FLUSH) {
      flush_adjust_batch(batch, batch_n);
      batch_n = 0;
    }
  }
  if (i + 4 <= len) {
    __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(slots + i));
    uint32_t mask = static_cast<uint32_t>(~_mm_movemask_ps(_mm_castsi128_ps(_mm_cmpeq_epi32(v0, zero)))) & 0xFu;
    while (mask != 0) {
      unsigned lane = count_trailing_zeros(mask);
      mask &= (mask - 1);
      int idx = i + (int)lane;
      uint32_t raw = CompressedOops::narrow_oop_value(slots[idx]);
      assert(raw != 0, "null lane in non-null mask");
      HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
      if (CheckCSetOnly && fast_attr_biased[reinterpret_cast<uintptr_t>(addr) >> region_shift] != TinyHeap::AttrInCSet) {
        continue;
      }
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = { slots + idx, addr };
    }
    i += 4;
  }
#else
  for (; i + 8 <= len; i += 8) {
    uint64_t w0, w1, w2, w3;
    memcpy(&w0, slots + i,     sizeof(uint64_t));
    memcpy(&w1, slots + i + 2, sizeof(uint64_t));
    memcpy(&w2, slots + i + 4, sizeof(uint64_t));
    memcpy(&w3, slots + i + 6, sizeof(uint64_t));
    if ((w0 | w1 | w2 | w3) == 0) {
      continue;
    }
    for (int k = 0; k < 8; k++) {
      uint32_t raw = CompressedOops::narrow_oop_value(slots[i + k]);
      if (raw != 0) {
        HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
        if (CheckCSetOnly && fast_attr_biased[reinterpret_cast<uintptr_t>(addr) >> region_shift] != TinyHeap::AttrInCSet) {
          continue;
        }
        assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
        batch[batch_n++] = { slots + i + k, addr };
      }
    }
    if (batch_n >= TINY_REFARRAY_BATCH_FLUSH) {
      flush_adjust_batch(batch, batch_n);
      batch_n = 0;
    }
  }
#endif
  for (; i < len; i++) {
    uint32_t raw = CompressedOops::narrow_oop_value(slots[i]);
    if (raw != 0) {
      HeapWord* addr = reinterpret_cast<HeapWord*>(coop_base + (static_cast<uintptr_t>(raw) << coop_shift));
      assert(heap->is_in_reserved(addr), "oop outside heap: " PTR_FORMAT, p2i(addr));
      if (CheckCSetOnly && fast_attr_biased[reinterpret_cast<uintptr_t>(addr) >> region_shift] != TinyHeap::AttrInCSet) {
        continue;
      }
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = { slots + i, addr };
    }
  }
  if (batch_n > 0) {
    flush_adjust_batch(batch, batch_n);
  }
}

template <bool CheckCSetOnly>
static inline void swar_adjust_refarray_wide(oop* slots, int len, const TinyHeap* heap) {
  const uint8_t* const fast_attr_biased = heap->fast_attr_biased();
  const uint region_shift = heap->region_shift();
  AdjustSlotEntry<oop> batch[TINY_REFARRAY_BATCH_CAP];
  int batch_n = 0;
  int i = 0;

  auto push_wide = [&](int idx) {
    oop o = RawAccess<>::oop_load(slots + idx);
    HeapWord* addr = cast_from_oop<HeapWord*>(o);
    if (CheckCSetOnly && fast_attr_biased[reinterpret_cast<uintptr_t>(addr) >> region_shift] != TinyHeap::AttrInCSet) {
      return;
    }
    assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
    batch[batch_n++] = { slots + idx, addr };
  };

  for (; i + 4 <= len; i += 4) {
    uint64_t w0, w1, w2, w3;
    memcpy(&w0, slots + i,     sizeof(uint64_t));
    memcpy(&w1, slots + i + 1, sizeof(uint64_t));
    memcpy(&w2, slots + i + 2, sizeof(uint64_t));
    memcpy(&w3, slots + i + 3, sizeof(uint64_t));
    if ((w0 | w1 | w2 | w3) == 0) {
      continue;
    }
    if (w0 != 0) push_wide(i);
    if (w1 != 0) push_wide(i + 1);
    if (w2 != 0) push_wide(i + 2);
    if (w3 != 0) push_wide(i + 3);
    if (batch_n >= TINY_REFARRAY_BATCH_FLUSH) {
      flush_adjust_batch(batch, batch_n);
      batch_n = 0;
    }
  }
  for (; i < len; i++) {
    oop o = RawAccess<>::oop_load(slots + i);
    if (!CompressedOops::is_null(o)) {
      HeapWord* addr = cast_from_oop<HeapWord*>(o);
      if (CheckCSetOnly && fast_attr_biased[reinterpret_cast<uintptr_t>(addr) >> region_shift] != TinyHeap::AttrInCSet) {
        continue;
      }
      assert(batch_n < TINY_REFARRAY_BATCH_CAP, "batch overflow");
      batch[batch_n++] = { slots + i, addr };
    }
  }
  if (batch_n > 0) {
    flush_adjust_batch(batch, batch_n);
  }
}

class TinyAdjustPointerClosure : public BasicOopIterateClosure {
  TinyHeap* _heap;
  bool      _check_cset_only;

  template <typename T>
  void do_oop_work(T* p) {
    T heap_oop = RawAccess<>::oop_load(p);
    if (CompressedOops::is_null(heap_oop)) {
      return;
    }
    oop obj = CompressedOops::decode_not_null(heap_oop);
    if (_check_cset_only) {
      if (_heap->fast_attr_for(obj) != TinyHeap::AttrInCSet) {
        return;
      }
    }
    if (FullGCForwarding::is_forwarded(obj)) {
      oop new_obj = FullGCForwarding::forwardee(obj);
      RawAccess<IS_NOT_NULL>::oop_store(p, new_obj);
    }
  }

  template <bool CheckCSetOnly>
  inline void adjust_refarray_impl(refArrayOop arr, int len) {
    if (UseCompressedOops) {
      narrowOop* slots = reinterpret_cast<narrowOop*>(arr->base());
#ifdef TINY_HAS_AVX2_TARGET
      if (len >= TINY_REFARRAY_AVX2_MIN_NARROW && VM_Version::supports_avx2()) {
        avx2_adjust_refarray_narrow<CheckCSetOnly>(slots, len, _heap);
        return;
      }
#endif
      sse2_or_swar_adjust_refarray_narrow<CheckCSetOnly>(slots, len, _heap);
    } else {
      oop* slots = reinterpret_cast<oop*>(arr->base());
#ifdef TINY_HAS_AVX2_TARGET
      if (len >= TINY_REFARRAY_AVX2_MIN_WIDE && VM_Version::supports_avx2()) {
        avx2_adjust_refarray_wide<CheckCSetOnly>(slots, len, _heap);
        return;
      }
#endif
      swar_adjust_refarray_wide<CheckCSetOnly>(slots, len, _heap);
    }
  }

public:
  TinyAdjustPointerClosure(TinyHeap* heap, bool check_cset_only)
    : _heap(heap), _check_cset_only(check_cset_only) {}

  inline void adjust_refarray(refArrayOop arr, int len) {
    if (_check_cset_only) {
      adjust_refarray_impl<true>(arr, len);
    } else {
      adjust_refarray_impl<false>(arr, len);
    }
  }

  ReferenceIterationMode reference_iteration_mode() override { return DO_FIELDS; }

  void do_oop(oop* p) override       { do_oop_work(p); }
  void do_oop(narrowOop* p) override { do_oop_work(p); }
};

static inline void adjust_object_pointers(oop obj, Klass* klass, TinyAdjustPointerClosure* adjust_cl) {
  if (klass->is_refArray_klass()) {
    refArrayOop arr = oop_cast<refArrayOop>(obj);
    int len = arr->length();
    if (len > 0) {
      adjust_cl->adjust_refarray(arr, len);
    }
    return;
  }
  OopIteratorClosureDispatch::oop_oop_iterate(adjust_cl, obj, klass);
}

void TinyHeap::mark_live_objects(bool clear_soft_refs) {
  if (_pending_bitmap_release) {
    _mark_bitmap->clear_and_release();
    _scanned_bitmap->clear_and_release();
    _pending_bitmap_release = false;
  }
  HeapWord* low_end = _reserved.start() + ((size_t)_low_frontier << (_region_shift - LogHeapWordSize));
  HeapWord* high_start = _reserved.start() + ((size_t)_high_frontier << (_region_shift - LogHeapWordSize));
  _mark_bitmap->ensure_committed(low_end, high_start);
  _scanned_bitmap->ensure_committed_low(low_end);

  // Reset live counters & cset flags on active regions only (skip freed/OS-returned gaps).
  auto reset_list = [&](const GrowableArrayCHeap<uint32_t, mtGC>& list) {
    for (int i = 0; i < list.length(); i++) {
      TinyRegion* r = &_regions[list.at(i)];
      r->set_live_words(0);
      r->set_in_cset(false);
    }
  };
  reset_list(_eden_regions);
  reset_list(_survivor_regions);
  for (int i = 0; i < _old_regions.length(); i++) {
    uint32_t idx = _old_regions.at(i);
    TinyRegion* r = &_regions[idx];
    r->set_live_words(0);
    r->set_in_cset(false);
    if (r->is_noscan()) {
      assert(!r->is_archive(), "archive region must not be noscan");
      assert(_fast_attr[idx] == AttrNotInCSet, "fast_attr leak before mark at idx %u", idx);
      _fast_attr[idx] = AttrOldNoScan;
      r->set_has_marked_noscan(false);
    }
  }
  reset_list(_humongous_regions);

  ClassUnloadingContext unloading_ctx(1 /* num_nmethod_unlink_workers */,
                                      false /* unregister_nmethods_during_purge */,
                                      false /* lock_nmethod_free_separately */);
  CodeCache::on_gc_marking_cycle_start();

  TinyMarkIsAliveClosure is_alive(_mark_bitmap);
  ReferenceProcessorIsAliveMutator is_alive_mutator(_full_ref_processor, &is_alive);
  _full_ref_processor->start_discovery(clear_soft_refs);

  TinyMarkContext ctx(this);
  TinyMarkOopClosure mark_cl(&ctx, _full_ref_processor);

  {
    NMethodMarkingScope nmethod_marking_scope;
    MarkingNMethodClosure mark_code_cl(&mark_cl);
    TinyStackChunkMarkClosure chunk_mark_cl(&ctx, _full_ref_processor, &mark_code_cl);
    TinyMarkDrainClosure drain_cl(&ctx, &mark_cl, &chunk_mark_cl);

    // 1. Strong roots: all CLDs (ClassUnloading is false), thread stacks + on-stack
    //    nmethods (and StackChunk nmethods during drain), and VM OopStorage.
    CLDToOopClosure cld_cl(&mark_cl, ClassLoaderData::_claim_none);
    ClassLoaderDataGraph::cld_do(&cld_cl);
    Threads::oops_do(&mark_cl, &mark_code_cl);
    OopStorageSet::strong_oops_do(&mark_cl);

    drain_cl.do_void();

    // 2. Reference processing (kept inside NMethodMarkingScope in case Soft/Final
    //    references transitively keep a parked StackChunk alive).
    ReferenceProcessorPhaseTimes pt(_old_timer, _full_ref_processor->max_num_queues());
    TinyFullRefProcProxyTask task(is_alive, mark_cl, drain_cl);
    _full_ref_processor->process_discovered_references(task, nullptr, pt);
  }

  // Finalize live_words for noscan Old regions in one sequential bitmap pass and clear AttrOldNoScan.
  // Must run AFTER ReferenceProcessor (so resurrected referents in noscan Old are counted)
  // and BEFORE free_completely_dead_regions().
  for (int i = 0; i < _old_regions.length(); i++) {
    uint32_t idx = _old_regions.at(i);
    TinyRegion* r = &_regions[idx];
    if (r->is_noscan()) {
      _fast_attr[idx] = AttrNotInCSet;
      if (r->has_marked_noscan()) {
        uint32_t live = 0;
        HeapWord* p = r->bottom();
        HeapWord* limit = r->top();
        while (p < limit) {
          p = _mark_bitmap->get_next_marked_addr(p, limit);
          if (p >= limit) {
            break;
          }
          size_t sz = cast_to_oop(p)->size();
          live += (uint32_t)sz;
          p += sz;
        }
        r->set_live_words(live);
        r->set_has_marked_noscan(false);
      }
    }
  }

  CodeCache::on_gc_marking_cycle_finish();

  // 3. Weak root clearing (StringTable, ResolvedMethodTable, JNIWeak, etc.).
  {
    WeakProcessor::weak_oops_do(&is_alive, &do_nothing_cl);
  }

  // 4. Unlink and free not-entrant, cold, or dead-oop nmethods from CodeCache.
  {
    CodeCache::UnlinkingScope scope(&is_alive);
    CodeCache::do_unloading(false /* unloading_occurred */);
  }
  unloading_ctx.purge_nmethods();
  ScavengableNMethods::prune_unlinked_nmethods();
  unloading_ctx.free_nmethods();
}

void TinyHeap::free_completely_dead_regions() {
  auto prune_small_list = [&](GrowableArrayCHeap<uint32_t, mtGC>& list, size_t& bytes_out) {
    int w = 0;
    for (int i = 0; i < list.length(); i++) {
      uint32_t idx = list.at(i);
      TinyRegion* r = &_regions[idx];
      if (r->live_words() == 0 && !r->is_archive()) {
        free_region(r);
      } else {
        list.at_put(w++, idx);
      }
    }
    list.trunc_to(w);
    bytes_out = (size_t)w * _region_bytes;
  };

  prune_small_list(_eden_regions, _eden_bytes);
  prune_small_list(_survivor_regions, _survivor_bytes);
  prune_small_list(_old_regions, _old_bytes);

  int hw = 0;
  size_t new_hum_bytes = 0;
  for (int i = 0; i < _humongous_regions.length(); i++) {
    uint32_t idx = _humongous_regions.at(i);
    TinyRegion* sr = &_regions[idx];
    if (sr->live_words() == 0) {
      free_humongous_span(sr);
    } else {
      _humongous_regions.at_put(hw++, idx);
      new_hum_bytes += (size_t)sr->humongous_span() * _region_bytes;
    }
  }
  _humongous_regions.trunc_to(hw);
  _humongous_bytes = new_hum_bytes;
  _current_old_alloc = nullptr;
  _current_old_noscan_alloc = nullptr;
}

static bool has_contiguous_high_span(TinyRegion* regions,
                                     uint32_t low_frontier,
                                     uint32_t high_frontier,
                                     uint32_t num_regions,
                                     uint32_t needed_span) {
  if (needed_span == 0) {
    return true;
  }
  uint32_t run = 0;
  for (int64_t i = (int64_t)num_regions - 1; i >= (int64_t)high_frontier; i--) {
    if (regions[i].is_free()) {
      run++;
      if (run >= needed_span) {
        return true;
      }
    } else {
      run = 0;
    }
  }
  uint32_t edge_free = 0;
  for (uint32_t i = high_frontier; i < num_regions && regions[i].is_free(); i++) {
    edge_free++;
  }
  uint32_t middle_free = high_frontier - low_frontier;
  return (edge_free + middle_free) >= needed_span;
}

static void adjust_all_roots(TinyAdjustPointerClosure* adjust_cl) {
  CLDToOopClosure cld_cl(adjust_cl, ClassLoaderData::_claim_none);
  ClassLoaderDataGraph::cld_do(&cld_cl);

  Threads::oops_do(adjust_cl, nullptr);

  NMethodToOopClosure nm_cl(adjust_cl, NMethodToOopClosure::FixRelocations);
  CodeCache::nmethods_do(&nm_cl);

  OopStorageSet::strong_oops_do(adjust_cl);
  WeakProcessor::oops_do(adjust_cl);
}

static void adjust_and_fill_archive_span(TinyHeap* heap,
                                         TinyRegion* regions,
                                         uint32_t archive_start_idx,
                                         uint32_t archive_region_count,
                                         HeapWord* archive_end,
                                         TinyMarkBitMap* bitmap,
                                         TinyBlockOffsetTable* bot,
                                         TinyAdjustPointerClosure* adjust_cl) {
  if (archive_region_count == 0) {
    return;
  }

  for (uint32_t i = 0; i < archive_region_count; i++) {
    regions[archive_start_idx + i].set_first_obj_offset(0);
  }

  auto record_span_offsets = [&](HeapWord* obj_start, HeapWord* obj_end) {
    uint32_t r_start = heap->region_index_for(obj_start);
    uint32_t r_last  = heap->region_index_for(obj_end - 1);
    if (r_last > r_start) {
      for (uint32_t r = r_start + 1; r < r_last; r++) {
        regions[r].set_first_obj_offset((uint32_t)heap->region_words());
      }
      TinyRegion* last_r = &regions[r_last];
      uint32_t off = (obj_end < last_r->top())
                     ? (uint32_t)pointer_delta(obj_end, last_r->bottom())
                     : (uint32_t)pointer_delta(last_r->top(), last_r->bottom());
      last_r->set_first_obj_offset(off);
    }
  };

  auto fill_gap = [&](HeapWord* gap_start, HeapWord* gap_end) {
    if (gap_start >= gap_end) {
      return;
    }
    CollectedHeap::fill_with_objects(gap_start, pointer_delta(gap_end, gap_start));
    HeapWord* f = gap_start;
    while (f < gap_end) {
      size_t fsz = cast_to_oop(f)->size();
      bot->update_for_block(f, f + fsz);
      record_span_offsets(f, f + fsz);
      f += fsz;
    }
  };

  HeapWord* start = regions[archive_start_idx].bottom();
  HeapWord* prev_end = start;
  HeapWord* p = start;

  while (p < archive_end) {
    p = bitmap->get_next_marked_addr(p, archive_end);
    if (p >= archive_end) {
      break;
    }
    fill_gap(prev_end, p);
    oop obj = cast_to_oop(p);
    Klass* klass = obj->klass();
    size_t sz = obj->size_given_klass(klass);
    if (adjust_cl != nullptr && !TinyHeap::is_noscan_klass(klass)) {
      adjust_object_pointers(obj, klass, adjust_cl);
    }
    record_span_offsets(p, p + sz);
    prev_end = p + sz;
    p = prev_end;
  }
  fill_gap(prev_end, archive_end);
}

void TinyHeap::do_emergency_compact(bool mark_already_done, bool clear_soft_refs) {
  if (!mark_already_done) {
    mark_live_objects(clear_soft_refs);
    free_completely_dead_regions();
  }

  PreservedMarksSet preserved_marks(false /* in_c_heap */);
  preserved_marks.init(1);

  // Skip leading contiguous prefix of CDS archive or >=95%-live dense Old regions
  // (unless clear_soft_refs is set for extreme OOM compaction, where we squeeze all holes).
  const size_t dense_threshold = (_region_words * 95) / 100;
  uint32_t dense_prefix_end = 0;
  if (!clear_soft_refs) {
    while (dense_prefix_end < _low_frontier) {
      TinyRegion* r = &_regions[dense_prefix_end];
      if (r->is_archive() || (r->is_old() && r->live_words() >= dense_threshold)) {
        dense_prefix_end++;
      } else {
        break;
      }
    }
  }

  // Collect all non-empty non-archive small regions after dense_prefix_end in ascending order.
  GrowableArrayCHeap<uint32_t, mtGC> small_live(32);
  for (uint32_t i = dense_prefix_end; i < _low_frontier; i++) {
    TinyRegion* r = &_regions[i];
    if (!r->is_free() && !r->is_uncommitted() && !r->is_archive() && r->live_words() > 0) {
      small_live.append(i);
    }
  }

  // Collect all live StartsHumongous regions in descending index order [_num_regions-1 .. _high_frontier].
  GrowableArrayCHeap<uint32_t, mtGC> hum_live(16);
  for (int64_t i = (int64_t)_num_regions - 1; i >= (int64_t)_high_frontier; i--) {
    TinyRegion* r = &_regions[i];
    if (r->is_starts_humongous() && r->live_words() > 0) {
      hum_live.append((uint32_t)i);
    }
  }

  auto next_non_archive = [&](uint32_t idx) -> uint32_t {
    while (idx < _low_frontier && _regions[idx].is_archive()) {
      idx++;
    }
    return idx;
  };

  // Phase 2a: Assign compacted destinations for non-archive small objects bottom-up.
  GrowableArrayCHeap<uint32_t, mtGC>  dst_reg_indices(small_live.length() + 1);
  GrowableArrayCHeap<HeapWord*, mtGC> new_small_tops(small_live.length() + 1);
  GrowableArrayCHeap<bool, mtGC>      dst_all_noscan(small_live.length() + 1);
  uint32_t dst_reg = next_non_archive(dense_prefix_end);
  HeapWord* dst_top = (dst_reg < _low_frontier) ? _regions[dst_reg].bottom() : nullptr;
  bool any_small_live = false;
  bool cur_dst_noscan = true;

  for (int i = 0; i < small_live.length(); i++) {
    TinyRegion* r = &_regions[small_live.at(i)];
    const bool src_noscan = r->is_noscan();
    HeapWord* p = r->bottom();
    HeapWord* limit = r->top();
    while (p < limit) {
      p = _mark_bitmap->get_next_marked_addr(p, limit);
      if (p >= limit) {
        break;
      }
      oop obj = cast_to_oop(p);
      Klass* klass = obj->klass();
      size_t sz = obj->size_given_klass(klass);
      bool obj_noscan = src_noscan || is_noscan_klass(klass);
      any_small_live = true;

      if (pointer_delta(_regions[dst_reg].end(), dst_top) < sz) {
        dst_reg_indices.append(dst_reg);
        new_small_tops.append(dst_top);
        dst_all_noscan.append(cur_dst_noscan);
        dst_reg = next_non_archive(dst_reg + 1);
        assert(dst_reg < _low_frontier, "compaction cannot exceed low_frontier");
        dst_top = _regions[dst_reg].bottom();
        cur_dst_noscan = true;
      }
      if (!obj_noscan) {
        cur_dst_noscan = false;
      }

      HeapWord* new_addr = dst_top;
      dst_top += sz;

      if (new_addr != p) {
        markWord m = obj->mark();
        if (obj->mark_must_be_preserved(m)) {
          preserved_marks.get()->push_always(obj, m);
        }
        FullGCForwarding::forward_to(obj, cast_to_oop(new_addr));
      }
      p += sz;
    }
  }
  if (any_small_live) {
    dst_reg_indices.append(dst_reg);
    new_small_tops.append(dst_top);
    dst_all_noscan.append(cur_dst_noscan);
  }

  // Phase 2b: Assign compacted destinations for humongous spans top-down ending at _num_regions.
  struct HumMove {
    uint32_t src_idx;
    uint32_t dst_idx;
    uint32_t span;
    size_t   obj_words;
  };
  GrowableArrayCHeap<HumMove, mtGC> hum_moves(hum_live.length());
  uint32_t dst_high_end = _num_regions;

  for (int i = 0; i < hum_live.length(); i++) {
    uint32_t src_idx = hum_live.at(i);
    TinyRegion* sr = &_regions[src_idx];
    uint32_t span = sr->humongous_span();
    assert(dst_high_end >= _high_frontier + span, "humongous compaction cannot cross high_frontier");
    uint32_t dst_idx = dst_high_end - span;
    dst_high_end = dst_idx;

    oop obj = cast_to_oop(sr->bottom());
    size_t sz = obj->size();
    hum_moves.append({ src_idx, dst_idx, span, sz });

    if (dst_idx != src_idx) {
      HeapWord* new_addr = _regions[dst_idx].bottom();
      markWord m = obj->mark();
      if (obj->mark_must_be_preserved(m)) {
        preserved_marks.get()->push_always(obj, m);
      }
      FullGCForwarding::forward_to(obj, cast_to_oop(new_addr));
    }
  }

  // Phase 3: Adjust all roots, preserved marks, archive span, dense prefix, and compacted objects.
  {
    COMPILER2_PRESENT(DerivedPointerTable::set_active(false));
    TinyAdjustPointerClosure adjust_cl(this, false /* check_cset_only */);

    adjust_all_roots(&adjust_cl);
    preserved_marks.get()->adjust_during_full_gc();

    adjust_and_fill_archive_span(this, _regions, _archive_start_idx, _archive_region_count,
                                 _archive_end, _mark_bitmap, _bot, &adjust_cl);

    // Adjust live objects and fill tiny (<5%) dead gaps in skipped dense-prefix Old regions.
    for (uint32_t i = 0; i < dense_prefix_end; i++) {
      TinyRegion* r = &_regions[i];
      if (r->is_archive()) {
        continue;
      }
      const bool noscan = r->is_noscan();
      if (noscan && r->live_words() >= r->used_words()) {
        continue;
      }
      HeapWord* prev_end = r->bottom();
      HeapWord* p = r->bottom();
      HeapWord* limit = r->top();
      while (p < limit) {
        p = _mark_bitmap->get_next_marked_addr(p, limit);
        if (p >= limit) {
          break;
        }
        if (p > prev_end) {
          CollectedHeap::fill_with_objects(prev_end, pointer_delta(p, prev_end));
          HeapWord* f = prev_end;
          while (f < p) {
            size_t fsz = cast_to_oop(f)->size();
            _bot->update_for_block(f, f + fsz);
            f += fsz;
          }
        }
        oop obj = cast_to_oop(p);
        Klass* klass = obj->klass();
        size_t sz = obj->size_given_klass(klass);
        if (!noscan && !is_noscan_klass(klass)) {
          adjust_object_pointers(obj, klass, &adjust_cl);
        }
        prev_end = p + sz;
        p = prev_end;
      }
      if (prev_end < limit) {
        r->set_top(prev_end);
        r->set_saved_top(prev_end);
      }
    }

    for (int i = 0; i < small_live.length(); i++) {
      TinyRegion* r = &_regions[small_live.at(i)];
      if (r->is_noscan()) {
        continue;
      }
      HeapWord* p = r->bottom();
      HeapWord* limit = r->top();
      while (p < limit) {
        p = _mark_bitmap->get_next_marked_addr(p, limit);
        if (p >= limit) {
          break;
        }
        oop obj = cast_to_oop(p);
        Klass* klass = obj->klass();
        size_t sz = obj->size_given_klass(klass);
        if (!is_noscan_klass(klass)) {
          adjust_object_pointers(obj, klass, &adjust_cl);
        }
        p += sz;
      }
    }

    for (int i = 0; i < hum_live.length(); i++) {
      TinyRegion* sr = &_regions[hum_live.at(i)];
      if (!sr->fresh_humongous() && !sr->is_objarray_humongous()) {
        continue;
      }
      oop obj = cast_to_oop(sr->bottom());
      Klass* klass = obj->klass();
      if (!is_noscan_klass(klass)) {
        adjust_object_pointers(obj, klass, &adjust_cl);
      }
    }

    COMPILER2_PRESENT(DerivedPointerTable::set_active(true));
  }

  // Phase 4a: Relocate non-archive small objects bottom-up (ascending source order -> safe conjoint copy).
  for (int i = 0; i < small_live.length(); i++) {
    TinyRegion* r = &_regions[small_live.at(i)];
    HeapWord* p = r->bottom();
    HeapWord* limit = r->top();
    while (p < limit) {
      p = _mark_bitmap->get_next_marked_addr(p, limit);
      if (p >= limit) {
        break;
      }
      oop obj = cast_to_oop(p);
      size_t sz = obj->size();
      if (FullGCForwarding::is_forwarded(obj)) {
        oop new_obj = FullGCForwarding::forwardee(obj);
        HeapWord* new_addr = cast_from_oop<HeapWord*>(new_obj);
        Copy::aligned_conjoint_words(p, new_addr, sz);
        new_obj->init_mark();
      }
      p += sz;
    }
  }

  // Phase 4b: Relocate humongous spans top-down (descending source order -> safe conjoint copy).
  for (int i = 0; i < hum_moves.length(); i++) {
    const HumMove& hm = hum_moves.at(i);
    if (hm.dst_idx != hm.src_idx) {
      HeapWord* src = _regions[hm.src_idx].bottom();
      HeapWord* dst = _regions[hm.dst_idx].bottom();
      Copy::aligned_conjoint_words(src, dst, hm.obj_words);
      cast_to_oop(dst)->init_mark();
    }
  }

  // Restore preserved marks on moved objects.
  preserved_marks.restore(nullptr);
  preserved_marks.reclaim();

  // Rebuild low-end region descriptors + BOT, preserving pinned CDS archive and dense prefix regions.
  _eden_regions.clear();
  _survivor_regions.clear();
  _old_regions.clear();
  _eden_bytes = 0;
  _survivor_bytes = 0;

  for (uint32_t i = 0; i < _low_frontier; i++) {
    TinyRegion* r = &_regions[i];
    if (r->is_archive() || i < dense_prefix_end) {
      r->set_in_cset(false);
      r->set_live_words(0);
      _card_table->clear_range(r->bottom(), r->end());
      _old_regions.append(i);
    } else {
      free_region(r);
    }
  }

  for (int i = 0; i < dst_reg_indices.length(); i++) {
    uint32_t idx = dst_reg_indices.at(i);
    TinyRegion* r = &_regions[idx];
    if (r->os_returned()) {
      r->set_os_returned(false);
      assert(_os_returned_regions.load_relaxed() > 0, "accounting");
      _os_returned_regions.sub_then_fetch(1u);
    }
    r->set_state(TinyRegion::Old);
    r->set_first_obj_offset(0);
    r->reset_free_idle_gcs();
    r->set_top(new_small_tops.at(i));
    r->set_saved_top(r->top());
    r->set_in_cset(false);
    r->set_live_words(0);
    r->set_noscan(dst_all_noscan.at(i));
    r->set_has_marked_noscan(false);
    _card_table->clear_range(r->bottom(), r->end());

    // Rebuild BOT entries for compacted Old region.
    HeapWord* p = r->bottom();
    HeapWord* t = r->top();
    while (p < t) {
      size_t sz = cast_to_oop(p)->size();
      _bot->update_for_block(p, p + sz);
      p += sz;
    }
    _old_regions.append(idx);
  }
  _old_bytes = (size_t)_old_regions.length() * _region_bytes;
  _current_old_alloc = nullptr;
  _current_old_noscan_alloc = nullptr;
  if (dst_reg_indices.length() > 0) {
    TinyRegion* last_r = &_regions[dst_reg_indices.at(dst_reg_indices.length() - 1)];
    if (last_r->is_noscan()) {
      _current_old_noscan_alloc = last_r;
    } else {
      _current_old_alloc = last_r;
    }
  }

  // Rebuild high-end region descriptors for compacted humongous spans.
  for (uint32_t i = _high_frontier; i < _num_regions; i++) {
    free_region(&_regions[i]);
  }
  _humongous_regions.clear();
  size_t new_hum_bytes = 0;
  for (int i = 0; i < hum_moves.length(); i++) {
    const HumMove& hm = hum_moves.at(i);
    for (uint32_t k = 0; k < hm.span; k++) {
      TinyRegion* r = &_regions[hm.dst_idx + k];
      if (r->os_returned()) {
        r->set_os_returned(false);
        assert(_os_returned_regions.load_relaxed() > 0, "accounting");
        _os_returned_regions.sub_then_fetch(1u);
      }
      r->reset_free_idle_gcs();
      r->set_humongous_start(hm.dst_idx);
      r->set_humongous_span(hm.span);
      r->set_age(TinyHumongousTenuringThreshold); // Promoted after full GC
      r->set_fresh_humongous(false);
      r->set_in_cset(false);
      r->set_live_words(0);
      if (k == 0) {
        r->set_state(TinyRegion::StartsHumongous);
        r->set_top(r->bottom() + hm.obj_words);
      } else {
        r->set_state(TinyRegion::ContinuesHumongous);
        r->set_top(r->end());
      }
    }
    oop obj = cast_to_oop(_regions[hm.dst_idx].bottom());
    bool is_objarr = !obj->is_typeArray();
    _regions[hm.dst_idx].set_objarray_humongous(is_objarr);
    if (is_objarr) {
      _card_table->clear_range(_regions[hm.dst_idx].bottom(), _regions[hm.dst_idx].top());
    }
    _humongous_regions.append(hm.dst_idx);
    new_hum_bytes += (size_t)hm.span * _region_bytes;
  }
  _humongous_bytes = new_hum_bytes;
  _young_humongous_bytes = 0;
}

bool TinyHeap::do_old_collection(bool clear_soft_refs,
                                 bool force_compact,
                                 uint32_t needed_humongous_span) {
  bool cb_escape_hatch = false;
  if (!force_compact &&
      is_cpu_circuit_breaker_active() &&
      _consecutive_low_yield_old_gcs >= 2) {
    clear_soft_refs = true;
    force_compact = true;
    cb_escape_hatch = true;
    _consecutive_low_yield_old_gcs = 0;
    log_info(gc, ergo)("TinyGC CPU circuit breaker escape hatch: "
                       "gc_cpu=%.1f%% >= %u%%, escalating to Tier 2 + clear_soft_refs",
                       _gc_cpu_ewma_pct, TinyGCCpuCircuitBreakerPercent);
  }

  IsSTWGCActiveMark gc_active_mark;
  SvcGCMarker sgcm(SvcGCMarker::FULL);
  GCIdMark gc_id_mark;

  print_before_gc();
  increment_total_collections(true);
  const bool should_verify = total_collections() >= VerifyGCStartAt;
  if (should_verify && VerifyBeforeGC) {
    prepare_for_verify();
    Universe::verify("Before GC");
  }

  {
    GCTraceTime(Info, gc) tm(force_compact ? "Pause Full (Tiny Compact)" : "Pause Old (Tiny Mixed)",
                             nullptr, gc_cause(), true);
    TraceMemoryManagerStats tmms(_old_manager, gc_cause(), "end of major GC");

    size_t used_before = used();
    size_t cap_before = capacity();
    jlong gc_start_ns = os::javaTimeNanos();

    gc_prologue();
  COMPILER2_PRESENT(DerivedPointerTable::clear());
  _old_timer->register_gc_start();
  pre_full_gc_dump(_old_timer);

  // Phase 1: STW mark into lazy bitmap + immediately reclaim 100%-dead regions.
  mark_live_objects(clear_soft_refs);
  free_completely_dead_regions();

  // If a requested humongous span still cannot fit contiguously, escalate to Tier 2.
  if (!force_compact &&
      !has_contiguous_high_span(_regions, _low_frontier, _high_frontier,
                                _num_regions, needed_humongous_span)) {
    force_compact = true;
  }

  bool ran_tier2 = false;
  uint32_t evacuated_regions = 0;

  if (force_compact) {
    do_emergency_compact(true /* mark_already_done */, clear_soft_refs);
    ran_tier2 = true;
  } else {
    // Tier 1: Budgeted Garbage-First evacuation of live Eden/Survivor + sparsest
    // non-archive Old regions that safely fit inside available copy reserve.
    uint32_t free_low_and_middle = _high_frontier - _low_frontier;
    for (uint32_t i = 0; i < _low_frontier; i++) {
      if (_regions[i].is_free()) {
        free_low_and_middle++;
      }
    }

    const size_t half_reg = _region_words / 2;
    auto worst_case_dst_for = [&](size_t live_words) -> uint32_t {
      return (uint32_t)(((live_words + half_reg - 1) / half_reg) + 3);
    };

    uint effective_mixed_pct = TinyMixedLiveThresholdPercent;
    if (is_cpu_circuit_breaker_active() && FLAG_IS_DEFAULT(TinyMixedLiveThresholdPercent)) {
      effective_mixed_pct = MAX2(effective_mixed_pct, 85u);
    }
    const size_t sparse_word_limit = (_region_words * effective_mixed_pct) / 100;

    // Promote dense Eden/Survivor regions (>= sparse_word_limit) in-place to Old
    // by filling any dead gaps and populating their BOT, avoiding redundant copying
    // and full-heap pointer adjustment when no sparse regions need evacuation.
    auto promote_young_in_place = [&](TinyRegion* r) {
      HeapWord* prev_end = r->bottom();
      HeapWord* p = r->bottom();
      HeapWord* limit = r->top();
      bool all_noscan = true;
      while (p < limit) {
        p = _mark_bitmap->get_next_marked_addr(p, limit);
        if (p >= limit) {
          break;
        }
        if (p > prev_end) {
          CollectedHeap::fill_with_objects(prev_end, pointer_delta(p, prev_end));
          HeapWord* f = prev_end;
          while (f < p) {
            size_t fsz = cast_to_oop(f)->size();
            _bot->update_for_block(f, f + fsz);
            f += fsz;
          }
        }
        oop obj = cast_to_oop(p);
        Klass* klass = obj->klass();
        if (all_noscan && !is_noscan_klass(klass)) {
          all_noscan = false;
        }
        size_t sz = obj->size_given_klass(klass);
        _bot->update_for_block(p, p + sz);
        prev_end = p + sz;
        p = prev_end;
      }
      r->set_top(prev_end);
      r->set_saved_top(prev_end);
      r->set_state(TinyRegion::Old);
      r->set_in_cset(false);
      r->set_noscan(all_noscan);
      r->set_has_marked_noscan(false);
      _old_regions.append(r->index());
      _old_bytes += _region_bytes;
    };

    const int orig_old_count = _old_regions.length();
    GrowableArrayCHeap<uint32_t, mtGC> evac_set(16);
    size_t evac_live_words = 0;

    for (int i = 0; i < _eden_regions.length(); i++) {
      uint32_t idx = _eden_regions.at(i);
      TinyRegion* r = &_regions[idx];
      if (r->live_words() >= sparse_word_limit) {
        promote_young_in_place(r);
      } else {
        r->set_in_cset(true);
        evac_set.append(idx);
        evac_live_words += r->live_words();
      }
    }
    for (int i = 0; i < _survivor_regions.length(); i++) {
      uint32_t idx = _survivor_regions.at(i);
      TinyRegion* r = &_regions[idx];
      if (r->live_words() >= sparse_word_limit) {
        promote_young_in_place(r);
      } else {
        r->set_in_cset(true);
        evac_set.append(idx);
        evac_live_words += r->live_words();
      }
    }

    // Bucket sparse non-archive Old regions into 10 live-ratio deciles (sparsest first)
    // and greedily pack as many as safely fit into free_low_and_middle.
    if (free_low_and_middle >= worst_case_dst_for(evac_live_words)) {
      constexpr int NUM_BUCKETS = 10;
      GrowableArrayCHeap<uint32_t, mtGC> buckets[NUM_BUCKETS];

      for (int i = 0; i < orig_old_count; i++) {
        uint32_t idx = _old_regions.at(i);
        TinyRegion* r = &_regions[idx];
        if (!r->is_archive() && r->live_words() < sparse_word_limit) {
          int b = (int)((r->live_words() * NUM_BUCKETS) / _region_words);
          if (b >= NUM_BUCKETS) b = NUM_BUCKETS - 1;
          buckets[b].append(idx);
        }
      }

      for (int b = 0; b < NUM_BUCKETS; b++) {
        for (int i = 0; i < buckets[b].length(); i++) {
          uint32_t idx = buckets[b].at(i);
          size_t next_live = evac_live_words + _regions[idx].live_words();
          if (worst_case_dst_for(next_live) > free_low_and_middle) {
            break;
          }
          _regions[idx].set_in_cset(true);
          evac_set.append(idx);
          evac_live_words = next_live;
        }
      }
    }

    // Learned ROI gate: if evacuating evac_set would reclaim < 4 regions (512 KB)
    // and < 5% of Old while plenty of heap headroom remains, promote any remaining
    // sparse Young regions in-place and skip copying + full-heap pointer adjustment.
    if (evac_set.length() > 0 &&
        used() < (max_capacity() * 80) / 100 &&
        free_low_and_middle >= 16) {
      uint32_t est_dst_regs = (uint32_t)((evac_live_words + _region_words - 1) / _region_words);
      uint32_t net_reclaim_regs = ((uint32_t)evac_set.length() > est_dst_regs)
                                  ? ((uint32_t)evac_set.length() - est_dst_regs) : 0;
      if (net_reclaim_regs < 4 && (net_reclaim_regs * 20) < (uint32_t)_old_regions.length()) {
        for (int i = 0; i < evac_set.length(); i++) {
          TinyRegion* r = &_regions[evac_set.at(i)];
          r->set_in_cset(false);
          if (r->is_young_small()) {
            promote_young_in_place(r);
          }
        }
        evac_set.clear();
        evac_live_words = 0;
      }
    }

    if (evac_set.length() > 0) {
      if (free_low_and_middle < worst_case_dst_for(evac_live_words)) {
        for (int i = 0; i < evac_set.length(); i++) {
          _regions[evac_set.at(i)].set_in_cset(false);
        }
        do_emergency_compact(true /* mark_already_done */, clear_soft_refs);
        ran_tier2 = true;
      } else {
        evacuated_regions = (uint32_t)evac_set.length();
        // Record count of pre-existing Old regions so we know which ones are new destinations.
        int pre_old_count = _old_regions.length();
        for (int i = 0; i < pre_old_count; i++) {
          TinyRegion* r = &_regions[_old_regions.at(i)];
          r->set_saved_top(r->top());
        }
        _current_old_alloc = nullptr;
        _current_old_noscan_alloc = nullptr;

        // Evacuate all live objects out of evac_set into fresh destination Old regions.
        for (int i = 0; i < evac_set.length(); i++) {
          TinyRegion* r = &_regions[evac_set.at(i)];
          HeapWord* p = r->bottom();
          HeapWord* limit = r->top();
          while (p < limit) {
            p = _mark_bitmap->get_next_marked_addr(p, limit);
            if (p >= limit) {
              break;
            }
            oop obj = cast_to_oop(p);
            Klass* klass = obj->klass();
            size_t sz = obj->size_given_klass(klass);
            HeapWord* dst = is_noscan_klass(klass)
                            ? allocate_in_old_noscan(sz)
                            : allocate_in_old(sz);
            guarantee(dst != nullptr, "destination reserve check guarantees space");
            Copy::aligned_disjoint_words(p, dst, sz);
            oop new_obj = cast_to_oop(dst);
            ContinuationGCSupport::transform_stack_chunk(new_obj, klass);
            FullGCForwarding::forward_to(obj, new_obj);
            p += sz;
          }
        }

        // Tag evac_set in L1 _fast_attr table for single-byte cset checks during pointer adjustment.
        for (int i = 0; i < evac_set.length(); i++) {
          _fast_attr[evac_set.at(i)] = AttrInCSet;
        }

        // Single-pass pointer adjustment across roots, archive span, kept Old/Humongous, and destination Old.
        {
          COMPILER2_PRESENT(DerivedPointerTable::set_active(false));
          TinyAdjustPointerClosure adjust_cl(this, true /* check_cset_only */);

          adjust_all_roots(&adjust_cl);

          adjust_and_fill_archive_span(this, _regions, _archive_start_idx, _archive_region_count,
                                       _archive_end, _mark_bitmap, _bot, &adjust_cl);

          // Kept pre-existing non-archive Old regions: adjust live objects and fill dead gaps
          // with zero-oop filler objects (updating BOT) so future card scans never visit dead oops.
          for (int i = 0; i < pre_old_count; i++) {
            TinyRegion* r = &_regions[_old_regions.at(i)];
            if (r->in_cset() || r->is_archive()) {
              continue;
            }
            const bool noscan = r->is_noscan();
            if (noscan && r->live_words() >= r->used_words()) {
              continue;
            }
            HeapWord* prev_end = r->bottom();
            HeapWord* p = r->bottom();
            HeapWord* limit = r->saved_top();
            while (p < limit) {
              p = _mark_bitmap->get_next_marked_addr(p, limit);
              if (p >= limit) {
                break;
              }
              if (p > prev_end) {
                CollectedHeap::fill_with_objects(prev_end, pointer_delta(p, prev_end));
                HeapWord* f = prev_end;
                while (f < p) {
                  size_t fsz = cast_to_oop(f)->size();
                  _bot->update_for_block(f, f + fsz);
                  f += fsz;
                }
              }
              oop obj = cast_to_oop(p);
              Klass* klass = obj->klass();
              size_t sz = obj->size_given_klass(klass);
              if (!noscan && !is_noscan_klass(klass)) {
                adjust_object_pointers(obj, klass, &adjust_cl);
              }
              prev_end = p + sz;
              p = prev_end;
            }
            if (prev_end < limit) {
              r->set_top(prev_end);
              r->set_saved_top(prev_end);
            }
          }

          // Newly evacuated destination Old regions (100% live from bottom to top).
          for (int i = pre_old_count; i < _old_regions.length(); i++) {
            TinyRegion* r = &_regions[_old_regions.at(i)];
            if (r->is_noscan()) {
              continue;
            }
            HeapWord* p = r->bottom();
            HeapWord* limit = r->top();
            while (p < limit) {
              oop obj = cast_to_oop(p);
              Klass* klass = obj->klass();
              size_t sz = obj->size_given_klass(klass);
              if (!is_noscan_klass(klass)) {
                adjust_object_pointers(obj, klass, &adjust_cl);
              }
              p += sz;
            }
          }

          // Kept objArray Humongous objects (skip already-classified primitive arrays).
          for (int i = 0; i < _humongous_regions.length(); i++) {
            TinyRegion* sr = &_regions[_humongous_regions.at(i)];
            if (!sr->fresh_humongous() && !sr->is_objarray_humongous()) {
              continue;
            }
            oop obj = cast_to_oop(sr->bottom());
            Klass* klass = obj->klass();
            if (!is_noscan_klass(klass)) {
              adjust_object_pointers(obj, klass, &adjust_cl);
            }
          }

          COMPILER2_PRESENT(DerivedPointerTable::set_active(true));
        }

        // Clear _fast_attr and free all evacuated regions.
        for (int i = 0; i < evac_set.length(); i++) {
          uint32_t idx = evac_set.at(i);
          _fast_attr[idx] = AttrNotInCSet;
          free_region(&_regions[idx]);
        }
        _eden_regions.clear();
        _survivor_regions.clear();
        _eden_bytes = 0;
        _survivor_bytes = 0;

        int ow = 0;
        for (int i = 0; i < _old_regions.length(); i++) {
          uint32_t idx = _old_regions.at(i);
          if (_regions[idx].is_old()) {
            _old_regions.at_put(ow++, idx);
          }
        }
        _old_regions.trunc_to(ow);
        _old_bytes = (size_t)ow * _region_bytes;
      }
    } else {
      // No regions evacuated, but dense Eden/Survivor regions may have been promoted
      // in-place and 100%-dead regions may have been freed.
      _eden_regions.clear();
      _survivor_regions.clear();
      _eden_bytes = 0;
      _survivor_bytes = 0;

      // Still fill dead gaps inside archive span and kept Old regions.
      adjust_and_fill_archive_span(this, _regions, _archive_start_idx, _archive_region_count,
                                   _archive_end, _mark_bitmap, _bot, nullptr);

      for (int i = 0; i < orig_old_count; i++) {
        TinyRegion* r = &_regions[_old_regions.at(i)];
        if (r->is_archive() || r->live_words() >= r->used_words()) {
          continue;
        }
        HeapWord* prev_end = r->bottom();
        HeapWord* p = r->bottom();
        HeapWord* limit = r->top();
        while (p < limit) {
          p = _mark_bitmap->get_next_marked_addr(p, limit);
          if (p >= limit) {
            break;
          }
          if (p > prev_end) {
            CollectedHeap::fill_with_objects(prev_end, pointer_delta(p, prev_end));
            HeapWord* f = prev_end;
            while (f < p) {
              size_t fsz = cast_to_oop(f)->size();
              _bot->update_for_block(f, f + fsz);
              f += fsz;
            }
          }
          size_t sz = cast_to_oop(p)->size();
          prev_end = p + sz;
          p = prev_end;
        }
        if (prev_end < limit) {
          r->set_top(prev_end);
          r->set_saved_top(prev_end);
        }
      }
    }

    if (!ran_tier2) {
      // Promote all surviving YoungHumongous spans to OldHumongous so no young objects
      // remain anywhere in the heap, then clean all Old and objArray Humongous cards.
      for (int i = 0; i < _humongous_regions.length(); i++) {
        TinyRegion* sr = &_regions[_humongous_regions.at(i)];
        sr->set_age(TinyHumongousTenuringThreshold);
        sr->set_fresh_humongous(false);
        oop obj = cast_to_oop(sr->bottom());
        bool is_objarr = !obj->is_typeArray();
        sr->set_objarray_humongous(is_objarr);
        if (is_objarr) {
          _card_table->clear_range(sr->bottom(), sr->top());
        }
      }
      _young_humongous_bytes = 0;

      for (int i = 0; i < _old_regions.length(); i++) {
        TinyRegion* r = &_regions[_old_regions.at(i)];
        _card_table->clear_range(r->bottom(), r->end());
      }
    }
  }

  // Defer mark bitmap madvise(MADV_DONTNEED) to post-safepoint drain (0 bytes steady-state RSS,
  // zero STW TLB shootdown).
  _pending_bitmap_release = true;

  ScavengableNMethods::prune_nmethods_not_into_young();

  // Eagerly return freed regions outside the warm cushions to OS.
  return_free_regions_to_os(true /* eager_all */);
  update_gc_cpu_pacing(gc_start_ns, os::javaTimeNanos());
  {
    size_t used_after = used();
    size_t reclaimed_bytes = (used_before > used_after) ? (used_before - used_after) : 0;
    size_t low_yield_threshold = MAX2(_region_bytes * 2, (max_capacity() * 3) / 100);
    if (cb_escape_hatch || clear_soft_refs || gc_cause() == GCCause::_z_proactive) {
      _consecutive_low_yield_old_gcs = 0;
    } else if (is_cpu_circuit_breaker_active() && reclaimed_bytes < low_yield_threshold) {
      _consecutive_low_yield_old_gcs++;
    } else {
      _consecutive_low_yield_old_gcs = 0;
    }
  }
  update_old_pacing();
  recompute_pacing();

  // If a phase ended and live data dropped sharply, re-enable Survivor aging.
  if (_tenuring_threshold == 0 && used() * 2 < used_before) {
    _tenuring_threshold = MIN2((uint)2, (uint)TinyMaxTenuringThreshold);
  }

  update_capacity_and_used_at_gc();
  record_whole_heap_examined_timestamp();
  MetaspaceGC::compute_new_size();

  _promotion_failed = false;
  post_full_gc_dump(_old_timer);
  _old_timer->register_gc_end();
  if (BarrierSet::barrier_set()->barrier_set_nmethod() != nullptr) {
    CodeCache::arm_all_nmethods();
  }
  COMPILER2_PRESENT(DerivedPointerTable::update_pointers());

  log_info(gc, heap)("Tiny %s: %zuK->%zuK(%zuK->%zuK) old=%zuK hum=%zuK evac=%u os_ret=%zu",
                     ran_tier2 ? "Compact" : "Mixed",
                     used_before / K, used() / K, cap_before / K, capacity() / K,
                     _old_bytes / K, _humongous_bytes / K, evacuated_regions,
                     _os_returned_regions.load_relaxed());

    gc_epilogue();
  }

  print_after_gc();
  if (should_verify && VerifyAfterGC) {
    Universe::verify("After GC");
  }
  return true;
}
