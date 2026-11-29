/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifdef ENABLE_JS_AOT

#  include "jit/AOTInstaller.h"

#  include "mozilla/ScopeExit.h"

#  include "jit/AOT.h"
#  include "jit/AOTImage.h"
#  include "jit/AOTImageGenerated.h"
#  include "jit/BaselineCodeGen.h"
#  include "jit/BaselineIC.h"
#  include "jit/BaselineJIT.h"
#  include "jit/CacheIRCompiler.h"
#  include "jit/Ion.h"
#  include "jit/IonOptimizationLevels.h"
#  include "jit/JitCode.h"
#  include "jit/JitcodeMap.h"
#  include "jit/JitOptions.h"
#  include "jit/JitRuntime.h"
#  include "jit/JitScript.h"
#  include "jit/JitSpewer.h"
#  include "jit/JitZone.h"
#  include "jit/Linker.h"
#  include "jit/x86-shared/Patching-x86-shared.h"
#  include "vm/BytecodeIterator.h"
#  include "vm/BytecodeLocation.h"
#  include "vm/CodeCoverage.h"
#  include "vm/GeckoProfiler.h"
#  include "vm/JSContext.h"
#  include "vm/JSScript.h"
#  include "vm/Realm.h"
#  include "vm/Scope.h"
#  include "vm/SharedStencil.h"

#  include "jit/JitScript-inl.h"
#  include "jit/MacroAssembler-inl.h"
#  include "vm/BytecodeIterator-inl.h"
#  include "vm/BytecodeLocation-inl.h"
#  include "vm/JSScript-inl.h"
#  include "vm/Realm-inl.h"

