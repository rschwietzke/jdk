/*
 * Copyright (c) 2023, 2026, Oracle and/or its affiliates. All rights reserved.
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

#include "cds/aotCacheAccess.hpp"
#include "cds/archiveBuilder.hpp"
#include "cds/cds_globals.hpp"
#include "cds/cdsConfig.hpp"
#include "code/aotCodeCache.hpp"
#include "compiler/aotCompileBroker.hpp"
#include "compiler/compilationPolicy.hpp"
#include "compiler/compileBroker.hpp"
#include "compiler/compiler_globals.hpp"
#include "compiler/compilerDefinitions.hpp"
#include "interpreter/bytecodeStream.hpp"
#include "logging/log.hpp"
#include "logging/logStream.hpp"
#include "memory/allocation.hpp"
#include "oops/instanceKlass.hpp"
#include "oops/method.inline.hpp"
#include "oops/trainingData.hpp"
#include "runtime/atomicAccess.hpp"
#include "runtime/handles.inline.hpp"
#include "utilities/quickSort.hpp"

#include <cstdlib>

class AOTCompileIterator : StackObj {
private:
  CompLevel _comp_level;
  bool      _for_preload;
  Thread*   _thread;
  GrowableArray<Method*> _methods;

public:
  AOTCompileIterator(CompLevel comp_level, bool for_preload, JavaThread* thread)
  : _comp_level(comp_level), _for_preload(for_preload), _thread(thread) {
    assert(TrainingData::have_data(), "sanity");
  }

  bool include(MethodTrainingData* mtd) {
    Method* m = mtd->holder();
    if (m->is_native() || m->is_abstract() || !m->method_holder()->is_linked()) {
      return false;
    }
    CompilerDirectiveMatcher matcher(methodHandle(_thread, m), _comp_level);
    if (matcher.directive_set()->DontAOTCompileOption) {
      return false;
    }
    int high_top_level = mtd->highest_top_level();
    switch (_comp_level) {
      case CompLevel_simple:
      case CompLevel_full_optimization:
        // For final C1/C2 compilations, we only compile when there was relevant compilation during training.
        return _comp_level == high_top_level;
      case CompLevel_limited_profile:
        // For profiled C1 compilations, generate limited profile when there was limited/full
        // profiled compilation in training.
        return CompLevel_limited_profile <= high_top_level && high_top_level <= CompLevel_full_profile;
      default:
        // This includes CompLevel_full_profile which should be filtered out.
        assert(false, "Unexpected AOT compilation level: %d", _comp_level);
    }
    // Do not include methods by default.
    return false;
  }

  void apply(TrainingData* td) {
    if (td->is_MethodTrainingData()) {
      MethodTrainingData* mtd = td->as_MethodTrainingData();
      if (mtd->has_holder() && include(mtd)) {
        _methods.push(mtd->holder());
      }
    }
  }

  static MethodTrainingData* method_training_data(Method* m) {
    if (m->method_holder()->is_loaded()) {
      return MethodTrainingData::find(methodHandle(Thread::current(), m));
    }
    return nullptr;
  }

  // We sort methods by compile ID, presuming the methods that compiled earlier
  // are more important. This only matters for preload code, which is loaded
  // asynchronously; other levels are sorted for better consistency between training
  // runs. Since we can accept methods from multiple levels, we use the compile ID
  // from the lowest level.
  static int compare_methods(Method** m1, Method** m2) {
    int c1 = compile_id(*m1);
    int c2 = compile_id(*m2);
    if (c1 < c2) return -1;
    if (c1 > c2) return +1;
    return 0;
  }

  static int compile_id(Method* m) {
    // Methods without recorded compilations are treated as "compiled last"
    int id = INT_MAX;
    MethodTrainingData* mtd = method_training_data(m);
    if (mtd != nullptr) {
      for (int level = CompLevel_simple; level <= CompilationPolicy::highest_compile_level(); level++) {
        CompileTrainingData* ctd = mtd->last_toplevel_compile(level);
        if (ctd != nullptr) {
          id = MIN2(id, ctd->compile_id());
        }
      }
    }
    return id;
  }

  void schedule_compilations(TRAPS) {
    for (int i = 0; i < _methods.length(); i++) {
      Method* m = _methods.at(i);
      methodHandle mh(THREAD, m);
      assert(mh()->method_holder()->is_linked(), "required");
      if (!AOTCacheAccess::can_generate_aot_code(m)) {
        continue; // Method is not archived
      }
      assert(!HAS_PENDING_EXCEPTION, "");
      CompileBroker::compile_method(mh, InvocationEntryBci, _comp_level,
                                    0, nullptr /* AOTCodeEntry* */,
                                    _for_preload ? CompileTask::Reason_AOTCompileForPreload : CompileTask::Reason_AOTCompile,
                                    THREAD);
      if (HAS_PENDING_EXCEPTION) {
        CLEAR_PENDING_EXCEPTION;
      }
    }
  }

  void print_compilation_status(uint success_count) {
    LogStreamHandle(Info, aot, compilation) logi;
    if (!logi.is_enabled()) {
      return;
    }
    const int log_comp_level = _comp_level + (_for_preload ? 1 : 0);

    logi.print_cr("AOT Compilation for level A%d finished (%u successful out of %d total)",
                  log_comp_level, success_count, _methods.length());
  }

  void compile(TRAPS) {
    _methods.sort(&compare_methods);

    intx tier2_invoke_notify_freq_log = Tier2InvokeNotifyFreqLog;
    intx tier2_backedge_notify_freq_log = Tier2BackedgeNotifyFreqLog;
    double compile_threshold_scaling = CompileThresholdScaling;
    bool restore_freq_logs_flags = false;
    if (_comp_level == CompLevel_limited_profile && _methods.length() > 0 &&
        CompileThresholdScaling != CDSConfig::aot_compile_threshold_scaling()) {
      // CDSConfig reset CompileThresholdScaling to default 1.0 and preserved original value.
      // Restore scaling for A2 compilation based on preserved CompileThresholdScaling.
      CompileThresholdScaling = CDSConfig::aot_compile_threshold_scaling();
      Tier2InvokeNotifyFreqLog = CompilerConfig::jvmflag_scaled_freq_log(Tier2InvokeNotifyFreqLog);
      Tier2BackedgeNotifyFreqLog = CompilerConfig::jvmflag_scaled_freq_log(Tier2BackedgeNotifyFreqLog);
      restore_freq_logs_flags = true;
    }
    uint aot_nmethod_cnt = AOTCodeCache::store_nmethod_cnt();
    schedule_compilations(THREAD);
    CompileBroker::wait_for_no_active_tasks();
    uint success_count = AOTCodeCache::store_nmethod_cnt() - aot_nmethod_cnt;
    print_compilation_status(success_count);
    if (restore_freq_logs_flags) {
      Tier2InvokeNotifyFreqLog = tier2_invoke_notify_freq_log;
      Tier2BackedgeNotifyFreqLog = tier2_backedge_notify_freq_log;
      CompileThresholdScaling = compile_threshold_scaling;
    }
  }
};

