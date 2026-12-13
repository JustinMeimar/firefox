/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/BaselineJIT.h"

#include "mozilla/BinarySearch.h"
#include "mozilla/CheckedInt.h"
#include "mozilla/MemoryReporting.h"
#include "mozilla/ScopeExit.h"

#include <algorithm>

#include "debugger/DebugAPI.h"
#include "gc/GCContext.h"
#include "gc/PublicIterators.h"
#ifdef ENABLE_JS_AOT
#  include "jit/AOTInstaller.h"
#  include "jit/AOTRecorder.h"
#endif
#include "jit/AutoWritableJitCode.h"
#include "jit/BaselineCodeGen.h"
#include "jit/BaselineCompileTask.h"
#include "jit/BaselineDebugModeOSR.h"
#include "jit/BaselineIC.h"
#include "jit/CalleeToken.h"
#include "jit/Ion.h"
#include "jit/IonOptimizationLevels.h"
#include "jit/JitcodeMap.h"
#include "jit/JitCommon.h"
#include "jit/JitRuntime.h"
#include "jit/JitSpewer.h"
#include "jit/MacroAssembler.h"
#include "js/friend/StackLimits.h"  // js::AutoCheckRecursionLimit
#include "vm/BytecodeIterator.h"
#include "vm/BytecodeLocation.h"
#include "vm/GeckoProfiler.h"
#include "vm/Interpreter.h"
#include "vm/Scope.h"

#include "debugger/DebugAPI-inl.h"
#include "gc/GC-inl.h"
#include "gc/WeakMap-inl.h"
#include "jit/JitHints-inl.h"
#include "jit/JitScript-inl.h"
#include "vm/BytecodeIterator-inl.h"
#include "vm/BytecodeLocation-inl.h"
#include "vm/GeckoProfiler-inl.h"
#include "vm/JSScript-inl.h"
#include "vm/Stack-inl.h"

using mozilla::BinarySearchIf;
using mozilla::CheckedInt;

using namespace js;
using namespace js::jit;

void ICStubSpace::freeAllAfterMinorGC(Zone* zone) {
  if (zone->isAtomsZone()) {
    MOZ_ASSERT(allocator_.isEmpty());
  } else {
    JSRuntime* rt = zone->runtimeFromMainThread();
    rt->gc.queueAllLifoBlocksForFreeAfterMinorGC(&allocator_);
  }
}

static bool CheckFrame(InterpreterFrame* fp) {
  if (fp->isDebuggerEvalFrame()) {
    // Debugger eval-in-frame. These are likely short-running scripts so
    // don't bother compiling them for now.
    JitSpew(JitSpew_BaselineAbort, "debugger frame");
    return false;
  }

  if (fp->isFunctionFrame() && TooManyActualArguments(fp->numActualArgs())) {
    // Fall back to the interpreter to avoid running out of stack space.
    JitSpew(JitSpew_BaselineAbort, "Too many arguments (%u)",
            fp->numActualArgs());
    return false;
  }

  return true;
}

struct EnterJitData {
  explicit EnterJitData(JSContext* cx)
      : jitcode(nullptr),
        osrFrame(nullptr),
        calleeToken(nullptr),
        maxArgv(nullptr),
        maxArgc(0),
        numActualArgs(0),
        osrNumStackValues(0),
        envChain(cx),
        result(cx),
        constructing(false) {}

  uint8_t* jitcode;
  InterpreterFrame* osrFrame;

  void* calleeToken;

  Value* maxArgv;
  unsigned maxArgc;
  unsigned numActualArgs;
  unsigned osrNumStackValues;

  RootedObject envChain;
  RootedValue result;

  bool constructing;

  Value& thisv() const { return maxArgv[-1]; }
};

static JitExecStatus EnterBaseline(JSContext* cx, EnterJitData& data) {
  MOZ_ASSERT(data.osrFrame);

  // Check for potential stack overflow before OSR-ing.
  uint32_t extra =
      BaselineFrame::Size() + (data.osrNumStackValues * sizeof(Value));
  AutoCheckRecursionLimit recursion(cx);
  if (!recursion.checkWithExtra(cx, extra)) {
    return JitExec_Aborted;
  }

#ifdef DEBUG
  // Assert we don't GC before entering JIT code. A GC could discard JIT code
  // or move the function stored in the CalleeToken (it won't be traced at
  // this point). We use Maybe<> here so we can call reset() to call the
  // AutoAssertNoGC destructor before we enter JIT code.
  mozilla::Maybe<JS::AutoAssertNoGC> nogc;
  nogc.emplace(cx);
#endif

  MOZ_ASSERT(IsBaselineInterpreterEnabled());
  MOZ_ASSERT(CheckFrame(data.osrFrame));

  EnterJitCode enter = cx->runtime()->jitRuntime()->enterJit();

  // Caller must construct |this| before invoking the function.
  MOZ_ASSERT_IF(data.constructing,
                data.thisv().isObject() ||
                    data.thisv().isMagic(JS_UNINITIALIZED_LEXICAL));

  data.result.setInt32(data.numActualArgs);
  {
    AssertRealmUnchanged aru(cx);
    JitActivation activation(cx);

    data.osrFrame->setRunningInJit();

#ifdef DEBUG
    nogc.reset();
#endif
    // Single transition point from Interpreter to Baseline.
    CALL_GENERATED_CODE(enter, data.jitcode, data.maxArgc, data.maxArgv,
                        data.osrFrame, data.calleeToken, data.envChain.get(),
                        data.osrNumStackValues, data.result.address());

    data.osrFrame->clearRunningInJit();
  }

  // Jit callers wrap primitive constructor return, except for derived
  // class constructors, which are forced to do it themselves.
  if (!data.result.isMagic() && data.constructing &&
      data.result.isPrimitive()) {
    MOZ_ASSERT(data.thisv().isObject());
    data.result = data.thisv();
  }

  // Release temporary buffer used for OSR into Ion.
  cx->runtime()->jitRuntime()->freeIonOsrTempData();

  MOZ_ASSERT_IF(data.result.isMagic(), data.result.isMagic(JS_ION_ERROR));
  return data.result.isMagic() ? JitExec_Error : JitExec_Ok;
}

JitExecStatus jit::EnterBaselineInterpreterAtBranch(JSContext* cx,
                                                    InterpreterFrame* fp,
                                                    jsbytecode* pc) {
  MOZ_ASSERT(JSOp(*pc) == JSOp::LoopHead);

  EnterJitData data(cx);

  // Use the entry point that skips the debug trap because the C++ interpreter
  // already handled this for the current op.
  const BaselineInterpreter& interp =
      cx->runtime()->jitRuntime()->baselineInterpreter();
  data.jitcode = interp.interpretOpNoDebugTrapAddr().value;

  data.osrFrame = fp;
  data.osrNumStackValues =
      fp->script()->nfixed() + cx->interpreterRegs().stackDepth();

  if (fp->isFunctionFrame()) {
    data.constructing = fp->isConstructing();
    data.numActualArgs = fp->numActualArgs();
    data.maxArgc = std::max(fp->numActualArgs(), fp->numFormalArgs());
    data.maxArgv = fp->argv();
    data.envChain = nullptr;
    data.calleeToken = CalleeToToken(&fp->callee(), data.constructing);
  } else {
    data.constructing = false;
    data.numActualArgs = 0;
    data.maxArgc = 0;
    data.maxArgv = nullptr;
    data.envChain = fp->environmentChain();
    data.calleeToken = CalleeToToken(fp->script());
  }

  JitExecStatus status = EnterBaseline(cx, data);
  if (status != JitExec_Ok) {
    return status;
  }

  fp->setReturnValue(data.result);
  return JitExec_Ok;
}

bool BaselineCompileTask::OffThreadBaselineCompilationAvailable(
    JSContext* cx, JSScript* script, bool isEager) {
  if (!isEager && !cx->runtime()->canUseOffthreadBaselineCompilation()) {
    return false;
  }
  // TODO: Support off-thread scriptcounts?
  if (cx->runtime()->profilingScripts) {
    return false;
  }
  if (script->hasScriptCounts() || cx->realm()->collectCoverageForDebug()) {
    return false;
  }
  if (script->isDebuggee()) {
    return false;
  }
  return CanUseExtraThreads();
}

