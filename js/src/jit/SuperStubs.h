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
class ICCacheIRStub;
class ICEntry;
class ICFallbackStub;
class ICStub;
class ICScript;
class JitCode;

// [SMDOC] SuperStubs
//
// A SuperStub is one Baseline IC stub doing a region of ops: two or more ops
// with ICs and the cheap ops between them (frame reads and writes, constants,
// stack shuffles). Its CacheIR is the stubs of the region's ICs cloned one
// after another, their inputs and results being operands of the SuperStub.
//
// The Baseline compiler plans regions from the bytecode alone, so a script has
// the same regions however warm its ICs are when it compiles: a region starts
// at an op with an IC and ends at the last IC that cheap ops lead to from it.
// Code with regions gives the script a SuperStub hint once it warms up,
// recording which of its regions ran hot. Eager compiles for a Baseline hint
// plan only those regions, as a script runs much the same way each time it is
// loaded again, and its other regions would cost more than their ops' own code.
// Compiles leave out the regions that became generic before. The SuperFallback
// fills the region's chain as the region runs. The ops of a region get no code
// of their own. The region is one IC site: the code syncs the stack, lowers it
// to the region's peak depth, and calls the region's IC chain, whose fallback
// is the SuperFallback. The ICs of the region keep their own entries and
// chains, which only the SuperFallback runs.
//
// A script's IC data has an entry for each op with an IC that a region can
// take in, after those of its ops with ICs, so regions get their chains
// wherever a compile plans them. The chain of a region's IC runs the region
// from that IC, the region's site calling that of its first.
//
// A SuperStub failing a guard of its first IC before it wrote the frame or the
// heap goes to the next stub of its chain, like any stub. One failing a later
// IC, or after a write, writes the stack values the region changed to the
// frame and jumps to the chain of the IC, which takes the stack from the
// frame. Every SuperStub of the region failing at the IC shares that chain, so
// the rest of the region runs in the SuperStubs of the stubs it ran before,
// and the region's chains grow by the ICs whose stubs vary instead of by every
// combination of them.
//
// The stub of an IC can make calls, which may collect garbage and clobber
// every register. The SuperStub writes the stack values the region changed to
// the frame before such a stub, where the GC traces them, and takes the stack
// from the frame after it, so no operand lives across the calls. As the calls
// may write the heap, failures past the stub never go to the next stub.
//
// The fallback of a chain runs the rest of the region from its IC in the VM,
// each IC op through its own fallback in replay mode: a stub with the same
// CacheIR in the IC's chain is the stub the IC would have run, and the
// fallback leaves the IC as it is; otherwise it attaches and counts as it
// would have. The fallback then attaches to its chain a SuperStub of the stubs
// the replay ran. The ICs past a side exit the replay took ran no stub: the
// SuperStub takes in the first stub of the IC's chain it can, and ends at an
// IC without one, failing there every time, so that the first run getting that
// far fills the IC's chain.
//
// A full chain evicts the SuperStub that ran the fewest times since the last
// eviction, as the stubs a region runs tend to change in phases. A region
// evicting too often, whose IC has a stub a SuperStub can't take in or stopped
// attaching stubs without one it can, whose replay builds a SuperStub a chain
// has, or whose fallbacks keep running without attaching, as an IC's fallback
// gives up, discards its chains and the fallback of its first IC becomes
// generic. The code of the script is then failed: calls of the script start in
// the Baseline Interpreter, and frames reaching a generic region continue there
// at its start, the region's site having stored the stack. Once no frame runs
// the failed code, the Baseline Interpreter discards it and compiles the script
// again, leaving out the generic regions.
//
// The SuperStub of a region is the same for the same ops and parts with the
// same CacheIR, but for its fields, whose values the parts, the operands of the
// ops and the realm give. The ops' locals and arguments are fields, so only
// which of the ops use the same one matters, and the depths of the stack
// values are counted from the region's peak, which its ops give. So the zone
// keeps a template for each SuperStub it wrote: its code, and where each of
// its fields comes from. A SuperFallback for the same ops and parts of the
// same CacheIR, in any script of the zone and at any stack depth, lays out the
// fields of the template from its parts instead of writing the CacheIR again.

