/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_MonoStats_h
#define jit_MonoStats_h

#include "mozilla/Span.h"

#include <stddef.h>
#include <stdint.h>

#include "js/TypeDecls.h"

namespace js {
namespace jit {

class BaselineScript;
class ICCacheIRStub;
class ICFallbackStub;
class ICScript;

// Diagnostics of Baseline code, for release builds and the browser, in the
// format of the monomorphic Baseline branches so the same analyses read both.
// Each process writes its own files:
//
// JS_MONO_STATS=DIR writes DIR/mono-PID.events, one JSON object per line:
//   init: the JSOp, CacheKind and CacheOp tables the other events index.
//   compile: a Baseline compile, with whether it ran off thread, its code
//     bytes, its codegen and link times, its bytecode and, per IC call, its
//     IC state and whether it calls an IC chain or a SuperStub chain.
//   attach: an IC stub was attached or folded into a folded stub.
//   superstub: an event of a SuperStub region, as JS_SUPERSTUB_LOG has it.
// Stub CacheIR is written as dot-separated ops, each its CacheOp index and,
// after a colon, its argument bytes in hex.
// JS_MONO_CODEMAP=DIR writes DIR/codemap-PID.txt, a line per JIT code range:
//   "ns start bytes kind name", where later lines win over earlier ones.

// What an IC call of Baseline code calls.
enum class MonoICDisposition : uint8_t {
  Chain,
  SuperStub,
};

struct MonoStatsIC {
  uint32_t entryIndex;
  uint32_t pcOffset;
  uint32_t start;
  uint32_t end;
  uint32_t emitNs;
  MonoICDisposition disposition;
};

bool MonoStatsEnabled();
bool MonoCodeMapEnabled();

int64_t MonoStatsNowNs();

void LogMonoCompile(JSScript* script, BaselineScript* baselineScript,
                    bool offThread, int64_t codegenNs, int64_t linkNs,
                    mozilla::Span<const MonoStatsIC> ics);
void LogMonoAttach(JSScript* script, ICScript* icScript,
                   ICFallbackStub* fallback, ICCacheIRStub* stub, bool folded);
void LogMonoSuperStubEvent(JSScript* script, const char* event,
                           uint32_t startOffset, uint32_t a, uint32_t b);

void LogMonoCode(const void* start, size_t bytes, const char* kind,
                 const char* name);

}  // namespace jit
}  // namespace js

#endif /* jit_MonoStats_h */