static bool DispatchOffThreadBaselineCompile(JSContext* cx,
                                             BaselineSnapshot& snapshot) {
  JSScript* script = snapshot.script();
  MOZ_ASSERT(
      BaselineCompileTask::OffThreadBaselineCompilationAvailable(cx, script));

  auto alloc = cx->make_unique<LifoAlloc>(TempAllocator::PreferredLifoChunkSize,
                                          js::BackgroundMallocArena);
  if (!alloc) {
    ReportOutOfMemory(cx);
    return false;
  }
  auto* snapshotCopy =
      alloc->new_<OffThreadBaselineSnapshot>(std::move(snapshot));
  if (!snapshotCopy) {
    ReportOutOfMemory(cx);
    return false;
  }

  BaselineSnapshotList snapshots;
  snapshots.insertFront(snapshotCopy);
  CompileRealm* realm = CompileRealm::get(cx->realm());
  BaselineCompileTask* task = alloc->new_<BaselineCompileTask>(
      realm, alloc.get(), std::move(snapshots));
  if (!task) {
    // The allocation failed, so the constructor never ran and the snapshot is
    // still linked into |snapshots|. Unlink it to satisfy the LinkedList
    // destructor's "list must be empty" assertion.
    snapshotCopy->remove();
    ReportOutOfMemory(cx);
    return false;
  }

  AutoLockHelperThreadState lock;
  if (!StartOffThreadBaselineCompile(task, lock)) {
    ReportOutOfMemory(cx);
    return false;
  }

  script->jitScript()->setIsBaselineCompiling(script);

  // The allocator and associated data will be destroyed after being
  // processed in the finishedOffThreadCompilations list.
  (void)alloc.release();

  return true;
}

struct BaselineCompileBatch {
  LifoAlloc& alloc;
  BaselineSnapshotList& snapshots;
  bool isEager;
};

static MethodStatus BaselineCompileImpl(JSContext* cx, JSScript* script,
                                        BaselineOptions options,
                                        BaselineCompileBatch* batch);

// Off thread baseline batching can be called from two different locations.
// Either through stencil instantiation where we perform eager baseline
// compilations speculatively based on Jit Hints, or on demand through the JIT.
static bool DispatchOffThreadBaselineBatchImpl(JSContext* cx, bool isEager) {
  BaselineCompileQueue& queue = cx->realm()->baselineCompileQueue();
  MOZ_ASSERT(queue.numQueued() > 0);

  // We maintain the invariant that there's always room to push an entry into
  // the queue. This requires code that inserts entries into the queue to call
  // this function when it fills up, and it requires this function to always
  // remove at least one entry when the queue is full.
#ifdef DEBUG
  auto queueIsNotFullOnExit = mozilla::MakeScopeExit([&]() {
    MOZ_ASSERT(queue.numQueued() < JitOptions.baselineQueueCapacity);
  });
#endif

  auto alloc = cx->make_unique<LifoAlloc>(TempAllocator::PreferredLifoChunkSize,
                                          js::BackgroundMallocArena);
  if (!alloc) {
    // Maintain our invariant; the queue must not be full.
    if (queue.numQueued() == JitOptions.baselineQueueCapacity) {
      JSScript* script = queue.pop();
      if (script->hasJitScript()) {
        script->jitScript()->clearIsBaselineQueued(script);
      }
    }
    ReportOutOfMemory(cx);
    return false;
  }

  gc::AutoSuppressGC suppressGC(cx);

  BaselineSnapshotList snapshots;
  auto clearSnapshotList = mozilla::MakeScopeExit([&]() { snapshots.clear(); });

  BaselineCompileBatch batch{*alloc, snapshots, isEager};

  Rooted<JSScript*> script(cx);
  while (!queue.isEmpty()) {
    script = queue.pop();
    if (script->hasJitScript()) {
      script->jitScript()->clearIsBaselineQueued(script);
    }

    MOZ_ASSERT(cx->realm() == script->realm());

    if (!IsBaselineJitEnabled(cx)) {
      script->disableBaselineCompile();
      continue;
    }

    MethodStatus status =
        BaselineCompileImpl(cx, script, BaselineOptions(), &batch);
    if (status == Method_Error) {
      return false;
    }
    if (status == Method_CantCompile) {
      script->disableBaselineCompile();
    }
  }

  if (snapshots.isEmpty()) {
    return true;
  }

  CompileRealm* realm = CompileRealm::get(cx->realm());
  BaselineCompileTask* task = alloc->new_<BaselineCompileTask>(
      realm, alloc.get(), std::move(snapshots));
  if (!task) {
    ReportOutOfMemory(cx);
    return false;
  }
  clearSnapshotList.release();

  AutoLockHelperThreadState lock;
  if (!StartOffThreadBaselineCompile(task, lock)) {
    ReportOutOfMemory(cx);
    return false;
  }

  task->markScriptsAsCompiling();
  (void)alloc.release();

  return true;
}

bool jit::DispatchOffThreadBaselineBatchEager(JSContext* cx) {
  return DispatchOffThreadBaselineBatchImpl(cx, /* isEager = */ true);
}

bool jit::DispatchOffThreadBaselineBatch(JSContext* cx) {
  return DispatchOffThreadBaselineBatchImpl(cx, /* isEager = */ false);
}

// Debug instrumentation, code coverage and the profiler's source map are the
// script's own. Toggling the profiler discards baseline code.
static bool CanShareBaselineFunction(JSContext* cx, JSScript* script,
                                     bool compileDebugInstrumentation) {
  JSRuntime* rt = cx->runtime();
  return JitOptions.useBaselineCache && !compileDebugInstrumentation &&
         !script->hasScriptCounts() && !cx->realm()->collectCoverageForDebug() &&
         !rt->jitRuntime()->isProfilerInstrumentationEnabled(rt) &&
         !HasGenericSuperStubRegion(script);
}

static MethodStatus BaselineCompileImpl(JSContext* cx, JSScript* script,
                                        BaselineOptions options,
                                        BaselineCompileBatch* batch) {
  cx->check(script);
  MOZ_ASSERT(!script->hasBaselineScript());
  MOZ_ASSERT(script->canBaselineCompile());
  MOZ_ASSERT(IsBaselineJitEnabled(cx));
  AutoGeckoProfilerEntry pseudoFrame(
      cx, "Baseline script compilation",
      JS::ProfilingCategoryPair::JS_BaselineCompilation);

  bool compileDebugInstrumentation =
      script->isDebuggee() ||
      options.hasFlag(BaselineOption::ForceDebugInstrumentation);
  bool forceMainThread =
      compileDebugInstrumentation ||
      options.hasFlag(BaselineOption::ForceMainThreadCompilation);

  JitContext jctx(cx);

  // Suppress GC during compilation.
  gc::AutoSuppressGC suppressGC(cx);

  Rooted<JSScript*> rooted(cx, script);
  BaselineCache& cache = cx->runtime()->jitRuntime()->baselineCache();
  bool shareable =
      CanShareBaselineFunction(cx, script, compileDebugInstrumentation);

  // Regions are planned from the stubs of a warm script's ICs. A script
  // compiled before it warms up takes code with regions only if that paid
  // off for it in an earlier realm, as each region costs a SuperFallback.
  bool warm = script->getWarmUpCount() > JitOptions.baselineJitWarmUpThreshold;
  bool superStubRegions =
      SuperStubsEnabled() && (warm || HasSuperStubHint(cx, script));
  if (shareable) {
    bool installed = false;
    if (superStubRegions &&
        !cache.install(cx, rooted, /* hasSuperStubRegions = */ true,
                       &installed)) {
      return Method_Error;
    }
    if (!installed &&
        !cache.install(cx, rooted, /* hasSuperStubRegions = */ false,
                       &installed)) {
      return Method_Error;
    }
    if (installed) {
      return Method_Compiled;
    }
  }
#ifdef ENABLE_JS_AOT
  if (mozilla::Maybe<MethodStatus> status =
          LoadAOTBaselineScript(cx, rooted, compileDebugInstrumentation)) {
    return *status;
  }
#endif
  if (!BaselineCompiler::PrepareToCompile(cx, rooted,
                                          compileDebugInstrumentation)) {
    return Method_Error;
  }

  GlobalLexicalEnvironmentObject* globalLexical =
      &cx->global()->lexicalEnvironment();
  JSObject* globalThis = globalLexical->thisObject();
  uint32_t baseWarmUpThreshold =
      OptimizationInfo::baseWarmUpThresholdForScript(cx, script);
  bool isIonCompileable = IsIonEnabled(cx) && CanIonCompileScript(cx, script);

  JitCodeSharing sharing = shareable && cache.hasRoom()
                               ? JitCodeSharing::Runtime
                               : JitCodeSharing::Realm;
  BaselineSnapshot snapshot(script, globalLexical, globalThis,
                            baseWarmUpThreshold, isIonCompileable,
                            compileDebugInstrumentation, sharing);
  if (superStubRegions && !snapshot.planSuperStubRegions(cx)) {
    return Method_Error;
  }

#ifdef ENABLE_JS_AOT
  if (!CaptureAOTBaselineScript(cx, snapshot)) {
    return Method_Error;
  }
#endif

  if (!forceMainThread &&
      BaselineCompileTask::OffThreadBaselineCompilationAvailable(
          cx, script, batch && batch->isEager)) {
    if (batch) {
      auto* copy = batch->alloc.new_<OffThreadBaselineSnapshot>(
          std::move(snapshot));
      if (!copy) {
        ReportOutOfMemory(cx);
        return Method_Error;
      }
      batch->snapshots.insertFront(copy);
    } else if (!DispatchOffThreadBaselineCompile(cx, snapshot)) {
      return Method_Error;
    }
    return Method_Skipped;
  }

  TempAllocator temp(&cx->tempLifoAlloc());
  StackMacroAssembler masm(cx, temp, sharing);

  BaselineCompiler compiler(temp, CompileRuntime::get(cx->runtime()), masm,
                            &snapshot);
  if (!compiler.init()) {
    ReportOutOfMemory(cx);
    return Method_Error;
  }

  MethodStatus status = compiler.compile(cx);

  MOZ_ASSERT_IF(status == Method_Compiled, script->hasBaselineScript());
  MOZ_ASSERT_IF(status != Method_Compiled, !script->hasBaselineScript());

  if (status == Method_CantCompile) {
    script->disableBaselineCompile();
  }

  return status;
}

