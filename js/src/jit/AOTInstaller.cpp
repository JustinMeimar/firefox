/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/AOTInstaller.h"

#include "mozilla/ScopeExit.h"

#include "jit/AOT.h"
#include "jit/AOTImage.h"
#include "jit/AOTImageGenerated.h"
#include "jit/BaselineCodeGen.h"
#include "jit/BaselineIC.h"
#include "jit/BaselineJIT.h"
#include "jit/CacheIRCompiler.h"
#include "jit/Ion.h"
#include "jit/IonOptimizationLevels.h"
#include "jit/JitCode.h"
#include "jit/JitcodeMap.h"
#include "jit/JitOptions.h"
#include "jit/JitRuntime.h"
#include "jit/JitScript.h"
#include "jit/JitSpewer.h"
#include "jit/JitZone.h"
#include "jit/Linker.h"
#include "vm/BytecodeIterator.h"
#include "vm/BytecodeLocation.h"
#include "vm/CodeCoverage.h"
#include "vm/GeckoProfiler.h"
#include "vm/JSContext.h"
#include "vm/JSScript.h"
#include "vm/Realm.h"
#include "vm/Scope.h"
#include "vm/SharedStencil.h"

#include "jit/JitScript-inl.h"
#include "jit/MacroAssembler-inl.h"
#include "vm/BytecodeIterator-inl.h"
#include "vm/BytecodeLocation-inl.h"
#include "vm/JSContext-inl.h"
#include "vm/JSScript-inl.h"
#include "vm/Realm-inl.h"

