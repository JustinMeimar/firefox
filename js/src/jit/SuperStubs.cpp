/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/SuperStubs.h"

#include "mozilla/HashFunctions.h"
#include "mozilla/ScopeExit.h"
#include "mozilla/TimeStamp.h"

#include <algorithm>

#include "ds/Bitmap.h"
#include "gc/Tracer.h"
#include "jit/AutoWritableJitCode.h"
#include "jit/BaselineCacheIRCompiler.h"
#include "jit/BaselineFrame.h"
#include "jit/BaselineIC.h"
#include "jit/BaselineJIT.h"
#include "jit/CacheIRCloner.h"
#include "jit/CacheIRReader.h"
#include "jit/CacheIRWriter.h"
#include "jit/JitHints.h"
#include "jit/JitRuntime.h"
#include "jit/JitScript.h"
#include "jit/JitSpewer.h"
#include "jit/JSJitFrameIter.h"
#include "jit/MonoStats.h"
#include "jit/StubFolding.h"
#include "js/HashTable.h"
#include "js/Printf.h"
#include "util/GetPidProvider.h"
#include "vm/BytecodeIterator.h"
#include "vm/BytecodeLocation.h"
#include "vm/BytecodeUtil.h"
#include "vm/EnvironmentObject.h"
#include "vm/GlobalObject.h"
#include "vm/JSScript.h"

#include "jit/BaselineFrame-inl.h"
#include "jit/JitHints-inl.h"
#include "jit/JitScript-inl.h"
#include "jit/JSJitFrameIter-inl.h"
#include "vm/BytecodeIterator-inl.h"
#include "vm/BytecodeLocation-inl.h"
#include "vm/EnvironmentObject-inl.h"
#include "vm/GeckoProfiler-inl.h"
#include "vm/JSScript-inl.h"

using namespace js;
using namespace js::jit;

using Transpiles = SuperStubSite::Transpiles;

// The file the environment variable names, suffixed by the pid of each process
// writing it.
static FILE* OpenSuperStubLog(const char* var) {
  const char* path = getenv(var);
  if (!path) {
    return nullptr;
  }
  char name[512];
  snprintf(name, sizeof(name), "%s.%d", path, int(getpid()));
  return fopen(name, "w");
}

// The file JS_SUPERSTUB_LOG names, which gets a line for each region a compile
// plans, each SuperFallback entry and each attach.
static FILE* SuperStubLog() {
  static FILE* log = OpenSuperStubLog("JS_SUPERSTUB_LOG");
  return log;
}

// The file JS_SUPERSTUB_PROFILE names, which gets a line for each compile, a
// line each time a region's runs reach the next of 100, 125, 160, 200, 250,
// 320, 400, 500, 630, 800, 1000 and so on, as the warm-up checks see them,
// those that would be turned off staying on only to see them, and a line for
// each promotion, transpile and demotion. Each line starts with the milliseconds since the process started,
// the script and the region's offset in it, the script's warm-up count and
// where it is, as its file name can have spaces, and ends with the event's
// fields after a tab. The file is line buffered, as content processes exit
// without flushing it.
static FILE* SuperStubProfile() {
  static FILE* profile = []() {
    FILE* file = OpenSuperStubLog("JS_SUPERSTUB_PROFILE");
    if (file) {
      setvbuf(file, nullptr, _IOLBF, 0);
    }
    return file;
  }();
  return profile;
}

static void BeginSuperStubProfileLine(FILE* profile, JSScript* script,
                                      const char* event,
                                      uint32_t startOffset) {
  mozilla::TimeDuration sinceStart =
      mozilla::TimeStamp::Now() - mozilla::TimeStamp::ProcessCreation();
  fprintf(profile, "%.1f %s %p %u %u %s:%u:%u", sinceStart.ToMilliseconds(),
          event, script, startOffset, script->getWarmUpCount(),
          script->filename(), script->lineno(),
          script->column().oneOriginValue());
}

static void LogSuperStubEvent(JSScript* script, const char* event,
                              uint32_t startOffset, uint32_t a, uint32_t b) {
  LogMonoSuperStubEvent(script, event, startOffset, a, b);
  FILE* log = SuperStubLog();
  if (!log) {
    return;
  }
  fprintf(log, "%s %s:%u:%u %u %u %u\n", event, script->filename(),
          script->lineno(), script->column().oneOriginValue(), startOffset, a,
          b);
}

UniquePtr<SuperStubSites> SuperStubSites::New(
    mozilla::Span<const SuperStubRegion> regions,
    mozilla::Span<const SuperStubNativeOffset> icCalls,
    mozilla::Span<const SuperStubNativeOffset> sideExitTargets,
    mozilla::Span<const uint32_t> warmUpChecks) {
  static_assert(sizeof(SuperStubSites) <= HeaderSize &&
                HeaderSize % alignof(SuperStubSite) == 0);
  static_assert(alignof(SuperStubNativeOffset) == alignof(uint32_t));
  size_t size = HeaderSize + regions.size() * sizeof(SuperStubSite) +
                (icCalls.size() + sideExitTargets.size()) *
                    sizeof(SuperStubNativeOffset) +
                warmUpChecks.size() * sizeof(uint32_t);
  void* raw = js_pod_malloc<uint8_t>(size);
  if (!raw) {
    return nullptr;
  }
  UniquePtr<SuperStubSites> table(
      new (raw) SuperStubSites(regions.size(), icCalls.size(),
                               sideExitTargets.size(), warmUpChecks.size()));
  for (size_t i = 0; i < regions.size(); i++) {
    new (&table->sitesBegin()[i]) SuperStubSite(regions[i]);
  }
  std::copy(icCalls.begin(), icCalls.end(), table->icCallsBegin());
  std::copy(sideExitTargets.begin(), sideExitTargets.end(),
            table->sideExitTargetsBegin());
  std::copy(warmUpChecks.begin(), warmUpChecks.end(),
            table->warmUpChecksBegin());
  return table;
}

void SuperStubSites::toggleWarmUpChecks(JitCode* code, bool on) {
  MOZ_ASSERT(warmUpChecksOn_ != on);
  warmUpChecksOn_ = on;
  if (SuperStubProfile()) {
    return;
  }
  for (uint32_t toggleOffset : warmUpChecks()) {
    CodeLocationLabel toggle(code, CodeOffset(toggleOffset));
    if (on) {
      Assembler::ToggleToJmp(toggle);
    } else {
      Assembler::ToggleToCmp(toggle);
    }
  }
}

SuperStubSites::~SuperStubSites() {
  for (SuperStubSite& site : sites()) {
    site.~SuperStubSite();
  }
}

bool jit::InitSuperStubRegions(
    JSContext* cx, JSScript* script, BaselineScript* baselineScript,
    mozilla::Span<const SuperStubRegion> regions,
    mozilla::Span<const SuperStubNativeOffset> icCalls,
    mozilla::Span<const SuperStubNativeOffset> sideExitTargets,
    mozilla::Span<const uint32_t> warmUpChecks) {
  ICScript* icScript = script->jitScript()->icScript();
  FILE* profile = SuperStubProfile();
  // With promotion, the script's SuperStub entries are made once it promotes
  // a region, unless profiling, which counts the runs of their chains from the
  // compile.
  if ((!SuperStubsPromoted() || profile) && !regions.empty() &&
      !icScript->ensureSuperStubEntries(cx, script)) {
    return false;
  }
  if (icScript->numSuperStubEntries() > 0) {
    gc::AutoMarkingLock lock(cx->zone(), icScript->markingLock());
    for (uint32_t i = icScript->numICEntries(); i < icScript->numAllICEntries();
         i++) {
      icScript->fallbackStub(i)->discardStubs(cx->zone(),
                                              &icScript->icEntry(i), lock);
    }
  }
  for (const SuperStubRegion& region : regions) {
    LogSuperStubEvent(script, "region", region.startOffset, region.lastOffset,
                      region.numICs);
    if (!icScript->superStubEntries()) {
      continue;
    }
    // The entries past a region's first keep the state the SuperFallbacks of
    // an earlier compile left them in.
    uint32_t first = icScript->superStubEntryIndex(region.startOffset);
    for (uint32_t i = first; i < first + region.numICs; i++) {
      icScript->fallbackStub(i)->state().reset();
    }
  }
  if (!regions.empty()) {
    UniquePtr<SuperStubSites> sites =
        SuperStubSites::New(regions, icCalls, sideExitTargets, warmUpChecks);
    if (!sites) {
      ReportOutOfMemory(cx);
      return false;
    }
    baselineScript->initSuperStubSites(std::move(sites));
  }
  for (SuperStubSite& site : baselineScript->superStubSites()) {
    site.firstICEntry = icScript->icEntryIndex(icScript->fallbackStubForICEntry(
        &icScript->icEntryFromPCOffset(site.region.startOffset)));
    if (profile && !site.profiledRuns.appendN(SuperStubSite::ProfiledRuns(),
                                              site.region.numICs + 1)) {
      ReportOutOfMemory(cx);
      return false;
    }
  }
  if (profile) {
    BeginSuperStubProfileLine(profile, script, "compile", 0);
    fprintf(profile, "\t%zu\n", regions.size());
  }
  return true;
}

// The most ICs and ops of a region, so that its SuperStub likely fits in the
// operand ids and stub data a stub can have.
static constexpr uint32_t SuperStubMaxICs = 32;
static constexpr uint32_t SuperStubMaxOps = 96;

class MOZ_STATIC_CLASS SuperStubFormTable {
  SuperStubForm table_[JSOP_LIMIT] = {};

  constexpr void set(JSOp op, SuperStubForm form) {
    table_[size_t(op)] = form;
  }

 public:
  SuperStubForm lookup(JSOp op) const { return table_[size_t(op)]; }

  constexpr SuperStubFormTable() {
    set(JSOp::GetLocal, SuperStubForm::Cheap);
    set(JSOp::SetLocal, SuperStubForm::Cheap);
    set(JSOp::Pop, SuperStubForm::Cheap);
    set(JSOp::PopN, SuperStubForm::Cheap);
    set(JSOp::Dup, SuperStubForm::Cheap);
    set(JSOp::Dup2, SuperStubForm::Cheap);
    set(JSOp::Swap, SuperStubForm::Cheap);
    set(JSOp::Nop, SuperStubForm::Cheap);
    set(JSOp::NopDestructuring, SuperStubForm::Cheap);
    set(JSOp::NopIsAssignOp, SuperStubForm::Cheap);
    set(JSOp::Lineno, SuperStubForm::Cheap);
    set(JSOp::Undefined, SuperStubForm::Cheap);
    set(JSOp::Null, SuperStubForm::Cheap);
    set(JSOp::True, SuperStubForm::Cheap);
    set(JSOp::False, SuperStubForm::Cheap);
    set(JSOp::Zero, SuperStubForm::Cheap);
    set(JSOp::One, SuperStubForm::Cheap);
    set(JSOp::Int8, SuperStubForm::Cheap);
    set(JSOp::Uint16, SuperStubForm::Cheap);
    set(JSOp::Uint24, SuperStubForm::Cheap);
    set(JSOp::Int32, SuperStubForm::Cheap);
    set(JSOp::String, SuperStubForm::Cheap);
    set(JSOp::GetArg, SuperStubForm::Cheap);
    set(JSOp::SetArg, SuperStubForm::Cheap);
    set(JSOp::GetAliasedVar, SuperStubForm::Cheap);
    set(JSOp::SetAliasedVar, SuperStubForm::Cheap);
    set(JSOp::JumpIfFalse, SuperStubForm::Cheap);
    set(JSOp::JumpIfTrue, SuperStubForm::Cheap);
    set(JSOp::JumpTarget, SuperStubForm::Cheap);
    set(JSOp::Add, SuperStubForm::Result);
    set(JSOp::Sub, SuperStubForm::Result);
    set(JSOp::Mul, SuperStubForm::Result);
    set(JSOp::Div, SuperStubForm::Result);
    set(JSOp::Mod, SuperStubForm::Result);
    set(JSOp::Pow, SuperStubForm::Result);
    set(JSOp::BitOr, SuperStubForm::Result);
    set(JSOp::BitXor, SuperStubForm::Result);
    set(JSOp::BitAnd, SuperStubForm::Result);
    set(JSOp::Lsh, SuperStubForm::Result);
    set(JSOp::Rsh, SuperStubForm::Result);
    set(JSOp::Ursh, SuperStubForm::Result);
    set(JSOp::Pos, SuperStubForm::Result);
    set(JSOp::Neg, SuperStubForm::Result);
    set(JSOp::BitNot, SuperStubForm::Result);
    set(JSOp::Inc, SuperStubForm::Result);
    set(JSOp::Dec, SuperStubForm::Result);
    set(JSOp::ToNumeric, SuperStubForm::Result);
    set(JSOp::Eq, SuperStubForm::Result);
    set(JSOp::Ne, SuperStubForm::Result);
    set(JSOp::StrictEq, SuperStubForm::Result);
    set(JSOp::StrictNe, SuperStubForm::Result);
    set(JSOp::Lt, SuperStubForm::Result);
    set(JSOp::Le, SuperStubForm::Result);
    set(JSOp::Gt, SuperStubForm::Result);
    set(JSOp::Ge, SuperStubForm::Result);
    set(JSOp::GetProp, SuperStubForm::Result);
    set(JSOp::GetElem, SuperStubForm::Result);
    set(JSOp::GetGName, SuperStubForm::GlobalResult);
    set(JSOp::SetProp, SuperStubForm::StoreLast);
    set(JSOp::StrictSetProp, SuperStubForm::StoreLast);
    set(JSOp::SetElem, SuperStubForm::StoreLast);
    set(JSOp::StrictSetElem, SuperStubForm::StoreLast);
    set(JSOp::InitProp, SuperStubForm::InitFirst);
    set(JSOp::InitHiddenProp, SuperStubForm::InitFirst);
    set(JSOp::InitLockedProp, SuperStubForm::InitFirst);
    set(JSOp::InitElem, SuperStubForm::InitFirst);
    set(JSOp::InitHiddenElem, SuperStubForm::InitFirst);
    set(JSOp::InitLockedElem, SuperStubForm::InitFirst);
  }
};

static constexpr SuperStubFormTable SuperStubForms;

SuperStubForm jit::GetSuperStubForm(JSScript* script, jsbytecode* pc) {
  JSOp op = JSOp(*pc);
  SuperStubForm form = SuperStubForms.lookup(op);
  if ((op == JSOp::GetArg || op == JSOp::SetArg) && script->needsArgsObj()) {
    return SuperStubForm::None;
  }
  if (form == SuperStubForm::GlobalResult && script->hasNonSyntacticScope()) {
    return SuperStubForm::None;
  }
  // Baseline code counts the runs of jump targets for code coverage.
  if (op == JSOp::JumpTarget && script->hasScriptCounts()) {
    return SuperStubForm::None;
  }
  return form;
}

bool jit::SuperStubOpPushesBoolean(JSOp op) {
  switch (op) {
    case JSOp::Eq:
    case JSOp::Ne:
    case JSOp::StrictEq:
    case JSOp::StrictNe:
    case JSOp::Lt:
    case JSOp::Le:
    case JSOp::Gt:
    case JSOp::Ge:
      return true;
    default:
      return false;
  }
}

// A region takes in a conditional jump only as a side exit, which jumps
// forward on the boolean the op before it pushed, and takes in a jump target
// only as the jump's fall through, which the frontend may have made the
// target of other jumps too.
static bool ContinuesRegion(JSScript* script, const DenseBitmap& targets,
                            jsbytecode* prev, jsbytecode* pc) {
  switch (JSOp(*pc)) {
    case JSOp::JumpIfFalse:
    case JSOp::JumpIfTrue:
      return SuperStubOpPushesBoolean(JSOp(*prev)) && GET_JUMP_OFFSET(pc) > 0;
    case JSOp::JumpTarget:
      return (JSOp(*prev) == JSOp::JumpIfFalse ||
              JSOp(*prev) == JSOp::JumpIfTrue) &&
             !targets.getBit(script->pcToOffset(pc));
    default:
      return true;
  }
}