MethodStatus jit::BaselineCompile(JSContext* cx, JSScript* script,
                                  BaselineOptions options) {
  return BaselineCompileImpl(cx, script, options, nullptr);
}

static MethodStatus CanEnterBaselineJIT(JSContext* cx, HandleScript script,
                                        AbstractFramePtr osrSourceFrame) {
  // This check is needed in the following corner case. Consider a function h,
  //
  //   function h(x) {
  //      if (!x)
  //        return;
  //      h(false);
  //      for (var i = 0; i < N; i++)
  //         /* do stuff */
  //   }
  //
  // Suppose h is not yet compiled in baseline and is executing in the
  // interpreter. Let this interpreter frame be f_older. The debugger marks
  // f_older as isDebuggee. At the point of the recursive call h(false), h is
  // compiled in baseline without debug instrumentation, pushing a baseline
  // frame f_newer. The debugger never flags f_newer as isDebuggee, and never
  // recompiles h. When the recursive call returns and execution proceeds to
  // the loop, the interpreter attempts to OSR into baseline. Since h is
  // already compiled in baseline, execution jumps directly into baseline
  // code. This is incorrect as h's baseline script does not have debug
  // instrumentation.
  if (osrSourceFrame && osrSourceFrame.isDebuggee() &&
      !DebugAPI::ensureExecutionObservabilityOfOsrFrame(cx, osrSourceFrame)) {
    return Method_Error;
  }

  if (script->hasBaselineScript()) {
    if (!script->baselineScript()->superStubsFailed()) {
      return Method_Compiled;
    }
    if (!MaybeDiscardFailedSuperStubs(cx, script)) {
      return Method_Skipped;
    }
  }

  if (!CanBaselineCompileScript(cx, script)) {
    return Method_CantCompile;
  }

  if (script->isBaselineCompilingOffThread()) {
    return Method_Skipped;
  }

  // If a hint is available, skip the warmup count threshold.
  bool mightHaveEagerBaselineHint = false;
  if (!JitOptions.disableJitHints && !script->noEagerBaselineHint() &&
      cx->runtime()->jitRuntime()->hasJitHintsMap()) {
    JitHintsMap* jitHints = cx->runtime()->jitRuntime()->getJitHintsMap();
    // If this lookup fails, the NoEagerBaselineHint script flag is set
    // to true to prevent any further lookups for this script.
    if (jitHints->mightHaveEagerBaselineHint(script)) {
      mightHaveEagerBaselineHint = true;
    }
  }
  // Check script warm-up counter if no hint.
  if (!mightHaveEagerBaselineHint) {
    if (script->getWarmUpCount() <= JitOptions.baselineJitWarmUpThreshold) {
      return Method_Skipped;
    }
  }

  // Check this before calling ensureJitZoneExists, so we're less
  // likely to report OOM in JSRuntime::createJitRuntime.
  if (!CanLikelyAllocateMoreExecutableMemory()) {
    return Method_Skipped;
  }

  if (!cx->zone()->ensureJitZoneExists(cx)) {
    return Method_Error;
  }

  // Frames can be marked as debuggee frames independently of its underlying
  // script being a debuggee script, e.g., when performing
  // Debugger.Frame.prototype.eval.
  BaselineOptions options;
  if (osrSourceFrame && osrSourceFrame.isDebuggee()) {
    options.setFlag(BaselineOption::ForceDebugInstrumentation);
  }

  MethodStatus status = BaselineCompile(cx, script, options);
  if (status == Method_CantCompile) {
    script->disableBaselineCompile();
  }
  return status;
}

bool jit::CanBaselineInterpretScript(JSScript* script) {
  MOZ_ASSERT(IsBaselineInterpreterEnabled());

  if (script->nslots() > BaselineMaxScriptSlots) {
    // Avoid overrecursion exceptions when the script has a ton of stack slots
    // by forcing such scripts to run in the C++ interpreter with heap-allocated
    // stack frames.
    return false;
  }

  return true;
}

bool jit::CanBaselineCompileScript(JSContext* cx, JSScript* script) {
  if (!script->canBaselineCompile()) {
    return false;
  }
  if (!IsBaselineJitEnabled(cx)) {
    script->disableBaselineCompile();
    return false;
  }
  if (!CanBaselineInterpretScript(script)) {
    script->disableBaselineCompile();
    return false;
  }
  if (script->length() > BaselineMaxScriptLength) {
    script->disableBaselineCompile();
    return false;
  }
  MOZ_RELEASE_ASSERT(script->nslots() <= BaselineMaxScriptSlots,
                     "nslots is checked in CanBaselineInterpretScript");
  return true;
}

static bool MaybeCreateBaselineInterpreterEntryScript(JSContext* cx,
                                                      JSScript* script) {
  MOZ_ASSERT(script->hasJitScript());

  Zone* zone = script->zone();
  EntryTrampolineMap* map =
      zone->jitZone()->getOrCreateInterpreterEntryMap(zone);
  if (!map) {
    return false;
  }

  JitRuntime* jitRuntime = cx->runtime()->jitRuntime();
  if (script->jitCodeRaw() != jitRuntime->baselineInterpreter().entryAddr()) {
    // script already has an updated interpreter trampoline.
#ifdef DEBUG
    auto ptr = map->lookup(script);
    MOZ_ASSERT(ptr);
    MOZ_ASSERT(ptr->value()->raw() == script->jitCodeRaw());
#endif
    return true;
  }

  auto ptr = map->lookupForAdd(script);
  if (!ptr) {
    Rooted<JitCode*> code(
        cx, jitRuntime->generateEntryTrampolineForScript(cx, script));
    if (!code || !map->relookupOrAdd(ptr, script, code)) {
      return false;
    }
  }

  script->updateJitCodeRaw(cx->runtime());
  return true;
}

static MethodStatus CanEnterBaselineInterpreter(JSContext* cx,
                                                JSScript* script) {
  MOZ_ASSERT(IsBaselineInterpreterEnabled());

  if (script->hasJitScript()) {
    return Method_Compiled;
  }

  if (!CanBaselineInterpretScript(script)) {
    return Method_CantCompile;
  }

  // Check script warm-up counter.
  if (script->getWarmUpCount() <=
      JitOptions.baselineInterpreterWarmUpThreshold) {
    return Method_Skipped;
  }

  if (!cx->zone()->ensureJitZoneExists(cx)) {
    return Method_Error;
  }

  AutoKeepJitScripts keepJitScript(cx);
  if (!script->ensureHasJitScript(cx, keepJitScript)) {
    return Method_Error;
  }

  if (JitOptions.emitInterpreterEntryTrampoline) {
    if (!MaybeCreateBaselineInterpreterEntryScript(cx, script)) {
      ReportOutOfMemory(cx);
      return Method_Error;
    }
  }
  return Method_Compiled;
}

