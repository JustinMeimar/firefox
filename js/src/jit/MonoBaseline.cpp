/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/MonoBaseline.h"

#include "mozilla/EnumeratedRange.h"

#include <algorithm>
#include <bit>
#include <iterator>

#include "gc/Barrier.h"
#include "gc/GC.h"
#include "jit/BaselineCacheIRCompiler.h"
#include "jit/BaselineCodeGen.h"
#include "jit/BaselineFrame.h"
#include "jit/BaselineIC.h"
#include "jit/BaselineJIT.h"
#include "jit/CacheIR.h"
#include "jit/CacheIRCloner.h"
#include "jit/CacheIRCompiler.h"
#include "jit/CacheIRGenerator.h"
#include "jit/CacheIRReader.h"
#include "jit/CacheIRWriter.h"
#include "jit/Invalidation.h"
#include "jit/IonOptimizationLevels.h"
#include "jit/JitcodeMap.h"
#include "jit/JitFrames.h"
#include "jit/JitRuntime.h"
#include "jit/JitScript.h"
#include "jit/JSJitFrameIter.h"
#include "jit/MacroAssembler.h"
#include "jit/MonoTemplates.h"
#include "jit/SharedICHelpers.h"
#include "util/Memory.h"
#include "vm/HelperThreads.h"

#include "jit/JitHints-inl.h"
#include "jit/JitScript-inl.h"
#include "jit/JSJitFrameIter-inl.h"
#include "jit/MacroAssembler-inl.h"
#include "jit/SharedICHelpers-inl.h"
#include "vm/GeckoProfiler-inl.h"
#include "vm/JSScript-inl.h"

using namespace js;
using namespace js::jit;

mozilla::Maybe<MonoOperands> js::jit::MonoOperandsFor(CacheKind kind,
                                                      uint32_t popped) {
  switch (kind) {
    case CacheKind::GetProp:
    case CacheKind::TypeOf:
    case CacheKind::TypeOfEq:
    case CacheKind::ToPropertyKey:
    case CacheKind::GetIterator:
    case CacheKind::OptimizeSpreadCall:
    case CacheKind::OptimizeGetIterator:
    case CacheKind::ToBool:
    case CacheKind::UnaryArith:
      if (popped == 1) {
        return mozilla::Some(MonoOperands::R0);
      }
      break;
    case CacheKind::Compare:
    case CacheKind::GetElem:
    case CacheKind::In:
    case CacheKind::HasOwn:
    case CacheKind::InstanceOf:
    case CacheKind::BinaryArith:
      if (popped == 2) {
        return mozilla::Some(MonoOperands::R0R1);
      }
      break;
    case CacheKind::SetProp:
      if (popped == 1) {
        return mozilla::Some(MonoOperands::SetProp);
      }
      break;
    case CacheKind::SetElem:
      if (popped == 2) {
        return mozilla::Some(MonoOperands::SetElem);
      }
      break;
    case CacheKind::GetPropSuper:
    case CacheKind::GetElemSuper:
    case CacheKind::CheckPrivateField:
    case CacheKind::CloseIter:
      return mozilla::Nothing();
    default:
      break;
  }
  if (popped == 0) {
    return mozilla::Some(MonoOperands::InPlace);
  }
  return mozilla::Nothing();
}

// Ops whose Baseline code reads stub data without a constant form.
static bool CanInlineOp(CacheOp op) {
  switch (op) {
    case CacheOp::AddAndStoreFixedSlot:
    case CacheOp::AddAndStoreDynamicSlot:
    case CacheOp::AllocateAndStoreDynamicSlot:
    case CacheOp::GuardDOMExpandoMissingOrGuardShape:
    case CacheOp::LoadDOMExpandoValueGuardGeneration:
    case CacheOp::HasClassResult:
    case CacheOp::HasShapeResult:
    case CacheOp::NewArrayObjectResult:
    case CacheOp::NewPlainObjectResult:
    case CacheOp::NewFunctionCloneResult:
    case CacheOp::MetaCreateThis:
    case CacheOp::ProxyGetResult:
    case CacheOp::ProxySet:
    case CacheOp::CallNativeGetterResult:
    case CacheOp::CallDOMGetterResult:
    case CacheOp::CallNativeSetter:
    case CacheOp::CallDOMSetter:
      return false;
    default:
      return true;
  }
}

// Scans the CacheIR and fields of the info once for what monomorphic compiles
// need to know about its stubs.
static const CacheIRStubInfo::MonoBaselineCache& ScanStubInfo(
    const CacheIRStubInfo* info) {
  CacheIRStubInfo::MonoBaselineCache& cache = info->monoBaselineCache();
  if (cache.cacheIRScanned) {
    return cache;
  }

  cache.allOpsInlinable = true;
  CacheIRReader reader(info);
  while (reader.more()) {
    CacheOp op = reader.readOp();
    if (cache.allOpsInlinable && !CanInlineOp(op)) {
      cache.allOpsInlinable = false;
      cache.noInlineOp = op;
    }
    switch (op) {
      case CacheOp::CallScriptedFunction:
      case CacheOp::CallBoundScriptedFunction:
      case CacheOp::CallScriptedGetterResult:
      case CacheOp::CallScriptedSetter:
        cache.callsScriptedFunction = true;
        break;
      default:
        break;
    }
    reader.skip(CacheIROpInfos[size_t(op)].argLength);
  }
  cache.knownTypes = ComputeCacheIRKnownTypes(info);

  for (uint32_t field = 0;; field++) {
    StubField::Type type = info->fieldType(field);
    if (type == StubField::Type::Limit) {
      break;
    }
    switch (type) {
      case StubField::Type::ICScript:
        cache.hasICScriptStubField = true;
        break;
      case StubField::Type::JSObject:
      case StubField::Type::WeakObject:
      case StubField::Type::String:
      case StubField::Type::Symbol:
      case StubField::Type::Value:
      case StubField::Type::WeakValue:
        cache.hasStubFieldThatCanBeInNursery = true;
        break;
      default:
        break;
    }
  }

  cache.cacheIRScanned = true;
  return cache;
}