// The most SuperStubs the chain of a region's IC holds.
static constexpr size_t SuperStubMaxChainLength = 6;

// The most SuperStubs a region's chain evicts to make room for others before
// the region gives up on SuperStubs.
static constexpr size_t SuperStubMaxEvictions = 32;

// Gives the clone of a SuperStub that a stub frame runs the fallback as its
// next stub, as the stubs after it go away with the stub space the clone
// leaves.
void CloneSuperStub(ICCacheIRStub* stub, ICCacheIRStub* clone);

// A region of a Baseline compile, which its code keeps for the SuperFallback.
struct SuperStubRegion {
  uint32_t startOffset;
  // The offset of the region's last op.
  uint32_t lastOffset;
  uint32_t entryDepth;
  uint32_t peakDepth;
  uint32_t numICs;
  // With promotion, the toggled jump of the code of the region's first IC to
  // its out-of-line code, where the out-of-line call of the region's chain
  // returns, and the end of the code's compare of the runs of the first stub
  // of the region's first IC to those from which the region is promoted.
  uint32_t promotionToggleOffset = 0;
  uint32_t outOfLineReturnOffset = 0;
  uint32_t promotionCheckOffset = 0;
};

// With promotion, the code at an op of a region: the call of an IC, or the
// target of a conditional jump.
struct SuperStubNativeOffset {
  uint32_t pcOffset;
  uint32_t nativeOffset;
};
using SuperStubNativeOffsets =
    Vector<SuperStubNativeOffset, 16, SystemAllocPolicy>;

// The region of a Baseline script's code, and how its SuperStubs fared.
struct SuperStubSite {
  SuperStubRegion region;
  // The index of the entry of the region's first IC.
  uint32_t firstICEntry = 0;
  uint32_t numEvictions = 0;
  // With promotion, whether the chain of the region's first IC has a
  // SuperStub, whether the region's first IC ran enough for the next warm-up
  // check to consider promoting it, and the SuperStubs transpiled for the
  // region.
  bool promoted = false;
  bool promotionRequested = false;
  uint32_t numTranspiles = 0;
  // The successes of the stubs of the region's ICs at the last transpile,
  // which later transpiles leave out to see what the code of the region's ops
  // ran since.
  struct StubHits {
    const ICStub* stub;
    uint32_t hits;
  };
  // What the region's transpiles saw, from its first.
  struct Transpiles {
    // The entries of the chain's first stub and of its fallback at the last
    // transpile, the fallback's being those on which every SuperStub of the
    // chain failed the guards of the region's first IC.
    uint32_t entriesAtTranspile = 0;
    uint32_t missesAtTranspile = 0;
    Vector<StubHits, 0, SystemAllocPolicy> hitsAtPromotion;
    // Whether the region's fallback traces the stubs its ICs run, which it
    // does once its SuperStubs missed, until it saw one run of the region's
    // ops from a miss. The trace holds the stub each IC ran then, up to the
    // last IC run, and the snapshot the successes of the stubs of the region's
    // ICs and the entries of their fallbacks at the last miss.
    bool tracing = false;
    Vector<StubHits, 0, SystemAllocPolicy> traceSnapshot;
    Vector<const ICStub*, 0, SystemAllocPolicy> trace;
  };
  UniquePtr<Transpiles> transpiles;
  // With profiling, the runs and fallback entries of the chain of each of the
  // region's ICs, then of the chain of its SuperStubs, that resets of their
  // entered counts left out, and the milestones of the region's runs the
  // profile has a line for.
  struct ProfiledRuns {
    uint64_t runs = 0;
    uint64_t misses = 0;
  };
  Vector<ProfiledRuns, 0, SystemAllocPolicy> profiledRuns;
  uint32_t profiledMilestones = 0;

  explicit SuperStubSite(const SuperStubRegion& region) : region(region) {}

  bool tracing() const { return transpiles && transpiles->tracing; }
};