MethodStatus jit::CanEnterBaselineInterpreterAtBranch(JSContext* cx,
                                                      InterpreterFrame* fp) {
  if (!CheckFrame(fp)) {
    return Method_CantCompile;
  }

  // JITs do not respect the debugger's OnNativeCall hook, so JIT execution is
  // disabled if this hook might need to be called.
  if (cx->realm()->debuggerObservesNativeCall()) {
    return Method_CantCompile;
  }

  return CanEnterBaselineInterpreter(cx, fp->script());
}

template <BaselineTier Tier>
MethodStatus jit::CanEnterBaselineMethod(JSContext* cx, RunState& state) {
  if (state.isInvoke()) {
    InvokeState& invoke = *state.asInvoke();
    if (TooManyActualArguments(invoke.args().length())) {
      JitSpew(JitSpew_BaselineAbort, "Too many arguments (%u)",
              invoke.args().length());
      return Method_CantCompile;
    }
  } else {
    if (state.asExecute()->isDebuggerEval()) {
      JitSpew(JitSpew_BaselineAbort, "debugger frame");
      return Method_CantCompile;
    }
  }

  RootedScript script(cx, state.script());
  switch (Tier) {
    case BaselineTier::Interpreter:
      return CanEnterBaselineInterpreter(cx, script);

    case BaselineTier::Compiler:
      return CanEnterBaselineJIT(cx, script,
                                 /* osrSourceFrame = */ NullFramePtr());
  }

  MOZ_CRASH("Unexpected tier");
}

template MethodStatus jit::CanEnterBaselineMethod<BaselineTier::Interpreter>(
    JSContext* cx, RunState& state);
template MethodStatus jit::CanEnterBaselineMethod<BaselineTier::Compiler>(
    JSContext* cx, RunState& state);

bool jit::BaselineCompileFromBaselineInterpreter(JSContext* cx,
                                                 BaselineFrame* frame,
                                                 uint8_t** res) {
  MOZ_ASSERT(frame->runningInInterpreter());

  RootedScript script(cx, frame->script());
  jsbytecode* pc = frame->interpreterPC();
  MOZ_ASSERT(pc == script->code() || JSOp(*pc) == JSOp::LoopHead);

  MethodStatus status = CanEnterBaselineJIT(cx, script,
                                            /* osrSourceFrame = */ frame);
  switch (status) {
    case Method_Error:
      return false;

    case Method_CantCompile:
    case Method_Skipped:
      *res = nullptr;
      return true;

    case Method_Compiled: {
      if (JSOp(*pc) == JSOp::LoopHead) {
        MOZ_ASSERT(pc > script->code(),
                   "Prologue vs OSR cases must not be ambiguous");
        BaselineScript* baselineScript = script->baselineScript();
        uint32_t pcOffset = script->pcToOffset(pc);
        *res = baselineScript->nativeCodeForOSREntry(pcOffset);
      } else {
        *res = script->baselineScript()->warmUpCheckPrologueAddr();
      }
      frame->prepareForBaselineInterpreterToJitOSR();
      return true;
    }
  }

  MOZ_CRASH("Unexpected status");
}

#ifdef DEBUG
void BaselineCompileQueue::assertInvariants() const {
  // The queue always contains |numQueued| JSScript* pointers,
  // followed by |Capacity - numQueued| null pointers.
  MOZ_ASSERT(numQueued_ <= JitOptions.baselineQueueCapacity);
  MOZ_ASSERT(JitOptions.baselineQueueCapacity <= MaxCapacity);
  for (uint32_t i = 0; i < numQueued_; i++) {
    MOZ_ASSERT(queue_[i]);
    if (queue_[i]->hasJitScript()) {
      MOZ_ASSERT(queue_[i]->jitScript()->isBaselineQueued());
    }
  }
  for (uint32_t i = numQueued_; i < MaxCapacity; i++) {
    MOZ_ASSERT(!queue_[i]);
  }
}
#endif

void BaselineCompileQueue::trace(JSTracer* trc) {
  for (uint32_t i = 0; i < numQueued_; i++) {
    TraceEdge(trc, &queue_[i], "baseline_compile_queue");
  }
}

void BaselineCompileQueue::remove(JSScript* script) {
  assertInvariants();
  for (uint32_t i = 0; i < numQueued_; i++) {
    if (queue_[i] == script) {
      std::swap(queue_[i], queue_[numQueued_ - 1]);
      pop();
      break;
    }
  }
  assertInvariants();
}

BaselineScript* BaselineScript::New(JSContext* cx,
                                    uint32_t warmUpCheckPrologueOffset,
                                    uint32_t profilerEnterToggleOffset,
                                    uint32_t profilerExitToggleOffset,
                                    size_t retAddrEntries, size_t osrEntries,
                                    size_t debugTrapEntries,
                                    size_t resumeEntries) {
  // Compute size including trailing arrays.
  CheckedInt<Offset> size = sizeof(BaselineScript);
  size += CheckedInt<Offset>(resumeEntries) * sizeof(uintptr_t);
  size += CheckedInt<Offset>(retAddrEntries) * sizeof(RetAddrEntry);
  size += CheckedInt<Offset>(osrEntries) * sizeof(OSREntry);
  size += CheckedInt<Offset>(debugTrapEntries) * sizeof(DebugTrapEntry);

  if (!size.isValid()) {
    ReportAllocationOverflow(cx);
    return nullptr;
  }

  // Allocate contiguous raw buffer.
  void* raw = cx->pod_malloc<uint8_t>(size.value());
  MOZ_ASSERT(uintptr_t(raw) % alignof(BaselineScript) == 0);
  if (!raw) {
    return nullptr;
  }
  BaselineScript* script = new (raw)
      BaselineScript(warmUpCheckPrologueOffset, profilerEnterToggleOffset,
                     profilerExitToggleOffset);

  Offset cursor = sizeof(BaselineScript);

  MOZ_ASSERT(isAlignedOffset<uintptr_t>(cursor));
  script->resumeEntriesOffset_ = cursor;
  cursor += resumeEntries * sizeof(uintptr_t);

  MOZ_ASSERT(isAlignedOffset<RetAddrEntry>(cursor));
  script->retAddrEntriesOffset_ = cursor;
  cursor += retAddrEntries * sizeof(RetAddrEntry);

  MOZ_ASSERT(isAlignedOffset<OSREntry>(cursor));
  script->osrEntriesOffset_ = cursor;
  cursor += osrEntries * sizeof(OSREntry);

  MOZ_ASSERT(isAlignedOffset<DebugTrapEntry>(cursor));
  script->debugTrapEntriesOffset_ = cursor;
  cursor += debugTrapEntries * sizeof(DebugTrapEntry);

  MOZ_ASSERT(isAlignedOffset<uint32_t>(cursor));

  script->allocBytes_ = cursor;

  MOZ_ASSERT(script->endOffset() == size.value());

  return script;
}

int32_t jit::SharedWarmUpThresholdDelta(JSScript* script, jsbytecode* pc) {
  uint32_t base = JitOptions.normalIonWarmUpThreshold;
  return int32_t(OptimizationInfo::warmUpThresholdForPC(script, pc, base) -
                 base);
}

bool jit::InitBaselineFunctionKey(JSScript* script, bool ionCompileable,
                                  BaselineFunctionKey* key) {
  JSFunction* fun = script->function();
  *key = BaselineFunctionKey{
      .ionCompileable = ionCompileable,
      .immutableFlags = uint32_t(script->immutableFlags().toRaw()),
      .functionFlags = fun ? uint32_t(fun->flags().toRaw()) : 0,
      .nargs = fun ? uint32_t(fun->nargs()) : 0,
      .nfixed = uint32_t(script->nfixed()),
      .nslots = uint32_t(script->nslots()),
      .numICEntries = uint32_t(script->numICEntries()),
      .scopeKind = uint32_t(script->outermostScope()->kind()),
      .hasNonSyntacticScope = script->hasNonSyntacticScope(),
      .isFunction = !!fun,
      .needsArgsObj = script->needsArgsObj(),
      .argsObjAliasesFormals = script->argsObjAliasesFormals(),
      .callObjectSlotSpan =
          fun && fun->needsCallObject()
              ? script->bodyScope()->environmentShape()->slotSpan()
              : 0,
      .immutableScriptData = script->immutableScriptData()->immutableData(),
  };
  for (const JS::GCCellPtr& thing : script->gcthings()) {
    if (!key->gcThingKinds.append(uint8_t(thing.kind()))) {
      return false;
    }
  }
  if (!ionCompileable) {
    return true;
  }
  auto appendDelta = [&](jsbytecode* pc) {
    return key->warmUpThresholdDeltas.append(
        SharedWarmUpThresholdDelta(script, pc));
  };
  if (!appendDelta(script->code())) {
    return false;
  }
  for (BytecodeLocation loc : AllBytecodesIterable(script)) {
    if (loc.is(JSOp::LoopHead) && !appendDelta(loc.toRawBytecode())) {
      return false;
    }
  }
  return true;
}

