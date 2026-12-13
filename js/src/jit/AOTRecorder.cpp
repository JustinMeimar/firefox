/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/AOTRecorder.h"

#include "mozilla/Result.h"
#include "mozilla/ScopeExit.h"
#include "mozilla/SHA1.h"
#include "mozilla/UniquePtrExtensions.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "frontend/CompilationStencil.h"
#include "gc/Zone.h"
#include "jit/AOTImageGenerated.h"
#include "jit/AOTInstaller.h"
#include "jit/BaselineCacheIRCompiler.h"
#include "jit/BaselineCodeGen.h"
#include "jit/BaselineCompileTask.h"
#include "jit/BaselineJIT.h"
#include "jit/CacheIR.h"
#include "jit/JitCode.h"
#include "jit/JitOptions.h"
#include "jit/JitRuntime.h"
#include "jit/JitScript.h"
#include "jit/JitSpewer.h"
#include "jit/JitZone.h"
#include "jit/Linker.h"
#include "js/ErrorReport.h"
#include "js/Printer.h"
#include "js/Printf.h"
#include "vm/GeckoProfiler.h"
#include "vm/JSAtomUtils.h"
#include "vm/JSContext.h"
#include "vm/JSFunction.h"
#include "vm/JSScript.h"
#include "vm/Runtime.h"

#include "jit/JitScript-inl.h"
#include "vm/JSObject-inl.h"
#include "vm/JSScript-inl.h"
#include "vm/Realm-inl.h"