// The sites of a Baseline script's code, in bytecode order, followed by where
// the code calls their ICs and the code at the targets of their conditional
// jumps, in bytecode order, and the toggled jumps of the code's warm-up checks,
// in one allocation.
class SuperStubSites {
  uint32_t numSites_;
  uint32_t numICCalls_;
  uint32_t numSideExitTargets_;
  uint32_t numWarmUpChecks_;
  // The warm-up count below which the warm-up checks keep transpiling the
  // promoted regions again, from the last request to promote one, and whether
  // the checks are on. With profiling, they are on from the compile, and only
  // profile while this is off.
  uint32_t promotionWindowEnd_ = 0;
  bool warmUpChecksOn_ = false;

  SuperStubSites(uint32_t numSites, uint32_t numICCalls,
                 uint32_t numSideExitTargets, uint32_t numWarmUpChecks)
      : numSites_(numSites),
        numICCalls_(numICCalls),
        numSideExitTargets_(numSideExitTargets),
        numWarmUpChecks_(numWarmUpChecks) {}

  SuperStubSite* sitesBegin() const {
    return reinterpret_cast<SuperStubSite*>(
        reinterpret_cast<uint8_t*>(const_cast<SuperStubSites*>(this)) +
        HeaderSize);
  }
  SuperStubNativeOffset* icCallsBegin() const {
    return reinterpret_cast<SuperStubNativeOffset*>(sitesBegin() + numSites_);
  }
  SuperStubNativeOffset* sideExitTargetsBegin() const {
    return icCallsBegin() + numICCalls_;
  }
  uint32_t* warmUpChecksBegin() const {
    return reinterpret_cast<uint32_t*>(sideExitTargetsBegin() +
                                       numSideExitTargets_);
  }

 public:
  static constexpr size_t HeaderSize = 24;

  static UniquePtr<SuperStubSites> New(
      mozilla::Span<const SuperStubRegion> regions,
      mozilla::Span<const SuperStubNativeOffset> icCalls,
      mozilla::Span<const SuperStubNativeOffset> sideExitTargets,
      mozilla::Span<const uint32_t> warmUpChecks);
  ~SuperStubSites();

  mozilla::Span<SuperStubSite> sites() const {
    return {sitesBegin(), numSites_};
  }
  mozilla::Span<const SuperStubNativeOffset> icCalls() const {
    return {icCallsBegin(), numICCalls_};
  }
  mozilla::Span<const SuperStubNativeOffset> sideExitTargets() const {
    return {sideExitTargetsBegin(), numSideExitTargets_};
  }
  mozilla::Span<const uint32_t> warmUpChecks() const {
    return {warmUpChecksBegin(), numWarmUpChecks_};
  }
  uint32_t promotionWindowEnd() const { return promotionWindowEnd_; }
  void setPromotionWindowEnd(uint32_t end) { promotionWindowEnd_ = end; }
  bool warmUpChecksOn() const { return warmUpChecksOn_; }

  // Turns the code's warm-up checks on or off, unless profiling.
  void toggleWarmUpChecks(JitCode* code, bool on);
};

using SuperStubRegionVector = Vector<SuperStubRegion, 8, SystemAllocPolicy>;
using SuperStubEntryOffsets = Vector<uint32_t, 16, SystemAllocPolicy>;

// A region can continue past its conditional jumps, each of which exits the
// region to the jump's target when taken. A SuperStub and its fallback return
// in the payload of R0 the exit they took, or zero at the region's end.
inline uint32_t SuperStubSideExit(uint32_t regionStart, uint32_t jumpOffset) {
  return jumpOffset - regionStart + 1;
}

bool SuperStubsEnabled();