bool jit::InstallBaselineScript(JSContext* cx, HandleScript script,
                                JitCode* code, JitCode* entry,
                                const BaselineScriptMetadata& md,
                                uint32_t warmUpThreshold) {
  if (!cx->zone()->ensureJitZoneExists(cx)) {
    return false;
  }
  AutoKeepJitScripts keepJitScript(cx);
  if (!script->ensureHasJitScript(cx, keepJitScript)) {
    return false;
  }
  if (!script->jitScript()->ensureHasCachedBaselineJitData(cx, script)) {
    return false;
  }

  BaselineScript* bs = BaselineScript::New(
      cx, md.warmUpCheckPrologueOffset, md.profilerEnterToggleOffset,
      md.profilerExitToggleOffset, md.retAddrEntries.size(),
      md.osrEntries.size(), md.debugTrapEntries.size(),
      script->resumeOffsets().size());
  if (!bs) {
    return false;
  }

  auto destroy = mozilla::MakeScopeExit(
      [&] { BaselineScript::Destroy(cx->gcContext(), bs); });
  bs->setMethod(code, entry);
  if (!md.retAddrEntries.empty()) {
    bs->copyRetAddrEntries(md.retAddrEntries.data());
  }
  if (!md.osrEntries.empty()) {
    bs->copyOSREntries(md.osrEntries.data());
  }
  if (!md.debugTrapEntries.empty()) {
    bs->copyDebugTrapEntries(md.debugTrapEntries.data());
  }
  bs->computeResumeNativeOffsets(script, md.resumeOffsetEntries);
  if (!InitSuperStubRegions(cx, script, bs, md.superStubRegions)) {
    return false;
  }

  if (md.flags & BaselineScript::HAS_DEBUG_INSTRUMENTATION) {
    bs->setHasDebugInstrumentation();
  }

  // Register the code with the profiler once, so stack walkers can associate
  // return addresses with a script.
  JitcodeGlobalTable* globalTable =
      cx->runtime()->jitRuntime()->getJitcodeGlobalTable();
  if (!globalTable->lookup(code->raw())) {
    UniqueChars str = GeckoProfilerRuntime::allocProfileString(cx, script);
    if (!str) {
      return false;
    }
    auto profEntry = MakeJitcodeGlobalEntry<RealmIndependentSharedEntry>(
        cx, code, code->raw(), code->rawEnd(), std::move(str));
    if (!profEntry) {
      return false;
    }
    if (!globalTable->addEntry(std::move(profEntry))) {
      ReportOutOfMemory(cx);
      return false;
    }
    code->setHasBytecodeMap();
  }

  if (md.disableIon) {
    script->disableIon();
  }
  if (md.uninlineable) {
    script->setUninlineable();
  }
  script->jitScript()->setRanBytecodeAnalysis();
  script->jitScript()->setIonThreshold(warmUpThreshold);
  script->jitScript()->setBaselineScript(script, bs);
  destroy.release();
  FinalizeInstalledBaselineScript(script);
  return true;
}

template <typename T>
static bool SameElements(const T& a, const T& b) {
  return a.length() == b.length() && std::equal(a.begin(), a.end(), b.begin());
}

bool BaselineCache::Hasher::match(const UniquePtr<Entry>& entry,
                                  const Lookup& l) {
  const BaselineFunctionKey& a = entry->key;
  const BaselineFunctionKey& b = l.key;
  return entry->hash == l.hash && a.ionCompileable == b.ionCompileable &&
         a.immutableFlags == b.immutableFlags &&
         a.functionFlags == b.functionFlags && a.nargs == b.nargs &&
         a.nfixed == b.nfixed && a.nslots == b.nslots &&
         a.numICEntries == b.numICEntries && a.scopeKind == b.scopeKind &&
         a.hasNonSyntacticScope == b.hasNonSyntacticScope &&
         a.isFunction == b.isFunction && a.needsArgsObj == b.needsArgsObj &&
         a.argsObjAliasesFormals == b.argsObjAliasesFormals &&
         a.callObjectSlotSpan == b.callObjectSlotSpan &&
         SameElements(a.warmUpThresholdDeltas, b.warmUpThresholdDeltas) &&
         SameElements(a.gcThingKinds, b.gcThingKinds) &&
         a.immutableScriptData == b.immutableScriptData &&
         !entry->superStubRegions.empty() == l.hasSuperStubRegions;
}

bool BaselineCache::install(JSContext* cx, HandleScript script,
                            bool hasSuperStubRegions, bool* installed) {
  *installed = false;
  uint32_t warmUpThreshold =
      OptimizationInfo::baseWarmUpThresholdForScript(cx, script);
  bool ionCompileable = IsIonEnabled(cx) && CanIonCompileScript(cx, script);
  BaselineFunctionKey key;
  if (!InitBaselineFunctionKey(script, ionCompileable, &key)) {
    ReportOutOfMemory(cx);
    return false;
  }
  auto p = entries_.lookup(
      Lookup{key, script->sharedData()->hash(), hasSuperStubRegions});
  if (!p) {
    return true;
  }
  const Entry& entry = **p;
  if (!InstallBaselineScript(cx, script, entry.code, entry.code,
                             entry.metadata, warmUpThreshold)) {
    return false;
  }
  *installed = true;
  return true;
}

void BaselineCache::add(JSScript* script, JitCode* code,
                        const BaselineScriptMetadata& md,
                        bool ionCompileable) {
  MOZ_ASSERT(!md.flags && md.debugTrapEntries.empty());
  auto entry = MakeUnique<Entry>();
  if (!entry || !InitBaselineFunctionKey(script, ionCompileable, &entry->key)) {
    return;
  }
  entry->hash = script->sharedData()->hash();
  auto p = entries_.lookupForAdd(
      Lookup{entry->key, entry->hash, !md.superStubRegions.empty()});
  if (p) {
    return;
  }

  // The key borrows the script's data, which may die before the entry.
  mozilla::Span<const uint8_t> data = entry->key.immutableScriptData;
  if (!entry->immutableScriptData.append(data.data(), data.size()) ||
      !entry->retAddrEntries.append(md.retAddrEntries.data(),
                                    md.retAddrEntries.size()) ||
      !entry->osrEntries.append(md.osrEntries.data(), md.osrEntries.size()) ||
      !entry->resumeOffsetEntries.append(md.resumeOffsetEntries.data(),
                                         md.resumeOffsetEntries.size()) ||
      !entry->superStubRegions.append(md.superStubRegions.data(),
                                      md.superStubRegions.size())) {
    return;
  }
  entry->key.immutableScriptData = {entry->immutableScriptData.begin(),
                                    entry->immutableScriptData.length()};
  entry->code = code;
  entry->metadata = md;
  entry->metadata.retAddrEntries = {entry->retAddrEntries.begin(),
                                    entry->retAddrEntries.length()};
  entry->metadata.osrEntries = {entry->osrEntries.begin(),
                                entry->osrEntries.length()};
  entry->metadata.resumeOffsetEntries = {entry->resumeOffsetEntries.begin(),
                                         entry->resumeOffsetEntries.length()};
  entry->metadata.superStubRegions = {entry->superStubRegions.begin(),
                                      entry->superStubRegions.length()};

  size_t bytes = code->instructionsSize() + data.size();
  if (!entries_.add(p, std::move(entry))) {
    return;
  }
  bytes_ += bytes;
}

void BaselineScript::trace(JSTracer* trc) {
  TraceEdge(trc, &method_, "baseline-method");
  TraceEdge(trc, &entry_, "baseline-entry");
}