// Whether the stub can be copied: it holds no nursery cell, which would need
// the store buffer to point into the copy, and no ICScript, which trial
// inlining may free. A stub trial inlining may replace is called through the
// IC chain, so the callee gets the ICScript of the replacement and the stub
// counts the calls trial inlining reads.
static bool CanCopyStub(ICCacheIRStub* stub) {
  const CacheIRStubInfo* info = stub->stubInfo();
  const CacheIRStubInfo::MonoBaselineCache& cache = ScanStubInfo(info);
  if (cache.hasICScriptStubField || cache.callsScriptedFunction) {
    return false;
  }
  if (!cache.hasStubFieldThatCanBeInNursery) {
    return true;
  }
  const uint8_t* data = stub->stubDataStart();
  size_t offset = 0;
  for (uint32_t field = 0;; field++) {
    StubField::Type type = info->fieldType(field);
    switch (type) {
      case StubField::Type::Limit:
        return true;
      case StubField::Type::JSObject:
      case StubField::Type::WeakObject:
      case StubField::Type::String:
      case StubField::Type::Symbol: {
        auto* cell =
            reinterpret_cast<gc::Cell*>(info->getStubRawWord(data, offset));
        if (IsInsideNursery(cell)) {
          return false;
        }
        break;
      }
      case StubField::Type::Value:
      case StubField::Type::WeakValue: {
        Value v = Value::fromRawBits(info->getStubRawInt64(data, offset));
        if (v.isGCThing() && IsInsideNursery(v.toGCThing())) {
          return false;
        }
        break;
      }
      default:
        break;
    }
    offset += StubField::sizeInBytes(type);
  }
}

MonoNoInline js::jit::WhyNotInlineMonoStub(const MonoIC& ic, CacheOp* op) {
  if (ic.info->makesGCCalls()) {
    return MonoNoInline::GCCalls;
  }
  if (!ic.stub) {
    return MonoNoInline::NoCopy;
  }
  const CacheIRStubInfo::MonoBaselineCache& cache = ScanStubInfo(ic.info);
  *op = cache.noInlineOp;
  return cache.allOpsInlinable ? MonoNoInline::None : MonoNoInline::Op;
}

// Scripts with monomorphic hints rarely fail their monomorphic code, however
// long they are.
static bool TooLongForMono(JSScript* script) {
  return JitOptions.baselineMonoCapScriptLength &&
         !script->jitScript()->hasMonoHint() &&
         script->length() > JitOptions.baselineMonoMaxScriptLength;
}

// Monomorphic code of a script with a monomorphic hint inlines only the ICs
// that stayed monomorphic before.
static bool IsInlinableMonoIC(JSScript* script, size_t entryIndex) {
  ICScript* icScript = script->jitScript()->icScript();
  return IsMonomorphicIC(icScript, entryIndex) &&
         (!script->jitScript()->hasMonoHint() ||
          icScript->fallbackStub(entryIndex)->state().monoHinted());
}

// Scripts with monomorphic hints kept their monomorphic ICs before, so they
// need only one.
static bool HasMonoICs(JSScript* script) {
  bool mixed = JitOptions.baselineMonoMixed ||
               (JitOptions.baselineMonoMixedHinted &&
                script->jitScript()->hasMonoHint());
  return mixed ? HasInlinableMonoIC(script) : IsMonomorphicScript(script);
}

MonoScriptReason js::jit::MonoReasonFor(JSContext* cx, JSScript* script,
                                        bool compileDebugInstrumentation) {
  if (!JitOptions.baselineMono) {
    return MonoScriptReason::OptionOff;
  }
  if (compileDebugInstrumentation) {
    return MonoScriptReason::Debug;
  }
  if (cx->runtime()->geckoProfiler().enabled()) {
    return MonoScriptReason::Profiler;
  }
  if (script->jitScript()->monoFailed()) {
    return MonoScriptReason::Failed;
  }
  if (IsRealmIndependentBaselineCode(script)) {
    return MonoScriptReason::RealmIndependent;
  }
  if (script->isGenerator()) {
    return MonoScriptReason::Generator;
  }
  if (script->isAsync()) {
    return MonoScriptReason::Async;
  }
  if (TooLongForMono(script)) {
    return MonoScriptReason::TooLong;
  }
  if (!HasMonoICs(script)) {
    return MonoScriptReason::NotMonomorphic;
  }
  return MonoScriptReason::Mono;
}

bool js::jit::CanCompileMonoOffThread() {
#ifdef JS_CODEGEN_X64
  return JitOptions.baselineMonoExitTables && JitOptions.baselineMonoTemplates;
#else
  return false;
#endif
}

static void ReadBarrierWeakFields(const CacheIRStubInfo* info,
                                  const uint8_t* data) {
  size_t offset = 0;
  for (uint32_t i = 0;; i++) {
    StubField::Type type = info->fieldType(i);
    if (type == StubField::Type::Limit) {
      return;
    }
    uintptr_t word = info->getStubRawWord(data, offset);
    switch (type) {
      case StubField::Type::WeakShape:
        gc::ReadBarrier(reinterpret_cast<Shape*>(word));
        break;
      case StubField::Type::WeakObject:
        gc::ReadBarrier(reinterpret_cast<JSObject*>(word));
        break;
      case StubField::Type::WeakBaseScript:
        gc::ReadBarrier(reinterpret_cast<BaseScript*>(word));
        break;
      case StubField::Type::WeakValue:
        gc::ValueReadBarrier(
            Value::fromRawBits(info->getStubRawInt64(data, offset)));
        break;
      default:
        break;
    }
    offset += StubField::sizeInBytes(type);
  }
}

MonoIC* js::jit::TakeMonoICs(JSContext* cx, JSScript* script,
                             LifoAlloc& alloc) {
  ICScript* icScript = script->jitScript()->icScript();
  size_t numICs = icScript->numICEntries();
  LifoAlloc::AutoFallibleScope fallible(&alloc);
  MonoIC* ics = alloc.newArrayUninitialized<MonoIC>(numICs);
  if (!ics) {
    return nullptr;
  }
  Zone* zone = script->zone();
  for (size_t i = 0; i < numICs; i++) {
    MonoIC& ic = ics[i];
    ic = MonoIC{.info = nullptr,
                .stub = nullptr,
                .empty = icScript->icEntry(i).firstStub()->isFallback(),
                .unhinted = false};
    if (!IsMonomorphicIC(icScript, i)) {
      continue;
    }
    if (!IsInlinableMonoIC(script, i)) {
      ic.unhinted = true;
      continue;
    }

    // The stub needs the alloc sites it gets when Baseline compiles.
    jsbytecode* pc = script->offsetToPC(icScript->fallbackStub(i)->pcOffset());
    if (BytecodeOpCanHaveAllocSite(JSOp(*pc))) {
      gc::AutoMarkingLock lock(zone, icScript->markingLock());
      CreateAllocSitesForICChain(script, i, lock);
    }

    ICCacheIRStub* stub = icScript->icEntry(i).firstStub()->toCacheIRStub();
    const CacheIRStubInfo* info = stub->stubInfo();
    ic.info = info;
    if (!CanCopyStub(stub)) {
      continue;
    }

    // The code and copies hold weak edges strongly, so mark them if we are
    // marking.
    if (zone->needsMarkingBarrier()) {
      TraceCacheIRStub(zone->barrierTracer(),
                       reinterpret_cast<MonoStubCopy*>(stub), info);
    }
    ReadBarrierWeakFields(info, stub->stubDataStart());

    void* mem = alloc.alloc(info->stubDataOffset() + info->stubDataSize());
    if (!mem) {
      return nullptr;
    }
    ic.stub = new (mem) ICCacheIRStub(stub->jitCode(), info);
    CopyCacheIRStubData(info, stub->stubDataStart(), ic.stub->stubDataStart());
  }
  return ics;
}

