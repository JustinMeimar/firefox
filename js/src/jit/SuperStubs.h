/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_SuperStubs_h
#define jit_SuperStubs_h

#include "mozilla/Span.h"

#include <stddef.h>
#include <stdint.h>

#include "js/AllocPolicy.h"
#include "js/RootingAPI.h"
#include "js/TypeDecls.h"
#include "js/Value.h"
#include "js/Vector.h"

class JSScript;
struct JSContext;

namespace js {
namespace jit {

class BaselineFrame;
class CompactBufferWriter;
class ICCacheIRStub;
class ICFallbackStub;
class ICScript;
class OperandLocation;

// [SMDOC] SuperStubs
//
// A SuperStub is one Baseline IC stub doing a region of ops: two or more ops
// with ICs and the cheap ops between them (frame reads and writes, constants,
// stack shuffles). Its CacheIR is the stubs of the region's ICs cloned one
// after another, their inputs and results being operands of the SuperStub.
//
// The Baseline compiler plans regions from the bytecode and the stubs the
// Baseline Interpreter attached: only ICs with one stub a SuperStub can take
// in go in, and a region starts at its first IC and ends at its last. The ops
// of a region get no code of their own. The region is one IC site: the code
// syncs the stack, lowers it to the region's peak depth, and calls the
// region's IC chain, whose fallback is the SuperFallback. The ICs of the
// region keep their own entries and chains, which only the SuperFallback
// runs.
//
// A script's IC data has an entry for each op that can start a region, after
// those of its ops with ICs, so regions get their chains wherever a compile
// plans them.
//
// A SuperStub failing a guard of its first IC goes to the next stub of the
// chain, like any stub. One failing a later IC calls a trampoline instead,
// with the state of the failure written in its code after the call: which IC,
// and which operands hold the stack values the region changed. The
// trampoline writes those to the frame and enters the SuperFallback, which
// runs the rest of the region in the VM, each IC op through its own fallback
// in replay mode: a stub with the same CacheIR in the IC's chain is the stub
// the IC would have run, and the fallback leaves the IC as it is; otherwise
// it attaches and counts as it would have. The SuperFallback then attaches a
// SuperStub of the stubs the region ran: those the failed SuperStub took in
// before the IC that failed, and those of the replay after.

// The most SuperStubs a region's chain holds.
static constexpr size_t SuperStubMaxChainLength = 6;

// A region of a Baseline compile, which its code keeps for the SuperFallback.
struct SuperStubRegion {
  uint32_t startOffset;
  // The offset of the region's last op.
  uint32_t lastOffset;
  uint32_t entryDepth;
  uint32_t peakDepth;
  uint32_t numICs;
};

using SuperStubRegionVector = Vector<SuperStubRegion, 0, SystemAllocPolicy>;

// The number of IC entries a script has for ops that can start a region.
uint32_t NumSuperStubEntries(JSScript* script);

// Whether a region can start at the op: it has an IC a region takes in, and
// cheap ops lead from it to another.
bool CanStartSuperStubRegion(JSScript* script, jsbytecode* pc);

// Logs the regions of a Baseline compile when JS_SUPERSTUB_LOG names a file.
void LogSuperStubRegions(JSScript* script,
                         mozilla::Span<const SuperStubRegion> regions);

// Plans the regions of a Baseline compile of the script from its ICs.
[[nodiscard]] bool PlanSuperStubRegions(JSContext* cx, JSScript* script,
                                        SuperStubRegionVector& regions);

// The state of a SuperStub's failure: the stub's stack pushed after its
// entry, which IC failed, and the operand locations of the stack values the
// region changed, with their depth below the region's peak.
[[nodiscard]] bool EncodeSuperStubFailure(
    CompactBufferWriter& writer, uint32_t stackPushed, uint32_t icIndex,
    mozilla::Span<const uint32_t> belowPeak,
    mozilla::Span<const OperandLocation> locations);

// Called by the failures of SuperStubs with the registers they saved. Writes
// the stack values to the frame, and sets the saved stack and stub registers
// to enter the fallback with.
void SuperStubFailure(BaselineFrame* frame, uintptr_t* regs);

bool DoSuperStubFallback(JSContext* cx, BaselineFrame* frame,
                         ICFallbackStub* stub, JS::MutableHandleValue res);

// Set while the SuperFallback runs an IC op through its fallback. The stub
// the IC would have run, or the one it attached, is its part.
struct SuperStubReplay {
  ICFallbackStub* fallback;
  ICCacheIRStub* part = nullptr;
  bool matched = false;
};

// The replay of the fallback stub, if it is being replayed.
SuperStubReplay* SuperStubReplayFor(JSContext* cx, ICFallbackStub* stub);

// The ops a region takes in, as their form in the SuperStub.
enum class SuperStubForm : uint8_t {
  // Ends the region.
  None,
  // An op without an IC.
  Cheap,
  // Takes its operands off the stack as the inputs of its IC and pushes its
  // result.
  Result,
  // Result, with the global lexical environment as the first input.
  GlobalResult,
  // Pushes the last of its inputs, the value stored.
  StoreLast,
  // Pushes the first of its inputs, the object initialized.
  InitFirst,
};

SuperStubForm GetSuperStubForm(JSScript* script, jsbytecode* pc);

}  // namespace jit
}  // namespace js

#endif /* jit_SuperStubs_h */