static bool IsICForm(SuperStubForm form) {
  return form != SuperStubForm::None && form != SuperStubForm::Cheap;
}

// The inputs of the IC before those it takes off the stack.
static uint32_t NumOtherInputs(SuperStubForm form) {
  return form == SuperStubForm::GlobalResult ? 1 : 0;
}

// Calls visit with the first and last ops and the ICs of each region of the
// script, in one forward pass. Only jumps to loop heads go backward, and no
// region takes in a loop head, so the pass has seen every jump to an op by the
// time it reaches it.
template <typename F>
[[nodiscard]] static bool ForEachSuperStubRegion(JSScript* script, F visit) {
  DenseBitmap targets;
  if (!targets.ensureSpace(script->length() / JS_BITS_PER_WORD + 1)) {
    return false;
  }
  auto markTarget = [&](uint32_t offset) {
    targets.word(offset / JS_BITS_PER_WORD) |= uintptr_t(1)
                                               << (offset % JS_BITS_PER_WORD);
  };
  for (const TryNote& tn : script->trynotes()) {
    markTarget(tn.start + tn.length);
  }

  jsbytecode* start = nullptr;
  jsbytecode* last = nullptr;
  jsbytecode* prev = nullptr;
  uint32_t numICs = 0;
  uint32_t numOps = 0;
  auto endRegion = [&]() {
    bool ok =
        numICs < JitOptions.superStubMinICs || visit(start, last, numICs);
    start = nullptr;
    return ok;
  };
  for (jsbytecode* pc = script->code(); pc < script->codeEnd();
       pc += GetBytecodeLength(pc)) {
    BytecodeLocation loc(script, pc);
    if (loc.isJump()) {
      MOZ_ASSERT_IF(loc.getJumpTarget() < loc,
                    loc.getJumpTarget().is(JSOp::LoopHead));
      markTarget(loc.getJumpTargetOffset(script));
    } else if (loc.is(JSOp::TableSwitch)) {
      markTarget(loc.getTableSwitchDefaultOffset(script));
      int32_t numCases = loc.getTableSwitchHigh() - loc.getTableSwitchLow() + 1;
      for (int32_t i = 0; i < numCases; i++) {
        markTarget(loc.tableSwitchCaseOffset(script, i));
      }
    }

    SuperStubForm form = GetSuperStubForm(script, pc);
    if (start) {
      if (numICs < SuperStubMaxICs && numOps < SuperStubMaxOps &&
          form != SuperStubForm::None &&
          ContinuesRegion(script, targets, prev, pc)) {
        prev = pc;
        numOps++;
        if (IsICForm(form)) {
          last = pc;
          numICs++;
        }
        continue;
      }
      if (!endRegion()) {
        return false;
      }
    }
    if (IsICForm(form)) {
      start = last = prev = pc;
      numICs = 1;
      numOps = 1;
    }
  }
  return !start || endRegion();
}

static bool AppendICOffsets(JSScript* script, jsbytecode* start,
                            jsbytecode* last, SuperStubEntryOffsets& offsets) {
  for (jsbytecode* pc = start; pc <= last; pc += GetBytecodeLength(pc)) {
    if (IsICForm(GetSuperStubForm(script, pc)) &&
        !offsets.append(script->pcToOffset(pc))) {
      return false;
    }
  }
  return true;
}

bool jit::CollectSuperStubEntryOffsets(JSScript* script,
                                       SuperStubEntryOffsets& offsets) {
  return ForEachSuperStubRegion(
      script, [&](jsbytecode* start, jsbytecode* last, uint32_t numICs) {
        return AppendICOffsets(script, start, last, offsets);
      });
}

bool jit::SuperStubsEnabled() {
#ifndef JS_CODEGEN_X64
  return false;
#endif
  return JitOptions.superStubs && !JitOptions.enableICFramePointers;
}

bool jit::SuperStubsPromoted() {
  return SuperStubsEnabled() && JitOptions.superStubPromotionWarmUp > 0;
}

bool jit::SuperStubsProfiled() { return SuperStubProfile(); }

// Whether a SuperStub can take in the stub for an op of the form. The code of
// a SuperStub has one count of the values its stub frames trace, so it takes
// in no stub whose stub frame traces values.
static bool CanTakeStub(ICCacheIRStub* stub, jsbytecode* pc,
                        SuperStubForm form) {
  const CacheIRStubInfo* info = stub->stubInfo();
  if (stub->jitCode()->localTracingSlots() > 0) {
    return false;
  }
  if (NumInputsForCacheKind(info->kind()) !=
      StackUses(JSOp(*pc), pc) + NumOtherInputs(form)) {
    return false;
  }
  for (uint32_t field = 0;; field++) {
    StubField::Type type = info->fieldType(field);
    if (type == StubField::Type::Limit) {
      return true;
    }
    if (type == StubField::Type::ICScript) {
      return false;
    }
  }
}

static mozilla::Maybe<ValueType> ResultType(CacheOp op) {
  switch (op) {
#define RESULT_TYPE(op, type) \
  case CacheOp::op:           \
    return mozilla::Some(ValueType::type);
    CACHE_IR_RESULT_TYPES(RESULT_TYPE)
#undef RESULT_TYPE
    default:
      return mozilla::Nothing();
  }
}

// The first stub of the IC of the op a SuperStub can take in, if any.
static ICCacheIRStub* FirstTakeableStub(ICEntry& entry, jsbytecode* pc,
                                        SuperStubForm form) {
  for (ICStub* iter = entry.firstStub();
       !iter->isFallback(); iter = iter->toCacheIRStub()->next()) {
    if (CanTakeStub(iter->toCacheIRStub(), pc, form)) {
      return iter->toCacheIRStub();
    }
  }
  return nullptr;
}

// A run of a promoted region calls the chain of its SuperStubs instead of that
// of each of its ICs, saving a call for each IC past its first, so a region
// with more ICs pays for transpiling and attaching its SuperStub in fewer runs.
// The runs are those since its first IC last attached a stub, which goes at
// the head of its chain, so that a region whose stubs keep changing waits for
// them to settle. No region promotes before superStubPromotionWarmUp runs, so
// that the many scripts that run a few hundred times and go away, as pages
// load them again, don't pay for promoting their regions.
uint32_t jit::SuperStubPromotionRuns(const SuperStubRegion& region) {
  uint64_t callsSavedPerRun = std::max(region.numICs - 1, 1u);
  uint64_t runs = std::max<uint64_t>(
      (JitOptions.superStubPromotionCallsSaved + callsSavedPerRun - 1) /
          callsSavedPerRun,
      JitOptions.superStubPromotionWarmUp);
  return uint32_t(std::min<uint64_t>(runs, UINT32_MAX));
}

uint32_t jit::SuperStubHintWarmUpCount() {
  return JitOptions.baselineJitWarmUpThreshold + 2 * SuperStubHotRegionRuns;
}

bool jit::RecordSuperStubHint(JSContext* cx, BaselineFrame* frame,
                              uint32_t toggleOffset) {
  JSScript* script = frame->script();
  ICScript* icScript = frame->icScript();
  JitHintsMap* jitHints = cx->runtime()->jitRuntime()->getJitHintsMap();
  jitHints->setSuperStubHint(script);
  script->baselineScript()->forEachSuperStubRegion(
      [&](const SuperStubRegion& region) {
        uint32_t entryIndex = icScript->superStubEntryIndex(region.startOffset);
        // A run failing on to the next stub of the chain counts again.
        uint32_t runs = 0;
        for (ICStub* stub = icScript->icEntry(entryIndex).firstStub();;
             stub = stub->toCacheIRStub()->next()) {
          runs += stub->enteredCount();
          if (stub->isFallback()) {
            break;
          }
        }
        if (runs >= SuperStubHotRegionRuns) {
          jitHints->setHotSuperStubRegion(script, region.startOffset);
        }
      });

  JitCode* code = script->baselineScript()->method();
  AutoWritableJitCode awjc(code);
  Assembler::ToggleToCmp(CodeLocationLabel(code, CodeOffset(toggleOffset)));
  return true;
}

static bool ICRan(ICScript* icScript, ICEntry& entry) {
  return !entry.firstStub()->isFallback() ||
         icScript->fallbackStubForICEntry(&entry)->enteredCount() > 0;
}

// The offset of the last IC of the script that ran before the compile, or
// zero if none did.
static uint32_t LastRanICOffset(ICScript* icScript) {
  for (uint32_t i = icScript->numICEntries(); i > 0; i--) {
    if (ICRan(icScript, icScript->icEntry(i - 1))) {
      return icScript->fallbackStub(i - 1)->pcOffset();
    }
  }
  return 0;
}

// Whether the region's first IC was passed over before the compile: it didn't
// run, but an IC past the region did. Such a region is likely on a path the
// script rarely takes, where the SuperStub would cost more than its runs save,
// while one no IC past ran is likely code the script hasn't reached yet, such
// as a loop after the one a compile on entering a loop came from.
static bool SuperStubRegionPassedOver(JSScript* script, ICScript* icScript,
                                      jsbytecode* start, jsbytecode* last,
                                      uint32_t lastRanOffset) {
  if (script->pcToOffset(last) >= lastRanOffset) {
    return false;
  }
  BytecodeLocation loc(script, start);
  while (!IsICForm(GetSuperStubForm(script, loc.toRawBytecode()))) {
    loc = loc.next();
  }
  return !ICRan(icScript,
                icScript->icEntryFromPCOffset(loc.bytecodeToOffset(script)));
}

bool jit::PlanSuperStubRegions(JSContext* cx, JSScript* script,
                               SuperStubRegionVector& regions,
                               bool* recordsHint) {
  *recordsHint = false;
  if (!SuperStubsEnabled()) {
    return true;
  }
  JitRuntime* jrt = cx->runtime()->jitRuntime();
  JitHintsMap* jitHints = !JitOptions.disableJitHints && jrt->hasJitHintsMap()
                              ? jrt->getJitHintsMap()
                              : nullptr;
  // Regions cost the code nothing until they are promoted, so code that
  // promotes them plans every region.
  if (SuperStubsPromoted()) {
    if (script->isDebuggee()) {
      return true;
    }
    bool ok = ForEachSuperStubRegion(
        script, [&](jsbytecode* start, jsbytecode* last, uint32_t numICs) {
          return regions.append(SuperStubRegion{
              uint32_t(script->pcToOffset(start)),
              uint32_t(script->pcToOffset(last)), 0, 0, numICs});
        });
    if (!ok) {
      ReportOutOfMemory(cx);
      return false;
    }
    return true;
  }
  bool hasHint = jitHints && jitHints->mightHaveSuperStubHint(script);
  bool eager =
      script->getWarmUpCount() <= JitOptions.baselineJitWarmUpThreshold;
  if (eager && !hasHint) {
    return true;
  }
  ICScript* icScript = script->jitScript()->icScript();
  auto isGeneric = [&](uint32_t offset) {
    return icScript->superStubEntries() &&
           icScript->fallbackStub(icScript->superStubEntryIndex(offset))
                   ->state()
                   .mode() == ICState::Mode::Generic;
  };
  bool makesEntries = !icScript->superStubEntries();
  uint32_t lastRanOffset = eager ? 0 : LastRanICOffset(icScript);
  SuperStubEntryOffsets entryOffsets;
  bool ok = ForEachSuperStubRegion(
      script, [&](jsbytecode* start, jsbytecode* last, uint32_t numICs) {
        if (makesEntries &&
            !AppendICOffsets(script, start, last, entryOffsets)) {
          return false;
        }
        uint32_t startOffset = script->pcToOffset(start);
        if (isGeneric(startOffset) ||
            (eager &&
             !jitHints->mightHaveHotSuperStubRegion(script, startOffset)) ||
            (!eager && SuperStubRegionPassedOver(script, icScript, start, last,
                                                 lastRanOffset)) ||
            (jitHints && jitHints->mightHaveUnprofitableSuperStubRegion(
                             script, startOffset))) {
          return true;
        }
        return regions.append(SuperStubRegion{
            startOffset, uint32_t(script->pcToOffset(last)), 0, 0, numICs});
      });
  if (!ok) {
    ReportOutOfMemory(cx);
    return false;
  }
  if (regions.empty()) {
    return true;
  }
  *recordsHint = jitHints && !hasHint;
  return !makesEntries || icScript->initSuperStubEntries(cx, entryOffsets);
}

// The value of the field of a SuperStub for the operand of the op.
static uint64_t OpOperandField(JSScript* script, BytecodeLocation loc) {
  switch (loc.getOp()) {
    case JSOp::GetLocal:
    case JSOp::SetLocal:
      return uint32_t(BaselineFrame::reverseOffsetOfLocal(loc.local()));
    case JSOp::GetArg:
    case JSOp::SetArg:
      return uint32_t(JitFrameLayout::offsetOfActualArg(loc.arg()));
    case JSOp::GetAliasedVar:
    case JSOp::SetAliasedVar: {
      EnvironmentCoordinate ec(loc.toRawBytecode());
      if (EnvironmentObject::nonExtensibleIsFixedSlot(ec)) {
        return NativeObject::getFixedSlotOffset(ec.slot());
      }
      return EnvironmentObject::nonExtensibleDynamicSlotIndex(ec) *
             sizeof(Value);
    }
    case JSOp::Zero:
      return 0;
    case JSOp::One:
      return 1;
    case JSOp::Int8:
      return uint32_t(loc.getInt8());
    case JSOp::Uint16:
      return loc.getUint16();
    case JSOp::Uint24:
      return loc.getUint24();
    case JSOp::Int32:
      return uint32_t(loc.getInt32());
    case JSOp::String:
      return uintptr_t(script->getString(loc.toRawBytecode()));
    default:
      MOZ_CRASH("Op without an operand field");
  }
}

namespace {

// Writes the CacheIR of a region's SuperStub from the stubs of its ICs. The
// stack starts out as the frame's, and its values become operands of the
// SuperStub as the region's ops use them.
// Where the Baseline code's call of the IC of the op returns.
static uint8_t* ICReturnAddress(JSScript* script, uint32_t pcOffset) {
  BaselineScript* baselineScript = script->baselineScript();
  return baselineScript->returnAddressForEntry(
      baselineScript->retAddrEntryFromPCOffset(pcOffset,
                                               RetAddrEntry::Kind::IC));
}

// The offset in an ICScript of the script of the first stub of the IC of the
// op at pcOffset.
static uint32_t ICFirstStubOffset(JSScript* script, uint32_t pcOffset) {
  ICScript* icScript = script->jitScript()->icScript();
  return ICScript::offsetOfFirstStub(
      icScript->icEntryIndex(icScript->fallbackStubForICEntry(
          &icScript->icEntryFromPCOffset(pcOffset))));
}

// With promotion, whether the failures of a region's IC, icIndex past its
// first, call the IC's chain and continue the SuperStub with its result,
// instead of leaving it to the code of the region's ops.
static bool CallsOut(SuperStubForm form, uint32_t icIndex) {
  return icIndex > 0 &&
         (form == SuperStubForm::Result || form == SuperStubForm::GlobalResult);
}

// Where the out-of-line call of the chain of the region returns.
static uint8_t* OutOfLineReturnAddress(JSScript* script, uint32_t regionStart) {
  BaselineScript* baselineScript = script->baselineScript();
  return baselineScript->method()->raw() +
         baselineScript->superStubRegion(regionStart).outOfLineReturnOffset;
}

class MOZ_RAII SuperStubBuilder {
  static constexpr uint32_t None = UINT32_MAX;

  // A value on the stack: the frame's value at a depth the region didn't
  // change, an operand, or both once loaded. Values on the stack at the
  // region's start that are the same value share an alias, the least depth
  // holding it then.
  struct StackEntry {
    uint32_t frameDepth;
    uint32_t operand;
    uint32_t alias = None;
  };

  // The ops loading and storing slots count in order, the last of a slot's
  // giving the frame offset of the slot.
  struct SlotOperand {
    uint32_t slot;
    uint32_t operand;
    uint32_t slotOp;
  };