void js::jit::TraceMonoICs(JSTracer* trc, MonoIC* ics, size_t numICs) {
  for (size_t i = 0; i < numICs; i++) {
    ICCacheIRStub* stub = ics[i].stub;
    if (!stub) {
      continue;
    }
    JitCode* code = stub->jitCode();
    TraceManuallyBarrieredEdge(trc, &code, "mono-ic-code");
    TraceCacheIRStub(trc, reinterpret_cast<MonoStubCopy*>(stub),
                     stub->stubInfo());
  }
}

bool js::jit::MonoUnboxesValues() {
#ifdef JS_CODEGEN_X64
  return JitOptions.baselineMonoUnboxed && JitOptions.baselineMonoExitTables;
#else
  return false;
#endif
}

bool js::jit::MonoInputUnboxed(size_t input, JSValueType type) {
  if (input >= 2 || !MonoUnboxesValues()) {
    return false;
  }
  switch (type) {
    case JSVAL_TYPE_INT32:
    case JSVAL_TYPE_BOOLEAN:
    case JSVAL_TYPE_OBJECT:
    case JSVAL_TYPE_STRING:
    case JSVAL_TYPE_SYMBOL:
    case JSVAL_TYPE_BIGINT:
      return true;
    default:
      return false;
  }
}

Register js::jit::MonoUnboxedInputReg(size_t input) {
#ifdef JS_CODEGEN_X64
  static constexpr Register regs[] = {rax, rdx};
  MOZ_ASSERT(input < std::size(regs));
  return regs[input];
#else
  MOZ_CRASH("Monomorphic code keeps no unboxed values");
#endif
}

mozilla::Span<const Register> js::jit::MonoSlotRegs() {
#ifdef JS_CODEGEN_X64
  static constexpr Register regs[] = {r12, r13, r14, r15};
  return mozilla::Span(regs);
#else
  return {};
#endif
}

bool js::jit::EmitInlinedMonoStub(JSContext* cx, MacroAssembler& masm,
                                  TempAllocator& alloc, ICCacheIRStub* stub,
                                  mozilla::Span<const MonoInput> inputs,
                                  InlinedInputVector& origInputs,
                                  InlinedFailureVector& failures,
                                  GeneralRegisterSet* clobbers) {
  const CacheIRStubInfo* info = stub->stubInfo();
  BaselineCacheIRCompiler compiler(
      cx, alloc, CacheIRSource(info, stub->stubDataStart()), 0, &masm);
  if (!compiler.init(info->kind()) ||
      !compiler.compileInline(inputs, origInputs, failures)) {
    return false;
  }
  *clobbers = compiler.clobberedMonoSlotRegs();
  return true;
}

bool js::jit::EmitInlinedMonoStubWithExitTable(
    JSContext* cx, MacroAssembler& masm, TempAllocator& alloc, JS::Zone* zone,
    ICCacheIRStub* stub, const MonoStubTemplate* templ,
    mozilla::Span<const MonoInput> inputs, CompactBufferWriter& states,
    MonoExitJumpVector& jumps, GeneralRegisterSet* clobbers) {
  if (templ) {
    *clobbers = templ->clobbers();
    return templ->instantiate(masm, zone, stub->stubDataStart(), states, jumps);
  }

  MOZ_ASSERT(cx);
  InlinedInputVector origInputs;
  InlinedFailureVector failures;
  return EmitInlinedMonoStub(cx, masm, alloc, stub, inputs, origInputs,
                             failures, clobbers) &&
         MonoExitTableWriter::encodeStates(masm, origInputs, failures, states,
                                           jumps);
}

const CacheIRKnownTypes& js::jit::MonoStubKnownTypes(
    const CacheIRStubInfo* info) {
  return ScanStubInfo(info).knownTypes;
}

void js::jit::EmitMonoExit(MacroAssembler& masm, MonoOperands operands,
                           uint32_t pcOffset, TrampolinePtr exitTail) {
  Address top(masm.getStackPointer(), 0);
  switch (operands) {
    case MonoOperands::InPlace:
      break;
    case MonoOperands::R0:
      masm.pushValue(R0);
      break;
    case MonoOperands::R0R1:
      masm.pushValue(R0);
      masm.pushValue(R1);
      break;
    case MonoOperands::SetProp:
      masm.storeValue(R0, top);
      masm.pushValue(R1);
      break;
    case MonoOperands::SetElem:
      masm.loadValue(top, R2);
      masm.storeValue(R0, top);
      masm.pushValue(R1);
      masm.pushValue(R2);
      break;
    case MonoOperands::Count:
      MOZ_CRASH();
  }
  masm.move32(Imm32(pcOffset), ICStubReg);
  masm.jump(exitTail);
}

MonoStub* MonoStub::New(ICCacheIRStub* stub, TrampolinePtr exit,
                        uint32_t pcOffset) {
  const CacheIRStubInfo* info = stub->stubInfo();
  size_t bytes = offsetOfStub() + info->stubDataOffset() + info->stubDataSize();
  uint8_t* mem = js_pod_malloc<uint8_t>(bytes);
  if (!mem) {
    return nullptr;
  }
  auto* monoStub = new (mem) MonoStub(Exit{exit.value, pcOffset, false});
  auto* copy = new (monoStub->stub()) ICCacheIRStub(stub->jitCode(), info);
  // The stub holds no nursery cells, so its fields need no post barriers,
  // which can't run off thread.
  memcpy(copy->stubDataStart(), stub->stubDataStart(), info->stubDataSize());
  copy->setNext(reinterpret_cast<ICStub*>(&monoStub->exit_));
  return monoStub;
}

void MonoStub::DestroyList(MonoStub* list) {
  while (list) {
    MonoStub* next = list->next_;
    js_free(list);
    list = next;
  }
}

