/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_AOTInstaller_h
#define jit_AOTInstaller_h

#include "mozilla/Maybe.h"

#include <cstdint>

#include "jstypes.h"

#include "jit/AOTImageFormatGenerated.h"
#include "jit/JitContext.h"
#include "js/RootingAPI.h"
#include "js/TypeDecls.h"

struct JS_PUBLIC_API JSContext;
class JSScript;

namespace js::jit {

class BaselineInterpreter;
enum class CacheKind : uint8_t;
class CacheIRStubInfo;
class CacheIRWriter;
class JitCode;
class JitZone;

// The image holds the interpreter with its instrumentation off, so it is
// neither recorded nor installed while the profiler or code coverage is on.
bool BaselineInterpreterNeedsInstrumentation(JSContext* cx);

// [SMDOC] AOT Installer
// =====================
//
// Incompatible or absent artifacts are cache misses. Strict AOT enforcement
// is handled by callers.
[[nodiscard]] bool InstallAOTBaselineInterpreter(JSContext* cx,
                                                 BaselineInterpreter& interp);

// Replaces the installed image interpreter with a copy in this runtime's
// executable memory, whose instrumentation can be patched. Every offset is
// unchanged.
[[nodiscard]] bool InstallAOTBaselineInterpreterCopy(
    JSContext* cx, BaselineInterpreter& interp);

// Like the interpreter copy, for a script running image baseline code. The
// copy is entered through a preamble of its own.
[[nodiscard]] bool InstallAOTBaselineScriptCopy(JSContext* cx,
                                                JSScript* script);

// The status of a baseline compilation the policy settles without compiling,
// either by installing the image's code or by staying in the interpreter.
mozilla::Maybe<MethodStatus> LoadAOTBaselineScript(
    JSContext* cx, JS::HandleScript script, bool compileDebugInstrumentation);

// The kind of the artifact holding a Baseline CacheIR stub of the kind.
AOTBaselineArtifactKind AOTStubArtifactKind(CacheKind kind);

[[nodiscard]] bool InstallAOTICStubs(JSContext* cx, JitZone* jitZone);

// The image's stub for the writer's CacheIR, provided its stub fields have the
// same types.
JitCode* LookupAOTICStub(JSContext* cx, CacheKind kind,
                         const CacheIRWriter& writer,
                         CacheIRStubInfo** stubInfo);

// Looks up the stub when the policy loads stubs, crashing on a miss when the
// policy fails on misses.
JitCode* LoadAOTICStub(JSContext* cx, CacheKind kind,
                       const CacheIRWriter& writer, CacheIRStubInfo** stubInfo);

// Fast prefilter for baseline function lookups. Colliding scripts are
// disambiguated by exact compilation inputs on the load path.
uint32_t ComputeBaselineProbeHash(JSScript* script);

}  // namespace js::jit

#endif  // jit_AOTInstaller_h
