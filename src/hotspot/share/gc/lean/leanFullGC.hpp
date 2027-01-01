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

#ifndef SHARE_GC_LEAN_LEANFULLGC_HPP
#define SHARE_GC_LEAN_LEANFULLGC_HPP

#include "gc/shared/collectedHeap.hpp"
#include "gc/shared/partialArraySplitter.hpp"
#include "gc/shared/preservedMarks.hpp"
#include "gc/shared/referenceProcessor.hpp"
#include "gc/shared/taskqueue.hpp"
#include "memory/iterator.hpp"
#include "oops/markWord.hpp"
#include "oops/oop.hpp"
#include "utilities/stack.hpp"

class STWGCTimer;
class SerialOldTracer;
class WorkerThreads;
class LeanPageQueue;
class LeanPageQueueSet;
class LeanGreenTeaMarkState;

class LeanMarkAndPushClosure : public ClaimMetadataVisitingOopIterateClosure {
  static constexpr uint PrefetchRingSize = 8;
  static constexpr uint PrefetchRingMask = PrefetchRingSize - 1;

  oopDesc* _pf_ring[PrefetchRingSize];
  uint     _pf_idx;
  uint     _pf_count;

public:
  LeanMarkAndPushClosure(int claim)
    : ClaimMetadataVisitingOopIterateClosure(claim),
      _pf_ring{},
      _pf_idx(0),
      _pf_count(0) {}

  inline void enqueue_prefetch(oop obj);
  bool drain_prefetch_ring();
  bool has_pending_prefetch() const { return _pf_count > 0; }

  template <typename T> void do_oop_work(T* p);
  void do_oop(oop* p) override;
  void do_oop(narrowOop* p) override;

  void set_ref_discoverer(ReferenceDiscoverer* rd) {
    set_ref_discoverer_internal(rd);
  }
};

class LeanAdjustPointerClosure : public BasicOopIterateClosure {
public:
  template <typename T> void do_oop_work(T* p);
  void do_oop(oop* p) override;
  void do_oop(narrowOop* p) override;
  ReferenceIterationMode reference_iteration_mode() override { return DO_FIELDS; }
};

typedef OverflowTaskQueue<ScannerTask, mtGC, 16384>          LeanMarkTaskQueue;
typedef GenericTaskQueueSet<LeanMarkTaskQueue, mtGC>         LeanMarkTaskQueueSet;

class LeanFullGC : AllStatic {
  class FollowRootClosure : public BasicOopIterateClosure {
  public:
    void do_oop(oop* p) override;
    void do_oop(narrowOop* p) override;
  };

  class FollowStackClosure : public VoidClosure {
  public:
    void do_void() override;
  };

  class IsAliveClosure : public BoolObjectClosure {
  public:
    bool do_object_b(oop p) override;
  };

  class KeepAliveClosure : public OopClosure {
    template <class T> void do_oop_work(T* p);
  public:
    void do_oop(oop* p) override;
    void do_oop(narrowOop* p) override;
  };

  static Stack<oop, mtGC>          _marking_stack;
  static Stack<ObjArrayTask, mtGC> _objarray_stack;
  static PreservedMarksSet         _preserved_marks_set;
  static size_t                    _live_words;

  static AlwaysTrueClosure         _always_true_closure;
  static ReferenceProcessor*       _ref_processor;
  static STWGCTimer*               _gc_timer;
  static SerialOldTracer*          _gc_tracer;

  // Parallel Full GC state (allocated only when LeanParallelFullGC is enabled)
  static WorkerThreads*            _workers;
  static uint                      _max_workers;
  static LeanMarkTaskQueueSet*     _task_queues;
  static LeanMarkTaskQueue**       _worker_queues;
  static PartialArraySplitter*     _worker_splitters;
  static size_t*                   _worker_live_words;

  // Transient Green Tea 8 KiB page-FIFO marking state (disclaimed after Phase 1)
  static LeanGreenTeaMarkState*    _green_tea;
  static LeanPageQueueSet*         _page_queues;
  static bool                      _serial_green_tea_active;

  static KeepAliveClosure          keep_alive;

  static void phase1_mark_serial(bool clear_all_softrefs);
  static void phase1_mark_parallel(bool clear_all_softrefs);
  static void phase1_class_unloading();

  static void mark_object(oop obj, Klass* k);
  template <class T> static inline void follow_root(T* p);
  static inline void push_objarray(objArrayOop obj, size_t index);
  static void follow_object(oop obj);
  static void follow_array(objArrayOop array);
  static void follow_array_chunk(objArrayOop array, int index);

public:
  static void initialize(WorkerThreads* workers);

  static IsAliveClosure           is_alive;
  static FollowRootClosure        follow_root_closure;
  static LeanMarkAndPushClosure   mark_and_push_closure;
  static FollowStackClosure       follow_stack_closure;
  static CLDToOopClosure          follow_cld_closure;
  static LeanAdjustPointerClosure adjust_pointer_closure;
  static CLDToOopClosure          adjust_cld_closure;

  static void invoke_at_safepoint(bool clear_all_softrefs, bool force_full_compact);

  static ReferenceProcessor* ref_processor() { return _ref_processor; }
  static STWGCTimer*         gc_timer()      { return _gc_timer; }
  static SerialOldTracer*    gc_tracer()     { return _gc_tracer; }

  // Parallel marking helpers
  static void add_worker_live_words(uint worker_id, size_t words) {
    _worker_live_words[worker_id] += words;
  }
  static PreservedMarksSet* preserved_marks_set() { return &_preserved_marks_set; }
  static LeanMarkTaskQueueSet* task_queues()      { return _task_queues; }
  static LeanMarkTaskQueue* worker_queue(uint id) { return _worker_queues[id]; }
  static PartialArraySplitter* worker_splitter(uint id) { return &_worker_splitters[id]; }
  static LeanGreenTeaMarkState* green_tea()             { return _green_tea; }
  static LeanPageQueueSet*      page_queues()           { return _page_queues; }
  static LeanPageQueue*         worker_page_queue(uint id);

  static void follow_stack();
  static bool drain_mark_prefetch_ring();
  static inline void mark_and_push_obj(oop obj);
  template <class T> static void mark_and_push_direct(T* p);
  template <class T> static void mark_and_push(T* p);
  template <class T> static void adjust_pointer(T* p);
};

#endif // SHARE_GC_LEAN_LEANFULLGC_HPP