void MonoStub::TraceList(JSTracer* trc, MonoStub* list) {
  for (MonoStub* monoStub = list; monoStub; monoStub = monoStub->next_) {
    if (monoStub->exit_.discarded) {
      continue;
    }
    ICCacheIRStub* stub = monoStub->stub();
    JitCode* code = stub->jitCode();
    TraceManuallyBarrieredEdge(trc, &code, "mono-stub-code");
    TraceCacheIRStub(trc, reinterpret_cast<MonoStubCopy*>(stub),
                     stub->stubInfo());
  }
}

void MonoStub::DiscardList(JSRuntime* rt, MonoStub* list) {
  uint8_t* fail = rt->jitRuntime()->monoStubFail().value;
  for (MonoStub* monoStub = list; monoStub; monoStub = monoStub->next_) {
    monoStub->stub()->setStubCode(fail);
    monoStub->exit_.discarded = true;
  }
}

void js::jit::MaybeRecordMonoHint(JSContext* cx, JSScript* script) {
  if (!cx->runtime()->jitRuntime()->hasJitHintsMap() ||
      script->hasIonScript()) {
    return;
  }
  MonoScriptReason reason = MonoReasonFor(cx, script, script->isDebuggee());
  if (reason != MonoScriptReason::Mono &&
      reason != MonoScriptReason::NotMonomorphic) {
    return;
  }
  JitHintsMap* hints = cx->runtime()->jitRuntime()->getJitHintsMap();
  JitHintsMap::ScriptKey key = hints->getScriptKey(script);
  if (!key || hints->getMonoHint(script)) {
    return;
  }
  ICScript* icScript = script->jitScript()->icScript();
  size_t numICs = icScript->numICEntries();
  JitHintsMap::MonoHint hint;
  hint.numICs = numICs;
  if (!hint.monoICs.appendN(0, (numICs + 31) / 32)) {
    return;
  }
  uint32_t numMonoICs = 0;
  bool allMono = true;
  for (size_t i = 0; i < numICs; i++) {
    if (icScript->icEntry(i).firstStub()->isFallback()) {
      continue;
    }
    if (!IsMonomorphicIC(icScript, i)) {
      allMono = false;
      continue;
    }
    numMonoICs++;
    hint.monoICs[i / 32] |= uint32_t(1) << (i % 32);
    uint32_t count = icScript->fallbackStub(i)->warmUpCountAtLastStub();
    hint.threshold =
        std::max(hint.threshold, count < UINT8_MAX ? count : UINT32_MAX);
  }
  if (!numMonoICs || numMonoICs < JitOptions.baselineMonoMinHintICs ||
      (!allMono && !JitOptions.baselineMonoMixedHinted) ||
      hint.threshold > JitOptions.baselineMonoMaxHintThreshold) {
    return;
  }
  for (size_t i = 0; i < numICs; i++) {
    if (hint.isMonoIC(i)) {
      icScript->fallbackStub(i)->state().setMonoHinted();
    }
  }
  uint32_t threshold = hint.threshold;
  hints->recordMonoHint(key, std::move(hint));
  LogMonoHint(script, numMonoICs, threshold, hints->numMonoHints());
}

void js::jit::RecordMonoICMiss(BaselineFrame* frame, ICFallbackStub* stub) {
  stub->state().clearMonoHinted();
  JSContext* cx = TlsContext.get();
  ICScript* icScript = frame->icScript();
  if (icScript->isInlined() || !cx->runtime()->jitRuntime()->hasJitHintsMap()) {
    return;
  }
  size_t icIndex = icScript->icEntryForStub(stub) - icScript->icEntries();
  cx->runtime()->jitRuntime()->getJitHintsMap()->recordMonoICMiss(
      frame->script(), icIndex);
}

void js::jit::DiscardMonoStubs(JSRuntime* rt, JSScript* script) {
  BaselineScript* baselineScript = script->baselineScript();
  MOZ_ASSERT(baselineScript->isMono());
  if (baselineScript->monoStatsId()) {
    LogMonoScriptEvent("invalidate", script, baselineScript);
  }
  baselineScript->discardMonoStubs(rt);
  if (!baselineScript->monoFailed()) {
    baselineScript->setMonoFailed();
    script->updateJitCodeRaw(rt);
  }
}

bool js::jit::IsMonomorphicIC(ICScript* icScript, size_t entryIndex) {
  if (icScript->icEntry(entryIndex).firstStub()->isFallback()) {
    return false;
  }
  const ICState& state = icScript->fallbackStub(entryIndex)->state();
  return state.mode() == ICState::Mode::Specialized &&
         state.numOptimizedStubs() == 1 && !state.hasFailures();
}

bool js::jit::IsMonomorphicScript(JSScript* script) {
  ICScript* icScript = script->jitScript()->icScript();
  bool hasStub = false;
  for (size_t i = 0; i < icScript->numICEntries(); i++) {
    if (icScript->icEntry(i).firstStub()->isFallback()) {
      continue;
    }
    if (!IsMonomorphicIC(icScript, i)) {
      return false;
    }
    hasStub = true;
  }
  return hasStub;
}

bool js::jit::HasInlinableMonoIC(JSScript* script) {
  for (size_t i = 0; i < script->jitScript()->numICEntries(); i++) {
    if (IsInlinableMonoIC(script, i)) {
      return true;
    }
  }
  return false;
}

bool js::jit::RunsMonoCode(JSScript* script) {
  if (!JitOptions.baselineMono) {
    return false;
  }
  if (script->hasBaselineScript()) {
    BaselineScript* baselineScript = script->baselineScript();
    return baselineScript->isMono() && !baselineScript->monoFailed();
  }
  return !script->jitScript()->monoFailed() && !TooLongForMono(script) &&
         HasMonoICs(script);
}

static uint8_t* ContinueInInterpreter(BaselineFrame* frame, uint32_t pcOffset) {
  JSContext* cx = TlsContext.get();
  JSScript* script = frame->script();
  JitScript* jitScript = script->jitScript();
  BaselineScript* baselineScript = script->baselineScript();
  MOZ_ASSERT(baselineScript->isMono());

  if (baselineScript->monoStatsId()) {
    LogMonoExit(script, baselineScript, pcOffset);
  }

  if (!baselineScript->monoFailed()) {
    baselineScript->setMonoFailed();
    jitScript->setMonoFailed();
    script->updateJitCodeRaw(cx->runtime());
    if (cx->runtime()->jitRuntime()->hasJitHintsMap()) {
      cx->runtime()->jitRuntime()->getJitHintsMap()->recordMonoFailure(script);
    }
  }
  baselineScript->leaveMonoFrame();

  AutoSuppressProfilerSampling suppressProfilerSampling(cx);
  frame->switchFromJitToInterpreter(cx, script->offsetToPC(pcOffset));
  return cx->runtime()
      ->jitRuntime()
      ->baselineInterpreter()
      .interpretOpAddr()
      .value;
}