void BaselineScript::Destroy(JS::GCContext* gcx, BaselineScript* script) {
  MOZ_ASSERT(!script->hasPendingIonCompileTask());

  // Trigger write barrier since we are destroying this outside GC.
  script->method_ = nullptr;
  script->entry_ = nullptr;

  // This allocation is tracked by JSScript::setBaselineScriptImpl.
  gcx->deleteUntracked(script);
}

bool BaselineScript::initSuperStubRegions(
    mozilla::Span<const SuperStubRegion> regions) {
  MOZ_ASSERT(superStubSites_.empty());
  if (!superStubSites_.reserve(regions.size())) {
    return false;
  }
  for (const SuperStubRegion& region : regions) {
    superStubSites_.infallibleAppend(SuperStubSite{region});
  }
  return true;
}

BaselineScript::SuperStubSite* BaselineScript::maybeSuperStubSite(
    uint32_t startOffset) const {
  size_t loc;
  bool found = mozilla::BinarySearchIf(
      superStubSites_, 0, superStubSites_.length(),
      [startOffset](const SuperStubSite& site) {
        return startOffset < site.region.startOffset   ? -1
               : startOffset > site.region.startOffset ? 1
                                                        : 0;
      },
      &loc);
  return found ? const_cast<SuperStubSite*>(&superStubSites_[loc]) : nullptr;
}

const SuperStubRegion& BaselineScript::superStubRegion(
    uint32_t startOffset) const {
  SuperStubSite* site = maybeSuperStubSite(startOffset);
  MOZ_RELEASE_ASSERT(site);
  return site->region;
}

uint32_t& BaselineScript::superStubEvictions(uint32_t startOffset) {
  SuperStubSite* site = maybeSuperStubSite(startOffset);
  MOZ_RELEASE_ASSERT(site);
  return site->numEvictions;
}

void JS::DeletePolicy<js::jit::BaselineScript>::operator()(
    const js::jit::BaselineScript* script) {
  BaselineScript::Destroy(rt_->gcContext(),
                          const_cast<BaselineScript*>(script));
}

const RetAddrEntry& BaselineScript::retAddrEntryFromReturnOffset(
    CodeOffset returnOffset) {
  mozilla::Span<RetAddrEntry> entries = retAddrEntries();
  size_t loc;
#ifdef DEBUG
  bool found =
#endif
      BinarySearchIf(
          entries.data(), 0, entries.size(),
          [&returnOffset](const RetAddrEntry& entry) {
            size_t roffset = returnOffset.offset();
            size_t entryRoffset = entry.returnOffset().offset();
            if (roffset < entryRoffset) {
              return -1;
            }
            if (entryRoffset < roffset) {
              return 1;
            }
            return 0;
          },
          &loc);

  MOZ_ASSERT(found);
  MOZ_ASSERT(entries[loc].returnOffset().offset() == returnOffset.offset());
  return entries[loc];
}

template <typename Entry>
static bool ComputeBinarySearchMid(mozilla::Span<Entry> entries,
                                   uint32_t pcOffset, size_t* loc) {
  return BinarySearchIf(
      entries.data(), 0, entries.size(),
      [pcOffset](const Entry& entry) {
        uint32_t entryOffset = entry.pcOffset();
        if (pcOffset < entryOffset) {
          return -1;
        }
        if (entryOffset < pcOffset) {
          return 1;
        }
        return 0;
      },
      loc);
}

uint8_t* BaselineScript::returnAddressForEntry(const RetAddrEntry& ent) {
  return method()->raw() + ent.returnOffset().offset();
}

const RetAddrEntry& BaselineScript::retAddrEntryFromPCOffset(
    uint32_t pcOffset, RetAddrEntry::Kind kind) {
  mozilla::Span<RetAddrEntry> entries = retAddrEntries();
  size_t mid;
  MOZ_ALWAYS_TRUE(ComputeBinarySearchMid(entries, pcOffset, &mid));
  MOZ_ASSERT(mid < entries.size());

  // Search for the first entry for this pc.
  size_t first = mid;
  while (first > 0 && entries[first - 1].pcOffset() == pcOffset) {
    first--;
  }

  // Search for the last entry for this pc.
  size_t last = mid;
  while (last + 1 < entries.size() &&
         entries[last + 1].pcOffset() == pcOffset) {
    last++;
  }

  MOZ_ASSERT(first <= last);
  MOZ_ASSERT(entries[first].pcOffset() == pcOffset);
  MOZ_ASSERT(entries[last].pcOffset() == pcOffset);

  for (size_t i = first; i <= last; i++) {
    const RetAddrEntry& entry = entries[i];
    if (entry.kind() != kind) {
      continue;
    }

#ifdef DEBUG
    // There must be a unique entry for this pcOffset and Kind to ensure our
    // return value is well-defined.
    for (size_t j = i + 1; j <= last; j++) {
      MOZ_ASSERT(entries[j].kind() != kind);
    }
#endif

    return entry;
  }

  MOZ_CRASH("Didn't find RetAddrEntry.");
}

const RetAddrEntry& BaselineScript::prologueRetAddrEntry(
    RetAddrEntry::Kind kind) {
  MOZ_ASSERT(kind == RetAddrEntry::Kind::StackCheck);

  // The prologue entries will always be at a very low offset, so just do a
  // linear search from the beginning.
  for (const RetAddrEntry& entry : retAddrEntries()) {
    if (entry.pcOffset() != 0) {
      break;
    }
    if (entry.kind() == kind) {
      return entry;
    }
  }
  MOZ_CRASH("Didn't find prologue RetAddrEntry.");
}

const RetAddrEntry& BaselineScript::retAddrEntryFromReturnAddress(
    const uint8_t* returnAddr) {
  MOZ_ASSERT(returnAddr > method_->raw());
  MOZ_ASSERT(returnAddr < method_->raw() + method_->instructionsSize());
  CodeOffset offset(returnAddr - method_->raw());
  return retAddrEntryFromReturnOffset(offset);
}

uint8_t* BaselineScript::nativeCodeForOSREntry(uint32_t pcOffset) {
  mozilla::Span<OSREntry> entries = osrEntries();
  size_t mid;
  if (!ComputeBinarySearchMid(entries, pcOffset, &mid)) {
    return nullptr;
  }

  uint32_t nativeOffset = entries[mid].nativeOffset();
  return method_->raw() + nativeOffset;
}

void BaselineScript::computeResumeNativeOffsets(
    JSScript* script, mozilla::Span<const ResumeOffsetEntry> entries) {
  // Translate pcOffset to BaselineScript native address. This may return
  // nullptr if compiler decided code was unreachable.
  auto computeNative = [this, &entries](uint32_t pcOffset) -> uint8_t* {
    size_t mid;
    if (!ComputeBinarySearchMid(entries, pcOffset, &mid)) {
      return nullptr;
    }

    uint32_t nativeOffset = entries[mid].nativeOffset();
    return method_->raw() + nativeOffset;
  };

  mozilla::Span<const uint32_t> pcOffsets = script->resumeOffsets();
  mozilla::Span<uint8_t*> nativeOffsets = resumeEntryList();
  std::transform(pcOffsets.begin(), pcOffsets.end(), nativeOffsets.begin(),
                 computeNative);
}

bool BaselineScript::OSREntryForFrame(JSContext* cx, BaselineFrame* frame,
                                      uint8_t** entry) {
  MOZ_ASSERT(frame->runningInInterpreter());

  JSScript* script = frame->script();
  BaselineScript* baselineScript = script->baselineScript();
  jsbytecode* pc = frame->interpreterPC();
  size_t pcOffset = script->pcToOffset(pc);

  if (baselineScript->superStubsFailed()) {
    *entry = nullptr;
    return true;
  }

  if (MOZ_UNLIKELY(frame->isDebuggee() &&
                   !baselineScript->hasDebugInstrumentation())) {
    // This check is needed in the following corner case. Consider a function h,
    //
    //   function h(x) {
    //      if (!x)
    //        return;
    //      h(false);
    //      for (var i = 0; i < N; i++)
    //         /* do stuff */
    //   }
    //
    // Suppose h is not yet compiled in baseline and is executing in the
    // baseline interpreter. Let this interpreter frame be f_older. The debugger
    // marks f_older as isDebuggee. At the point of the recursive call h(false),
    // h is compiled in baseline without debug instrumentation, pushing a
    // baseline frame f_newer. The debugger never flags f_newer as isDebuggee,
    // and never recompiles h. When the recursive call returns and execution
    // proceeds to the loop, the baseline interpreter attempts to OSR into
    // baseline. Since h is already compiled in baseline, execution jumps
    // directly into baseline code. This is incorrect as h's baseline script
    // does not have debug instrumentation.
    if (!DebugAPI::ensureExecutionObservabilityOfOsrFrame(cx, frame)) {
      return false;
    }
    baselineScript = script->baselineScript();
  }

  if (JSOp(*pc) == JSOp::LoopHead) {
    MOZ_ASSERT(pc > script->code(),
               "Prologue vs OSR cases must not be ambiguous");
    *entry = baselineScript->nativeCodeForOSREntry(pcOffset);
  } else {
    *entry = baselineScript->warmUpCheckPrologueAddr();
  }

  frame->prepareForBaselineInterpreterToJitOSR();
  return true;
}