static Method** _deep_aot_methods = nullptr;
static int      _deep_aot_method_count = 0;

static volatile int _deep_a4_total = 0;
static volatile int _deep_a4_locked = 0;
static volatile int _deep_a4_locked_extra_inline = 0;
static volatile int _deep_a4_locked_poly = 0;
static volatile int _deep_a4_locked_large_arr = 0;
static volatile int _deep_a4_locked_pea = 0;
static volatile int _deep_a4_elim_allocs_total = 0;

void AOTCompileBroker::record_deep_aot_decision(bool locked, bool extra_inline, bool poly, bool large_arr, bool pea, int elim_allocs) {
  AtomicAccess::inc(&_deep_a4_total);
  if (locked) {
    AtomicAccess::inc(&_deep_a4_locked);
    if (extra_inline) {
      AtomicAccess::inc(&_deep_a4_locked_extra_inline);
    }
    if (poly) {
      AtomicAccess::inc(&_deep_a4_locked_poly);
    }
    if (large_arr) {
      AtomicAccess::inc(&_deep_a4_locked_large_arr);
    }
    if (pea) {
      AtomicAccess::inc(&_deep_a4_locked_pea);
    }
    if (elim_allocs > 0) {
      AtomicAccess::add(&_deep_a4_elim_allocs_total, elim_allocs);
    }
  }
}