uint8_t* js::jit::MonoBaselineExit(BaselineFrame* frame, uint32_t pcOffset) {
  AutoUnsafeCallWithABI unsafe;
  return ContinueInInterpreter(frame, pcOffset);
}

MonoExitTable* MonoExitTable::New(mozilla::Span<const uint64_t> constants,
                                  const CompactBufferWriter& sites) {
  size_t bytes =
      sizeof(MonoExitTable) + constants.size() * sizeof(Value) + sites.length();
  uint8_t* mem = js_pod_malloc<uint8_t>(bytes);
  if (!mem) {
    return nullptr;
  }
  auto* table = new (mem) MonoExitTable(constants.size(), sites.length());
  for (size_t i = 0; i < constants.size(); i++) {
    table->constants()[i] = Value::fromRawBits(constants[i]);
  }
  if (sites.length() != 0) {
    memcpy(const_cast<uint8_t*>(table->data()), sites.buffer(), sites.length());
  }
  return table;
}

void MonoExitTable::trace(JSTracer* trc) {
  for (uint32_t i = 0; i < numConstants_; i++) {
    TraceManuallyBarrieredEdge(trc, &constants()[i], "mono-exit-constant");
  }
}

void MonoExitTableWriter::writeSite(uint32_t stubOffset, uint32_t pcOffset,
                                    uint32_t drop, uint32_t numValues) {
  MOZ_ASSERT(stubOffset > lastStubOffset_);
  MOZ_ASSERT(drop <= 1);
  MOZ_RELEASE_ASSERT(numValues <= MonoExitMaxValues);
  sites_.writeUnsigned(stubOffset - lastStubOffset_);
  lastStubOffset_ = stubOffset;
  sites_.writeUnsigned(pcOffset);
  sites_.writeByte(drop);
  sites_.writeByte(numValues);
}

void MonoExitTableWriter::writeValue(MonoExitValue kind, uint32_t index) {
  MOZ_ASSERT(kind != MonoExitValue::Constant);
  sites_.writeByte(uint32_t(kind));
  if (kind != MonoExitValue::This) {
    sites_.writeUnsigned(index);
  }
}

bool MonoExitTableWriter::writeConstant(const Value& value) {
  sites_.writeByte(uint32_t(MonoExitValue::Constant));
  sites_.writeUnsigned(constants_.length());
  return constants_.append(value.asRawBits());
}

static void WriteOperandLocation(CompactBufferWriter& writer,
                                 const OperandLocation& loc) {
  writer.writeByte(uint32_t(loc.kind()));
  switch (loc.kind()) {
    case OperandLocation::ValueReg:
#ifdef JS_PUNBOX64
      writer.writeByte(loc.valueReg().valueReg().code());
      return;
#else
      break;
#endif
    case OperandLocation::PayloadReg:
      writer.writeByte(loc.payloadReg().code());
      writer.writeByte(uint32_t(loc.payloadType()));
      return;
    case OperandLocation::PayloadStack:
      writer.writeUnsigned(loc.payloadStack());
      writer.writeByte(uint32_t(loc.payloadType()));
      return;
    case OperandLocation::ValueStack:
      writer.writeUnsigned(loc.valueStack());
      return;
    case OperandLocation::BaselineFrame:
      writer.writeUnsigned(loc.baselineFrameSlot().slot());
      return;
    case OperandLocation::Uninitialized:
    case OperandLocation::DoubleReg:
    case OperandLocation::Constant:
      break;
  }
  MOZ_CRASH("Unexpected location of an inline stub input");
}

bool MonoExitTableWriter::encodeStates(
    MacroAssembler& masm, mozilla::Span<const OperandLocation> origInputs,
    mozilla::Span<FailurePath> failures, CompactBufferWriter& states,
    MonoExitJumpVector& jumps) {
#ifdef JS_CODEGEN_X64
  // The failure leaving the inputs in each state, but the first.
  Vector<const FailurePath*, 4, SystemAllocPolicy> stateFailures;
  Vector<uint32_t, 8, SystemAllocPolicy> stateOfFailure;
  if (!stateFailures.append(nullptr)) {
    return false;
  }
  for (const FailurePath& failure : failures) {
    uint32_t state = 0;
    if (failure.needsRestore(origInputs)) {
      state = 1;
      while (state < stateFailures.length() &&
             !stateFailures[state]->canShareFailurePath(failure)) {
        state++;
      }
      if (state == stateFailures.length() && !stateFailures.append(&failure)) {
        return false;
      }
    }
    if (!stateOfFailure.append(state)) {
      return false;
    }
  }

  MOZ_ASSERT(origInputs.size() <= MonoMaxStackInputs);
  states.writeByte(origInputs.size());
  states.writeByte(stateFailures.length());
  for (uint32_t state = 0; state < stateFailures.length(); state++) {
    size_t jumpsStart = jumps.length();
    bool ok = true;
    for (size_t i = 0; i < failures.size(); i++) {
      if (stateOfFailure[i] == state) {
        masm.forEachLabelUse(failures[i].labelUnchecked(),
                             [&](uint32_t offset) {
                               ok &= jumps.append(MonoExitJump{offset, state});
                             });
      }
    }
    if (!ok) {
      return false;
    }
    const FailurePath* failure = stateFailures[state];
    states.writeByte(jumps.length() != jumpsStart);
    states.writeUnsigned(failure ? failure->stackPushed() : 0);
    for (size_t i = 0; i < origInputs.size(); i++) {
      WriteOperandLocation(states, failure ? failure->input(i) : origInputs[i]);
    }
  }
  return !states.oom();
#else
  MOZ_CRASH("Monomorphic exit tables are x64 only");
#endif
}

void MonoExitTableWriter::writeStates(mozilla::Maybe<uint32_t> callsOffset,
                                      mozilla::Span<const uint8_t> states) {
  if (callsOffset) {
    MOZ_ASSERT(*callsOffset > lastCallsOffset_);
    sites_.writeUnsigned(*callsOffset - lastCallsOffset_);
    lastCallsOffset_ = *callsOffset;
  } else {
    sites_.writeUnsigned(0);
  }
  sites_.writeBytes(states.data(), states.size());
}

MonoExitTable* MonoExitTableWriter::finish() {
  if (oom()) {
    return nullptr;
  }
  return MonoExitTable::New(constants_, sites_);
}