  JSScript* script_;
  CacheIRWriter& writer_;
  uint32_t regionStart_;
  uint32_t nfixed_;
  uint32_t entryDepth_;
  uint32_t peakDepth_;
  Vector<StackEntry, 16, SystemAllocPolicy> stack_;
  // The operands holding locals and arguments, counting arguments after the
  // locals.
  Vector<SlotOperand, 8, SystemAllocPolicy> slots_;
  bool ok_ = true;
  // Whether the ops added so far wrote the frame or the heap.
  bool wrote_ = false;
  // The ICs added so far.
  uint32_t numICs_ = 0;
  // Whether the last IC exited on its comparison for the conditional jump
  // after it.
  bool testedComparison_ = false;
  bool promoted_;
  // Whether the last op added was an IC pushing its result.
  bool lastPushedResult_ = false;
  // Whether a part of the SuperStub makes calls.
  bool makesCalls_;
  // The ICs of the ops added so far, by which the entry of the next op's IC
  // is past that of the region's first.
  uint32_t icEntryDelta_ = 0;
  uint32_t numSlotOps_ = 0;
  SuperStubFieldSources sources_;

  void recordField(const SuperStubFieldSource& source) {
    ok_ &= sources_.append(source);
  }

  void recordOperandField(BytecodeLocation loc) {
    recordField(mozilla::AsVariant(SuperStubOpOperand{
        uint32_t(script_->pcToOffset(loc.toRawBytecode())) - regionStart_}));
  }

  uint32_t operandField(BytecodeLocation loc) {
    recordOperandField(loc);
    return uint32_t(OpOperandField(script_, loc));
  }

  uint32_t pcDelta(BytecodeLocation loc) const {
    return uint32_t(script_->pcToOffset(loc.toRawBytecode())) - regionStart_;
  }

  // With promotion, how the code calls the IC of the op, which takes its
  // inputs off the top of the stack.
  void writeICCall(BytecodeLocation loc) {
    if (!promoted_) {
      return;
    }
    BaselineScript* baselineScript = script_->baselineScript();
    uint32_t base = stack_.length() - StackUses(loc.getOp(), loc.toRawBytecode());
    if (numICs_ == 0) {
      writer_.superStubEnter(loc.getOp(), belowPeak(base), makesCalls_,
                             OutOfLineReturnAddress(script_, regionStart_));
      recordField(mozilla::AsVariant(SuperStubOutOfLineReturnAddress{}));
      // The code passes the first two inputs of the op in R0 and R1, which
      // SuperStubEnter also stores to the frame.
      uint32_t numInRegs = std::min(uint32_t(stack_.length()) - base, 2u);
      for (uint32_t i = 0; i < numInRegs; i++) {
        setOperand(base + i, writer_.loadSuperStubInput(i).id());
      }
      writer_.superStubRegionICs(ICFirstStubOffset(script_, regionStart_));
      recordField(mozilla::AsVariant(SuperStubRegionICs{}));
    }
    uint32_t pcOffset = script_->pcToOffset(loc.toRawBytecode());
    writer_.superStubICCall(loc.getOp(), belowPeak(base),
                            baselineScript->superStubICCall(pcOffset),
                            ICReturnAddress(script_, pcOffset));
    recordField(mozilla::AsVariant(SuperStubICCallAddress{pcDelta(loc)}));
    recordField(mozilla::AsVariant(SuperStubICReturnAddress{pcDelta(loc)}));
  }

  // With promotion, where the next side exit, that of the conditional jump,
  // returns to.
  void writeSideExitTarget(BytecodeLocation jump) {
    if (!promoted_) {
      return;
    }
    writer_.superStubSideExitTarget(
        belowPeak(stack_.length()),
        script_->baselineScript()->superStubSideExitTarget(
            script_->pcToOffset(jump.toRawBytecode())));
    recordField(mozilla::AsVariant(SuperStubSideExitAddress{pcDelta(jump)}));
  }

  void pushInt32(BytecodeLocation loc) {
    push(writer_.loadInt32Constant(operandField(loc)).id());
  }

  uint32_t belowPeak(uint32_t depth) const {
    MOZ_RELEASE_ASSERT(depth < peakDepth_);
    return peakDepth_ - depth;
  }

  // The values with an alias share one operand, so that the ops of later ICs
  // see what earlier ones guarded about it.
  uint32_t operandAt(size_t depth) {
    StackEntry& entry = stack_[depth];
    if (entry.operand == None) {
      setOperand(depth,
                 writer_.loadBaselineStackValue(belowPeak(entry.frameDepth))
                     .id());
    }
    return entry.operand;
  }

  void setOperand(size_t depth, uint32_t operand) {
    StackEntry& entry = stack_[depth];
    entry.operand = operand;
    if (entry.alias == None) {
      return;
    }
    for (StackEntry& same : stack_) {
      if (same.alias == entry.alias && same.operand == None) {
        same.operand = operand;
      }
    }
  }

  void aliasEntryStack(uint32_t start);

  void push(uint32_t operand) {
    ok_ &= stack_.append(StackEntry{None, operand});
  }

  uint32_t loadSlot(BytecodeLocation loc, uint32_t slot) {
    for (const SlotOperand& s : slots_) {
      if (s.slot == slot) {
        return s.operand;
      }
    }
    uint32_t operand = writer_.loadBaselineFrameSlot(operandField(loc)).id();
    ok_ &= slots_.append(SlotOperand{slot, operand, numSlotOps_++});
    return operand;
  }

  void storeSlot(BytecodeLocation loc, uint32_t slot) {
    uint32_t operand = operandAt(stack_.length() - 1);
    writer_.storeBaselineFrameSlot(operandField(loc),
                                   ValOperandId(uint16_t(operand)));
    uint32_t slotOp = numSlotOps_++;
    wrote_ = true;
    for (SlotOperand& s : slots_) {
      if (s.slot == slot) {
        s.operand = operand;
        s.slotOp = slotOp;
        return;
      }
    }
    ok_ &= slots_.append(SlotOperand{slot, operand, slotOp});
  }

  // Writes the stack values the region changed to the frame, loading those
  // it moved before storing any.
  void storeStack() {
    for (uint32_t depth = 0; depth < stack_.length(); depth++) {
      if (stack_[depth].frameDepth != depth) {
        operandAt(depth);
      }
    }
    for (uint32_t depth = 0; depth < stack_.length(); depth++) {
      StackEntry& entry = stack_[depth];
      if (entry.frameDepth != depth) {
        writer_.storeBaselineStackValue(belowPeak(depth),
                                        ValOperandId(uint16_t(entry.operand)));
        wrote_ |= depth < entryDepth_;
        entry.frameDepth = depth;
      }
    }
  }

  // Drops the operands holding the stack and the slots, once the frame holds
  // their values.
  void forgetOperands() {
    for (uint32_t depth = 0; depth < stack_.length(); depth++) {
      MOZ_ASSERT(stack_[depth].frameDepth == depth);
      stack_[depth].operand = None;
    }
    slots_.clear();
  }

  using StackOperands = Vector<uint32_t, 16, SystemAllocPolicy>;

  // Starts the ops of the next IC, whose failures write the stack values the
  // region changed. Those values are in the operands changed, which stay alive
  // through the IC's ops.
  void startIC(StackOperands& changed, bool callsOut);
  void keepAlive(const StackOperands& changed);

  void addIC(BytecodeLocation loc, SuperStubForm form, ICCacheIRStub* stub,
             bool jumpFollows);
  void joinCallOut(size_t depth, mozilla::Maybe<ValueType> resultType,
                   mozilla::Maybe<bool> exitIfTrue);

  [[nodiscard]] bool succeeded() const;

 public:
  SuperStubBuilder(JSScript* script, CacheIRWriter& writer,
                   uint32_t regionStart, uint32_t start, uint32_t entryDepth,
                   uint32_t peakDepth, ICEntry* entries, bool makesCalls)
      : script_(script),
        writer_(writer),
        regionStart_(regionStart),
        nfixed_(script->nfixed()),
        entryDepth_(entryDepth),
        peakDepth_(peakDepth),
        promoted_(SuperStubsPromoted()),
        makesCalls_(makesCalls) {
    writer_.superStubICEntries(entries);
    recordField(mozilla::AsVariant(SuperStubICEntries{}));
    for (uint32_t depth = 0; depth < entryDepth; depth++) {
      push(None);
      stack_.back().frameDepth = depth;
    }
    aliasEntryStack(start);
  }

  // Adds the region's op, with the stub for its IC if it has one, and
  // whether the region's next op is a conditional jump.
  void add(BytecodeLocation loc, ICCacheIRStub* stub, bool jumpFollows);

  // Writes the stack values the region changed to the frame. Returns false
  // on OOM.
  [[nodiscard]] bool finish();

  // Ends the SuperStub at the next IC, that of the op at loc, which fails
  // every time instead of running a stub. Returns false on OOM.
  [[nodiscard]] bool finishAtUnfilledIC(BytecodeLocation loc);

  // Where each field written comes from.
  SuperStubFieldSources& fieldSources() { return sources_; }
};

}  // namespace

void SuperStubBuilder::startIC(StackOperands& changed, bool callsOut) {
  // With promotion, the chain's fallback continues at the code of the region's
  // first IC, so a SuperStub failing before it changed anything outside the
  // stub can leave the input to the next one, which may take in the stubs it
  // failed on at a later IC.
  writer_.superStubIC((numICs_ == 0 || promoted_) && !wrote_ && !callsOut);
  for (uint32_t depth = 0; depth < stack_.length(); depth++) {
    if (stack_[depth].frameDepth == depth) {
      continue;
    }
    uint32_t operand = operandAt(depth);
    writer_.superStubStackValue(belowPeak(depth),
                                ValOperandId(uint16_t(operand)));
    ok_ &= changed.append(operand);
  }
}

void SuperStubBuilder::keepAlive(const StackOperands& changed) {
  for (uint32_t operand : changed) {
    writer_.keepOperandAlive(ValOperandId(uint16_t(operand)));
  }
}

// Ends the ops of an IC whose failures call its chain, giving where the frame
// holds the operands of the stack below depth and of the slots, which those
// failures load again once the chain returns: the frame holds a stack value
// the region changed once the failures wrote it. The SuperStub continues with
// a result of the type its ops give, or with the side exit of the conditional
// jump the IC's comparison was tested for.
void SuperStubBuilder::joinCallOut(size_t depth,
                                   mozilla::Maybe<ValueType> resultType,
                                   mozilla::Maybe<bool> exitIfTrue) {
  for (size_t i = 0; i < depth; i++) {
    if (stack_[i].operand != None) {
      writer_.superStubJoinStackValue(belowPeak(i), stack_[i].operand);
    }
  }
  for (const SlotOperand& s : slots_) {
    writer_.superStubJoinSlot(s.slotOp, s.operand);
  }
  writer_.superStubCallOutJoin(resultType.isSome(),
                               resultType.valueOr(ValueType::Undefined),
                               exitIfTrue.isSome(), exitIfTrue.valueOr(false));
}

// Whether the op leaves a comparison the stub's conditional jump after it can
// branch on instead of a boolean result.
static bool IsTestableComparison(CacheOp op) {
  return op == CacheOp::CompareInt32Result || op == CacheOp::CompareDoubleResult;
}

// Finds the values on the stack at start, the op the SuperStub starts at, that
// are the same value, following the ops of its basic block from the op of the
// previous IC: the copies of Dup, Dup2 and Swap, and the values of locals and
// arguments the block hasn't set since.
void SuperStubBuilder::aliasEntryStack(uint32_t start) {
  ICScript* icScript = script_->jitScript()->icScript();
  uint32_t index = icScript->icEntryIndex(icScript->fallbackStubForICEntry(
      &icScript->icEntryFromPCOffset(start)));
  BytecodeLocation loc(script_, script_->code());
  if (index > 0) {
    loc = BytecodeLocation(
        script_,
        script_->offsetToPC(icScript->fallbackStub(index - 1)->pcOffset()))
              .next();
  }

  // A value's symbol: the slot and its version for locals and arguments, or a
  // value of its own.
  enum class Kind : uint64_t { Own, Slot };
  uint64_t numOwn = 0;
  auto symbol = [](Kind kind, uint64_t version, uint64_t index) {
    return (uint64_t(kind) << 60) | (version << 32) | index;
  };
  Vector<uint64_t, 16, SystemAllocPolicy> stack;
  Vector<std::pair<uint32_t, uint32_t>, 4, SystemAllocPolicy> slotVersions;
  uint32_t lostVersion = 0;
  auto version = [&](uint32_t slot) -> uint32_t& {
    for (auto& [s, v] : slotVersions) {
      if (s == slot) {
        return v;
      }
    }
    if (!slotVersions.append(std::make_pair(slot, 0u))) {
      ok_ = false;
      return lostVersion;
    }
    return slotVersions.back().second;
  };
  auto pushSlot = [&](uint32_t slot) {
    ok_ &= stack.append(symbol(Kind::Slot, version(slot), slot));
  };

  for (; ok_ && loc.bytecodeToOffset(script_) < start; loc = loc.next()) {
    JSOp op = loc.getOp();
    if (loc.isJumpTarget()) {
      stack.clear();
      continue;
    }
    switch (op) {
      case JSOp::GetLocal:
        pushSlot(loc.local());
        continue;
      case JSOp::GetArg:
        pushSlot(nfixed_ + loc.arg());
        continue;
      case JSOp::SetLocal:
        version(loc.local())++;
        continue;
      case JSOp::SetArg:
        version(nfixed_ + loc.arg())++;
        continue;
      case JSOp::Dup:
        if (stack.length() >= 1) {
          ok_ &= stack.append(stack.back());
          continue;
        }
        break;
      case JSOp::Dup2:
        if (stack.length() >= 2) {
          uint64_t second = stack[stack.length() - 2];
          uint64_t first = stack.back();
          ok_ &= stack.append(second) && stack.append(first);
          continue;
        }
        break;
      case JSOp::Swap:
        if (stack.length() >= 2) {
          std::swap(stack[stack.length() - 2], stack.back());
          continue;
        }
        break;
      default:
        break;
    }
    size_t uses = StackUses(op, loc.toRawBytecode());
    if (uses > stack.length()) {
      stack.clear();
    } else {
      stack.shrinkBy(uses);
    }
    for (size_t i = 0; i < StackDefs(op); i++) {
      ok_ &= stack.append(symbol(Kind::Own, 0, numOwn++));
    }
  }

  size_t known = std::min(stack.length(), stack_.length());
  size_t firstKnown = stack_.length() - known;
  for (size_t depth = firstKnown; depth < stack_.length(); depth++) {
    uint64_t value = stack[stack.length() - known + (depth - firstKnown)];
    for (size_t same = firstKnown; same < depth; same++) {
      if (stack[stack.length() - known + (same - firstKnown)] == value) {
        stack_[same].alias = uint32_t(same);
        stack_[depth].alias = uint32_t(same);
        break;
      }
    }
  }
}