namespace js::jit {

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
static mozilla::Maybe<AOTBlobReader> FindAOTArtifact(AOTBlobKind kind,
                                                     uint32_t probeHash,
                                                     const Key& key) {
  if (const AOTImage* image = CompatibleAOTImage()) {
    for (uint32_t i = 0; i < image->blobCount(); i++) {
      auto candidate = image->blobAt(i);
      if (candidate.kind() == kind &&
          candidate.entry()->probeHash == probeHash &&
          key.matches(candidate.key())) {
        return mozilla::Some(candidate);
      }
    }
  }
  return mozilla::Nothing();
}

static bool IsLinkCall(const uint8_t* field) {
  return field[-1] == X86Encoding::OP_CALL_rel32;
}

static mozilla::Maybe<AOTBlobReader> FindAOTArtifactAt(const uint8_t* code) {
  const AOTImage* image = CompatibleAOTImage();
  MOZ_ASSERT(image);
  for (uint32_t i = 0; i < image->blobCount(); i++) {
    auto candidate = image->blobAt(i);
    if (candidate.code().data() == code) {
      return mozilla::Some(candidate);
    }
  }
  return mozilla::Nothing();
}

// Installs code laid out exactly as the artifact's, either the static code
// itself or a copy of it.
static bool InstallBaselineInterpreterCode(JSContext* cx,
                                           BaselineInterpreter& interp,
                                           const AOTBlobReader& reader,
                                           JitCode* code) {
  BaselineInterpreterMetadata md;
  if (!DecodeMetadata_BaselineInterpreter(reader.metadata(), &md)) {
    return false;
  }

  JitRuntime* jrt = cx->runtime()->jitRuntime();
  JitCode* trampoline =
      jrt->generateAOTPreambleTrampoline(cx, code->raw(), AOTInterpPassReg);
  if (!trampoline) {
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

  jrt->aotInterpPreambleTrampoline_ = trampoline;
  interp.init(code, std::move(md));
  return true;
}

bool InstallAOTBaselineInterpreter(JSContext* cx, BaselineInterpreter& interp) {
  MOZ_ASSERT(cx->runtime()->jitRuntime()->aotPolicy().shouldLoad(
      AOTBlobKind::BaselineInterpreter));
  if (cx->runtime()->geckoProfiler().enabled() || coverage::IsLCovEnabled()) {
    return false;
  }

  auto reader = FindAOTArtifact(AOTBlobKind::BaselineInterpreter, 0,
                                AOTEmptyRecord());
  if (!reader) {
    return false;
  }

  auto code = reader->code();
  JitCode* jitCode =
      JitCode::NewStatic(cx, const_cast<uint8_t*>(code.data()),
                         uint32_t(code.size()), CodeKind::Other);
  if (!jitCode || !InstallBaselineInterpreterCode(cx, interp, *reader, jitCode)) {
    return false;
  }

  JitSpew(JitSpew_BaselineAOT,
          "installed baseline interpreter from AOT image: bytes=%zu",
          size_t(code.size()));
  return true;
}

using AOTLinkIslands = Vector<CodeOffset, 0, SystemAllocPolicy>;

// Link sites reach symbols in the binary with a 32 bit displacement, which
// executable memory may be too far away to use. Each one is redirected to an
// island appended to the copy: an address that a lea becomes a load of, or a
// jump that a call lands on.
static bool AppendAOTCodeCopy(MacroAssembler& masm, const AOTBlobReader& reader,
                              AOTLinkIslands& islands) {
  auto code = reader.code();
  if (!masm.appendRawCode(code.data(), code.size()) ||
      !islands.reserve(reader.linkSites().size())) {
    return false;
  }
  for (const AOTLinkSite& site : reader.linkSites()) {
    const uint8_t* field = code.data() + site.codeOffset;
    void* target = X86Encoding::GetRel32Target(
        const_cast<uint8_t*>(field + sizeof(int32_t)));
    if (IsLinkCall(field)) {
      islands.infallibleAppend(CodeOffset(masm.currentOffset()));
      masm.jump(ImmPtr(target));
    } else {
      MOZ_RELEASE_ASSERT(field[-2] == X86Encoding::OP_LEA);
      masm.haltingAlign(sizeof(void*));
      islands.infallibleAppend(CodeOffset(masm.currentOffset()));
      if (!masm.appendRawCode(reinterpret_cast<const uint8_t*>(&target),
                              sizeof(target))) {
        return false;
      }
    }
  }
  return true;
}

static void RelinkAOTCodeCopy(JitCode* copy, const AOTBlobReader& reader,
                              const AOTLinkIslands& islands) {
  for (size_t i = 0; i < islands.length(); i++) {
    uint32_t offset = reader.linkSites()[i].codeOffset;
    uint8_t* field = copy->raw() + offset;
    if (!IsLinkCall(reader.code().data() + offset)) {
      field[-2] = X86Encoding::OP_MOV_GvEv;
    }
    X86Encoding::SetRel32(field + sizeof(int32_t),
                          copy->raw() + islands[i].offset());
  }
}

bool InstallAOTBaselineInterpreterCopy(JSContext* cx,
                                       BaselineInterpreter& interp) {
  auto reader = FindAOTArtifactAt(interp.codeRaw());
  MOZ_RELEASE_ASSERT(reader);

  JitCode* copy;
  {
    TempAllocator temp(&cx->tempLifoAlloc());
    StackMacroAssembler masm(cx, temp);
    AutoCreatedBy acb(masm, "InstallAOTBaselineInterpreterCopy");
    AOTLinkIslands islands;
    if (!AppendAOTCodeCopy(masm, *reader, islands)) {
      return false;
    }
    Linker linker(masm);
    copy = linker.newCode(cx, CodeKind::Other);
    if (!copy) {
      return false;
    }
    RelinkAOTCodeCopy(copy, *reader, islands);
  }
  return InstallBaselineInterpreterCode(cx, interp, *reader, copy);
}

bool InstallAOTBaselineScriptCopy(JSContext* cx, JSScript* script) {
  BaselineScript* baselineScript = script->baselineScript();
  auto reader = FindAOTArtifactAt(baselineScript->method()->raw());
  MOZ_RELEASE_ASSERT(reader);

  AutoRealm ar(cx, script);
  mozilla::Maybe<JitContext> jctx;
  if (!MaybeGetJitContext()) {
    jctx.emplace(cx);
  }
  TempAllocator temp(&cx->tempLifoAlloc());
  StackMacroAssembler masm(cx, temp);
  AutoCreatedBy acb(masm, "InstallAOTBaselineScriptCopy");
  Label start;
  masm.bind(&start);
  AOTLinkIslands islands;
  if (!AppendAOTCodeCopy(masm, *reader, islands)) {
    return false;
  }
  masm.haltingAlign(CodeAlignment);
  CodeOffset preamble(masm.currentOffset());
  masm.movePtr(
      ImmPtr(cx->runtime()->jitRuntime()->aotIndirectionTable().baseAddress()),
      AOTFuncPassReg);
  masm.jump(&start);

  Linker linker(masm);
  JitCode* copy = linker.newCode(cx, CodeKind::Baseline);
  if (!copy) {
    return false;
  }
  RelinkAOTCodeCopy(copy, *reader, islands);
  baselineScript->replaceStaticMethod(copy, copy->raw() + preamble.offset());
  script->updateJitCodeRaw(cx->runtime());
  return true;
}

// Finds the matching baseline function artifact and installs its static code.
// On failure the script remains unchanged.
bool TryInstallAOTBaselineScript(JSContext* cx, JS::HandleScript script) {
  JitRuntime* jrt = cx->runtime()->jitRuntime();
  if (!jrt->aotPolicy().shouldLoad(AOTBlobKind::BaselineFunction) ||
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
  auto reader =
      FindAOTArtifact(AOTBlobKind::BaselineFunction,
                      ComputeBaselineProbeHash(script),
                      EncodeKey_BaselineFunction(key));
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
  if (!DecodeMetadata_BaselineFunction(reader->metadata(), &md)) {
    JitSpew(JitSpew_BaselineAOT,
            "AOT baseline function decode failed for %s:%u",
            script->filename() ? script->filename() : "<null>",
            unsigned(script->lineno()));
    return false;
  }

  auto code = reader->code();
  uint8_t* codeStart = const_cast<uint8_t*>(code.data());
  JitCode* jitCode = JitCode::NewStatic(cx, codeStart, uint32_t(code.size()),
                                        CodeKind::Baseline);
  if (!jitCode) {
    return false;
  }

  if (!EnsureAOTPreambleTrampolineFor(cx, jitCode, AOTFuncPassReg)) {
    return false;
  }
  uint8_t* trampoline =
      cx->runtime()->jitRuntime()->lookupAOTPreambleTrampoline(jitCode->raw());
  MOZ_ASSERT(trampoline);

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
  bs->setMethod(jitCode);
  bs->setAOTPreambleTrampoline(trampoline);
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

  // Register the static baseline code with the profiler so stack walkers can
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

bool InstallAOTICStubs(JSContext* cx, JitZone* jitZone) {
  if (!cx->runtime()->jitRuntime()->aotPolicy().shouldLoad(
          AOTBlobKind::InlineCacheStub)) {
    return true;
  }

  const AOTImage* image = CompatibleAOTImage();
  if (!image) {
    return true;
  }

  for (uint32_t i = 0; i < image->blobCount(); i++) {
    AOTBlobReader reader = image->blobAt(i);
    if (reader.kind() != AOTBlobKind::InlineCacheStub) {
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

}  // namespace js::jit

#endif  // ENABLE_JS_AOT