namespace {

struct MonoExitInput {
  OperandLocation::Kind kind;
  uint32_t reg;
  uint32_t offset;
  JSValueType type;
};

struct MonoExitValueSource {
  MonoExitValue kind;
  uint32_t index;
};

// An exit decoded from the exit table.
struct MonoExit {
  uint32_t pcOffset;
  uint32_t drop;
  uint32_t numValues;
  MonoExitValueSource values[MonoExitMaxValues];
  uint32_t stackPushed;
  MonoExitInput inputs[MonoMaxStackInputs];
};

}  // namespace

static MonoExitInput ReadOperandLocation(CompactBufferReader& reader) {
  MonoExitInput input{};
  input.kind = OperandLocation::Kind(reader.readByte());
  switch (input.kind) {
    case OperandLocation::ValueReg:
      input.reg = reader.readByte();
      break;
    case OperandLocation::PayloadReg:
      input.reg = reader.readByte();
      input.type = JSValueType(reader.readByte());
      break;
    case OperandLocation::PayloadStack:
      input.offset = reader.readUnsigned();
      input.type = JSValueType(reader.readByte());
      break;
    case OperandLocation::ValueStack:
    case OperandLocation::BaselineFrame:
      input.offset = reader.readUnsigned();
      break;
    default:
      MOZ_CRASH("Unexpected location of an inline stub input");
  }
  return input;
}

// Finds the exit whose call returns to the code offset.
static MonoExit FindMonoExit(MonoExitTable* table, uint32_t returnOffset) {
  CompactBufferReader reader(table->dataStart(), table->dataEnd());
  uint32_t stubOffset = 0;
  uint32_t callsOffset = 0;
  while (reader.more()) {
    MonoExit exit;
    stubOffset += reader.readUnsigned();
    exit.pcOffset = reader.readUnsigned();
    exit.drop = reader.readByte();
    exit.numValues = reader.readByte();
    for (uint32_t i = 0; i < exit.numValues; i++) {
      MonoExitValueSource& value = exit.values[i];
      value.kind = MonoExitValue(reader.readByte());
      value.index =
          value.kind == MonoExitValue::This ? 0 : reader.readUnsigned();
    }
    callsOffset += reader.readUnsigned();
    uint32_t callReturnOffset = callsOffset;
    uint32_t numInputs = reader.readByte();
    uint32_t numStates = reader.readByte();
    MOZ_RELEASE_ASSERT(numInputs <= MonoMaxStackInputs);
    for (uint32_t state = 0; state < numStates; state++) {
      bool hasCall = reader.readByte();
      exit.stackPushed = reader.readUnsigned();
      for (uint32_t i = 0; i < numInputs; i++) {
        exit.inputs[i] = ReadOperandLocation(reader);
      }
      if (hasCall) {
        callReturnOffset += Assembler::PatchWrite_NearCallSize();
      }
      // The nop of a discarded stub calls the trampoline before the stub ran,
      // with its inputs where they are in the first state.
      bool discarded = state == 0 && returnOffset == stubOffset;
      if (discarded || (hasCall && returnOffset == callReturnOffset)) {
        return exit;
      }
    }
  }
  MOZ_CRASH("No monomorphic exit for the return address");
}

static Value BoxPayload(JSValueType type, uintptr_t payload) {
  switch (type) {
    case JSVAL_TYPE_INT32:
      return Int32Value(int32_t(payload));
    case JSVAL_TYPE_BOOLEAN:
      return BooleanValue(payload & 1);
    case JSVAL_TYPE_OBJECT:
      return ObjectValue(*reinterpret_cast<JSObject*>(payload));
    case JSVAL_TYPE_STRING:
      return StringValue(reinterpret_cast<JSString*>(payload));
    case JSVAL_TYPE_SYMBOL:
      return SymbolValue(reinterpret_cast<JS::Symbol*>(payload));
    case JSVAL_TYPE_BIGINT:
      return BigIntValue(reinterpret_cast<JS::BigInt*>(payload));
    default:
      MOZ_CRASH("Unexpected type of an unboxed input");
  }
}

static Value ReadMonoExitInput(const MonoExitInput& input, uintptr_t* regs,
                               uint8_t* stackTop) {
  switch (input.kind) {
    case OperandLocation::ValueReg:
      return Value::fromRawBits(regs[input.reg]);
    case OperandLocation::PayloadReg:
      return BoxPayload(input.type, regs[input.reg]);
    case OperandLocation::PayloadStack:
      return BoxPayload(input.type,
                        *reinterpret_cast<uintptr_t*>(stackTop - input.offset));
    case OperandLocation::ValueStack:
      return *reinterpret_cast<Value*>(stackTop - input.offset);
    case OperandLocation::BaselineFrame:
      return reinterpret_cast<Value*>(stackTop)[input.offset];
    default:
      MOZ_CRASH("Unexpected location of an inline stub input");
  }
}

uint8_t* js::jit::MonoBailout(BaselineFrame* frame, uintptr_t* regs) {
#ifdef JS_CODEGEN_X64
  AutoUnsafeCallWithABI unsafe;
  BaselineScript* baselineScript = frame->script()->baselineScript();
  MOZ_ASSERT(baselineScript->monoExitTable());

  uint8_t* returnAddress = reinterpret_cast<uint8_t*>(regs[Registers::Total]);
  uint32_t returnOffset = returnAddress - baselineScript->method()->raw();
  MonoExit exit = FindMonoExit(baselineScript->monoExitTable(), returnOffset);

  // The stack as the compiler left it at the op, past what the stub pushed.
  uint8_t* stackTop = reinterpret_cast<uint8_t*>(regs + Registers::Total + 1) +
                      exit.stackPushed;

  Value values[MonoExitMaxValues];
  for (uint32_t i = 0; i < exit.numValues; i++) {
    const MonoExitValueSource& source = exit.values[i];
    switch (source.kind) {
      case MonoExitValue::Input:
        values[i] =
            ReadMonoExitInput(exit.inputs[source.index], regs, stackTop);
        break;
      case MonoExitValue::Local:
        values[i] = *reinterpret_cast<Value*>(
            reinterpret_cast<uint8_t*>(frame) + BaselineFrame::Size() +
            BaselineFrame::reverseOffsetOfLocal(source.index));
        break;
      case MonoExitValue::Arg:
        values[i] = frame->argv()[source.index];
        break;
      case MonoExitValue::This:
        values[i] = frame->thisArgument();
        break;
      case MonoExitValue::Register:
        values[i] = Value::fromRawBits(regs[source.index]);
        break;
      case MonoExitValue::Constant:
        values[i] = baselineScript->monoExitTable()->constant(source.index);
        break;
    }
  }

  Value* sp = reinterpret_cast<Value*>(stackTop) + exit.drop;
  for (uint32_t i = 0; i < exit.numValues; i++) {
    *--sp = values[i];
  }
  regs[StackPointer.code()] = uintptr_t(sp);

  return ContinueInInterpreter(frame, exit.pcOffset);
#else
  MOZ_CRASH("Monomorphic exit tables are x64 only");
#endif
}

