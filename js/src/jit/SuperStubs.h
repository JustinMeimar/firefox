/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_SuperStubs_h
#define jit_SuperStubs_h

#include "mozilla/HashFunctions.h"
#include "mozilla/Span.h"
#include "mozilla/Variant.h"

#include <stddef.h>
#include <stdint.h>

#include "gc/Barrier.h"
#include "js/AllocPolicy.h"
#include "js/HashTable.h"
#include "js/RootingAPI.h"
#include "js/TypeDecls.h"
#include "js/UniquePtr.h"
#include "js/Value.h"
#include "js/Vector.h"

class JS_PUBLIC_API JSTracer;
class JSScript;
enum class JSOp : uint8_t;
struct JSContext;

namespace js {
namespace jit {

class BaselineFrame;
class BaselineScript;
class CacheIRStubInfo;
class CompactBufferWriter;
class ICCacheIRStub;
class ICFallbackStub;
class ICScript;
class JitCode;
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
// A SuperStub failing a guard of an IC before it wrote the frame or the heap
// goes to the next stub of the chain, like any stub. One failing after a write
// jumps to the tail its IC has, if any: a SuperStub of the region from that
// IC, taking the stack from the frame, which the failure first writes the
// stack values the region changed to. Tails have tails of their own, so the
// SuperStubs of a region's chain grow trees, and the tails never join.
//
// The stub of an IC can make calls, which may collect garbage and clobber
// every register. The SuperStub writes the stack values the region changed to
// the frame before such a stub, where the GC traces them, and takes the stack
// from the frame after it, so no operand lives across the calls. As the calls
// may write the heap, failures past the stub never go to the next stub.
//
// An IC with no tail calls a trampoline instead, with the state of the
// failure written in its code after the call: which IC, and which operands
// hold the stack values the region changed. The trampoline writes those to
// the frame and enters the SuperFallback, which runs the rest of the region
// in the VM, each IC op through its own fallback in replay mode: a stub with
// the same CacheIR in the IC's chain is the stub the IC would have run, and
// the fallback leaves the IC as it is; otherwise it attaches and counts as it
// would have. The SuperFallback then attaches a SuperStub of the stubs the
// replay ran: to the chain if the region started there, or else as the tail
// of the IC that failed, until the region has the most tails it can.
//
// A full chain evicts the SuperStub that ran the fewest times since the last
// eviction, as the stubs a region runs tend to change in phases. A region
// evicting too often, whose IC has a stub a SuperStub can't take in, or whose
// replay builds a SuperStub its chain has, discards its chain and its fallback
// becomes generic. The code of the script is then failed: calls of the script start in the Baseline
// Interpreter, and frames reaching a generic region continue there at its
// start, the region's site having stored the stack. Once no frame runs the
// failed code, the Baseline Interpreter discards it and compiles the script
// again, leaving out the generic regions.
//
// The SuperStub of a region is the same for parts with the same CacheIR, but
// for its fields, whose values the parts and the realm give. So the zone keeps
// a template for each SuperStub it wrote: its code, and where each of its
// fields comes from. A SuperFallback for the same ops and parts of the same
// CacheIR, in any script of the zone, lays out the fields of the template from
// its parts instead of writing the CacheIR again.

// The most SuperStubs a region's chain holds.
static constexpr size_t SuperStubMaxChainLength = 6;

// The most tails the SuperStubs of a region's chain hold together.
static constexpr size_t SuperStubMaxTails = 8;

// The most SuperStubs a region's chain evicts to make room for others before
// the region gives up on SuperStubs.
static constexpr size_t SuperStubMaxEvictions = 32;

// What follows the stub data of a SuperStub: the region's IC it starts at,
// how many ICs it does, the tail each of its ICs' failures jump to if it has
// one, and the parts of the region's ICs up to its last.
struct SuperStubTrailer {
  uint32_t firstIC;
  uint32_t numICs;

  ICCacheIRStub** tails() {
    return reinterpret_cast<ICCacheIRStub**>(this + 1);
  }
  ICCacheIRStub** parts() { return tails() + numICs; }