void SuperStubBuilder::addIC(BytecodeLocation loc, SuperStubForm form,
                             ICCacheIRStub* stub, bool jumpFollows) {
  size_t numUses = StackUses(loc.getOp(), loc.toRawBytecode());
  size_t inputsStart = stack_.length() - numUses;
  writeICCall(loc);

  // Calls clobber every register and may move the things operands point to,
  // so the stack goes through the frame, which the GC traces, around a stub
  // that makes them.
  bool makesCalls = stub->stubInfo()->makesGCCalls();
  bool callsOut = promoted_ && CallsOut(form, numICs_);
  if (makesCalls) {
    storeStack();
    forgetOperands();
    writer_.superStubCallingOp(pcDelta(loc));
  }

  StackOperands changed;
  startIC(changed, callsOut);
  if (callsOut) {
    writer_.superStubCallOut(icEntryDelta_);
  }

  uint32_t otherInput = None;
  if (form == SuperStubForm::GlobalResult) {
    JSObject* env = &script_->global().lexicalEnvironment();
    otherInput = writer_.loadObject(env).id();
    recordField(mozilla::AsVariant(SuperStubGlobalLexicalEnvironment{}));
  }
  for (size_t i = inputsStart; i < stack_.length(); i++) {
    operandAt(i);
  }

  // Inputs the stub takes twice get copies, as its ops may move or unbox
  // each of them.
  CacheIRCloner cloner(stub);
  Vector<uint32_t, 4, SystemAllocPolicy> mapped;
  auto map = [&](uint16_t input, uint32_t operand) {
    if (std::find(mapped.begin(), mapped.end(), operand) != mapped.end()) {
      operand = writer_.copyOperand(ValOperandId(uint16_t(operand))).id();
    }
    ok_ &= mapped.append(operand);
    cloner.mapOperandId(ValOperandId(input), ValOperandId(uint16_t(operand)));
  };
  uint16_t input = 0;
  if (otherInput != None) {
    map(input++, otherInput);
  }
  for (size_t i = inputsStart; i < stack_.length(); i++) {
    map(input++, stack_[i].operand);
  }
  CacheIRCloner::FieldOffsets offsets;
  cloner.recordFieldOffsets(&offsets);
  CacheIRReader reader(stub->stubInfo());
  CacheOp lastOp;
  bool testsComparison = false;
  JSOp compareOp;
  uint16_t lhs, rhs;
  do {
    lastOp = reader.readOp();
    if (jumpFollows && !makesCalls && IsTestableComparison(lastOp)) {
      compareOp = reader.jsop();
      lhs = cloner.clonedOperandId(reader.valOperandId()).id();
      rhs = cloner.clonedOperandId(reader.valOperandId()).id();
      MOZ_ASSERT(!reader.more());
      testsComparison = true;
      break;
    }
    cloner.cloneOp(lastOp, reader, writer_);
  } while (reader.more());
  ok_ &= cloner.recordedFieldOffsets();
  for (uint32_t offset : offsets) {
    recordField(mozilla::AsVariant(SuperStubPartField{numICs_, offset}));
  }
  numICs_++;
  keepAlive(changed);
  if (callsOut && !testsComparison) {
    joinCallOut(inputsStart, ResultType(lastOp),
                /* exitIfTrue = */ mozilla::Nothing());
  }
  if (makesCalls) {
    writer_.superStubAfterCalls();
    forgetOperands();
  }
  // The calls may have written the heap.
  wrote_ |= makesCalls || callsOut;

  if (testsComparison) {
    stack_.shrinkBy(numUses);
    storeStack();
    BytecodeLocation jump = loc.next();
    writeSideExitTarget(jump);
    uint32_t exit =
        SuperStubSideExit(regionStart_, script_->pcToOffset(jump.toRawBytecode()));
    bool exitIfTrue = jump.is(JSOp::JumpIfTrue);
    if (lastOp == CacheOp::CompareInt32Result) {
      writer_.superStubCompareInt32SideExit(compareOp, Int32OperandId(lhs),
                                            Int32OperandId(rhs), exitIfTrue,
                                            exit);
    } else {
      writer_.superStubCompareDoubleSideExit(compareOp, NumberOperandId(lhs),
                                             NumberOperandId(rhs), exitIfTrue,
                                             exit);
    }
    if (callsOut) {
      joinCallOut(stack_.length(), mozilla::Nothing(),
                  mozilla::Some(exitIfTrue));
    }
    testedComparison_ = true;
    return;
  }

  StackEntry pushed{None, None};
  if (form == SuperStubForm::StoreLast) {
    pushed = stack_.back();
  } else if (form == SuperStubForm::InitFirst) {
    pushed = stack_[inputsStart];
  }
  stack_.shrinkBy(numUses);
  wrote_ |=
      form == SuperStubForm::StoreLast || form == SuperStubForm::InitFirst;
  switch (form) {
    case SuperStubForm::Result:
    case SuperStubForm::GlobalResult:
      if (mozilla::Maybe<ValueType> type = ResultType(lastOp)) {
        push(writer_.loadTypedResultValue(*type).id());
      } else {
        push(writer_.loadResultValue().id());
      }
      break;
    case SuperStubForm::StoreLast:
    case SuperStubForm::InitFirst:
      ok_ &= stack_.append(pushed);
      break;
    case SuperStubForm::None:
    case SuperStubForm::Cheap:
      MOZ_CRASH("Not an IC");
  }
}

void SuperStubBuilder::add(BytecodeLocation loc, ICCacheIRStub* stub,
                           bool jumpFollows) {
  auto nextEntry = mozilla::MakeScopeExit(
      [&] { icEntryDelta_ += BytecodeOpHasIC(loc.getOp()); });
  SuperStubForm form = GetSuperStubForm(script_, loc.toRawBytecode());
  lastPushedResult_ = form == SuperStubForm::Result ||
                      form == SuperStubForm::GlobalResult;
  if (IsICForm(form)) {
    addIC(loc, form, stub, jumpFollows);
    return;
  }
  MOZ_ASSERT(!stub);

  JSOp op = loc.getOp();
  switch (op) {
    case JSOp::GetLocal:
      push(loadSlot(loc, loc.local()));
      break;
    case JSOp::GetArg:
      push(loadSlot(loc, nfixed_ + loc.arg()));
      break;
    case JSOp::SetLocal:
      storeSlot(loc, loc.local());
      break;
    case JSOp::SetArg:
      storeSlot(loc, nfixed_ + loc.arg());
      break;
    case JSOp::GetAliasedVar: {
      EnvironmentCoordinate ec(loc.toRawBytecode());
      push(writer_
               .loadBaselineAliasedVar(
                   ec.hops(), EnvironmentObject::nonExtensibleIsFixedSlot(ec),
                   operandField(loc))
               .id());
      break;
    }
    case JSOp::SetAliasedVar: {
      EnvironmentCoordinate ec(loc.toRawBytecode());
      auto val = ValOperandId(uint16_t(operandAt(stack_.length() - 1)));
      writer_.storeBaselineAliasedVar(
          ec.hops(), EnvironmentObject::nonExtensibleIsFixedSlot(ec),
          operandField(loc), val);
      wrote_ = true;
      break;
    }
    case JSOp::Pop:
      stack_.popBack();
      break;
    case JSOp::PopN:
      stack_.shrinkBy(loc.getPopCount());
      break;
    case JSOp::Dup:
      ok_ &= stack_.append(stack_.back());
      break;
    case JSOp::Dup2: {
      StackEntry second = stack_[stack_.length() - 2];
      StackEntry first = stack_.back();
      ok_ &= stack_.append(second) && stack_.append(first);
      break;
    }
    case JSOp::Swap:
      std::swap(stack_[stack_.length() - 2], stack_.back());
      break;
    case JSOp::JumpIfFalse:
    case JSOp::JumpIfTrue: {
      if (testedComparison_) {
        testedComparison_ = false;
        break;
      }
      uint32_t cond = operandAt(stack_.length() - 1);
      stack_.popBack();
      storeStack();
      writeSideExitTarget(loc);
      writer_.superStubSideExit(
          BooleanOperandId(uint16_t(cond)), op == JSOp::JumpIfTrue,
          SuperStubSideExit(regionStart_,
                            script_->pcToOffset(loc.toRawBytecode())));
      break;
    }
    case JSOp::Nop:
    case JSOp::NopDestructuring:
    case JSOp::NopIsAssignOp:
    case JSOp::Lineno:
    case JSOp::JumpTarget:
      break;
    case JSOp::Undefined:
      push(writer_.loadUndefined().id());
      break;
    case JSOp::Null:
      push(writer_.loadNull().id());
      break;
    case JSOp::True:
    case JSOp::False:
      push(writer_.loadBooleanConstant(op == JSOp::True).id());
      break;
    case JSOp::Zero:
    case JSOp::One:
    case JSOp::Int8:
    case JSOp::Uint16:
    case JSOp::Uint24:
    case JSOp::Int32:
      pushInt32(loc);
      break;
    case JSOp::String:
      push(writer_.loadConstantString(script_->getString(loc.toRawBytecode()))
               .id());
      recordOperandField(loc);
      break;
    default:
      MOZ_CRASH("Unexpected op in a SuperStub region");
  }
}

bool SuperStubBuilder::succeeded() const {
  MOZ_ASSERT_IF(ok_ && !writer_.failed(),
                sources_.length() == writer_.numStubFields());
  return ok_ && !writer_.oom();
}

bool SuperStubBuilder::finish() {
  // With promotion, the result of a last IC pushing one stays in R0, where the
  // code takes it from.
  if (promoted_ && lastPushedResult_) {
    uint32_t result = operandAt(stack_.length() - 1);
    stack_.popBack();
    storeStack();
    writer_.superStubResult(ValOperandId(uint16_t(result)));
    return succeeded();
  }
  storeStack();
  return succeeded();
}

bool SuperStubBuilder::finishAtUnfilledIC(BytecodeLocation loc) {
  writeICCall(loc);
  StackOperands changed;
  startIC(changed, /* callsOut = */ false);
  writer_.superStubUnfilledIC();
  keepAlive(changed);
  return succeeded();
}

void jit::CloneSuperStub(ICCacheIRStub* stub, ICCacheIRStub* clone) {
  ICStub* fallback = stub->next();
  while (!fallback->isFallback()) {
    fallback = fallback->toCacheIRStub()->next();
  }
  clone->setNext(fallback);
}

SuperStubReplay* jit::SuperStubReplayFor(JSContext* cx, ICFallbackStub* stub) {
  if (!cx->runtime()->hasJitRuntime()) {
    return nullptr;
  }
  SuperStubReplay* replay = cx->runtime()->jitRuntime()->superStubReplay();
  return replay && replay->fallback == stub ? replay : nullptr;
}

namespace {

class MOZ_RAII AutoSuperStubReplay {
  JitRuntime* jitRuntime_;
  SuperStubReplay* prev_;

 public:
  AutoSuperStubReplay(JSContext* cx, SuperStubReplay* replay)
      : jitRuntime_(cx->runtime()->jitRuntime()),
        prev_(jitRuntime_->superStubReplay()) {
    jitRuntime_->setSuperStubReplay(replay);
  }
  ~AutoSuperStubReplay() { jitRuntime_->setSuperStubReplay(prev_); }
};

}  // namespace

static EnvironmentObject& AliasedEnvironment(BaselineFrame* frame,
                                             EnvironmentCoordinate ec) {
  JSObject* env = frame->environmentChain();
  for (unsigned i = ec.hops(); i; i--) {
    env = &env->as<EnvironmentObject>().enclosingEnvironment();
  }
  return env->as<EnvironmentObject>();
}

// Runs the op on the stack of the frame, whose depth *depth is, through the
// fallback of its IC if it has one, which then gives the IC's part. A
// conditional jump sets *exits when taken.
static bool RunSuperStubOp(JSContext* cx, BaselineFrame* frame,
                           BytecodeLocation loc, ICFallbackStub* stub,
                           uint32_t* depth, ICCacheIRStub** part,
                           bool* exits) {
  JSScript* script = frame->script();
  uint32_t nfixed = script->nfixed();
  auto slot = [&](int32_t index) -> Value& {
    return *frame->valueSlot(nfixed + *depth + index);
  };
  auto push = [&](const Value& v) {
    *frame->valueSlot(nfixed + *depth) = v;
    (*depth)++;
  };
  auto popn = [&](uint32_t n) {
    MOZ_ASSERT(*depth >= n);
    *depth -= n;
  };

  JSOp op = loc.getOp();
  RootedValue lhs(cx);
  RootedValue rhs(cx);
  RootedValue third(cx);
  RootedValue result(cx);

  switch (op) {
    case JSOp::GetLocal:
      push(*frame->valueSlot(loc.local()));
      return true;
    case JSOp::SetLocal:
      *frame->valueSlot(loc.local()) = slot(-1);
      return true;
    case JSOp::GetArg:
      push(frame->argv()[loc.arg()]);
      return true;
    case JSOp::SetArg:
      frame->argv()[loc.arg()] = slot(-1);
      return true;
    case JSOp::GetAliasedVar: {
      EnvironmentCoordinate ec(loc.toRawBytecode());
      push(AliasedEnvironment(frame, ec).aliasedBinding(ec));
      return true;
    }
    case JSOp::SetAliasedVar: {
      EnvironmentCoordinate ec(loc.toRawBytecode());
      AliasedEnvironment(frame, ec).setAliasedBinding(ec, slot(-1));
      return true;
    }
    case JSOp::Pop:
      popn(1);
      return true;
    case JSOp::PopN:
      popn(loc.getPopCount());
      return true;
    case JSOp::Dup:
      lhs = slot(-1);
      push(lhs);
      return true;
    case JSOp::Dup2:
      lhs = slot(-2);
      rhs = slot(-1);
      push(lhs);
      push(rhs);
      return true;
    case JSOp::Swap:
      std::swap(slot(-2), slot(-1));
      return true;
    case JSOp::JumpIfFalse:
    case JSOp::JumpIfTrue:
      *exits = slot(-1).toBoolean() == (op == JSOp::JumpIfTrue);
      popn(1);
      return true;
    case JSOp::Nop:
    case JSOp::NopDestructuring:
    case JSOp::NopIsAssignOp:
    case JSOp::Lineno:
    case JSOp::JumpTarget:
      return true;
    case JSOp::Undefined:
      push(UndefinedValue());
      return true;
    case JSOp::Null:
      push(NullValue());
      return true;
    case JSOp::True:
    case JSOp::False:
      push(BooleanValue(op == JSOp::True));
      return true;
    case JSOp::Zero:
    case JSOp::One:
      push(Int32Value(op == JSOp::One));
      return true;
    case JSOp::Int8:
      push(Int32Value(loc.getInt8()));
      return true;
    case JSOp::Uint16:
      push(Int32Value(loc.getUint16()));
      return true;
    case JSOp::Uint24:
      push(Int32Value(loc.getUint24()));
      return true;
    case JSOp::Int32:
      push(Int32Value(loc.getInt32()));
      return true;
    case JSOp::String:
      push(StringValue(script->getString(loc.toRawBytecode())));
      return true;
    default:
      break;
  }

  MOZ_RELEASE_ASSERT(stub);
  SuperStubReplay replay{stub};
  AutoSuperStubReplay autoReplay(cx, &replay);
  bool ok;
  uint32_t numPopped = 0;
  switch (op) {
    case JSOp::Add:
    case JSOp::Sub:
    case JSOp::Mul:
    case JSOp::Div:
    case JSOp::Mod:
    case JSOp::Pow:
    case JSOp::BitOr:
    case JSOp::BitXor:
    case JSOp::BitAnd:
    case JSOp::Lsh:
    case JSOp::Rsh:
    case JSOp::Ursh:
      lhs = slot(-2);
      rhs = slot(-1);
      ok = DoBinaryArithFallback(cx, frame, stub, lhs, rhs, &result);
      numPopped = 2;
      break;
    case JSOp::Pos:
    case JSOp::Neg:
    case JSOp::BitNot:
    case JSOp::Inc:
    case JSOp::Dec:
    case JSOp::ToNumeric:
      lhs = slot(-1);
      ok = DoUnaryArithFallback(cx, frame, stub, lhs, &result);
      numPopped = 1;
      break;
    case JSOp::Lt:
    case JSOp::Le:
    case JSOp::Gt:
    case JSOp::Ge:
    case JSOp::Eq:
    case JSOp::Ne:
    case JSOp::StrictEq:
    case JSOp::StrictNe:
      lhs = slot(-2);
      rhs = slot(-1);
      ok = DoCompareFallback(cx, frame, stub, lhs, rhs, &result);
      numPopped = 2;
      break;
    case JSOp::GetProp:
      lhs = slot(-1);
      ok = DoGetPropFallback(cx, frame, stub, lhs, &result);
      numPopped = 1;
      break;
    case JSOp::GetElem:
      lhs = slot(-2);
      rhs = slot(-1);
      ok = DoGetElemFallback(cx, frame, stub, lhs, rhs, &result);
      numPopped = 2;
      break;
    case JSOp::GetGName: {
      RootedObject env(cx, &script->global().lexicalEnvironment());
      ok = DoGetNameFallback(cx, frame, stub, env, &result);
      break;
    }
    case JSOp::SetProp:
    case JSOp::StrictSetProp:
      lhs = slot(-2);
      rhs = slot(-1);
      ok = DoSetPropFallback(cx, frame, stub, nullptr, lhs, rhs);
      result = rhs;
      numPopped = 2;
      break;
    case JSOp::SetElem:
    case JSOp::StrictSetElem:
      lhs = slot(-3);
      rhs = slot(-2);
      third = slot(-1);
      ok = DoSetElemFallback(cx, frame, stub, nullptr, lhs, rhs, third);
      result = third;
      numPopped = 3;
      break;
    case JSOp::InitProp:
    case JSOp::InitHiddenProp:
    case JSOp::InitLockedProp:
      lhs = slot(-2);
      rhs = slot(-1);
      ok = DoSetPropFallback(cx, frame, stub, nullptr, lhs, rhs);
      result = lhs;
      numPopped = 2;
      break;
    case JSOp::InitElem:
    case JSOp::InitHiddenElem:
    case JSOp::InitLockedElem:
      lhs = slot(-3);
      rhs = slot(-2);
      third = slot(-1);
      ok = DoSetElemFallback(cx, frame, stub, nullptr, lhs, rhs, third);
      result = lhs;
      numPopped = 3;
      break;
    default:
      MOZ_CRASH("Unexpected op in a SuperStub region");
  }
  if (!ok) {
    return false;
  }
  popn(numPopped);
  push(result);
  *part = replay.part;
  return true;
}