static void LogDiscardBlocked(JSContext* cx, JSScript* script) {
  BaselineScript* baselineScript = script->baselineScript();
  uint32_t blocked = baselineScript->addMonoDiscardBlocked();
  if (!std::has_single_bit(blocked)) {
    return;
  }
  uint32_t monoFrames = 0;
  uint32_t jitFrames = 0;
  for (JitActivationIterator iter(cx); !iter.done(); ++iter) {
    for (OnlyJSJitFrameIter frames(iter); !frames.done(); ++frames) {
      const JSJitFrameIter& frame = frames.frame();
      if (!frame.isScripted()) {
        continue;
      }
      jitFrames++;
      if (frame.isBaselineJS() && frame.script() == script &&
          !frame.baselineFrame()->runningInInterpreter()) {
        monoFrames++;
      }
    }
  }
  LogMonoDiscardBlocked(script, baselineScript, blocked, monoFrames, jitFrames);
}

static uint32_t CountBaselineCodeFrames(JSContext* cx, JSScript* script) {
  uint32_t count = 0;
  for (JitActivationIterator iter(cx); !iter.done(); ++iter) {
    for (OnlyJSJitFrameIter frames(iter); !frames.done(); ++frames) {
      const JSJitFrameIter& frame = frames.frame();
      if (frame.isBaselineJS() && frame.script() == script &&
          !frame.baselineFrame()->runningInInterpreter()) {
        count++;
      }
    }
  }
  return count;
}

bool js::jit::MaybeDiscardFailedMonoBaseline(JSContext* cx, JSScript* script) {
  BaselineScript* baselineScript = script->baselineScript();
  MOZ_ASSERT(baselineScript->monoFailed());

  // No frame enters the code after it failed, so it is enough to count the
  // frames still running it once and have them count down as they leave.
  if (!baselineScript->monoFramesCounted()) {
    baselineScript->setMonoLiveFrames(CountBaselineCodeFrames(cx, script));
  }
  MOZ_ASSERT(baselineScript->monoLiveFrames() ==
             CountBaselineCodeFrames(cx, script));
  if (baselineScript->monoLiveFrames()) {
    if (baselineScript->monoStatsId()) {
      LogDiscardBlocked(cx, script);
    }
    return false;
  }
  if (script->hasIonScript()) {
    Invalidate(cx, script, /* resetUses = */ false);
  }
  CancelOffThreadIonCompile(script);
  if (baselineScript->monoStatsId()) {
    LogMonoScriptEvent("discard", script, baselineScript);
  }
  BaselineScript* cleared =
      script->jitScript()->clearBaselineScript(cx->gcContext(), script);
  MOZ_ASSERT(cleared == baselineScript);
  BaselineScript::Destroy(cx->gcContext(), cleared);
  return true;
}

void js::jit::ScheduleMonoRecompile(JSScript* script, uint32_t threshold) {
  JitScript* jitScript = script->jitScript();
  if (threshold <= jitScript->warmUpCount() ||
      threshold >= jitScript->ionThreshold()) {
    return;
  }
  jitScript->setIonThreshold(threshold);
  jitScript->setMonoRecompilePending(true);
}

bool js::jit::MaybeRecompileMono(JSContext* cx, HandleScript script) {
  JitScript* jitScript = script->jitScript();
  MOZ_ASSERT(jitScript->monoRecompilePending());
  jitScript->setMonoRecompilePending(false);
  jitScript->setIonThreshold(
      OptimizationInfo::baseWarmUpThresholdForScript(cx, script));
  if (jitScript->monoRecompiling() || !script->hasBaselineScript() ||
      script->baselineScript()->isMono()) {
    return true;
  }

  // ICs that attached stubs in the later half of the warm-up may still be
  // attaching their first ones, so wait as long again. The hint of a script
  // already names the ICs to inline, and if none of them has a stub yet it
  // waits as long again too.
  uint32_t warmUp = jitScript->warmUpCount();
  bool hinted = jitScript->hasMonoHint();
  if (!hinted && jitScript->warmUpCountAtLastICStub() > warmUp / 2) {
    ScheduleMonoRecompile(script, 2 * warmUp);
    return true;
  }
  MonoScriptReason reason =
      MonoReasonFor(cx, script, /* compileDebugInstrumentation = */ false);
  if (reason != MonoScriptReason::Mono) {
    if (hinted && reason == MonoScriptReason::NotMonomorphic) {
      ScheduleMonoRecompile(script, 2 * warmUp);
    }
    return true;
  }
  BaselineScript* baselineScript = script->baselineScript();
  if (baselineScript->monoStatsId()) {
    LogMonoScriptEvent("recompile", script, baselineScript);
  }
  return DispatchMonoRecompile(cx, script);
}

bool js::jit::MonoRecompileBlocked(JSContext* cx, JSScript* script) {
  return script->hasBaselineScript() && !script->baselineScript()->isMono() &&
         CountBaselineCodeFrames(cx, script);
}

bool js::jit::PrepareMonoRecompileLink(JSContext* cx, JSScript* script) {
  if (!script->hasBaselineScript()) {
    return false;
  }
  BaselineScript* baselineScript = script->baselineScript();
  if (baselineScript->isMono()) {
    return false;
  }
  const char* dropped = nullptr;
  if (script->isDebuggee() || baselineScript->hasDebugInstrumentation()) {
    dropped = "recompile-dropped-debug";
  } else if (baselineScript->hasPendingIonCompileTask() ||
             script->hasIonScript() || script->isIonCompilingOffThread()) {
    dropped = "recompile-dropped-ion";
  }
  MOZ_ASSERT(!CountBaselineCodeFrames(cx, script));
  if (dropped) {
    if (baselineScript->monoStatsId()) {
      LogMonoScriptEvent(dropped, script, baselineScript);
    }
    return false;
  }
  if (baselineScript->monoStatsId()) {
    LogMonoScriptEvent("replace", script, baselineScript);
  }
  BaselineScript* cleared =
      script->jitScript()->clearBaselineScript(cx->gcContext(), script);
  BaselineScript::Destroy(cx->gcContext(), cleared);
  return true;
}