struct DeepAOTCandidate {
  Method*  method;
  uint64_t heat;
};

static int compare_deep_candidates_desc(DeepAOTCandidate* a, DeepAOTCandidate* b) {
  if (a->heat > b->heat) return -1;
  if (a->heat < b->heat) return +1;
  return 0;
}

static int compare_method_ptrs(const void* a, const void* b) {
  uintptr_t pa = p2u(*(Method* const*)a);
  uintptr_t pb = p2u(*(Method* const*)b);
  if (pa < pb) return -1;
  if (pa > pb) return +1;
  return 0;
}

bool AOTCompileBroker::is_deep_aot_method(Method* m) {
  Method** table = _deep_aot_methods;
  int count = _deep_aot_method_count;
  if (table == nullptr || count <= 0 || m == nullptr) {
    return false;
  }
  uintptr_t key = p2u(m);
  int lo = 0;
  int hi = count - 1;
  while (lo <= hi) {
    int mid = lo + (hi - lo) / 2;
    uintptr_t val = p2u(table[mid]);
    if (key < val) {
      hi = mid - 1;
    } else if (key > val) {
      lo = mid + 1;
    } else {
      return true;
    }
  }
  return false;
}

void AOTCompileBroker::find_archived_implementors(Klass* holder, GrowableArray<InstanceKlass*>& out, int max_count) {
  out.clear();
  if (holder == nullptr || max_count <= 0 || !ArchiveBuilder::is_active()) {
    return;
  }
  GrowableArray<Klass*>* klasses = ArchiveBuilder::current()->klasses();
  if (klasses == nullptr) {
    return;
  }
  for (int i = 0; i < klasses->length(); i++) {
    Klass* k = klasses->at(i);
    if (!k->is_instance_klass()) {
      continue;
    }
    InstanceKlass* ik = InstanceKlass::cast(k);
    if (ik->is_interface() || ik->is_abstract() || !ik->is_linked()) {
      continue;
    }
    if (!ik->is_subtype_of(holder)) {
      continue;
    }
    if (out.length() >= max_count) {
      out.clear();
      return;
    }
    out.append(ik);
  }
}