// Whether the stub is still in the chain of its IC.
static bool IsInChain(ICEntry& entry, ICCacheIRStub* stub) {
  for (ICStub* iter = entry.firstStub(); !iter->isFallback();
       iter = iter->toCacheIRStub()->next()) {
    if (iter == stub) {
      return true;
    }
  }
  return false;
}

// Observation mode, behind JS_SUPERSTUB_OBSERVE: regions never attach, so
// every execution replays, and the tuples of parts they ran are counted and
// written to the log at exit.
static bool SuperStubObserving() {
  static bool observing = getenv("JS_SUPERSTUB_OBSERVE");
  return observing;
}

namespace {

struct ObservedTuple {
  uint64_t count = 0;
  uint64_t first = 0;
  uint64_t runs = 0;
  UniqueChars text;
};

struct ObservedRegion {
  HashNumber last = 0;
  uint64_t executions = 0;
};

using ObservedTuples = HashMap<HashNumber, ObservedTuple,
                               DefaultHasher<HashNumber>, SystemAllocPolicy>;
using ObservedRegions = HashMap<HashNumber, ObservedRegion,
                                DefaultHasher<HashNumber>, SystemAllocPolicy>;

ObservedTuples* observedTuples = nullptr;
ObservedRegions* observedRegions = nullptr;
uint64_t observedSeq = 0;

}  // namespace

static void DumpObservedTuples() {
  FILE* log = SuperStubLog();
  if (!log) {
    return;
  }
  for (auto iter = observedTuples->iter(); !iter.done(); iter.next()) {
    const ObservedTuple& t = iter.get().value();
    fprintf(log, "tuple %llu %llu %llu %s\n", (unsigned long long)t.count,
            (unsigned long long)t.first, (unsigned long long)t.runs,
            t.text.get());
  }
  fflush(log);
}

static HashNumber HashPart(ICCacheIRStub* part) {
  if (!part) {
    return 0;
  }
  const CacheIRStubInfo* info = part->stubInfo();
  HashNumber h = mozilla::HashBytes(info->code(), info->codeLength());
  h = mozilla::AddToHash(h, uint32_t(info->kind()));
  static bool codeOnly = getenv("JS_SUPERSTUB_OBSERVE_CODE");
  if (!codeOnly) {
    h = mozilla::AddToHash(
        h, mozilla::HashBytes(part->stubDataStart(), info->stubDataSize()));
  }
  return h ? h : 1;
}

static void ObserveTuple(JSScript* script, const SuperStubRegion& region,
                         mozilla::Span<ICCacheIRStub*> parts) {
  if (!observedTuples) {
    observedTuples = js_new<ObservedTuples>();
    observedRegions = js_new<ObservedRegions>();
    MOZ_RELEASE_ASSERT(observedTuples && observedRegions);
    atexit(DumpObservedTuples);
  }
  HashNumber regionHash =
      mozilla::HashString(script->filename(), strlen(script->filename()));
  regionHash =
      mozilla::AddToHash(regionHash, script->lineno(),
                         script->column().oneOriginValue(), region.startOffset);
  HashNumber tupleHash = regionHash;
  char tokens[8 * 9 + 3 + 8 * 17 + 1] = {};
  size_t length = 0;
  for (ICCacheIRStub* part : parts) {
    HashNumber h = HashPart(part);
    tupleHash = mozilla::AddToHash(tupleHash, h);
    length += snprintf(tokens + length, sizeof(tokens) - length, " %08x", h);
  }
  length += snprintf(tokens + length, sizeof(tokens) - length, " |");
  for (ICCacheIRStub* part : parts) {
    tupleHash = mozilla::AddToHash(tupleHash, part);
    length += snprintf(tokens + length, sizeof(tokens) - length, " %p",
                       static_cast<void*>(part));
  }
  uint64_t seq = observedSeq++;

  auto r = observedRegions->lookupForAdd(regionHash);
  if (!r) {
    MOZ_RELEASE_ASSERT(observedRegions->add(r, regionHash, ObservedRegion()));
  }
  ObservedRegion& reg = r->value();
  bool sameAsLast = reg.executions > 0 && reg.last == tupleHash;
  reg.executions++;
  reg.last = tupleHash;

  auto t = observedTuples->lookupForAdd(tupleHash);
  if (!t) {
    ObservedTuple tuple;
    tuple.first = seq;
    tuple.text =
        JS_smprintf("%s:%u:%u %u %u%s", script->filename(), script->lineno(),
                    script->column().oneOriginValue(), region.startOffset,
                    region.numICs, tokens);
    MOZ_RELEASE_ASSERT(tuple.text);
    MOZ_RELEASE_ASSERT(observedTuples->add(t, tupleHash, std::move(tuple)));
  }
  ObservedTuple& tuple = t->value();
  tuple.count++;
  if (!sameAsLast) {
    tuple.runs++;
  }
}

// Later compiles of the script leave out a region that became generic, as it
// would again.
static void HintUnprofitableSuperStubRegion(JSContext* cx, JSScript* script,
                                            const SuperStubRegion& region) {
  JitRuntime* jrt = cx->runtime()->jitRuntime();
  if (!JitOptions.disableJitHints && jrt->hasJitHintsMap()) {
    jrt->getJitHintsMap()->setUnprofitableSuperStubRegion(script,
                                                          region.startOffset);
  }
}

// Makes the region generic and fails the Baseline code of the script.
static void MakeSuperStubRegionGeneric(JSContext* cx, BaselineFrame* frame,
                                       const SuperStubRegion& region,
                                       uint32_t reason) {
  JSScript* script = frame->script();
  LogSuperStubEvent(script, "generic", region.startOffset, reason, 0);
  HintUnprofitableSuperStubRegion(cx, script, region);
  ICScript* icScript = frame->icScript();
  DiscardSuperStubs(cx, icScript,
                    icScript->superStubEntryIndex(region.startOffset),
                    region.numICs);
  BaselineScript* baselineScript = script->baselineScript();
  if (!baselineScript->superStubsFailed()) {
    baselineScript->setSuperStubsFailed();
    script->updateJitCodeRaw(cx->runtime());
    script->jitScript()->resetWarmUpCount(0);
  }
}

bool SuperStubTemplate::Lookup::init(JSScript* script,
                                     const SuperStubRegion& region) {
  Vector<uint32_t, 8, SystemAllocPolicy> slots;
  auto appendSlot = [&](uint32_t slot) {
    size_t order = std::find(slots.begin(), slots.end(), slot) - slots.begin();
    if (order == slots.length() && !slots.append(slot)) {
      return false;
    }
    return ops.append(uint32_t(order));
  };

  BytecodeLocation last(script, script->offsetToPC(region.lastOffset));
  for (BytecodeLocation loc(script, script->offsetToPC(region.startOffset));;
       loc = loc.next()) {
    JSOp op = loc.getOp();
    if (!ops.append(uint32_t(op))) {
      return false;
    }
    bool ok = true;
    switch (op) {
      case JSOp::GetLocal:
      case JSOp::SetLocal:
        ok = appendSlot(loc.local());
        break;
      case JSOp::GetArg:
      case JSOp::SetArg:
        ok = appendSlot(script->nfixed() + loc.arg());
        break;
      case JSOp::GetAliasedVar:
      case JSOp::SetAliasedVar: {
        EnvironmentCoordinate ec(loc.toRawBytecode());
        ok = ops.append(ec.hops()) &&
             ops.append(EnvironmentObject::nonExtensibleIsFixedSlot(ec));
        break;
      }
      case JSOp::PopN:
        ok = ops.append(loc.getPopCount());
        break;
      default:
        break;
    }
    if (!ok) {
      return false;
    }
    if (loc == last) {
      break;
    }
  }

  hash = mozilla::HashBytes(ops.begin(), ops.length() * sizeof(uint32_t));
  hash = mozilla::AddToHash(hash, firstIC);
  for (ICCacheIRStub* part : parts) {
    hash = mozilla::AddToHash(hash, part->stubInfo());
  }
  return true;
}

bool SuperStubTemplate::match(const UniquePtr<SuperStubTemplate>& entry,
                              const Lookup& lookup) {
  const SuperStubTemplate& tmpl = *entry;
  if (tmpl.firstIC_ != lookup.firstIC ||
      tmpl.parts_.length() != lookup.parts.size() ||
      !std::equal(tmpl.ops_.begin(), tmpl.ops_.end(), lookup.ops.begin(),
                  lookup.ops.end())) {
    return false;
  }
  for (size_t i = 0; i < lookup.parts.size(); i++) {
    if (tmpl.parts_[i].stubInfo != lookup.parts[i]->stubInfo()) {
      return false;
    }
  }
  return true;
}

UniquePtr<SuperStubTemplate> SuperStubTemplate::create(
    const Lookup& lookup, CacheIRStubInfo* stubInfo, JitCode* code,
    SuperStubFieldSources&& sources) {
  auto tmpl = js::MakeUnique<SuperStubTemplate>(lookup.firstIC, stubInfo, code,
                                                std::move(sources));
  if (!tmpl || !tmpl->ops_.appendAll(lookup.ops) ||
      !tmpl->parts_.reserve(lookup.parts.size())) {
    return nullptr;
  }
  for (ICCacheIRStub* part : lookup.parts) {
    tmpl->parts_.infallibleEmplaceBack(part->stubInfo(), part->jitCode());
  }
  return tmpl;
}

bool SuperStubTemplate::traceWeak(JSTracer* trc) {
  bool alive = TraceWeakEdge(trc, &code_, "SuperStubTemplate code");
  for (Part& part : parts_) {
    alive &= TraceWeakEdge(trc, &part.code, "SuperStubTemplate part code");
  }
  return alive;
}

void jit::TraceWeakSuperStubTemplates(JSTracer* trc,
                                      SuperStubTemplateSet& set) {
  for (auto iter = set.modIter(); !iter.done(); iter.next()) {
    if (!iter.get()->traceWeak(trc)) {
      iter.remove();
    }
  }
}

using StubFieldVector = Vector<StubField, 32, SystemAllocPolicy>;

// Lays out the fields of the template's SuperStub from the parts of its ICs.
static bool LayOutSuperStubFields(JSScript* script,
                                  const SuperStubRegion& region,
                                  const SuperStubTemplate& tmpl,
                                  mozilla::Span<ICCacheIRStub* const> parts,
                                  ICEntry* entries, StubFieldVector& fields) {
  const SuperStubFieldSources& sources = tmpl.sources();
  if (!fields.reserve(sources.length())) {
    return false;
  }
  for (size_t i = 0; i < sources.length(); i++) {
    StubField::Type type = tmpl.stubInfo()->fieldType(i);
    uint64_t value = sources[i].match(
        [&](const SuperStubPartField& field) -> uint64_t {
          ICCacheIRStub* part = parts[field.ic];
          const CacheIRStubInfo* info = part->stubInfo();
          if (StubField::sizeIsWord(type)) {
            return info->getStubRawWord(part, field.offset);
          }
          return uint64_t(info->getStubRawInt64(part, field.offset));
        },
        [&](const SuperStubGlobalLexicalEnvironment&) -> uint64_t {
          return uintptr_t(&script->global().lexicalEnvironment());
        },
        [&](const SuperStubOpOperand& operand) -> uint64_t {
          jsbytecode* pc =
              script->offsetToPC(region.startOffset + operand.pcDelta);
          return OpOperandField(script, BytecodeLocation(script, pc));
        },
        [&](const SuperStubICEntries&) -> uint64_t {
          return uintptr_t(entries);
        },
        [&](const SuperStubOutOfLineReturnAddress&) -> uint64_t {
          return uintptr_t(OutOfLineReturnAddress(script, region.startOffset));
        },
        [&](const SuperStubICCallAddress& address) -> uint64_t {
          return uintptr_t(script->baselineScript()->superStubICCall(
              region.startOffset + address.pcDelta));
        },
        [&](const SuperStubICReturnAddress& address) -> uint64_t {
          return uintptr_t(
              ICReturnAddress(script, region.startOffset + address.pcDelta));
        },
        [&](const SuperStubSideExitAddress& address) -> uint64_t {
          return uintptr_t(script->baselineScript()->superStubSideExitTarget(
              region.startOffset + address.pcDelta));
        },
        [&](const SuperStubRegionICs&) -> uint64_t {
          return ICFirstStubOffset(script, region.startOffset);
        });
    fields.infallibleEmplaceBack(value, type);
  }
  return true;
}

// Writes the CacheIR of the SuperStub of the parts of the region's ICs from
// firstIC up to endIC, which is the op at loc with the stack at the depth, and
// whose entries those of the region's ICs from firstIC are. The SuperStub
// fails at the IC endIC, if the region has it.
static bool WriteSuperStub(JSScript* script, const SuperStubRegion& region,
                           BytecodeLocation loc, uint32_t depth,
                           mozilla::Span<ICCacheIRStub* const> parts,
                           uint32_t firstIC, uint32_t endIC, ICEntry* entries,
                           CacheIRWriter& writer,
                           SuperStubFieldSources& sources) {
  MOZ_ASSERT(firstIC < endIC && endIC <= region.numICs);
  writer.setSuperStubLayout();
  bool makesCalls = std::any_of(
      parts.begin() + firstIC, parts.begin() + endIC,
      [](ICCacheIRStub* part) { return part->stubInfo()->makesGCCalls(); });
  SuperStubBuilder builder(script, writer, region.startOffset,
                           loc.bytecodeToOffset(script), depth,
                           region.peakDepth, entries, makesCalls);
  BytecodeLocation last(script, script->offsetToPC(region.lastOffset));
  uint32_t ic = firstIC;
  bool ok;
  for (;; loc = loc.next()) {
    ICCacheIRStub* part = nullptr;
    if (IsICForm(GetSuperStubForm(script, loc.toRawBytecode()))) {
      if (ic == endIC) {
        ok = builder.finishAtUnfilledIC(loc);
        break;
      }
      part = parts[ic++];
    }
    builder.add(loc, part,
                loc != last && (loc.next().is(JSOp::JumpIfFalse) ||
                                loc.next().is(JSOp::JumpIfTrue)));
    if (loc == last) {
      MOZ_ASSERT(ic == region.numICs);
      ok = builder.finish();
      break;
    }
  }
  if (!ok) {
    return false;
  }
  sources = std::move(builder.fieldSources());
  return true;
}