// [SMDOC] IC Kind promotion
//
// With promotion, a region is a layer over the Baseline code of a script,
// which has the code of every op as it would without SuperStubs. The compile
// adds only a toggled jump before the call of each region's first IC, off
// until the region is promoted, a compare of the entered count of the IC's
// first stub to the runs from which the region pays for its promotion, and
// out-of-line code past the script's ops that the jump and the compare go to,
// and records the region's stack depths, where the code calls the region's
// ICs and the code at the targets of its conditional jumps. The compare
// costs the code of the region a load and a branch, and nothing else of the
// code counts anything until a region is promoted, as most code never warms
// up enough to promote one.
//
// Once the compare sees the runs, the region requests its promotion, which
// turns on the code's warm-up checks. The next of them promotes the region: as
// Warp transpiles the stubs of an IC to MIR, the stubs the region's ICs ran
// most are transpiled to a SuperStub, which becomes the first stub of the
// region's own chain, and the region's jump is turned on, with no other change
// to the code. The script's SuperStub entries are made then too, as most
// scripts never promote a region.
//
// The out-of-line code calls the region's chain with the inputs of the first
// IC's op in R0 and R1 and the rest of the stack in the frame. The SuperStub
// stores the inputs to the frame and lowers the stack to the region's peak.
// Every exit of the SuperStub returns to the out-of-line call, so that return
// predictions hold, with ICTailCallReg holding where the code goes on:
//
// - past the call of the region's last IC, with the stack and R0 as that IC
//   leaves them, so the code of the region's ops doesn't run;
// - the target of the side exit the SuperStub took;
// - the call of the IC whose guards the SuperStub failed, past the first,
//   having written the stack values the region changed to the frame, so the
//   code of the rest of the region runs as though it had run all along;
// - the call of the first IC, null in ICTailCallReg, when every SuperStub of
//   the chain failed its first IC's guards and the chain's fallback counted
//   the miss.
//
// There is no SuperFallback and no replay: the code of the ops attaches the
// stubs of their ICs, and later transpiles take them in. A stub frame of the
// SuperStub stores the return address of the call of the IC it runs as that
// of its own call, so the frame's pc is that of the IC's op. The SuperStub
// holds the addresses of the code it returns to, so a new compile of the
// script discards its SuperStubs. The Baseline Interpreter has no jumps to
// turn on and never runs them.
bool SuperStubsPromoted();

// Whether JS_SUPERSTUB_PROFILE names a file, whose profile code with
// promotion keeps its warm-up checks on for.
bool SuperStubsProfiled();

// The offsets of the ICs of the script's regions, which its SuperStub entries
// are for.
[[nodiscard]] bool CollectSuperStubEntryOffsets(
    JSScript* script, SuperStubEntryOffsets& offsets);

// Gives the script's new Baseline code its regions, discarding the SuperStubs
// of an earlier compile's, which may have other extents.
[[nodiscard]] bool InitSuperStubRegions(
    JSContext* cx, JSScript* script, BaselineScript* baselineScript,
    mozilla::Span<const SuperStubRegion> regions,
    mozilla::Span<const SuperStubNativeOffset> icCalls,
    mozilla::Span<const SuperStubNativeOffset> sideExitTargets,
    mozilla::Span<const uint32_t> warmUpChecks);

// The warm-up count at which the Baseline code of a script gives it a SuperStub
// hint, twice the runs by which a region is hot past those of a compile that
// wasn't eager, so that a region running on every other warm-up is hot.
uint32_t SuperStubHintWarmUpCount();

// The runs by which a region is hot when its script gets a SuperStub hint.
static constexpr uint32_t SuperStubHotRegionRuns = 100;

// Plans the regions of a Baseline compile of the script from its bytecode,
// leaving out those its hints rule out. Sets recordsHint if the code should
// give the script a SuperStub hint once it reaches SuperStubHintWarmUpCount.
[[nodiscard]] bool PlanSuperStubRegions(JSContext* cx, JSScript* script,
                                        SuperStubRegionVector& regions,
                                        bool* recordsHint);

// Gives the script of the frame a SuperStub hint and turns off the warm-up
// check of its code that called this.
bool RecordSuperStubHint(JSContext* cx, BaselineFrame* frame,
                         uint32_t toggleOffset);

// With profiling, adds the runs of the chain of an entry of the script's own
// ICs to the lifetime runs of its region before its entered counts are reset.
void ProfileSuperStubChainReset(JSScript* script, ICScript* icScript,
                                ICEntry* entry);

// The runs of the first stub of a region's first IC, since its IC last
// attached a stub, from which the region pays for its promotion.
uint32_t SuperStubPromotionRuns(const SuperStubRegion& region);

// Called by the code of a region's first IC once its first stub ran
// SuperStubPromotionRuns. Has the next warm-up check of the code consider
// promoting the region, turning the checks on, and turns the compare off.
void RequestSuperStubPromotion(BaselineFrame* frame, uint32_t startOffset);