void BaselineScript::copyRetAddrEntries(const RetAddrEntry* entries) {
  std::copy_n(entries, retAddrEntries().size(), retAddrEntries().data());
}

void BaselineScript::copyOSREntries(const OSREntry* entries) {
  std::copy_n(entries, osrEntries().size(), osrEntries().data());
}

void BaselineScript::copyDebugTrapEntries(const DebugTrapEntry* entries) {
  std::copy_n(entries, debugTrapEntries().size(), debugTrapEntries().data());
}

jsbytecode* BaselineScript::approximatePcForNativeAddress(
    JSScript* script, uint8_t* nativeAddress) {
  MOZ_ASSERT(script->baselineScript() == this);
  MOZ_ASSERT(containsCodeAddress(nativeAddress));

  uint32_t nativeOffset = nativeAddress - method_->raw();

  // Use the RetAddrEntry list (sorted on pc and return address) to look for the
  // first pc that has a return address >= nativeOffset. This isn't perfect but
  // it's a reasonable approximation for the profiler because most non-trivial
  // bytecode ops have a RetAddrEntry.

  for (const RetAddrEntry& entry : retAddrEntries()) {
    uint32_t retOffset = entry.returnOffset().offset();
    if (retOffset >= nativeOffset) {
      return script->offsetToPC(entry.pcOffset());
    }
  }

  // Return the last entry's pc. Every BaselineScript has at least one
  // RetAddrEntry for the prologue stack overflow check.
  MOZ_ASSERT(!retAddrEntries().empty());
  return script->offsetToPC(retAddrEntries().crbegin()->pcOffset());
}

void BaselineScript::toggleDebugTraps(JSScript* script, jsbytecode* pc) {
  MOZ_ASSERT(script->baselineScript() == this);

  // Only scripts compiled for debug mode have toggled calls.
  if (!hasDebugInstrumentation()) {
    return;
  }

  AutoWritableJitCode awjc(method());

  for (const DebugTrapEntry& entry : debugTrapEntries()) {
    jsbytecode* entryPC = script->offsetToPC(entry.pcOffset());

    // If the |pc| argument is non-null we can skip all other bytecode ops.
    if (pc && pc != entryPC) {
      continue;
    }

    bool enabled = DebugAPI::stepModeEnabled(script) ||
                   DebugAPI::hasBreakpointsAt(script, entryPC);

    // Patch the trap.
    CodeLocationLabel label(method(), CodeOffset(entry.nativeOffset()));
    Assembler::ToggleCall(label, enabled);
  }
}

void BaselineScript::setPendingIonCompileTask(JSRuntime* rt, JSScript* script,
                                              IonCompileTask* task) {
  MOZ_ASSERT(script->baselineScript() == this);
  MOZ_ASSERT(task);
  MOZ_ASSERT(!hasPendingIonCompileTask());

  if (script->isIonCompilingOffThread()) {
    script->jitScript()->clearIsIonCompilingOffThread(script);
  }

  pendingIonCompileTask_ = task;
  script->updateJitCodeRaw(rt);
}

void BaselineScript::removePendingIonCompileTask(JSRuntime* rt,
                                                 JSScript* script) {
  MOZ_ASSERT(script->baselineScript() == this);
  MOZ_ASSERT(hasPendingIonCompileTask());

  pendingIonCompileTask_ = nullptr;
  script->updateJitCodeRaw(rt);
}

static void ToggleProfilerInstrumentation(JitCode* code,
                                          uint32_t profilerEnterToggleOffset,
                                          uint32_t profilerExitToggleOffset,
                                          bool enable) {
  CodeLocationLabel enterToggleLocation(code,
                                        CodeOffset(profilerEnterToggleOffset));
  CodeLocationLabel exitToggleLocation(code,
                                       CodeOffset(profilerExitToggleOffset));

  code->setProfilerInstrumented(enable);

  if (enable) {
    Assembler::ToggleToCmp(enterToggleLocation);
    Assembler::ToggleToCmp(exitToggleLocation);
  } else {
    Assembler::ToggleToJmp(enterToggleLocation);
    Assembler::ToggleToJmp(exitToggleLocation);
  }
}

void BaselineScript::toggleProfilerInstrumentation(bool enable) {
  JitSpew(JitSpew_BaselineIC, "  toggling profiling %s for BaselineScript %p",
          enable ? "on" : "off", this);

  ToggleProfilerInstrumentation(method_, profilerEnterToggleOffset_,
                                profilerExitToggleOffset_, enable);
}

void BaselineCache::toggleProfilerInstrumentation(bool enable) {
  for (auto iter = entries_.iter(); !iter.done(); iter.next()) {
    const Entry& entry = *iter.get();
    if (entry.code->isProfilerInstrumented() != enable) {
      AutoWritableJitCode awjc(entry.code);
      ToggleProfilerInstrumentation(entry.code,
                                    entry.metadata.profilerEnterToggleOffset,
                                    entry.metadata.profilerExitToggleOffset,
                                    enable);
    }
  }
}

void BaselineInterpreter::toggleProfilerInstrumentation(bool enable) {
  if (!IsBaselineInterpreterEnabled()) {
    return;
  }

  AutoWritableJitCode awjc(code_);
  ToggleProfilerInstrumentation(code_, metadata_.profilerEnterToggleOffset,
                                metadata_.profilerExitToggleOffset, enable);
}

void BaselineInterpreter::toggleDebuggerInstrumentation(bool enable) {
  if (!IsBaselineInterpreterEnabled()) {
    return;
  }

  AutoWritableJitCode awjc(code_);

  // Toggle jumps for debugger instrumentation.
  for (uint32_t offset : metadata_.debugInstrumentationOffsets) {
    CodeLocationLabel label(code_, CodeOffset(offset));
    if (enable) {
      Assembler::ToggleToCmp(label);
    } else {
      Assembler::ToggleToJmp(label);
    }
  }

  // Toggle DebugTrapHandler calls.

  uint8_t* debugTrapHandler = codeAtOffset(metadata_.debugTrapHandlerOffset);

  for (uint32_t offset : metadata_.debugTrapOffsets) {
    uint8_t* trap = codeAtOffset(offset);
    if (enable) {
      MacroAssembler::patchNopToCall(trap, debugTrapHandler);
    } else {
      MacroAssembler::patchCallToNop(trap);
    }
  }
}

void BaselineInterpreter::toggleCodeCoverageInstrumentationUnchecked(
    bool enable) {
  if (!IsBaselineInterpreterEnabled()) {
    return;
  }

  AutoWritableJitCode awjc(code_);

  for (uint32_t offset : metadata_.codeCoverageOffsets) {
    CodeLocationLabel label(code_, CodeOffset(offset));
    if (enable) {
      Assembler::ToggleToCmp(label);
    } else {
      Assembler::ToggleToJmp(label);
    }
  }
}

void BaselineInterpreter::toggleCodeCoverageInstrumentation(bool enable) {
  if (coverage::IsLCovEnabled()) {
    // Instrumentation is enabled no matter what.
    return;
  }

  toggleCodeCoverageInstrumentationUnchecked(enable);
}

void jit::FinishDiscardBaselineScript(JS::GCContext* gcx, JSScript* script) {
  MOZ_ASSERT(script->hasBaselineScript());
  MOZ_ASSERT(!script->jitScript()->icScript()->active());

  BaselineScript* baseline =
      script->jitScript()->clearBaselineScript(gcx, script);
  BaselineScript::Destroy(gcx, baseline);
}