namespace js::jit {

namespace {

using ArtifactParts = mozilla::Span<const mozilla::Span<const uint8_t>>;
using UniqueFile = mozilla::UniquePtr<FILE, decltype(&fclose)>;

struct ArtifactIOError {
  const char* message;
  int error = 0;
};

bool FileMatches(FILE* file, ArtifactParts parts) {
  uint8_t buffer[4096];
  for (auto part : parts) {
    while (!part.empty()) {
      size_t count = std::min(part.size(), sizeof(buffer));
      if (fread(buffer, 1, count, file) != count ||
          memcmp(buffer, part.data(), count) != 0) {
        return false;
      }
      part = part.From(count);
    }
  }
  return fgetc(file) == EOF && !ferror(file);
}

// Publishes a file holding |parts| unless one already exists. Returns whether
// the published or existing file holds exactly |parts|.
mozilla::Result<bool, ArtifactIOError> PublishArtifact(const char* path,
                                                       ArtifactParts parts) {
  char temporaryPath[PATH_MAX];
  if (size_t(snprintf(temporaryPath, sizeof(temporaryPath), "%s.tmp.XXXXXX",
                      path)) >= sizeof(temporaryPath)) {
    return mozilla::Err(
        ArtifactIOError{"AOT temporary path too long", ENAMETOOLONG});
  }
  mozilla::UniqueFileHandle fd(mkstemp(temporaryPath));
  if (!fd) {
    return mozilla::Err(ArtifactIOError{"AOT record open failed", errno});
  }
  auto cleanup = mozilla::MakeScopeExit([&] { unlink(temporaryPath); });
  UniqueFile file(fdopen(fd.get(), "wb"), fclose);
  if (!file) {
    return mozilla::Err(ArtifactIOError{"AOT record fdopen failed", errno});
  }
  (void)fd.release();

  for (auto part : parts) {
    if (!part.empty() &&
        fwrite(part.data(), 1, part.size(), file.get()) != part.size()) {
      return mozilla::Err(ArtifactIOError{"AOT record write failed", errno});
    }
  }
  if (fclose(file.release()) != 0) {
    return mozilla::Err(ArtifactIOError{"AOT record close failed", errno});
  }

  // Publish complete artifacts without replacing a concurrent writer's file.
  if (link(temporaryPath, path) == 0) {
    return true;
  }
  if (errno != EEXIST) {
    return mozilla::Err(ArtifactIOError{"AOT record link failed", errno});
  }
  UniqueFile existing(fopen(path, "rb"), fclose);
  if (!existing) {
    return mozilla::Err(
        ArtifactIOError{"Cannot read existing AOT artifact", errno});
  }
  return FileMatches(existing.get(), parts);
}

}  // namespace

bool AOTBaselineArtifactRecorder::init(JSContext* cx, const char* dir) {
  directory_.assign(dir);
  if (mkdir(directory_.c_str(), 0755) != 0 && errno != EEXIST) {
    JS_ReportErrorASCII(cx, "AOT record dir mkdir failed: %s: %s",
                        directory_.c_str(), strerror(errno));
    return false;
  }

  auto path = JS_smprintf("%s/context", dir);
  if (!path) {
    ReportOutOfMemory(cx);
    return false;
  }
  AOTContext context = CurrentAOTContext();
  std::array parts = {mozilla::AsBytes(mozilla::Span(&context, 1))};
  auto result = PublishArtifact(path.get(), parts);
  if (result.isErr()) {
    ArtifactIOError error = result.unwrapErr();
    JS_ReportErrorASCII(cx, "%s: %s%s%s", error.message, path.get(),
                        error.error ? ": " : "",
                        error.error ? strerror(error.error) : "");
    return false;
  }
  if (!result.unwrap()) {
    JitSpew(JitSpew_BaselineAOT,
            "AOT corpus was recorded under other JIT options; recording "
            "nothing");
    return true;
  }
  corpusContext_.emplace(context);
  return true;
}

template <typename Key, typename Metadata>
bool AOTBaselineArtifactRecorder::record(JSContext* cx, JitCode* code,
                                         AOTBaselineArtifactKind kind,
                                         uint32_t probeHash, const Key& key,
                                         const Metadata& metadata) {
  // Options can change while running, so the context is checked for each
  // artifact rather than once.
  if (failed_ || corpusContext_ != mozilla::Some(CurrentAOTContext())) {
    return true;
  }

  // The header comes first and the code last.
  std::array<mozilla::Span<const uint8_t>,
             Key::PartCount + Metadata::PartCount + 2>
      parts;
  size_t partCount = 1;
  size_t keySize = 0;
  size_t metadataSize = 0;
  mozilla::SHA1Sum::Hash identity;
  mozilla::SHA1Sum sha;
  // The identity covers the metadata too, as the SuperStub regions a Function
  // holds depend on the recorded workload rather than its key, and each
  // variant is kept.
  key.forEachPart([&](mozilla::Span<const uint8_t> part) {
    parts[partCount++] = part;
    keySize += part.size();
    sha.update(part.data(), part.size());
  });
  metadata.forEachPart([&](mozilla::Span<const uint8_t> part) {
    parts[partCount++] = part;
    metadataSize += part.size();
    sha.update(part.data(), part.size());
  });
  sha.finish(identity);

  char idHex[2 * sizeof(identity) + 1];
  FixedBufferPrinter printer(idHex, sizeof(idHex));
  for (uint8_t byte : identity) {
    printer.printf("%02x", unsigned(byte));
  }
  auto path = JS_smprintf("%s/%s-%s.aotb", directory_.c_str(),
                          AOTBaselineArtifactPrefix(kind), idHex);
  if (!path) {
    if (kind != AOTBaselineArtifactKind::InlineCacheStub &&
        kind != AOTBaselineArtifactKind::SuperStub) {
      ReportOutOfMemory(cx);
    }
    return false;
  }

  // IC attachment forbids exceptions, and debug OSR cannot report an error
  // while rewriting the stack, so the failure is reported after execution.
  auto reportPublicationError = [&](ArtifactIOError error) {
    failed_ = true;
    fprintf(stderr, "%s: %s%s%s\n", error.message, path.get(),
            error.error ? ": " : "", error.error ? strerror(error.error) : "");
  };
  if (keySize > UINT32_MAX || metadataSize > UINT32_MAX) {
    reportPublicationError({"AOT artifact exceeds format limits"});
    return true;
  }

  AOTBaselineArtifactFileHeader hdr = {
      .magic = image::ArtifactFileMagic,
      .version = image::Version,
      .kind = uint32_t(kind),
      .probeHash = probeHash,
      .keySize = uint32_t(keySize),
      .metadataSize = uint32_t(metadataSize),
      .codeSize = uint32_t(code->instructionsSize()),
      .context = CurrentAOTContext(),
  };
  memcpy(hdr.identityHash, identity, sizeof(hdr.identityHash));
  memcpy(hdr.buildIdentity, CurrentAOTBuildIdentity().data(),
         sizeof(hdr.buildIdentity));

  parts[0] = mozilla::AsBytes(mozilla::Span(&hdr, 1));
  parts[partCount++] = {code->raw(), code->instructionsSize()};
  MOZ_ASSERT(partCount == parts.size());
  auto result = PublishArtifact(path.get(), parts);
  if (result.isErr()) {
    reportPublicationError(result.unwrapErr());
  } else if (!result.unwrap()) {
    reportPublicationError({"Conflicting or incomplete AOT artifact"});
  }
  return true;
}

bool AOTBaselineArtifactRecorder::recordInterpreter(
    JSContext* cx, JitCode* code, const BaselineInterpreterMetadata& md) {
  return record(cx, code, AOTBaselineArtifactKind::Interpreter, 0,
                AOTEmptyRecord(), EncodeMetadata_Interpreter(md));
}

bool AOTBaselineArtifactRecorder::recordBaselineFunction(
    JSContext* cx, JitCode* code, const BaselineFunctionKey& key,
    uint32_t probeHash, const BaselineScriptMetadata& md) {
  return record(cx, code, AOTBaselineArtifactKind::Function, probeHash,
                EncodeKey_Function(key), EncodeMetadata_Function(md));
}

bool AOTBaselineArtifactRecorder::recordSelfHostedBaselineCorpus(
    JSContext* cx) {
  if (selfHostedComplete_) {
    return true;
  }

  if (!cx->runtime()->hasSelfHostStencil()) {
    JitSpew(JitSpew_BaselineAOT,
            "AOT self-hosted corpus: no self-host stencil loaded");
    return true;
  }

  JS::RootedVector<JSAtom*> names(cx);
  {
    auto& map = cx->runtime()->selfHostScriptMap.ref();
    if (!names.reserve(map.count())) {
      return false;
    }
    for (auto iter = map.iter(); !iter.done(); iter.next()) {
      names.infallibleAppend(iter.get().key());
    }
  }

  // Self hosted function instantiation must not invoke the allocation metadata
  // builder.
  AutoSuppressAllocationMetadataBuilder suppressMetadata(cx);

  uint32_t compiled = 0;
  uint32_t skipped = 0;
  for (JSAtom* rawAtom : names.get()) {
    Rooted<JSAtom*> atom(cx, rawAtom);
    Rooted<PropertyName*> name(cx, atom->asPropertyName());
    auto indexRange = cx->runtime()->getSelfHostedScriptIndexRange(name);
    if (!indexRange) {
      skipped++;
      continue;
    }

    RootedFunction fun(
        cx, cx->runtime()->selfHostStencil().instantiateSelfHostedLazyFunction(
                cx, cx->runtime()->selfHostStencilInput().atomCache,
                indexRange->start, name));
    if (!fun) {
      skipped++;
      cx->clearPendingException();
      continue;
    }
    if (!cx->runtime()->delazifySelfHostedFunction(cx, name, fun)) {
      skipped++;
      cx->clearPendingException();
      continue;
    }

    // Trigger baseline compilation here so the recorder receives the generated
    // artifact through the normal compilation path.
    Rooted<JSScript*> script(cx, fun->nonLazyScript());
    if (!script || !CanBaselineInterpretScript(script) ||
        !script->canBaselineCompile() || script->hasBaselineScript()) {
      skipped++;
      continue;
    }
    if (!cx->zone()->ensureJitZoneExists(cx)) {
      return false;
    }
    AutoKeepJitScripts keepJitScript(cx);
    if (!script->ensureHasJitScript(cx, keepJitScript)) {
      skipped++;
      cx->clearPendingException();
      continue;
    }

    BaselineOptions options({BaselineOption::ForceMainThreadCompilation});
    MethodStatus status = BaselineCompile(cx, script, options);
    if (status == Method_Error) {
      return false;
    }
    if (status != Method_Compiled ||
        script->baselineScript()->method()->isImageCode() || failed()) {
      skipped++;
      cx->clearPendingException();
      continue;
    }
    compiled++;
  }

  selfHostedComplete_ = true;
  JitSpew(JitSpew_BaselineAOT, "AOT self-hosted corpus: recorded=%u skipped=%u",
          compiled, skipped);
  return true;
}

bool AOTBaselineArtifactRecorder::recordICStub(JSContext* cx, JitCode* code,
                                               const AOTICStubKey& key,
                                               const AOTICStubMetadata& md) {
  return record(cx, code, AOTBaselineArtifactKind::InlineCacheStub, 0,
                EncodeKey_InlineCacheStub(key),
                EncodeMetadata_InlineCacheStub(md));
}

bool AOTBaselineArtifactRecorder::recordSuperStub(
    JSContext* cx, JitCode* code, const AOTICStubKey& key,
    const AOTICStubMetadata& md) {
  return record(cx, code, AOTBaselineArtifactKind::SuperStub, 0,
                EncodeKey_SuperStub(key), EncodeMetadata_SuperStub(md));
}

bool CaptureAOTBaselineInterpreter(JSContext* cx) {
  JitRuntime* jrt = cx->runtime()->jitRuntime();
  if (jrt->baselineInterpreter().code()->isImageCode() ||
      !jrt->aotPolicy().shouldCapture(AOTBaselineArtifactKind::Interpreter) ||
      BaselineInterpreterNeedsInstrumentation(cx)) {
    return true;
  }

  TempAllocator temp(&cx->tempLifoAlloc());
  StackMacroAssembler masm(cx, temp, JitCodeSharing::Image);
  BaselineInterpreterGenerator generator(cx, temp, masm);
  BaselineInterpreter interpreter;
  if (!generator.generate(cx, interpreter)) {
    return false;
  }
  JitSpew(JitSpew_BaselineAOT, "blinterp AOT capture ok: bytes=%zu",
          size_t(masm.instructionsSize()));

  AOTBaselineArtifactRecorder* recorder = jrt->aotRecorder();
  return !recorder || recorder->recordInterpreter(cx, interpreter.code(),
                                                  interpreter.metadata());
}

bool CaptureAOTBaselineScript(JSContext* cx, const BaselineSnapshot& snapshot) {
  JitRuntime* jrt = cx->runtime()->jitRuntime();
  JSScript* script = snapshot.script();
  // Code coverage counters are the script's own.
  if (!jrt->aotPolicy().shouldCapture(AOTBaselineArtifactKind::Function) ||
      script->hasScriptCounts()) {
    return true;
  }

  // Debugger traps embed runtime addresses even when disabled, so shared code
  // never has debug instrumentation.
  BaselineSnapshot sharedSnapshot(
      script, snapshot.globalLexical(), snapshot.globalThis(),
      snapshot.baseWarmUpThreshold(), snapshot.isIonCompileable(),
      /* compileDebugInstrumentation = */ false, JitCodeSharing::Image);
  if (!sharedSnapshot.planSuperStubRegions(cx)) {
    return false;
  }
  BaselineFunctionKey key;
  if (!InitBaselineFunctionKey(script, sharedSnapshot.isIonCompileable(),
                               &key)) {
    ReportOutOfMemory(cx);
    return false;
  }

  TempAllocator temp(&cx->tempLifoAlloc());
  StackMacroAssembler masm(cx, temp, sharedSnapshot.sharing());
  BaselineCompiler compiler(temp, CompileRuntime::get(cx->runtime()), masm,
                            &sharedSnapshot);
  if (!compiler.init() || compiler.compileOffThread() != Method_Compiled) {
    ReportOutOfMemory(cx);
    return false;
  }
  JitSpew(JitSpew_BaselineAOT, "baseline func AOT capture ok: %s:%u bytes=%zu",
          script->filename() ? script->filename() : "<null>",
          unsigned(script->lineno()), size_t(masm.instructionsSize()));

  AOTBaselineArtifactRecorder* recorder = jrt->aotRecorder();
  if (!recorder) {
    return true;
  }
  Linker linker(masm);
  JitCode* code = linker.newCode(cx, CodeKind::Baseline);
  if (!code) {
    return false;
  }
  return recorder->recordBaselineFunction(cx, code, key,
                                          ComputeBaselineProbeHash(script),
                                          compiler.extractMetadata());
}

bool CaptureAOTICStub(JSContext* cx, CacheKind kind,
                      const CacheIRWriter& writer, uint32_t stubDataOffset) {
  JitRuntime* jrt = cx->runtime()->jitRuntime();
  if (!jrt->aotPolicy().shouldCapture(AOTStubArtifactKind(kind))) {
    return true;
  }

  TempAllocator temp(&cx->tempLifoAlloc());
  BaselineCacheIRCompiler compiler(cx, temp, writer, stubDataOffset,
                                   JitCodeSharing::Image);
  if (!compiler.init(kind)) {
    return false;
  }
  JitCode* code = compiler.compile();
  if (!code) {
    return false;
  }
  JitSpew(JitSpew_BaselineAOT, "baseline IC AOT capture ok: kind=%s bytes=%zu",
          CacheKindNames[uint8_t(kind)], size_t(code->instructionsSize()));

  AOTBaselineArtifactRecorder* recorder = jrt->aotRecorder();
  if (!recorder) {
    return true;
  }
  Vector<uint8_t, 0, SystemAllocPolicy> fieldTypes;
  if (!fieldTypes.reserve(writer.numStubFields())) {
    return false;
  }
  for (uint32_t i = 0; i < writer.numStubFields(); i++) {
    fieldTypes.infallibleAppend(uint8_t(writer.stubFieldType(i)));
  }
  AOTICStubKey key = {
      .cacheKind = uint8_t(kind),
      .stubDataOffset = uint8_t(stubDataOffset),
      .cacheIRCode = {writer.codeStart(), writer.codeLength()},
      .fieldTypes = fieldTypes,
  };
  AOTICStubMetadata md = {
      .makesGCCalls = compiler.makesGCCalls(),
      .localTracingSlots = code->localTracingSlots(),
  };
  return kind == CacheKind::SuperStub
             ? recorder->recordSuperStub(cx, code, key, md)
             : recorder->recordICStub(cx, code, key, md);
}

}  // namespace js::jit