// Attaches to the chain of the region's IC firstIC, whose fallback that is, a
// SuperStub of the parts of the region's ICs from it, the IC being the op at
// loc with the stack at the depth. The ICs from reachedIC on are past the side
// exit the region took. Returns whether it attached one.
static bool AttachSuperStubForRegion(JSContext* cx, BaselineFrame* frame,
                                     ICFallbackStub* fallback,
                                     const SuperStubRegion& region,
                                     mozilla::Span<ICCacheIRStub*> parts,
                                     mozilla::Span<ICEntry* const> opEntries,
                                     uint32_t firstIC, uint32_t reachedIC,
                                     BytecodeLocation loc, uint32_t depth) {
  JSScript* script = frame->script();
  ICScript* icScript = frame->icScript();
  ICEntry* entries = icScript->icEntryForStub(fallback);

  BytecodeLocation last(script, script->offsetToPC(region.lastOffset));
  MOZ_ASSERT(firstIC < reachedIC);
  uint32_t ic = firstIC;
  uint32_t endIC = region.numICs;
  for (BytecodeLocation iter = loc;; iter = iter.next()) {
    jsbytecode* pc = iter.toRawBytecode();
    SuperStubForm form = GetSuperStubForm(script, pc);
    if (IsICForm(form)) {
      MOZ_ASSERT(&icScript->icEntry(icScript->superStubEntryIndex(
                     script->pcToOffset(pc))) == entries + (ic - firstIC));
      ICEntry& entry = *opEntries[ic];
      ICCacheIRStub* part = parts[ic++];
      // A part the replay didn't run may have left its IC's chain since,
      // and been freed.
      if (part && !IsInChain(entry, part)) {
        part = nullptr;
      }
      // The SuperStub ends at an IC past the side exit without a stub,
      // failing there for the fallback to run the IC once a run gets that
      // far.
      if (!part && ic > reachedIC) {
        endIC = ic - 1;
        break;
      }
      if (!part || !CanTakeStub(part, pc, form)) {
        JitSpew(JitSpew_SuperStubs, "  IC %u at %u has no part to take",
                ic - 1, uint32_t(script->pcToOffset(pc)));
        ICFallbackStub* opStub = icScript->fallbackStubForICEntry(&entry);
        if (FILE* log = SuperStubLog()) {
          uint32_t chainLength = 0;
          for (ICStub* iter = entry.firstStub(); !iter->isFallback();
               iter = iter->toCacheIRStub()->next()) {
            chainLength++;
          }
          fprintf(log, "no-part-op %s %s %u %u %u %u\n", CodeName(JSOp(*pc)),
                  part ? "untakeable" : "none-or-evicted",
                  chainLength, uint32_t(opStub->state().mode()),
                  region.startOffset, ic - 1);
        }
        LogSuperStubEvent(script, "no-part", region.startOffset, ic - 1,
                          part ? 1 : 0);
        // The region can't have SuperStubs once an IC has a stub they can't
        // take in, or stopped attaching stubs without one they can.
        if (part || opStub->state().mode() == ICState::Mode::Generic) {
          MakeSuperStubRegionGeneric(cx, frame, region, 1);
        }
        return false;
      }
    }
    if (iter == last) {
      MOZ_ASSERT(ic == region.numICs);
      break;
    }
  }

  // The SuperStub is that of a template for the same ops and parts of the
  // same CacheIR, or else is written and becomes a template.
  mozilla::Span<ICCacheIRStub* const> taken =
      parts.Subspan(firstIC, endIC - firstIC);
  SuperStubTemplate::Lookup lookup(firstIC, taken);
  if (!lookup.init(script, region)) {
    return false;
  }
  SuperStubTemplateSet& templates = cx->zone()->jitZone()->superStubTemplates();
  SuperStubTemplateSet::AddPtr tmpl = templates.lookupForAdd(lookup);
  CacheIRWriter writer(cx);
  StubFieldVector templateFields;
  CacheIRStubInfo* stubInfo = nullptr;
  JitCode* code = nullptr;
  mozilla::Span<const StubField> fields;
  ICAttachResult prepared = ICAttachResult::Attached;
  if (tmpl) {
    stubInfo = (*tmpl)->stubInfo();
    code = (*tmpl)->code();
    if (!LayOutSuperStubFields(script, region, **tmpl, taken, entries,
                               templateFields)) {
      return false;
    }
    fields = templateFields;
    LogSuperStubEvent(script, "template", region.startOffset, firstIC, 0);
#ifdef DEBUG
    CacheIRWriter written(cx);
    SuperStubFieldSources sources;
    if (WriteSuperStub(script, region, loc, depth, parts, firstIC, endIC,
                       entries, written, sources) &&
        !written.failed()) {
      MOZ_ASSERT(std::equal(written.codeStart(),
                            written.codeStart() + written.codeLength(),
                            stubInfo->code(),
                            stubInfo->code() + stubInfo->codeLength()));
      auto writtenFields = written.stubFields();
      MOZ_ASSERT(std::equal(writtenFields.begin(), writtenFields.end(),
                            fields.begin(), fields.end(),
                            [](const StubField& a, const StubField& b) {
                              return a.type() == b.type() &&
                                     a.rawData() == b.rawData();
                            }));
    }
#endif
  } else {
    SuperStubFieldSources sources;
    if (!WriteSuperStub(script, region, loc, depth, parts, firstIC, endIC,
                        entries, writer, sources)) {
      cx->recoverFromOutOfMemory();
      return false;
    }
    if (writer.tooLarge()) {
      // The region's SuperStubs need more operand ids or stub data than a
      // stub can have.
      MakeSuperStubRegionGeneric(cx, frame, region, 4);
      return false;
    }
    prepared = CompileSuperStub(cx, writer, &stubInfo, &code);
    if (prepared == ICAttachResult::Attached) {
      fields = writer.stubFields();
      // The set is a cache, which a SuperStub not becoming a template leaves
      // as it was.
      if (UniquePtr<SuperStubTemplate> created = SuperStubTemplate::create(
              lookup, stubInfo, code, std::move(sources))) {
        (void)templates.add(tmpl, std::move(created));
      }
    }
  }
  uint32_t codeLength = stubInfo ? stubInfo->codeLength() : writer.codeLength();

  auto attach = [&]() {
    if (prepared != ICAttachResult::Attached) {
      return prepared;
    }
    return AttachSuperStub(cx, stubInfo, code, fields, icScript, fallback);
  };
  ICAttachResult result = attach();
  if (result == ICAttachResult::TooLarge) {
    uint32_t& numEvictions =
        script->baselineScript()->superStubEvictions(region.startOffset);
    if (numEvictions == SuperStubMaxEvictions) {
      MakeSuperStubRegionGeneric(cx, frame, region, 0);
      return false;
    }
    numEvictions++;
    LogSuperStubEvent(script, "evict", region.startOffset, numEvictions, 0);
    ProfileSuperStubChainReset(script, icScript,
                               icScript->icEntryForStub(fallback));
    EvictSuperStub(cx, icScript, fallback);
    result = attach();
  }
  if (result == ICAttachResult::Attached) {
    LogMonoAttach(script, icScript, fallback,
                  entries->firstStub()->toCacheIRStub(), /* folded = */ false);
  }
  LogSuperStubEvent(script, firstIC ? "tail" : "attach", region.startOffset,
                    uint32_t(result), codeLength);
  JitSpew(JitSpew_SuperStubs, "  %s, %u bytes of CacheIR",
          result == ICAttachResult::Attached        ? "attached"
          : result == ICAttachResult::DuplicateStub ? "duplicate"
          : result == ICAttachResult::TooLarge      ? "too large"
                                                    : "out of memory",
          codeLength);
  if (result == ICAttachResult::DuplicateStub) {
    // Every SuperStub of the chain failed on this input before writing, yet
    // the replay built one of them again, so the region can't learn the input.
    // The replay sees the values the VM produces, which can differ in
    // representation from those the parts produce: an arithmetic part on
    // doubles boxes a whole result as a double where the VM makes it an int32,
    // so the replay picks a later part guarding on an int32, which fails on
    // every run of the SuperStub. This is a stopgap that gives up on the
    // region instead of having the replay see what the parts produce.
    MakeSuperStubRegionGeneric(cx, frame, region, 2);
    return false;
  }
  if (result == ICAttachResult::OOM) {
    cx->recoverFromOutOfMemory();
  }
  return result == ICAttachResult::Attached;
}

// The successes of a stub, whose failures enter the next stub of the chain.
static uint32_t StubHits(ICCacheIRStub* stub) {
  uint32_t entered = stub->enteredCount();
  uint32_t failed = stub->next()->enteredCount();
  return entered > failed ? entered - failed : 0;
}

// The runs of the chain of an IC, a run failing on to the next stub counting
// again.
static uint32_t ChainRuns(ICEntry& entry) {
  uint32_t runs = 0;
  for (ICStub* stub = entry.firstStub();; stub = stub->toCacheIRStub()->next()) {
    runs += stub->enteredCount();
    if (stub->isFallback()) {
      return runs;
    }
  }
}

// The successes of the stub of the region's IC since the region's last
// transpile.
static uint32_t HitsSinceTranspile(const SuperStubSite& site,
                                   ICCacheIRStub* stub) {
  uint32_t hits = StubHits(stub);
  for (const SuperStubSite::StubHits& entry :
       site.transpiles->hitsAtPromotion) {
    if (entry.stub == stub) {
      return hits - std::min(entry.hits, hits);
    }
  }
  return hits;
}

// Calls f with the entry of each IC of the region and its op.
template <typename F>
static void ForEachRegionIC(JSScript* script, ICScript* icScript,
                            const SuperStubSite& site, F f) {
  // The entries of the ops' ICs are in the order of the ops.
  const SuperStubRegion& region = site.region;
  BytecodeLocation last(script, script->offsetToPC(region.lastOffset));
  ICEntry* entry = &icScript->icEntry(site.firstICEntry);
  for (BytecodeLocation loc(script, script->offsetToPC(region.startOffset));;
       loc = loc.next()) {
    if (IsICForm(GetSuperStubForm(script, loc.toRawBytecode()))) {
      f(*entry, loc);
    }
    if (loc == last) {
      return;
    }
    entry += BytecodeOpHasIC(loc.getOp());
  }
}

// The runs of the chain of an IC since its entered counts were last reset, as
// stubs are added at its head.
static uint64_t ChainExecutions(ICEntry& entry) {
  uint64_t runs = 0;
  ICStub* stub = entry.firstStub();
  for (; !stub->isFallback(); stub = stub->toCacheIRStub()->next()) {
    runs += StubHits(stub->toCacheIRStub());
  }
  return runs + stub->enteredCount();
}

static ICFallbackStub* ChainFallback(ICEntry& entry) {
  ICStub* stub = entry.firstStub();
  while (!stub->isFallback()) {
    stub = stub->toCacheIRStub()->next();
  }
  return stub->toFallbackStub();
}

// The entries of the region's chains: those of its ICs, then that of its
// SuperStubs.
template <typename F>
static void ForEachProfiledChain(JSScript* script, ICScript* icScript,
                                 const SuperStubSite& site, F f) {
  uint32_t slot = 0;
  ForEachRegionIC(script, icScript, site,
                  [&](ICEntry& entry, BytecodeLocation) { f(slot++, entry); });
  f(slot, icScript->icEntry(
              icScript->superStubEntryIndex(site.region.startOffset)));
}

void jit::ProfileSuperStubChainReset(JSScript* script, ICScript* icScript,
                                     ICEntry* entry) {
  if (!SuperStubProfile() || icScript->isInlined() ||
      !script->hasBaselineScript()) {
    return;
  }
  ICFallbackStub* fallback = ChainFallback(*entry);
  SuperStubSite* site =
      script->baselineScript()->maybeSuperStubSite(fallback->pcOffset());
  if (!site || site->profiledRuns.empty()) {
    return;
  }
  ForEachProfiledChain(script, icScript, *site,
                       [&](uint32_t slot, ICEntry& chain) {
                         if (&chain == entry) {
                           site->profiledRuns[slot].runs +=
                               ChainExecutions(chain);
                           site->profiledRuns[slot].misses +=
                               fallback->enteredCount();
                         }
                       });
}

// The runs of the region's ICs and SuperStubs since its compile.
static void ProfiledRegionRuns(
    JSScript* script, ICScript* icScript, const SuperStubSite& site,
    Vector<SuperStubSite::ProfiledRuns, 8, SystemAllocPolicy>& runs) {
  AutoEnterOOMUnsafeRegion oomUnsafe;
  if (!runs.appendN(SuperStubSite::ProfiledRuns(), site.profiledRuns.length())) {
    oomUnsafe.crash("ProfiledRegionRuns");
  }
  ForEachProfiledChain(script, icScript, site,
                       [&](uint32_t slot, ICEntry& chain) {
                         runs[slot].runs = site.profiledRuns[slot].runs +
                                           ChainExecutions(chain);
                         runs[slot].misses = site.profiledRuns[slot].misses +
                                             ChainFallback(chain)->enteredCount();
                       });
}

// The runs of the region: those of its first IC, which past promotion runs
// only when every SuperStub failed at it, and those of its SuperStubs that
// didn't.
static uint64_t RegionRuns(
    const Vector<SuperStubSite::ProfiledRuns, 8, SystemAllocPolicy>& runs) {
  const SuperStubSite::ProfiledRuns& superStubs = runs.back();
  return runs[0].runs + superStubs.runs - superStubs.misses;
}

static uint64_t SuperStubRunsMilestone(uint32_t index) {
  static constexpr uint64_t Steps[] = {100, 125, 160, 200, 250,
                                       320, 400, 500, 630, 800};
  uint64_t milestone = Steps[index % 10];
  for (uint32_t i = 0; i < index / 10; i++) {
    milestone *= 10;
  }
  return milestone;
}

// The region's runs and the leader's chain runs, the state of its promotion,
// the runs of each of its ICs' chains, and the runs and misses of its
// SuperStubs.
static void PrintProfiledRegion(
    FILE* profile, ICScript* icScript, const SuperStubSite& site,
    const Vector<SuperStubSite::ProfiledRuns, 8, SystemAllocPolicy>& runs) {
  fprintf(profile, "\t%llu %u %d %u", (unsigned long long)RegionRuns(runs),
          ChainRuns(icScript->icEntry(site.firstICEntry)), site.promoted,
          site.numTranspiles);
  for (const SuperStubSite::ProfiledRuns& chain : runs) {
    fprintf(profile, " %llu", (unsigned long long)chain.runs);
  }
  fprintf(profile, " %llu\n", (unsigned long long)runs.back().misses);
}

// Profiles the region once its runs reach the next milestone, and its ops the
// first time.
static void ProfileSuperStubRuns(FILE* profile, JSScript* script,
                                 ICScript* icScript, SuperStubSite& site) {
  Vector<SuperStubSite::ProfiledRuns, 8, SystemAllocPolicy> runs;
  ProfiledRegionRuns(script, icScript, site, runs);
  uint64_t regionRuns = RegionRuns(runs);
  if (regionRuns < SuperStubRunsMilestone(site.profiledMilestones)) {
    return;
  }
  const SuperStubRegion& region = site.region;
  if (site.profiledMilestones == 0) {
    BeginSuperStubProfileLine(profile, script, "region", region.startOffset);
    fprintf(profile, "\t%u %u", region.lastOffset, region.numICs);
    for (BytecodeLocation loc(script, script->offsetToPC(region.startOffset));
         loc.bytecodeToOffset(script) <= region.lastOffset; loc = loc.next()) {
      fprintf(profile, " %s%s", CodeName(loc.getOp()),
              BytecodeOpHasIC(loc.getOp()) ? "*" : "");
    }
    fputc('\n', profile);
  }
  while (regionRuns >= SuperStubRunsMilestone(site.profiledMilestones)) {
    site.profiledMilestones++;
  }
  BeginSuperStubProfileLine(profile, script, "runs", region.startOffset);
  PrintProfiledRegion(profile, icScript, site, runs);
}