void jit::AddSizeOfBaselineData(JSScript* script,
                                mozilla::MallocSizeOf mallocSizeOf,
                                size_t* data) {
  if (script->hasBaselineScript()) {
    script->baselineScript()->addSizeOfIncludingThis(mallocSizeOf, data);
  }
}

// Baseline scripts compiled while the profiler was disabled don't have a
// JitcodeGlobalTable entry. Register one so the profiler can resolve frames
// for baseline code that is still on the stack. This is best-effort: on
// failure the sampler simply won't resolve frames for this code.
static void EnsureBaselineJitcodeGlobalEntry(JSContext* cx, JSScript* script) {
  JitRuntime* jrt = cx->runtime()->jitRuntime();
  if (!jrt->hasJitcodeGlobalTable()) {
    return;
  }
  JitcodeGlobalTable* table = jrt->getJitcodeGlobalTable();

  JitCode* code = script->baselineScript()->method();
  JitcodeGlobalEntry* existing = table->lookup(code->raw());
  if (existing && existing->jitcode() == code) {
    return;
  }

  if (!AddBaselineJitcodeGlobalEntry(cx, script, code)) {
    cx->recoverFromOutOfMemory();
  }
}

#ifdef ENABLE_JS_AOT
// A copy of image code keeps its layout, so a frame returning into the
// original returns to the same offset in the copy.
struct ImageCodeCopy {
  mozilla::Span<uint8_t> original;
  uint8_t* copy;

  uint8_t* moved(uint8_t* addr) const {
    size_t offset = size_t(addr - original.data());
    return offset < original.size() ? copy + offset : addr;
  }
};

// Like debug mode OSR, frames are visited youngest first, so each baseline
// frame's code is where the frame before it returns.
template <typename CopyForFrame>
static void PatchBaselineFramesForCopies(JSContext* cx,
                                         CopyForFrame copyForFrame) {
  for (ActivationIterator iter(cx); !iter.done(); ++iter) {
    if (!iter->isJit()) {
      continue;
    }
    MOZ_ASSERT(!iter->asJit()->lastProfilingCallSite());
    CommonFrameLayout* prev = nullptr;
    for (OnlyJSJitFrameIter frames(iter); !frames.done(); ++frames) {
      const JSJitFrameIter& frame = frames.frame();
      if (frame.isBaselineJS()) {
        if (const ImageCodeCopy* copy = copyForFrame(frame.baselineFrame())) {
          prev->setReturnAddress(copy->moved(prev->returnAddress()));
        }
      }
      prev = frame.current();
    }
  }
}
#endif

void jit::ToggleBaselineProfiling(JSContext* cx, bool enable) {
  JitRuntime* jrt = cx->runtime()->jitRuntime();
  if (!jrt) {
    return;
  }

  jrt->ensurePatchableBaselineInterpreter(cx);
  jrt->ensurePatchableBaselineScripts(cx);
  jrt->baselineInterpreter().toggleProfilerInstrumentation(enable);
  jrt->baselineCache().toggleProfilerInstrumentation(enable);

  for (ZonesIter zone(cx->runtime(), SkipAtoms); !zone.done(); zone.next()) {
    if (!zone->jitZone()) {
      continue;
    }
    zone->jitZone()->forEachJitScript([&](jit::JitScript* jitScript) {
      JSScript* script = jitScript->owningScript();
      if (enable) {
        jitScript->ensureProfileString(cx, script);
        jitScript->ensureProfilerScriptSource(cx, script);
      }
      if (script->hasBaselineScript()) {
        if (enable) {
          EnsureBaselineJitcodeGlobalEntry(cx, script);
        }
        BaselineScript* baselineScript = script->baselineScript();
        if (baselineScript->isProfilerInstrumentationOn() != enable) {
          AutoWritableJitCode awjc(baselineScript->method());
          baselineScript->toggleProfilerInstrumentation(enable);
        }
      }
    });
  }
}

void BaselineInterpreter::init(JitCode* code,
                               BaselineInterpreterMetadata&& metadata) {
  code_ = code;
  metadata_ = std::move(metadata);
}

uint8_t* BaselineInterpreter::retAddrForIC(JSOp op) const {
  for (const auto& entry : metadata_.icReturnOffsets) {
    if (entry.op == op) {
      return codeAtOffset(entry.offset);
    }
  }
  MOZ_CRASH("Unexpected op");
}

bool jit::GenerateBaselineInterpreter(JSContext* cx,
                                      BaselineInterpreter& interpreter) {
  if (IsBaselineInterpreterEnabled()) {
#ifdef ENABLE_JS_AOT
    if (InstallAOTBaselineInterpreter(cx, interpreter)) {
      return true;
    }
    if (cx->isExceptionPending()) {
      return false;
    }
#endif

    TempAllocator temp(&cx->tempLifoAlloc());
    StackMacroAssembler masm(cx, temp);
    BaselineInterpreterGenerator generator(cx, temp, masm);
    return generator.generate(cx, interpreter);
  }

  return true;
}

void JitRuntime::ensurePatchableBaselineInterpreter(JSContext* cx) {
  if (!IsBaselineInterpreterEnabled() ||
      !baselineInterpreter_.code()->isImageCode()) {
    return;
  }

#ifdef ENABLE_JS_AOT
  // Image code is shared by every runtime in the process, so instrumenting it
  // means installing this runtime its own copy.
  AutoAllocInAtomsZone az(cx);
  mozilla::Maybe<JitContext> jctx;
  if (!MaybeGetJitContext()) {
    jctx.emplace(cx);
  }
  mozilla::Span<uint8_t> original(
      baselineInterpreter_.codeRaw(),
      baselineInterpreter_.code()->instructionsSize());
  AutoEnterOOMUnsafeRegion oomUnsafe;
  if (!InstallAOTBaselineInterpreterCopy(cx, baselineInterpreter_)) {
    oomUnsafe.crash("ensurePatchableBaselineInterpreter");
  }
  const ImageCodeCopy interpCopy = {.original = original,
                                    .copy = baselineInterpreter_.codeRaw()};
  PatchBaselineFramesForCopies(cx, [&](BaselineFrame* frame) {
    return frame->runningInInterpreter() ? &interpCopy : nullptr;
  });

  runtimeIndirectionTable_.setPointer(
      RITSlot::InterpretOp, baselineInterpreter_.interpretOpAddr().value);

  JSRuntime* rt = cx->runtime();
  MOZ_ASSERT(rt->numDebuggeeRealms() == 0);
  for (ZonesIter zone(rt, SkipAtoms); !zone.done(); zone.next()) {
    if (JitZone* jitZone = zone->jitZone()) {
      jitZone->forEachJitScript([&](JitScript* jitScript) {
        jitScript->owningScript()->updateJitCodeRaw(rt);
      });
    }
  }
#endif
}

void JitRuntime::ensurePatchableBaselineScripts(JSContext* cx) {
#ifdef ENABLE_JS_AOT
  // Like the interpreter, a script running image code needs a copy of its
  // own before its instrumentation can be patched.
  Vector<std::pair<BaselineScript*, ImageCodeCopy>, 0, SystemAllocPolicy>
      copies;
  AutoEnterOOMUnsafeRegion oomUnsafe;
  for (ZonesIter zone(cx->runtime(), SkipAtoms); !zone.done(); zone.next()) {
    if (!zone->jitZone()) {
      continue;
    }
    zone->jitZone()->forEachJitScript([&](JitScript* jitScript) {
      JSScript* script = jitScript->owningScript();
      if (!script->hasBaselineScript()) {
        return;
      }
      BaselineScript* baselineScript = script->baselineScript();
      JitCode* code = baselineScript->method();
      if (!code->isImageCode()) {
        return;
      }
      mozilla::Span<uint8_t> original(code->raw(), code->instructionsSize());
      if (!InstallAOTBaselineScriptCopy(cx, script) ||
          !copies.emplaceBack(
              baselineScript,
              ImageCodeCopy{.original = original,
                            .copy = baselineScript->method()->raw()})) {
        oomUnsafe.crash("ensurePatchableBaselineScripts");
      }
    });
  }

  PatchBaselineFramesForCopies(
      cx, [&](BaselineFrame* frame) -> const ImageCodeCopy* {
        if (frame->runningInInterpreter()) {
          return nullptr;
        }
        for (const auto& [baselineScript, copy] : copies) {
          if (frame->script()->baselineScript() == baselineScript) {
            return &copy;
          }
        }
        return nullptr;
      });
#endif
}