// How often the warm-up checks of code with promotion call
// PromoteSuperStubRegions.
static constexpr uint32_t SuperStubPromotionRetryMask = 63;

// Promotes the regions of the frame's code that requested it, transpiles
// SuperStubs again for those whose ICs ran other stubs since, and turns off
// the code's warm-up checks once the script warmed up past the window from the
// last request.
bool PromoteSuperStubRegions(JSContext* cx, BaselineFrame* frame,
                             uint32_t toggleOffset);

bool DoSuperStubFallback(JSContext* cx, BaselineFrame* frame,
                         ICFallbackStub* stub, JS::MutableHandleValue res);

// Whether the SuperFallback's region is generic, so frames reaching it
// continue in the Baseline Interpreter.
bool SuperStubRegionIsGeneric(ICFallbackStub* stub);

// Called by the fallback of a promoted region tracing the stubs its ICs run
// on each miss of its SuperStubs. Records the stubs of one run of the region's
// ops from a miss, then switches the fallback back to that of the region.
void TraceSuperStubRegion(BaselineFrame* frame, ICFallbackStub* fallback);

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
// The local, argument, aliased var, constant or string of an op.
struct SuperStubOpOperand {
  // The offset of the op from the region's start.
  uint32_t pcDelta;
};
// The entry of the SuperStub's first IC, which those of its others follow.
struct SuperStubICEntries {};
// With promotion, the code of the region: where its out-of-line call of the
// region's chain returns, where the code calls the IC of an op and where that
// call returns, and the target of a conditional jump.
struct SuperStubOutOfLineReturnAddress {};
struct SuperStubICCallAddress {
  uint32_t pcDelta;
};
struct SuperStubICReturnAddress {
  uint32_t pcDelta;
};
struct SuperStubSideExitAddress {
  uint32_t pcDelta;
};
// With promotion, the offset in an ICScript of the first stub of the IC of the
// region's first op.
struct SuperStubRegionICs {};
using SuperStubFieldSource = mozilla::Variant<
    SuperStubPartField, SuperStubGlobalLexicalEnvironment, SuperStubOpOperand,
    SuperStubICEntries, SuperStubOutOfLineReturnAddress, SuperStubICCallAddress,
    SuperStubICReturnAddress, SuperStubSideExitAddress, SuperStubRegionICs>;
using SuperStubFieldSources =
    Vector<SuperStubFieldSource, 16, SystemAllocPolicy>;

class SuperStubTemplate {
  struct Part {
    const CacheIRStubInfo* stubInfo;
    WeakHeapPtr<JitCode*> code;

    Part(const CacheIRStubInfo* stubInfo, JitCode* code)
        : stubInfo(stubInfo), code(code) {}
  };

  // The region's ops, as SuperStubTemplate::Lookup has them.
  Vector<uint32_t, 0, SystemAllocPolicy> ops_;
  uint32_t firstIC_;
  // The parts from the first IC on, whose code keeps their CacheIR alive.
  Vector<Part, 8, SystemAllocPolicy> parts_;
  CacheIRStubInfo* stubInfo_;
  WeakHeapPtr<JitCode*> code_;
  SuperStubFieldSources sources_;

 public:
  struct Lookup {
    // Each op of the region, followed by the operands its code depends on:
    // for a local or argument the order in which the region first used it,
    // for an aliased var its hops and whether its slot is fixed, and for a
    // PopN its count.
    Vector<uint32_t, 64, SystemAllocPolicy> ops;
    uint32_t firstIC;
    mozilla::Span<ICCacheIRStub* const> parts;
    HashNumber hash;

    Lookup(uint32_t firstIC, mozilla::Span<ICCacheIRStub* const> parts)
        : firstIC(firstIC), parts(parts) {}

    // Returns false on OOM.
    [[nodiscard]] bool init(JSScript* script, const SuperStubRegion& region);
  };

  SuperStubTemplate(uint32_t firstIC, CacheIRStubInfo* stubInfo, JitCode* code,
                    SuperStubFieldSources&& sources)
      : firstIC_(firstIC),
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