void JitRuntime::generateMonoStubExits(MacroAssembler& masm) {
  AutoCreatedBy acb(masm, "JitRuntime::generateMonoStubExits");

  // The code of discarded stubs, which fails right away.
  monoStubFailOffset_ = startTrampolineCode(masm);
  EmitStubGuardFailure(masm);

  // Stubs jump to these with the return address of their call on the stack,
  // their inputs restored and the stub register pointing to the exit. Inline
  // stubs jump to the tail with their operands put back and the stub register
  // holding the pc offset.
  Label exit;
  for (size_t i = 0; i < size_t(MonoOperands::Count); i++) {
    monoStubExitOffsets_[MonoOperands(i)] = startTrampolineCode(masm);
#ifndef JS_USE_LINK_REGISTER
    masm.addToStackPtr(Imm32(sizeof(void*)));
#endif
    Address top(masm.getStackPointer(), 0);
    switch (MonoOperands(i)) {
      case MonoOperands::InPlace:
        break;
      case MonoOperands::R0:
        masm.pushValue(R0);
        break;
      case MonoOperands::R0R1:
        masm.pushValue(R0);
        masm.pushValue(R1);
        break;
      case MonoOperands::SetProp:
        masm.storeValue(R0, top);
        masm.pushValue(R1);
        break;
      case MonoOperands::SetElem:
        masm.loadValue(top, R2);
        masm.storeValue(R0, top);
        masm.pushValue(R1);
        masm.pushValue(R2);
        break;
      case MonoOperands::Count:
        MOZ_CRASH();
    }
    masm.load32(Address(ICStubReg, MonoStub::offsetOfExitPcOffset()),
                ICStubReg);
    masm.jump(&exit);
  }

  masm.bind(&exit);
  monoStubExitTailOffset_ = uint32_t(exit.offset());
  AllocatableGeneralRegisterSet regs(GeneralRegisterSet::Volatile());
  regs.takeUnchecked(ICStubReg);
  Register frame = regs.takeAny();
  Register temp = regs.takeAny();

  masm.loadBaselineFramePtr(FramePointer, frame);
  using Fn = uint8_t* (*)(BaselineFrame*, uint32_t);
  masm.setupUnalignedABICall(temp);
  masm.passABIArg(frame);
  masm.passABIArg(ICStubReg);
  masm.callWithABI<Fn, MonoBaselineExit>();
  masm.jump(ReturnReg);

#ifdef JS_CODEGEN_X64
  // The exits of code with an exit table call this, with the return address
  // of the call telling the exit.
  monoBailoutOffset_ = startTrampolineCode(masm);
  masm.subFromStackPtr(Imm32(Registers::Total * sizeof(uintptr_t)));
  for (GeneralRegisterIterator iter(GeneralRegisterSet::All()); iter.more();
       ++iter) {
    Register reg = *iter;
    masm.storePtr(reg, Address(StackPointer, reg.code() * sizeof(uintptr_t)));
  }

  AllocatableGeneralRegisterSet bailoutRegs(GeneralRegisterSet::Volatile());
  Register bailoutFrame = bailoutRegs.takeAny();
  Register bailoutRegsPtr = bailoutRegs.takeAny();
  Register bailoutTemp = bailoutRegs.takeAny();
  masm.moveStackPtrTo(bailoutRegsPtr);
  masm.loadBaselineFramePtr(FramePointer, bailoutFrame);
  using BailoutFn = uint8_t* (*)(BaselineFrame*, uintptr_t*);
  masm.setupUnalignedABICall(bailoutTemp);
  masm.passABIArg(bailoutFrame);
  masm.passABIArg(bailoutRegsPtr);
  masm.callWithABI<BailoutFn, MonoBailout>();
  masm.loadStackPtr(
      Address(StackPointer, StackPointer.code() * sizeof(uintptr_t)));
  masm.jump(ReturnReg);
#endif
}

void JitRuntime::generateMonoThunks(JSContext* cx, MacroAssembler& masm) {
#ifdef JS_CODEGEN_X64
  AutoCreatedBy acb(masm, "JitRuntime::generateMonoThunks");

  LiveRegisterSet volatileRegs{GeneralRegisterSet(Registers::VolatileMask),
                               FloatRegisterSet(FloatRegisters::VolatileMask)};
  Label valuePreBarrier;
  valuePreBarrier.bind(valuePreBarrierOffset_);

  for (MonoThunk thunk : mozilla::MakeEnumeratedRange(MonoThunk::Count)) {
    monoThunkOffsets_[thunk] = startTrampolineCode(masm);

    uint32_t numArgs = thunk == MonoThunk::ElementPostBarrier ? 2 : 1;
    bool hasResult = thunk == MonoThunk::EmulatesUndefined;

    masm.setFramePushed(0);
    auto arg = [&](uint32_t i) {
      return Address(StackPointer, int32_t(masm.framePushed() +
                                           (numArgs - i) * sizeof(uintptr_t)));
    };

    switch (thunk) {
      case MonoThunk::ValuePreBarrier: {
        Label noBarrier;
        masm.Push(PreBarrierReg);
        masm.loadPtr(arg(0), PreBarrierReg);
        masm.branchTestGCThing(Assembler::NotEqual, Address(PreBarrierReg, 0),
                               &noBarrier);
        masm.call(&valuePreBarrier);
        masm.bind(&noBarrier);
        masm.Pop(PreBarrierReg);
        break;
      }
      case MonoThunk::PostBarrier:
      case MonoThunk::ElementPostBarrier: {
        Register obj = rax;
        Register index =
            thunk == MonoThunk::ElementPostBarrier ? rdx : InvalidReg;
        masm.Push(obj);
        masm.loadPtr(arg(0), obj);
        if (index != InvalidReg) {
          masm.Push(index);
          masm.loadPtr(arg(1), index);
        }
        EmitPostWriteBarrierCall(masm, cx->runtime(), obj, index, rcx,
                                 volatileRegs);
        if (index != InvalidReg) {
          masm.Pop(index);
        }
        masm.Pop(obj);
        break;
      }
      case MonoThunk::EmulatesUndefined: {
        Register obj = rax;
        Register result = rcx;
        masm.PushRegsInMask(volatileRegs);
        masm.loadPtr(arg(0), obj);
        using Fn = bool (*)(JSObject* obj);
        masm.setupUnalignedABICall(result);
        masm.passABIArg(obj);
        masm.callWithABI<Fn, js::EmulatesUndefined>();
        masm.storeCallBoolResult(result);
        masm.storePtr(result, arg(0));
        masm.PopRegsInMask(volatileRegs);
        break;
      }
      case MonoThunk::Count:
        MOZ_CRASH();
    }

    MOZ_ASSERT(masm.framePushed() == 0);
    uint32_t popped = hasResult ? numArgs - 1 : numArgs;
    masm.retn(Imm32((1 + popped) * sizeof(uintptr_t)));
  }
#endif
}