static void init_deep_aot_methods(Thread* thread) {
  if (!AOTDeepOptimize || !TrainingData::have_data()) {
    return;
  }
  GrowableArray<DeepAOTCandidate> candidates;
  int alloc_methods = 0;
  int poly_methods = 0;
  TrainingData::iterate([&](TrainingData* td) {
    if (!td->is_MethodTrainingData()) {
      return;
    }
    MethodTrainingData* mtd = td->as_MethodTrainingData();
    if (!mtd->has_holder()) {
      return;
    }
    Method* m = mtd->holder();
    if (m->is_native() || m->is_abstract() || !m->method_holder()->is_linked()) {
      return;
    }
    if (mtd->highest_top_level() != CompLevel_full_optimization) {
      return;
    }
    bool has_alloc = false;
    bool has_poly = false;
    if (m->code_size() > 0) {
      methodHandle mh(thread, m);
      BytecodeStream bcs(mh);
      Bytecodes::Code bc;
      while ((bc = bcs.next()) >= 0) {
        if (bc == Bytecodes::_new || bc == Bytecodes::_newarray ||
            bc == Bytecodes::_anewarray || bc == Bytecodes::_multianewarray) {
          has_alloc = true;
        } else if (bc == Bytecodes::_invokeinterface || bc == Bytecodes::_invokevirtual) {
          has_poly = true;
        }
        if (has_alloc && has_poly) {
          break;
        }
      }
    }
    if (has_alloc) alloc_methods++;
    if (has_poly) poly_methods++;
    uint64_t heat = (uint64_t)mtd->invocation_count() + (uint64_t)mtd->backedge_count() + 1;
    uint64_t mult = (has_alloc ? 4 : 1) * (has_poly ? 2 : 1);
    heat = (heat > UINT64_MAX / mult) ? UINT64_MAX : (heat * mult);
    DeepAOTCandidate c = { m, heat };
    candidates.append(c);
  });
  if (candidates.length() == 0) {
    return;
  }
  candidates.sort(&compare_deep_candidates_desc);
  int count = (int)(((uint64_t)candidates.length() * (uint64_t)AOTDeepC2HotPercent + 99) / 100);
  count = MAX2(1, MIN2(count, candidates.length()));
  Method** table = NEW_C_HEAP_ARRAY(Method*, count, mtCompiler);
  for (int i = 0; i < count; i++) {
    table[i] = candidates.at(i).method;
  }
  std::qsort(table, (size_t)count, sizeof(Method*), compare_method_ptrs);
  _deep_aot_method_count = count;
  _deep_aot_methods = table;
  log_info(aot, compilation)("AOTDeepOptimize selected %d of %d trained C2 methods (top %u%%, alloc=%d, poly=%d)",
                             count, candidates.length(), AOTDeepC2HotPercent, alloc_methods, poly_methods);
}

static void clear_deep_aot_methods() {
  Method** table = _deep_aot_methods;
  _deep_aot_methods = nullptr;
  _deep_aot_method_count = 0;
  if (table != nullptr) {
    FREE_C_HEAP_ARRAY(table);
  }
}

static void compile_unseen_tier2(TRAPS) {
  if (!AOTCompileUnseenTier2 || AOTUnseenMaxMethods == 0 ||
      CompileBroker::compiler(CompLevel_limited_profile) == nullptr ||
      AOTCodeCache::skip_aot_code(CompLevel_limited_profile) ||
      !ArchiveBuilder::is_active()) {
    return;
  }
  GrowableArray<Klass*>* klasses = ArchiveBuilder::current()->klasses();
  if (klasses == nullptr) {
    return;
  }
  GrowableArray<Method*> unseen;
  int max_methods = (int)AOTUnseenMaxMethods;
  for (int i = 0; i < klasses->length() && unseen.length() < max_methods; i++) {
    Klass* k = klasses->at(i);
    if (!k->is_instance_klass()) {
      continue;
    }
    InstanceKlass* ik = InstanceKlass::cast(k);
    if (!ik->is_linked() || ik->is_interface() || !AOTCacheAccess::can_generate_aot_code_for(ik)) {
      continue;
    }
    if (AOTUnseenAppClassesOnly && ik->class_loader_data()->is_boot_class_loader_data()) {
      continue;
    }
    Array<Method*>* methods = ik->methods();
    for (int j = 0; j < methods->length() && unseen.length() < max_methods; j++) {
      Method* m = methods->at(j);
      if (m->is_native() || m->is_abstract() || m->is_class_initializer() ||
          m->is_method_handle_intrinsic() || m->code_size() < 10 || m->code_size() > 8000) {
        continue;
      }
      if (!AOTCacheAccess::can_generate_aot_code(m)) {
        continue;
      }
      methodHandle mh(THREAD, m);
      if (TrainingData::have_data() && MethodTrainingData::find(mh) != nullptr) {
        continue;
      }
      CompilerDirectiveMatcher matcher(mh, CompLevel_limited_profile);
      if (matcher.directive_set()->DontAOTCompileOption) {
        continue;
      }
      unseen.append(m);
    }
  }
  if (unseen.length() == 0) {
    return;
  }
  uint aot_nmethod_cnt = AOTCodeCache::store_nmethod_cnt();
  for (int i = 0; i < unseen.length(); i++) {
    if (!AOTCodeCache::is_dumping_code()) {
      break;
    }
    methodHandle mh(THREAD, unseen.at(i));
    CompileBroker::compile_method(mh, InvocationEntryBci, CompLevel_limited_profile,
                                  0, nullptr /* AOTCodeEntry* */,
                                  CompileTask::Reason_AOTCompile,
                                  THREAD);
    if (HAS_PENDING_EXCEPTION) {
      CLEAR_PENDING_EXCEPTION;
    }
  }
  CompileBroker::wait_for_no_active_tasks();
  uint success_count = AOTCodeCache::store_nmethod_cnt() - aot_nmethod_cnt;
  LogStreamHandle(Info, aot, compilation) logi;
  if (logi.is_enabled()) {
    logi.print_cr("AOT Compilation for unseen methods (A2) finished (%u successful out of %d total)",
                  success_count, unseen.length());
  }
}