  static constexpr size_t offsetOfTail(uint32_t ic) {
    return sizeof(SuperStubTrailer) + ic * sizeof(ICCacheIRStub*);
  }
  static constexpr size_t sizeFor(uint32_t firstIC, uint32_t numICs) {
    return offsetOfTail(firstIC + 2 * numICs);
  }
};

SuperStubTrailer* GetSuperStubTrailer(ICCacheIRStub* stub);

// Traces the tails of a SuperStub, and those of its tails.
void TraceSuperStubTails(JSTracer* trc, ICCacheIRStub* stub);

// Drops the tails of a SuperStub holding weak pointers to dead GC things.
void TraceWeakSuperStubTails(JSTracer* trc, ICCacheIRStub* stub);

// Gives the clone of a SuperStub that a stub frame runs a trailer without tails
// or parts, as those go away with the stub space the clone leaves, and the
// fallback as its next stub.
void CloneSuperStubTrailer(ICCacheIRStub* stub, ICCacheIRStub* clone);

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

// A region can continue past its conditional jumps, each of which exits the
// region to the jump's target when taken. A SuperStub and its fallback return
// in the payload of R0 the exit they took, or zero at the region's end.
inline uint32_t SuperStubSideExit(uint32_t regionStart, uint32_t jumpOffset) {
  return jumpOffset - regionStart + 1;
}

bool SuperStubsEnabled();

// The first op from pc on that can start a region, if any: it has an IC a
// region takes in, and cheap ops lead from it to another.
jsbytecode* NextSuperStubRegionStart(JSScript* script, jsbytecode* pc);

// Gives the script's new Baseline code its regions, discarding the SuperStubs
// of an earlier compile's, which may have other extents.
[[nodiscard]] bool InitSuperStubRegions(
    JSContext* cx, JSScript* script, BaselineScript* baselineScript,
    mozilla::Span<const SuperStubRegion> regions);

// Whether a region of the script became generic. Its Baseline code leaves the
// region out, so it is the script's own.
bool HasGenericSuperStubRegion(JSScript* script);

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

// Called by a warm-up check of Baseline code with regions once the count shows
// the regions likely paid for their SuperFallbacks, turning that check off.
bool RecordSuperStubHint(JSContext* cx, BaselineFrame* frame,
                         uint32_t toggleOffset);

// Called by a warm-up check of Baseline code that deferred its regions once the
// script warms up. Fails the code, so the next entry recompiles it.
bool FailDeferredSuperStubRegions(JSContext* cx, BaselineFrame* frame);

// Whether code with regions likely paid off for the script in an earlier
// realm, so a compile before it warms up should install such code.
bool HasSuperStubHint(JSContext* cx, JSScript* script);

// Whether the SuperFallback's region is generic, so frames reaching it
// continue in the Baseline Interpreter.
bool SuperStubRegionIsGeneric(ICFallbackStub* stub);

// Called by the exit of a generic region with the registers it saved, the
// stack the region's site called the chain with following them. Switches the
// frame to the Baseline Interpreter at the region's start, sets the saved
// stack register and returns where the interpreter continues.
uint8_t* SuperStubExit(BaselineFrame* frame, uintptr_t* regs);

// Discards the failed Baseline code of the script if no frame runs it.
bool MaybeDiscardFailedSuperStubs(JSContext* cx, JSScript* script);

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

// Whether the op of an IC a region takes in always pushes a boolean.
bool SuperStubOpPushesBoolean(JSOp op);

// Where a field of a SuperStub comes from.
struct SuperStubPartField {
  // The IC whose part has the field, counting from the SuperStub's first.
  uint32_t ic;
  uint32_t offset;
};
struct SuperStubGlobalLexicalEnvironment {};
struct SuperStubScriptString {
  // The offset of the op from the region's start.
  uint32_t pcDelta;
};
struct SuperStubConstant {
  uint64_t value;
};
using SuperStubFieldSource =
    mozilla::Variant<SuperStubPartField, SuperStubGlobalLexicalEnvironment,
                     SuperStubScriptString, SuperStubConstant>;
using SuperStubFieldSources =
    Vector<SuperStubFieldSource, 16, SystemAllocPolicy>;

class SuperStubTemplate {
  struct Part {
    const CacheIRStubInfo* stubInfo;
    WeakHeapPtr<JitCode*> code;

    Part(const CacheIRStubInfo* stubInfo, JitCode* code)
        : stubInfo(stubInfo), code(code) {}
  };

  Vector<jsbytecode, 64, SystemAllocPolicy> bytecode_;
  uint32_t entryDepth_;
  uint32_t peakDepth_;
  uint32_t firstIC_;
  // The parts from the first IC on, whose code keeps their CacheIR alive.
  Vector<Part, 8, SystemAllocPolicy> parts_;
  CacheIRStubInfo* stubInfo_;
  WeakHeapPtr<JitCode*> code_;
  SuperStubFieldSources sources_;

 public:
  struct Lookup {
    mozilla::Span<const jsbytecode> bytecode;
    uint32_t entryDepth;
    uint32_t peakDepth;
    uint32_t firstIC;
    mozilla::Span<ICCacheIRStub* const> parts;
    HashNumber hash;

    Lookup(JSScript* script, const SuperStubRegion& region, uint32_t firstIC,
           mozilla::Span<ICCacheIRStub* const> parts);
  };

  SuperStubTemplate(uint32_t entryDepth, uint32_t peakDepth, uint32_t firstIC,
                    CacheIRStubInfo* stubInfo, JitCode* code,
                    SuperStubFieldSources&& sources)
      : entryDepth_(entryDepth),
        peakDepth_(peakDepth),
        firstIC_(firstIC),
        stubInfo_(stubInfo),
        code_(code),
        sources_(std::move(sources)) {}

  static UniquePtr<SuperStubTemplate> create(const Lookup& lookup,
                                             CacheIRStubInfo* stubInfo,
                                             JitCode* code,
                                             SuperStubFieldSources&& sources);

  CacheIRStubInfo* stubInfo() const { return stubInfo_; }
  JitCode* code() const { return code_; }
  const SuperStubFieldSources& sources() const { return sources_; }

  // Whether the code of the SuperStub and its parts survives.
  bool traceWeak(JSTracer* trc);

  static HashNumber hash(const Lookup& lookup) { return lookup.hash; }
  static bool match(const UniquePtr<SuperStubTemplate>& entry,
                    const Lookup& lookup);
};

using SuperStubTemplateSet = HashSet<UniquePtr<SuperStubTemplate>,
                                     SuperStubTemplate, SystemAllocPolicy>;

void TraceWeakSuperStubTemplates(JSTracer* trc, SuperStubTemplateSet& set);

}  // namespace jit
}  // namespace js

#endif /* jit_SuperStubs_h */