static void ProfileSuperStubEvent(JSScript* script, ICScript* icScript,
                                  const SuperStubSite& site,
                                  const char* event) {
  FILE* profile = SuperStubProfile();
  if (!profile) {
    return;
  }
  Vector<SuperStubSite::ProfiledRuns, 8, SystemAllocPolicy> runs;
  ProfiledRegionRuns(script, icScript, site, runs);
  BeginSuperStubProfileLine(profile, script, event, site.region.startOffset);
  PrintProfiledRegion(profile, icScript, site, runs);
}

// The stub of the IC a SuperStub of the region takes in, as Warp's oracle reads
// the stubs of an IC: the takeable stub that succeeded most since the region's
// last transpile, the region's SuperStubs having failed on the inputs the code
// of its ops ran since, and otherwise before.
static ICCacheIRStub* TranspiledStub(const SuperStubSite& site, ICEntry& entry,
                                     jsbytecode* pc, SuperStubForm form) {
  ICCacheIRStub* best = nullptr;
  uint64_t bestRank = 0;
  for (ICStub* iter = entry.firstStub(); !iter->isFallback();
       iter = iter->toCacheIRStub()->next()) {
    ICCacheIRStub* stub = iter->toCacheIRStub();
    if (!CanTakeStub(stub, pc, form)) {
      continue;
    }
    uint64_t rank =
        (uint64_t(HitsSinceTranspile(site, stub)) << 32) | StubHits(stub);
    if (!best || rank > bestRank) {
      best = stub;
      bestRank = rank;
    }
  }
  return best;
}

// The stub of the IC a SuperStub of the region takes in: the one the IC ran in
// the region's trace, which ran together with those the other ICs ran then,
// and otherwise TranspiledStub's.
static ICCacheIRStub* PartStub(const SuperStubSite& site, uint32_t ic,
                               ICEntry& entry, jsbytecode* pc,
                               SuperStubForm form) {
  if (ic < site.transpiles->trace.length()) {
    for (ICStub* iter = entry.firstStub(); !iter->isFallback();
         iter = iter->toCacheIRStub()->next()) {
      if (iter == site.transpiles->trace[ic] &&
          CanTakeStub(iter->toCacheIRStub(), pc, form)) {
        return iter->toCacheIRStub();
      }
    }
  }
  return TranspiledStub(site, entry, pc, form);
}

// The most successes since the region's last transpile of the stubs of one of
// its ICs together, which ran the inputs the region's SuperStubs failed on, a
// failure at the IC or before running one of them. With withCallOuts false,
// leaves out the ICs whose failures call their chain, through which the
// SuperStubs stay in the region.
static uint32_t RegionMissesSinceTranspile(JSScript* script, ICScript* icScript,
                                           const SuperStubSite& site,
                                           bool withCallOuts) {
  uint32_t misses = 0;
  uint32_t icIndex = 0;
  ForEachRegionIC(
      script, icScript, site, [&](ICEntry& entry, BytecodeLocation loc) {
        bool callsOut =
            CallsOut(GetSuperStubForm(script, loc.toRawBytecode()), icIndex++);
        if (callsOut && !withCallOuts) {
          return;
        }
        uint32_t icMisses = 0;
        for (ICStub* iter = entry.firstStub(); !iter->isFallback();
             iter = iter->toCacheIRStub()->next()) {
          icMisses += HitsSinceTranspile(site, iter->toCacheIRStub());
        }
        misses = std::max(misses, icMisses);
      });
  return misses;
}

static ICFallbackStub* RegionFallback(ICScript* icScript,
                                      const SuperStubRegion& region) {
  return icScript->fallbackStub(
      icScript->superStubEntryIndex(region.startOffset));
}

// What a trace counts of a stub of a region's IC, the successes of a CacheIR
// stub and the entries of a fallback.
static uint32_t TraceCount(ICStub* stub) {
  return stub->isFallback() ? stub->enteredCount()
                            : StubHits(stub->toCacheIRStub());
}

static uint32_t TraceCountSinceSnapshot(const SuperStubSite& site,
                                        ICStub* stub) {
  uint32_t count = TraceCount(stub);
  for (const SuperStubSite::StubHits& entry : site.transpiles->traceSnapshot) {
    if (entry.stub == stub) {
      return count - std::min(entry.hits, count);
    }
  }
  return count;
}

static void TakeTraceSnapshot(JSScript* script, ICScript* icScript,
                              SuperStubSite& site) {
  site.transpiles->traceSnapshot.clear();
  bool ok = true;
  ForEachRegionIC(script, icScript, site,
                  [&](ICEntry& entry, BytecodeLocation) {
                    for (ICStub* stub = entry.firstStub();;
                         stub = stub->toCacheIRStub()->next()) {
                      ok = ok &&
                           site.transpiles->traceSnapshot.append(
                               SuperStubSite::StubHits{stub, TraceCount(stub)});
                      if (stub->isFallback()) {
                        return;
                      }
                    }
                  });
  // Losing the snapshot to OOM only traces from a later miss.
  if (!ok) {
    site.transpiles->traceSnapshot.clear();
  }
}

// Reads into the region's trace the stub each of its ICs ran since the
// snapshot, which is one run of the region's ops from the miss of the
// snapshot when every IC up to the last run ran one stub once and no
// fallback ran, the ICs past a side exit taken running none. Returns whether
// it read one. A run of the region's ops from a failure past a write, or of
// the region in a call from it, counts the stubs of more runs.
static bool ReadTrace(JSScript* script, ICScript* icScript,
                      SuperStubSite& site) {
  site.transpiles->trace.clear();
  bool oneRun = true;
  bool ended = false;
  ForEachRegionIC(script, icScript, site,
                  [&](ICEntry& entry, BytecodeLocation) {
                    const ICStub* ran = nullptr;
                    uint32_t runs = 0;
                    ICStub* stub = entry.firstStub();
                    for (; !stub->isFallback();
                         stub = stub->toCacheIRStub()->next()) {
                      uint32_t count = TraceCountSinceSnapshot(site, stub);
                      if (count) {
                        runs += count;
                        ran = stub;
                      }
                    }
                    oneRun = oneRun && TraceCountSinceSnapshot(site, stub) == 0;
                    if (runs == 0) {
                      ended = true;
                      return;
                    }
                    oneRun = oneRun && runs == 1 && !ended &&
                             site.transpiles->trace.append(ran);
                  });
  if (!oneRun ||
      site.transpiles->trace.length() < std::min(2u, site.region.numICs)) {
    site.transpiles->trace.clear();
    return false;
  }
  return true;
}

static void SetSuperStubTracing(JSRuntime* rt, ICScript* icScript,
                                SuperStubSite& site, bool tracing) {
  // Baseline code compiled again since the region started tracing has no
  // transpiles of the region yet.
  MOZ_ASSERT_IF(tracing, site.transpiles);
  if (site.transpiles) {
    site.transpiles->tracing = tracing;
    site.transpiles->traceSnapshot.clear();
  }
  BaselineICFallbackKind kind = tracing ? BaselineICFallbackKind::SuperStubTrace
                                        : BaselineICFallbackKind::SuperStub;
  RegionFallback(icScript, site.region)
      ->setStubCode(rt->jitRuntime()->baselineICFallbackCode().addr(kind));
}

static void RecordHitsAtTranspile(JSScript* script, ICScript* icScript,
                                  SuperStubSite& site) {
  ICFallbackStub* fallback = RegionFallback(icScript, site.region);
  site.transpiles->entriesAtTranspile =
      icScript->icEntryForStub(fallback)->firstStub()->enteredCount();
  site.transpiles->missesAtTranspile = fallback->enteredCount();
  site.transpiles->hitsAtPromotion.clear();
  ForEachRegionIC(script, icScript, site,
                  [&](ICEntry& entry, BytecodeLocation) {
                    for (ICStub* iter = entry.firstStub(); !iter->isFallback();
                         iter = iter->toCacheIRStub()->next()) {
                      ICCacheIRStub* stub = iter->toCacheIRStub();
                      // Losing hits to OOM only transpiles again sooner.
                      (void)site.transpiles->hitsAtPromotion.append(
                          SuperStubSite::StubHits{stub, StubHits(stub)});
                    }
                  });
}

// The most SuperStubs transpiled for a region.
static constexpr uint32_t SuperStubMaxTranspiles = 8;

static void ToggleSuperStubPromotion(JSScript* script,
                                     const SuperStubRegion& region,
                                     bool enabled) {
  JitCode* code = script->baselineScript()->method();
  AutoWritableJitCode awjc(code);
  CodeLocationLabel toggle(code, CodeOffset(region.promotionToggleOffset));
  if (enabled) {
    Assembler::ToggleToJmp(toggle);
  } else {
    Assembler::ToggleToCmp(toggle);
  }
}

// Attaches to the region's chain a SuperStub transpiled from the stubs of its
// ICs, ending at the first IC without a stub to take in. Returns whether it
// attached one.
static bool TranspileSuperStub(JSContext* cx, JSScript* script,
                               ICScript* icScript, SuperStubSite& site) {
  const SuperStubRegion& region = site.region;
  // As before Warp transpiles them, the stubs of an IC that differ only in
  // their shapes become one, which a SuperStub takes in whole.
  bool folded = true;
  ForEachRegionIC(script, icScript, site,
                  [&](ICEntry& entry, BytecodeLocation) {
                    folded = folded &&
                             TryFoldingStubs(
                                 cx, icScript->fallbackStubForICEntry(&entry),
                                 script, icScript);
                  });
  if (!folded) {
    cx->recoverFromOutOfMemory();
  }

  Vector<ICCacheIRStub*, 8, SystemAllocPolicy> parts;
  uint32_t endIC = 0;
  bool ended = false;
  ForEachRegionIC(script, icScript, site,
                  [&](ICEntry& entry, BytecodeLocation loc) {
                    if (ended) {
                      return;
                    }
                    jsbytecode* pc = loc.toRawBytecode();
                    ICCacheIRStub* part = PartStub(
                        site, endIC, entry, pc, GetSuperStubForm(script, pc));
                    if (!part || !parts.append(part)) {
                      ended = true;
                      return;
                    }
                    endIC++;
                  });
  if (endIC < std::min(2u, region.numICs) ||
      parts.length() != endIC) {
    return false;
  }

  ICFallbackStub* fallback =
      icScript->fallbackStub(icScript->superStubEntryIndex(region.startOffset));
  ICEntry* entries = icScript->icEntryForStub(fallback);
  SuperStubTemplate::Lookup lookup(0, parts);
  if (!lookup.init(script, region)) {
    cx->recoverFromOutOfMemory();
    return false;
  }
  SuperStubTemplateSet& templates = cx->zone()->jitZone()->superStubTemplates();
  SuperStubTemplateSet::AddPtr tmpl = templates.lookupForAdd(lookup);
  CacheIRWriter writer(cx);
  StubFieldVector templateFields;
  CacheIRStubInfo* stubInfo = nullptr;
  JitCode* code = nullptr;
  mozilla::Span<const StubField> fields;
  bool templated = bool(tmpl);
  if (templated) {
    stubInfo = (*tmpl)->stubInfo();
    code = (*tmpl)->code();
    if (!LayOutSuperStubFields(script, region, **tmpl, parts, entries,
                               templateFields)) {
      cx->recoverFromOutOfMemory();
      return false;
    }
    fields = templateFields;
  } else {
    SuperStubFieldSources sources;
    BytecodeLocation start(script, script->offsetToPC(region.startOffset));
    if (!WriteSuperStub(script, region, start, region.entryDepth, parts, 0,
                        endIC, entries, writer, sources)) {
      cx->recoverFromOutOfMemory();
      return false;
    }
    if (writer.tooLarge()) {
      site.numTranspiles = SuperStubMaxTranspiles;
      return false;
    }
    if (CompileSuperStub(cx, writer, &stubInfo, &code) !=
        ICAttachResult::Attached) {
      cx->recoverFromOutOfMemory();
      return false;
    }
    fields = writer.stubFields();
    if (UniquePtr<SuperStubTemplate> created = SuperStubTemplate::create(
            lookup, stubInfo, code, std::move(sources))) {
      (void)templates.add(tmpl, std::move(created));
    }
  }

  ICAttachResult result =
      AttachSuperStub(cx, stubInfo, code, fields, icScript, fallback);
  if (result == ICAttachResult::TooLarge) {
    ProfileSuperStubChainReset(script, icScript,
                               icScript->icEntryForStub(fallback));
    EvictSuperStub(cx, icScript, fallback);
    result = AttachSuperStub(cx, stubInfo, code, fields, icScript, fallback);
  }
  LogSuperStubEvent(script, "transpile", region.startOffset, uint32_t(result),
                    endIC);
  if (FILE* profile = SuperStubProfile()) {
    BeginSuperStubProfileLine(profile, script, "transpile", region.startOffset);
    fprintf(profile, "\t%u %u %u %d\n", uint32_t(result), endIC,
            code->instructionsSize(), templated);
  }
  if (result == ICAttachResult::OOM) {
    cx->recoverFromOutOfMemory();
  }
  return result == ICAttachResult::Attached;
}

// The successes of the stubs of a promoted region's ICs since its last
// transpile from which it is transpiled again.
static constexpr uint32_t SuperStubTranspileMisses = 16;

// The entries of a promoted region by which SuperStubs that failed on most of
// them are taken as unprofitable.
static constexpr uint32_t SuperStubDemotionEntries = 1024;

// Whether the SuperStubs of a promoted region failed on most entries since its
// last transpile, at its first IC or at a later one, the code of the region's
// ops running from there. A failure at a later IC is no cheaper, and when an
// IC's stubs differ in more than their shapes, the SuperStubs can only take in
// one of them.
static bool MissesMostEntries(JSScript* script, ICScript* icScript,
                              const SuperStubSite& site) {
  ICFallbackStub* fallback = RegionFallback(icScript, site.region);
  uint32_t firstEntries =
      icScript->icEntryForStub(fallback)->firstStub()->enteredCount();
  uint32_t entries =
      firstEntries -
      std::min(site.transpiles->entriesAtTranspile, firstEntries);
  uint32_t fallbackEntries = fallback->enteredCount();
  uint32_t misses =
      std::max(fallbackEntries - std::min(site.transpiles->missesAtTranspile,
                                          fallbackEntries),
               RegionMissesSinceTranspile(script, icScript, site,
                                          /* withCallOuts = */ false));
  return entries >= SuperStubDemotionEntries && misses > entries / 2;
}

// The warm-ups past a request to promote a region for which code keeps
// promoting regions and transpiling them again.
static constexpr uint32_t SuperStubPromotionWindow = 4096;

static void PatchSuperStubPromotionCheck(JitCode* code,
                                         const SuperStubRegion& region,
                                         uint32_t runs) {
  Assembler::PatchCmplImm32(
      CodeLocationLabel(code, CodeOffset(region.promotionCheckOffset)),
      Imm32(int32_t(runs)));
}

void jit::RequestSuperStubPromotion(BaselineFrame* frame,
                                    uint32_t startOffset) {
  AutoUnsafeCallWithABI unsafe;
  JSScript* script = frame->script();
  BaselineScript* baselineScript = script->baselineScript();
  SuperStubSites* table = baselineScript->superStubSiteTable();
  SuperStubSite& site = baselineScript->superStubSite(startOffset);
  site.promotionRequested = true;
  table->setPromotionWindowEnd(script->getWarmUpCount() +
                               SuperStubPromotionWindow);
  JitCode* code = baselineScript->method();
  AutoWritableJitCode awjc(code);
  PatchSuperStubPromotionCheck(code, site.region, UINT32_MAX);
  if (!table->warmUpChecksOn()) {
    table->toggleWarmUpChecks(code, true);
  }
}

// Has the compare of the code of the region's first IC request its promotion
// again once the first stub of the IC ran SuperStubPromotionRuns more.
static void RetrySuperStubPromotion(JSScript* script, ICScript* icScript,
                                    const SuperStubSite& site) {
  uint64_t runs =
      uint64_t(
          icScript->icEntry(site.firstICEntry).firstStub()->enteredCount()) +
      SuperStubPromotionRuns(site.region);
  JitCode* code = script->baselineScript()->method();
  AutoWritableJitCode awjc(code);
  PatchSuperStubPromotionCheck(code, site.region,
                               uint32_t(std::min<uint64_t>(runs, UINT32_MAX)));
}