// Top level driver for AOT code compilation.  Runs after metadata and
// Java object heap have been added to the AOT cache.  Inside this pass,
// the scope function CDSConfig::is_dumping_aot_code returns true.
// Normal JIT compilation is suppressed, and the JIT pipeline is repurposed
// to create AOT code (tasks are marked Reason_AOTCompileForPreload, etc.).
// Some JIT policy flags are forcibly adjusted to settings required by AOT code.
// These include -FoldStableValues, +ForceUnreachable, -DelayCompilerStubsGeneration,
// +AOTCompileEagerly, CompileThresholdScaling=1.0
void AOTCompileBroker::compile_aot_code(TRAPS) {
  assert(AOTCodeCache::is_dumping_code(), "sanity");
  assert(CDSConfig::is_dumping_aot_code(), "AOT compilation must be enabled");
  if (TrainingData::have_data()) {
    // Drain normal JIT compilation tasks before submitting AOT compilation.
    CompileBroker::wait_for_no_active_tasks();

    ResourceMark rm;
    _deep_a4_total = 0;
    _deep_a4_locked = 0;
    _deep_a4_locked_extra_inline = 0;
    _deep_a4_locked_poly = 0;
    _deep_a4_locked_large_arr = 0;
    _deep_a4_locked_pea = 0;
    _deep_a4_elim_allocs_total = 0;
    init_deep_aot_methods(THREAD);

    CompLevel highest_level = CompilationPolicy::highest_compile_level();
    if (highest_level >= CompLevel_full_optimization && ClassInitBarrierMode > 0 &&
        !AOTCodeCache::skip_aot_code(CompLevel_preload_optimization)) {
      AOTCompileIterator aci(CompLevel_full_optimization, true /*for_preload*/, THREAD);
      TrainingData::iterate([&](TrainingData* td) {
        aci.apply(td);
      });
      aci.compile(THREAD);
    }

    for (int level = CompLevel_simple; level <= highest_level; level++) {
      if (!AOTCodeCache::skip_aot_code(level) && CompileBroker::compiler(level) != nullptr) {
        AOTCompileIterator aci((CompLevel)level, false /*for_preload*/, THREAD);
        TrainingData::iterate([&](TrainingData* td) {
          aci.apply(td);
        });
        aci.compile(THREAD);
      }
    }

    compile_unseen_tier2(THREAD);
    if (AOTDeepOptimize || AOTDeepEA || AOTDeepPEA) {
      log_info(aot, compilation)("AOTDeepSelectiveLock (%s): locked %d of %d A4 methods (extra_inline=%d, poly=%d, large_arr=%d, pea=%d, elim_allocs=%d)",
                                 AOTDeepSelectiveLock ? "selective" : "all",
                                 _deep_a4_locked, _deep_a4_total,
                                 _deep_a4_locked_extra_inline, _deep_a4_locked_poly,
                                 _deep_a4_locked_large_arr, _deep_a4_locked_pea, _deep_a4_elim_allocs_total);
    }
    clear_deep_aot_methods();
  }
}