namespace js::jit {

JitCode* JitCode::NewStatic(JSContext* cx, uint8_t* code, uint32_t codeSize,
                            CodeKind kind) {
  JitCode* codeObj = cx->newCell<JitCode, NoGC>(code, /* bufferSize = */ 0,
                                                /* headerSize = */ 0,
                                                /* pool = */ nullptr, kind);
  if (!codeObj) {
    ReportOutOfMemory(cx);
    return nullptr;
  }
  codeObj->isImageCode_ = true;
  codeObj->insnSize_ = codeSize;
  return codeObj;
}

uint32_t ComputeBaselineProbeHash(JSScript* script) {
  return uint32_t(script->sharedData()->hash());
}

bool InitBaselineFunctionKey(JSScript* script, uint32_t baseWarmUpThreshold,
                             bool ionCompileable, BaselineFunctionKey* key) {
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
    uint32_t threshold = OptimizationInfo::warmUpThresholdForPC(
        script, pc, baseWarmUpThreshold);
    return key->warmUpThresholdDeltas.append(
        int32_t(threshold - baseWarmUpThreshold));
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

// An image recorded under other process wide options serves nothing.
static const AOTImage* CompatibleAOTImage() {
  const AOTImage* image = AOTImage::embedded();
  return image && image->context() == CurrentAOTContext() ? image : nullptr;
}

template <typename Key>
static mozilla::Maybe<AOTBaselineArtifactReader> FindAOTBaselineArtifact(
    AOTBaselineArtifactKind kind, uint32_t probeHash, const Key& key) {
  if (const AOTImage* image = CompatibleAOTImage()) {
    for (uint32_t i = 0; i < image->artifactCount(); i++) {
      auto candidate = image->artifactAt(i);
      if (candidate.kind() == kind &&
          candidate.entry()->probeHash == probeHash &&
          key.matches(candidate.key())) {
        return mozilla::Some(candidate);
      }
    }
  }
  return mozilla::Nothing();
}

// Finds the artifact of code already installed from the image. Options may
// have changed since, so this does not check compatibility.
static mozilla::Maybe<AOTBaselineArtifactReader> FindAOTBaselineArtifactAt(
    const uint8_t* code) {
  const AOTImage* image = AOTImage::embedded();
  MOZ_ASSERT(image);
  for (uint32_t i = 0; i < image->artifactCount(); i++) {
    auto candidate = image->artifactAt(i);
    if (candidate.code().data() == code) {
      return mozilla::Some(candidate);
    }
  }
  return mozilla::Nothing();
}

// Installs code laid out exactly as the artifact's, either the image code
// itself or a copy of it.
static bool InstallBaselineInterpreterCode(
    JSContext* cx, BaselineInterpreter& interp,
    const AOTBaselineArtifactReader& reader, JitCode* code) {
  BaselineInterpreterMetadata md;
  if (!DecodeMetadata_Interpreter(reader.metadata(), &md)) {
    ReportOutOfMemory(cx);
    return false;
  }

  JitRuntime* jrt = cx->runtime()->jitRuntime();
  JitCode* preamble = jrt->generateAOTPreamble(cx, code, AOTInterpPassReg);
  if (!preamble) {
    return false;
  }
  {
    auto profEntry = MakeJitcodeGlobalEntry<BaselineInterpreterEntry>(
        cx, code, code->raw(), code->rawEnd());
    if (!profEntry) {
      return false;
    }
    JitcodeGlobalTable* globalTable = jrt->getJitcodeGlobalTable();
    if (!globalTable->addEntry(std::move(profEntry))) {
      ReportOutOfMemory(cx);
      return false;
    }
    code->setHasBytecodeMap();
  }

  interp.init(code, std::move(md));
  interp.setAOTPreamble(preamble);
  return true;
}

bool InstallAOTBaselineInterpreter(JSContext* cx, BaselineInterpreter& interp) {
  if (!cx->runtime()->jitRuntime()->aotPolicy().shouldLoad(
          AOTBaselineArtifactKind::Interpreter) ||
      cx->runtime()->geckoProfiler().enabled() || coverage::IsLCovEnabled()) {
    return false;
  }

  auto reader = FindAOTBaselineArtifact(AOTBaselineArtifactKind::Interpreter, 0,
                                        AOTEmptyRecord());
  if (!reader) {
    return false;
  }

  auto code = reader->code();
  JitCode* jitCode = JitCode::NewStatic(cx, const_cast<uint8_t*>(code.data()),
                                        uint32_t(code.size()), CodeKind::Other);
  if (!jitCode ||
      !InstallBaselineInterpreterCode(cx, interp, *reader, jitCode)) {
    return false;
  }

  JitSpew(JitSpew_BaselineAOT,
          "installed baseline interpreter from AOT image: bytes=%zu",
          size_t(code.size()));
  return true;
}

bool InstallAOTBaselineInterpreterCopy(JSContext* cx,
                                       BaselineInterpreter& interp) {
  auto reader = FindAOTBaselineArtifactAt(interp.codeRaw());
  MOZ_RELEASE_ASSERT(reader);

  JitCode* copy;
  {
    TempAllocator temp(&cx->tempLifoAlloc());
    StackMacroAssembler masm(cx, temp);
    AutoCreatedBy acb(masm, "InstallAOTBaselineInterpreterCopy");
    auto code = reader->code();
    if (!masm.appendRawCode(code.data(), code.size())) {
      return false;
    }
    Linker linker(masm);
    copy = linker.newCode(cx, CodeKind::Other);
    if (!copy) {
      return false;
    }
  }
  return InstallBaselineInterpreterCode(cx, interp, *reader, copy);
}

bool InstallAOTBaselineScriptCopy(JSContext* cx, JSScript* script) {
  BaselineScript* baselineScript = script->baselineScript();
  JitCode* method = baselineScript->method();

  AutoRealm ar(cx, script);
  mozilla::Maybe<JitContext> jctx;
  if (!MaybeGetJitContext()) {
    jctx.emplace(cx);
  }
  JitCode* copy;
  {
    TempAllocator temp(&cx->tempLifoAlloc());
    StackMacroAssembler masm(cx, temp);
    AutoCreatedBy acb(masm, "InstallAOTBaselineScriptCopy");
    if (!masm.appendRawCode(method->raw(), method->instructionsSize())) {
      return false;
    }
    Linker linker(masm);
    copy = linker.newCode(cx, CodeKind::Baseline);
    if (!copy) {
      return false;
    }
  }
  JitCode* preamble = cx->runtime()->jitRuntime()->generateAOTPreamble(
      cx, copy, AOTFuncPassReg);
  if (!preamble) {
    return false;
  }
  baselineScript->setAOTMethod(copy, preamble);
  script->updateJitCodeRaw(cx->runtime());
  return true;
}

// Finds the matching baseline function artifact and installs its image code.
// On failure the script remains unchanged.
static bool TryInstallAOTBaselineScript(JSContext* cx,
                                        JS::HandleScript script) {
  JitRuntime* jrt = cx->runtime()->jitRuntime();
  if (!jrt->aotPolicy().shouldLoad(AOTBaselineArtifactKind::Function) ||
      jrt->isProfilerInstrumentationEnabled(cx->runtime())) {
    return false;
  }

  uint32_t warmUpThreshold =
      OptimizationInfo::baseWarmUpThresholdForScript(cx, script);
  bool ionCompileable = IsIonEnabled(cx) && CanIonCompileScript(cx, script);
  BaselineFunctionKey key;
  if (!InitBaselineFunctionKey(script, warmUpThreshold, ionCompileable, &key)) {
    ReportOutOfMemory(cx);
    return false;
  }
  auto reader = FindAOTBaselineArtifact(AOTBaselineArtifactKind::Function,
                                        ComputeBaselineProbeHash(script),
                                        EncodeKey_Function(key));
  if (!reader) {
    return false;
  }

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

  BaselineScriptMetadata md;
  if (!DecodeMetadata_Function(reader->metadata(), &md)) {
    ReportOutOfMemory(cx);
    return false;
  }

  auto code = reader->code();
  uint8_t* codeStart = const_cast<uint8_t*>(code.data());
  JitCode* jitCode = JitCode::NewStatic(cx, codeStart, uint32_t(code.size()),
                                        CodeKind::Baseline);
  if (!jitCode) {
    return false;
  }

  JitCode* preamble = cx->runtime()->jitRuntime()->generateAOTPreamble(
      cx, jitCode, AOTFuncPassReg);
  if (!preamble) {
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
  bs->setAOTMethod(jitCode, preamble);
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

  if (md.flags & BaselineScript::HAS_DEBUG_INSTRUMENTATION) {
    bs->setHasDebugInstrumentation();
  }

  // Register the image baseline code with the profiler so stack walkers can
  // associate return addresses with the script.
  JitcodeGlobalTable* globalTable =
      cx->runtime()->jitRuntime()->getJitcodeGlobalTable();
  if (!globalTable->lookup(jitCode->raw())) {
    UniqueChars str = GeckoProfilerRuntime::allocProfileString(cx, script);
    if (!str) {
      return false;
    }
    auto profEntry = MakeJitcodeGlobalEntry<RealmIndependentSharedEntry>(
        cx, jitCode, jitCode->raw(), jitCode->rawEnd(), std::move(str));
    if (!profEntry) {
      return false;
    }
    if (!globalTable->addEntry(std::move(profEntry))) {
      ReportOutOfMemory(cx);
      return false;
    }
    jitCode->setHasBytecodeMap();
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

  JitSpew(JitSpew_BaselineAOT,
          "installed baseline function from AOT image: %s:%u bytes=%zu",
          script->filename() ? script->filename() : "<null>",
          unsigned(script->lineno()), size_t(code.size()));
  return true;
}

mozilla::Maybe<MethodStatus> LoadAOTBaselineScript(
    JSContext* cx, JS::HandleScript script, bool compileDebugInstrumentation) {
  if (!compileDebugInstrumentation) {
    if (TryInstallAOTBaselineScript(cx, script)) {
      return mozilla::Some(Method_Compiled);
    }
    if (cx->isExceptionPending()) {
      return mozilla::Some(Method_Error);
    }
  }
  const AOTPolicy& policy = cx->runtime()->jitRuntime()->aotPolicy();
  if (policy.shouldLoad(AOTBaselineArtifactKind::Function) &&
      policy.missBehavior() == AOTMissBehavior::Fail) {
    MOZ_CRASH("AOT baseline function miss under --aot-enforce");
  }
  if (policy.missBehavior() == AOTMissBehavior::StayInTier) {
    return mozilla::Some(Method_CantCompile);
  }
  return mozilla::Nothing();
}

bool InstallAOTICStubs(JSContext* cx, JitZone* jitZone) {
  if (!cx->runtime()->jitRuntime()->aotPolicy().shouldLoad(
          AOTBaselineArtifactKind::InlineCacheStub)) {
    return true;
  }

  const AOTImage* image = CompatibleAOTImage();
  if (!image) {
    return true;
  }

  for (uint32_t i = 0; i < image->artifactCount(); i++) {
    AOTBaselineArtifactReader reader = image->artifactAt(i);
    if (reader.kind() != AOTBaselineArtifactKind::InlineCacheStub) {
      continue;
    }

    AOTICStubMetadata md;
    MOZ_ALWAYS_TRUE(DecodeKey_InlineCacheStub(reader.key(), &md));
    MOZ_ALWAYS_TRUE(DecodeMetadata_InlineCacheStub(reader.metadata(), &md));

    CacheIRStubInfo* stubInfo = CacheIRStubInfo::NewFromSerialized(
        CacheKind(md.cacheKind), ICStubEngine::Baseline, md.makesGCCalls,
        md.stubDataOffset, md.cacheIRCode.data(), md.cacheIRCode.size(),
        md.fieldTypes.data(), md.fieldTypes.size());
    if (!stubInfo) {
      ReportOutOfMemory(cx);
      return false;
    }

    CacheIRStubKey key(stubInfo);
    CacheIRStubKey::Lookup lookup(CacheKind(md.cacheKind),
                                  ICStubEngine::Baseline, stubInfo->code(),
                                  stubInfo->codeLength());

    auto code = reader.code();
    JitCode* jitCode =
        JitCode::NewStatic(cx, const_cast<uint8_t*>(code.data()),
                           uint32_t(code.size()), CodeKind::Baseline);
    if (!jitCode) {
      return false;
    }
    jitCode->setLocalTracingSlots(md.localTracingSlots);

    if (!jitZone->putBaselineCacheIRStubCode(lookup, key, jitCode)) {
      ReportOutOfMemory(cx);
      return false;
    }
  }
  return true;
}

static bool StubFieldsMatch(const CacheIRStubInfo* stubInfo,
                            const CacheIRWriter& writer) {
  if (stubInfo->stubDataSize() != writer.stubDataSize()) {
    return false;
  }
  uint32_t numFields = writer.numStubFields();
  for (uint32_t i = 0; i < numFields; i++) {
    if (stubInfo->fieldType(i) != writer.stubFieldType(i)) {
      return false;
    }
  }
  return stubInfo->fieldType(numFields) == StubField::Type::Limit;
}

JitCode* LookupAOTICStub(JSContext* cx, CacheKind kind,
                         const CacheIRWriter& writer,
                         CacheIRStubInfo** stubInfo) {
  CacheIRStubKey::Lookup lookup(kind, ICStubEngine::Baseline,
                                writer.codeStart(), writer.codeLength());
  JitZone* atomsJitZone = cx->runtime()->atomsZone()->jitZone();
  JitCode* code = atomsJitZone->getBaselineCacheIRStubCode(lookup, stubInfo);
  if (code && code->isImageCode() && StubFieldsMatch(*stubInfo, writer)) {
    return code;
  }
  *stubInfo = nullptr;
  return nullptr;
}

JitCode* LoadAOTICStub(JSContext* cx, CacheKind kind,
                       const CacheIRWriter& writer,
                       CacheIRStubInfo** stubInfo) {
  const AOTPolicy& policy = cx->runtime()->jitRuntime()->aotPolicy();
  if (!policy.shouldLoad(AOTBaselineArtifactKind::InlineCacheStub)) {
    return nullptr;
  }
  JitCode* code = LookupAOTICStub(cx, kind, writer, stubInfo);
  if (!code && policy.missBehavior() == AOTMissBehavior::Fail) {
    CacheIRStubKey::Lookup lookup(kind, ICStubEngine::Baseline,
                                  writer.codeStart(), writer.codeLength());
    MOZ_CRASH_UNSAFE_PRINTF("AOT IC miss: kind=%s hash=%u",
                            CacheKindNames[uint8_t(kind)],
                            unsigned(CacheIRStubKey::hash(lookup)));
  }
  return code;
}

}  // namespace js::jit