bool jit::PromoteSuperStubRegions(JSContext* cx, BaselineFrame* frame,
                                  uint32_t) {
  JSScript* script = frame->script();
  BaselineScript* baselineScript = script->baselineScript();
  SuperStubSites* table = baselineScript->superStubSiteTable();
  // With profiling, the checks are on in code whose regions were all
  // unreachable.
  if (!table) {
    MOZ_ASSERT(SuperStubProfile());
    return true;
  }
  bool inWindow = script->getWarmUpCount() < table->promotionWindowEnd();
  // Frames with the ICs of a trial inlining don't promote the script's.
  ICScript* icScript = frame->icScript();
  bool ownICs = icScript == script->jitScript()->icScript();
  if (FILE* profile = SuperStubProfile()) {
    if (ownICs) {
      for (SuperStubSite& site : baselineScript->superStubSites()) {
        ProfileSuperStubRuns(profile, script, icScript, site);
      }
    }
  }
  if (!table->warmUpChecksOn()) {
    return true;
  }
  if (ownICs) {
    for (SuperStubSite& site : baselineScript->superStubSites()) {
      const SuperStubRegion& region = site.region;
      // A region whose SuperStubs miss on most entries even when transpiled
      // again from the stubs its ICs ran since goes back to the code of its
      // ops.
      if (site.promoted && site.numTranspiles > 1 &&
          MissesMostEntries(script, icScript, site)) {
        LogSuperStubEvent(script, "demote", region.startOffset, region.numICs,
                          site.numTranspiles);
        ProfileSuperStubEvent(script, icScript, site, "demote");
        ToggleSuperStubPromotion(script, region, false);
        if (site.tracing()) {
          SetSuperStubTracing(cx->runtime(), icScript, site, false);
        }
        site.promoted = false;
        site.numTranspiles = SuperStubMaxTranspiles;
        continue;
      }
      if (site.numTranspiles == SuperStubMaxTranspiles) {
        continue;
      }
      if (site.promoted) {
        if (RegionMissesSinceTranspile(script, icScript, site,
                                       /* withCallOuts = */ true) <
            SuperStubTranspileMisses) {
          continue;
        }
        // A region whose SuperStubs missed traces the stubs its ICs run
        // together from a miss to transpile them. Misses past a write, which
        // the fallback doesn't see, leave the trace empty until the next
        // check, which transpiles from the stubs that ran most instead, as
        // does the last check, past the window, which code running long
        // between checks may reach soon after it promoted its regions.
        Transpiles& transpiles = *site.transpiles;
        if (inWindow && !transpiles.tracing && transpiles.trace.empty()) {
          SetSuperStubTracing(cx->runtime(), icScript, site, true);
          continue;
        }
        if (transpiles.tracing) {
          SetSuperStubTracing(cx->runtime(), icScript, site, false);
        }
      } else {
        if (!site.promotionRequested) {
          continue;
        }
        site.promotionRequested = false;
        // A request from a frame with the ICs of a trial inlining saw their
        // runs.
        if (ChainRuns(icScript->icEntry(site.firstICEntry)) <
            SuperStubPromotionRuns(region)) {
          RetrySuperStubPromotion(script, icScript, site);
          continue;
        }
        if (!icScript->ensureSuperStubEntries(cx, script)) {
          return false;
        }
        if (!site.transpiles) {
          site.transpiles = cx->make_unique<Transpiles>();
          if (!site.transpiles) {
            return false;
          }
        }
      }
      site.numTranspiles++;
      if (TranspileSuperStub(cx, script, icScript, site)) {
        LogSuperStubEvent(script, site.promoted ? "retranspile" : "promote",
                          region.startOffset, region.numICs,
                          site.numTranspiles);
        ProfileSuperStubEvent(script, icScript, site,
                              site.promoted ? "retranspile" : "promote");
        if (!site.promoted) {
          ToggleSuperStubPromotion(script, region, true);
          site.promoted = true;
        }
      } else if (!site.promoted &&
                 site.numTranspiles < SuperStubMaxTranspiles) {
        RetrySuperStubPromotion(script, icScript, site);
      }
      site.transpiles->trace.clear();
      RecordHitsAtTranspile(script, icScript, site);
    }
  }

  mozilla::Span<SuperStubSite> sites = baselineScript->superStubSites();
  bool tracing =
      std::any_of(sites.begin(), sites.end(), [](const SuperStubSite& site) {
        return site.tracing() ||
               (site.transpiles && !site.transpiles->trace.empty());
      });
  // The checks go on past the window until they transpiled the regions they
  // were tracing, or considered those that requested promotion.
  bool requested = std::any_of(
      sites.begin(), sites.end(),
      [](const SuperStubSite& site) { return site.promotionRequested; });
  if (!inWindow && !tracing && !requested) {
    JitCode* code = baselineScript->method();
    AutoWritableJitCode awjc(code);
    table->toggleWarmUpChecks(code, false);
  }
  return true;
}

bool jit::DoSuperStubFallback(JSContext* cx, BaselineFrame* frame,
                              ICFallbackStub* stub, MutableHandleValue res) {
  stub->incrementEnteredCount();
  res.setInt32(0);

  JSScript* script = frame->script();
  const SuperStubRegion& region =
      script->baselineScript()->superStubRegion(stub->pcOffset());
  ICScript* icScript = frame->icScript();

  // The chain of an IC past the region's first was entered with the stack
  // written to the frame at that IC. The entries of the ops' own ICs are in
  // the order of the ops.
  uint32_t firstIC = 0;
  BytecodeLocation loc(script, script->offsetToPC(region.startOffset));
  BytecodeLocation last(script, script->offsetToPC(region.lastOffset));
  ICEntry* opEntry = &icScript->icEntryFromPCOffset(region.startOffset);
  uint32_t depth = region.entryDepth;
  for (; loc.bytecodeToOffset(script) < stub->pcOffset(); loc = loc.next()) {
    firstIC += IsICForm(GetSuperStubForm(script, loc.toRawBytecode()));
    opEntry += BytecodeOpHasIC(loc.getOp());
    depth = depth - StackUses(loc.getOp(), loc.toRawBytecode()) +
            StackDefs(loc.getOp());
  }
  ICFallbackStub* regionStub =
      icScript->fallbackStub(icScript->icEntryIndex(stub) - firstIC);
  BytecodeLocation firstLoc = loc;
  uint32_t firstDepth = depth;
  if (!SuperStubObserving()) {
    LogSuperStubEvent(script, "fallback", region.startOffset, firstIC, 0);
  }
  JitSpew(JitSpew_SuperStubs, "Fallback of %s:%u:%u region %u-%u at IC %u",
          script->filename(), script->lineno(),
          script->column().oneOriginValue(), region.startOffset,
          region.lastOffset, firstIC);

  Vector<ICCacheIRStub*, 8, SystemAllocPolicy> parts;
  Vector<ICEntry*, 8, SystemAllocPolicy> opEntries;
  if (!parts.appendN(nullptr, region.numICs) ||
      !opEntries.appendN(nullptr, region.numICs)) {
    ReportOutOfMemory(cx);
    return false;
  }

  uint32_t ic = firstIC;
  bool exited = false;
  uint32_t reachedIC = region.numICs;
  for (;; loc = loc.next()) {
    jsbytecode* pc = loc.toRawBytecode();
    SuperStubForm form = GetSuperStubForm(script, pc);
    bool hasIC = IsICForm(form);
    if (hasIC) {
      MOZ_ASSERT(opEntry ==
                 &icScript->icEntryFromPCOffset(script->pcToOffset(pc)));
      opEntries[ic] = opEntry;
    }
    if (exited) {
      // The ICs past a side exit taken didn't run, so any part they have
      // will do: if the exit isn't taken, the SuperStub fails where it
      // guessed wrong.
      if (hasIC) {
        parts[ic] = FirstTakeableStub(*opEntry, pc, form);
      }
    } else {
      ICFallbackStub* opStub = nullptr;
      if (hasIC) {
        opStub = icScript->fallbackStubForICEntry(opEntry);
      }
      ICCacheIRStub* part = nullptr;
      frame->setSuperStubPcDelta(loc.bytecodeToOffset(script) -
                                 region.startOffset);
      if (!RunSuperStubOp(cx, frame, loc, opStub, &depth, &part, &exited)) {
        return false;
      }
      if (hasIC) {
        parts[ic] = part;
      }
      if (exited) {
        reachedIC = ic;
        res.setInt32(int32_t(SuperStubSideExit(
            region.startOffset, script->pcToOffset(pc))));
      }
    }
    ic += hasIC;
    opEntry += BytecodeOpHasIC(loc.getOp());
    if (loc == last) {
      break;
    }
  }
  MOZ_ASSERT(ic == region.numICs);

  if (SuperStubObserving()) {
    ObserveTuple(script, region, mozilla::Span(parts.begin(), parts.length()));
    return true;
  }
  if (regionStub->state().mode() == ICState::Mode::Generic) {
    return true;
  }
  if (!AttachSuperStubForRegion(cx, frame, stub, region,
                                mozilla::Span(parts.begin(), parts.length()),
                                opEntries, firstIC, reachedIC, firstLoc,
                                firstDepth) &&
      regionStub->state().mode() != ICState::Mode::Generic) {
    // Like that of any IC, a fallback that keeps running without attaching
    // gives up, as running the region in the VM costs more than Baseline
    // code without the region.
    stub->trackNotAttached();
    if (stub->state().hasMaxFailures()) {
      MakeSuperStubRegionGeneric(cx, frame, region, 3);
    }
  }
  return true;
}

bool jit::SuperStubRegionIsGeneric(ICFallbackStub* stub) {
  AutoUnsafeCallWithABI unsafe;
  return stub->state().mode() == ICState::Mode::Generic;
}

void jit::TraceSuperStubRegion(BaselineFrame* frame, ICFallbackStub* fallback) {
  AutoUnsafeCallWithABI unsafe;
  JSScript* script = frame->script();
  ICScript* icScript = script->jitScript()->icScript();
  // The code of the region's ops in a frame with the ICs of a trial inlining
  // runs those ICs, which leaves the counts of the script's as they were.
  if (frame->icScript() != icScript) {
    return;
  }
  SuperStubSite& site =
      script->baselineScript()->superStubSite(fallback->pcOffset());
  // Baseline code compiled again since the region started tracing starts
  // without the trace.
  if (!site.tracing() || (!site.transpiles->traceSnapshot.empty() &&
                          ReadTrace(script, icScript, site))) {
    if (site.tracing()) {
      LogSuperStubEvent(script, "trace", site.region.startOffset,
                        site.transpiles->trace.length(), site.region.numICs);
    }
    SetSuperStubTracing(script->runtimeFromMainThread(), icScript, site,
                        false);
    return;
  }
  TakeTraceSnapshot(script, icScript, site);
}

uint8_t* jit::SuperStubExit(BaselineFrame* frame, uintptr_t* regs) {
  AutoUnsafeCallWithABI unsafe;
  JSContext* cx = TlsContext.get();
  JSScript* script = frame->script();
  auto* fallback = reinterpret_cast<ICFallbackStub*>(regs[ICStubReg.code()]);
  const SuperStubRegion& region =
      script->baselineScript()->superStubRegion(fallback->pcOffset());
  LogSuperStubEvent(script, "exit", region.startOffset, 0, 0);

  // The return address of the site's call, above the values from the
  // region's peak down.
  auto* entryStack = reinterpret_cast<uint8_t*>(regs + Registers::Total);
  regs[StackPointer.code()] = uintptr_t(
      entryStack + sizeof(uintptr_t) +
      (region.peakDepth - region.entryDepth) * sizeof(Value));

  AutoSuppressProfilerSampling suppressProfilerSampling(cx);
  frame->switchFromJitToInterpreter(cx,
                                    script->offsetToPC(region.startOffset));
  return cx->runtime()
      ->jitRuntime()
      ->baselineInterpreter()
      .interpretOpAddr()
      .value;
}

bool jit::MaybeDiscardFailedSuperStubs(JSContext* cx, JSScript* script) {
  BaselineScript* baselineScript = script->baselineScript();
  MOZ_ASSERT(baselineScript->superStubsFailed());
  if (script->hasIonScript() || baselineScript->hasPendingIonCompileTask()) {
    return false;
  }
  for (JitActivationIterator iter(cx); !iter.done(); ++iter) {
    for (OnlyJSJitFrameIter frames(iter); !frames.done(); ++frames) {
      const JSJitFrameIter& frame = frames.frame();
      if (frame.isBaselineJS() && frame.script() == script &&
          !frame.baselineFrame()->runningInInterpreter()) {
        LogSuperStubEvent(script, "discard-blocked", 0, 0, 0);
        script->jitScript()->resetWarmUpCount(0);
        return false;
      }
    }
  }
  LogSuperStubEvent(script, "discard", 0, 0, 0);
  BaselineScript* cleared =
      script->jitScript()->clearBaselineScript(cx->gcContext(), script);
  MOZ_ASSERT(cleared == baselineScript);
  BaselineScript::Destroy(cx->gcContext(), cleared);
  return true;
}

// Called by the out-of-line code of a region's first IC with the region's
// offset in ICTailCallReg, and the inputs of the IC and its first stub in their
// registers, which it keeps.
void JitRuntime::generateSuperStubPromotionRequestStub(MacroAssembler& masm) {
  AutoCreatedBy acb(masm, "JitRuntime::generateSuperStubPromotionRequestStub");
  superStubPromotionRequestOffset_ = startTrampolineCode(masm);

#ifdef JS_CODEGEN_X64
  LiveRegisterSet save(GeneralRegisterSet::Volatile(),
                       FloatRegisterSet::Volatile());
  masm.PushRegsInMask(save);
  AllocatableGeneralRegisterSet regs(GeneralRegisterSet::Volatile());
  regs.take(ICTailCallReg);
  Register frame = regs.takeAny();
  Register temp = regs.takeAny();
  masm.loadBaselineFramePtr(FramePointer, frame);
  using Fn = void (*)(BaselineFrame*, uint32_t);
  masm.setupUnalignedABICall(temp);
  masm.passABIArg(frame);
  masm.passABIArg(ICTailCallReg);
  masm.callWithABI<Fn, RequestSuperStubPromotion>();
  masm.PopRegsInMask(save);
  masm.ret();
#else
  masm.assumeUnreachable("SuperStubs are x64 only");
#endif
}

void JitRuntime::generateSuperStubExitStub(MacroAssembler& masm) {
  AutoCreatedBy acb(masm, "JitRuntime::generateSuperStubExitStub");
  superStubExitOffset_ = startTrampolineCode(masm);

#ifdef JS_CODEGEN_X64
  // The registers, indexed by code, then the return address of the site's
  // call.
  masm.subFromStackPtr(Imm32(Registers::Total * sizeof(uintptr_t)));
  for (GeneralRegisterIterator iter(GeneralRegisterSet::All()); iter.more();
       ++iter) {
    Register reg = *iter;
    masm.storePtr(reg, Address(StackPointer, reg.code() * sizeof(uintptr_t)));
  }

  AllocatableGeneralRegisterSet regs(GeneralRegisterSet::Volatile());
  Register frame = regs.takeAny();
  Register regsPtr = regs.takeAny();
  Register temp = regs.takeAny();
  masm.moveStackPtrTo(regsPtr);
  masm.loadBaselineFramePtr(FramePointer, frame);
  using Fn = uint8_t* (*)(BaselineFrame*, uintptr_t*);
  masm.setupUnalignedABICall(temp);
  masm.passABIArg(frame);
  masm.passABIArg(regsPtr);
  masm.callWithABI<Fn, SuperStubExit>();
  masm.loadStackPtr(
      Address(StackPointer, StackPointer.code() * sizeof(uintptr_t)));
  masm.jump(ReturnReg);
#else
  masm.assumeUnreachable("SuperStubs are x64 only");
#endif
}
