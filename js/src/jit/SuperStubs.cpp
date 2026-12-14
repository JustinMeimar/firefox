/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/SuperStubs.h"

#include "mozilla/HashFunctions.h"

#include <algorithm>

#include "gc/Tracer.h"
#include "jit/BaselineCacheIRCompiler.h"
#include "jit/BaselineFrame.h"
#include "jit/BaselineIC.h"
#include "jit/BaselineJIT.h"
#include "jit/CacheIRCloner.h"
#include "jit/CacheIRReader.h"
#include "jit/CacheIRWriter.h"
#include "jit/CompactBuffer.h"
#include "jit/JitRuntime.h"
#include "jit/JitScript.h"
#include "jit/JitSpewer.h"
#include "jit/JSJitFrameIter.h"
#include "jit/MonoStats.h"
#include "js/HashTable.h"
#include "js/Printf.h"
#include "vm/BytecodeIterator.h"
#include "vm/BytecodeLocation.h"
#include "vm/BytecodeUtil.h"
#include "vm/EnvironmentObject.h"
#include "vm/GlobalObject.h"
#include "vm/JSScript.h"

#include "jit/BaselineFrame-inl.h"
#include "jit/JitScript-inl.h"
#include "jit/JSJitFrameIter-inl.h"
#include "vm/BytecodeIterator-inl.h"
#include "vm/BytecodeLocation-inl.h"
#include "vm/EnvironmentObject-inl.h"
#include "vm/GeckoProfiler-inl.h"
#include "vm/JSScript-inl.h"

using namespace js;
using namespace js::jit;

// The file JS_SUPERSTUB_LOG names, which gets a line for each region a
// compile plans, each SuperFallback entry and each attach.
static FILE* SuperStubLog() {
  static FILE* log = [] {
    const char* path = getenv("JS_SUPERSTUB_LOG");
    return path ? fopen(path, "w") : nullptr;
  }();
  return log;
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

bool jit::InitSuperStubRegions(JSContext* cx, JSScript* script,
                               BaselineScript* baselineScript,
                               mozilla::Span<const SuperStubRegion> regions) {
  ICScript* icScript = script->jitScript()->icScript();
  if (!regions.empty() && !icScript->ensureSuperStubEntries(cx, script)) {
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
  }
  if (!baselineScript->initSuperStubRegions(regions)) {
    ReportOutOfMemory(cx);
    return false;
  }
  return true;
}

bool jit::HasGenericSuperStubRegion(JSScript* script) {
  if (!script->hasJitScript()) {
    return false;
  }
  ICScript* icScript = script->jitScript()->icScript();
  for (uint32_t i = icScript->numICEntries(); i < icScript->numAllICEntries();
       i++) {
    if (icScript->fallbackStub(i)->state().mode() == ICState::Mode::Generic) {
      return true;
    }
  }
  return false;
}

// The most ICs and ops of a region, so that its SuperStub likely fits in the
// operand ids and stub data a stub can have.
static constexpr uint32_t SuperStubMaxICs = 8;
static constexpr uint32_t SuperStubMaxOps = 48;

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
    set(JSOp::In, SuperStubForm::Result);
    set(JSOp::HasOwn, SuperStubForm::Result);
    set(JSOp::Instanceof, SuperStubForm::Result);
    set(JSOp::Typeof, SuperStubForm::Result);
    set(JSOp::TypeofExpr, SuperStubForm::Result);
    set(JSOp::TypeofEq, SuperStubForm::Result);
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
    case JSOp::In:
    case JSOp::HasOwn:
    case JSOp::Instanceof:
      return true;
    default:
      return false;
  }
}

using JumpTargetVector = Vector<uint32_t, 0, SystemAllocPolicy>;

// The offsets of the ops that jumps, switches and exception handlers enter
// the script at, sorted.
static bool CollectJumpTargets(JSScript* script, JumpTargetVector& targets) {
  for (const BytecodeLocation& loc : AllBytecodesIterable(script)) {
    if (loc.isJump()) {
      if (!targets.append(loc.getJumpTargetOffset(script))) {
        return false;
      }
    } else if (loc.is(JSOp::TableSwitch)) {
      if (!targets.append(loc.getTableSwitchDefaultOffset(script))) {
        return false;
      }
      int32_t numCases = loc.getTableSwitchHigh() - loc.getTableSwitchLow() + 1;
      for (int32_t i = 0; i < numCases; i++) {
        if (!targets.append(loc.tableSwitchCaseOffset(script, i))) {
          return false;
        }
      }
    }
  }
  for (const TryNote& tn : script->trynotes()) {
    if (!targets.append(tn.start + tn.length)) {
      return false;
    }
  }
  std::sort(targets.begin(), targets.end());
  return true;
}

// A region takes in a conditional jump only as a side exit, which jumps
// forward on the boolean the op before it pushed, and takes in a jump target
// only as the jump's fall through, which the frontend may have made the
// target of other jumps too.
static bool ContinuesRegion(JSScript* script, const JumpTargetVector& targets,
                            jsbytecode* prev, jsbytecode* pc) {
  switch (JSOp(*pc)) {
    case JSOp::JumpIfFalse:
    case JSOp::JumpIfTrue:
      return SuperStubOpPushesBoolean(JSOp(*prev)) && GET_JUMP_OFFSET(pc) > 0;
    case JSOp::JumpTarget:
      return (JSOp(*prev) == JSOp::JumpIfFalse ||
              JSOp(*prev) == JSOp::JumpIfTrue) &&
             !std::binary_search(targets.begin(), targets.end(),
                                 uint32_t(script->pcToOffset(pc)));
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

jsbytecode* jit::NextSuperStubRegionStart(JSScript* script, jsbytecode* pc) {
  jsbytecode* end = script->codeEnd();
  jsbytecode* start = nullptr;
  for (; pc < end; pc += GetBytecodeLength(pc)) {
    SuperStubForm form = GetSuperStubForm(script, pc);
    if (form == SuperStubForm::Cheap) {
      continue;
    }
    if (!IsICForm(form)) {
      start = nullptr;
      continue;
    }
    if (start) {
      return start;
    }
    start = pc;
  }
  return nullptr;
}

bool jit::SuperStubsEnabled() {
#ifndef JS_CODEGEN_X64
  return false;
#endif
  return JitOptions.superStubs && !JitOptions.enableICFramePointers;
}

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

static ICEntry& EntryForOp(ICScript* icScript, JSScript* script,
                           jsbytecode* pc) {
  return icScript->icEntryFromPCOffset(script->pcToOffset(pc));
}

// The first stub of the IC of the op a SuperStub can take in, if any.
static ICCacheIRStub* FirstTakeableStub(ICScript* icScript, JSScript* script,
                                        jsbytecode* pc, SuperStubForm form) {
  for (ICStub* iter = EntryForOp(icScript, script, pc).firstStub();
       !iter->isFallback(); iter = iter->toCacheIRStub()->next()) {
    if (CanTakeStub(iter->toCacheIRStub(), pc, form)) {
      return iter->toCacheIRStub();
    }
  }
  return nullptr;
}

bool jit::PlanSuperStubRegions(JSContext* cx, JSScript* script,
                               SuperStubRegionVector& regions) {
  if (!SuperStubsEnabled()) {
    return true;
  }
  ICScript* icScript = script->jitScript()->icScript();
  auto isGeneric = [&](jsbytecode* pc) {
    return icScript->superStubEntries() &&
           icScript
                   ->fallbackStub(
                       icScript->superStubEntryIndex(script->pcToOffset(pc)))
                   ->state()
                   .mode() == ICState::Mode::Generic;
  };
  JumpTargetVector jumpTargets;
  if (!CollectJumpTargets(script, jumpTargets)) {
    ReportOutOfMemory(cx);
    return false;
  }
  jsbytecode* end = script->codeEnd();
  for (jsbytecode* pc = NextSuperStubRegionStart(script, script->code()); pc;
       pc = NextSuperStubRegionStart(script, pc)) {
    if (isGeneric(pc)) {
      pc += GetBytecodeLength(pc);
      continue;
    }
    jsbytecode* start = pc;
    jsbytecode* last = pc;
    jsbytecode* prev = pc;
    uint32_t numICs = 0;
    uint32_t numOps = 0;
    for (; pc < end && numICs < SuperStubMaxICs && numOps < SuperStubMaxOps;
         prev = pc, pc += GetBytecodeLength(pc), numOps++) {
      SuperStubForm form = GetSuperStubForm(script, pc);
      if (form == SuperStubForm::None ||
          !ContinuesRegion(script, jumpTargets, prev, pc)) {
        break;
      }
      if (form == SuperStubForm::Cheap) {
        continue;
      }
      numICs++;
      last = pc;
    }
    pc = last + GetBytecodeLength(last);
    if (numICs < 2) {
      continue;
    }
    if (!regions.append(SuperStubRegion{uint32_t(script->pcToOffset(start)),
                                        uint32_t(script->pcToOffset(last)), 0,
                                        0, numICs})) {
      ReportOutOfMemory(cx);
      return false;
    }
  }
  return regions.empty() || icScript->ensureSuperStubEntries(cx, script);
}

namespace {

// Writes the CacheIR of a region's SuperStub from the stubs of its ICs. The
// stack starts out as the frame's, and its values become operands of the
// SuperStub as the region's ops use them.
class MOZ_RAII SuperStubBuilder {
  static constexpr uint32_t None = UINT32_MAX;

  // A value on the stack: the frame's value at a depth the region didn't
  // change, an operand, or both once loaded.
  struct StackEntry {
    uint32_t frameDepth;
    uint32_t operand;
  };

  struct SlotOperand {
    uint32_t slot;
    uint32_t operand;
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
  SuperStubFieldSources sources_;

  void recordField(const SuperStubFieldSource& source) {
    ok_ &= sources_.append(source);
  }

  void pushInt32(uint32_t value) {
    push(writer_.loadInt32Constant(value).id());
    recordField(mozilla::AsVariant(SuperStubConstant{value}));
  }

  uint32_t belowPeak(uint32_t depth) const {
    MOZ_RELEASE_ASSERT(depth < peakDepth_);
    return peakDepth_ - depth;
  }

  uint32_t operandAt(size_t depth) {
    StackEntry& entry = stack_[depth];
    if (entry.operand == None) {
      entry.operand =
          writer_.loadBaselineStackValue(belowPeak(entry.frameDepth)).id();
    }
    return entry.operand;
  }

  void push(uint32_t operand) {
    ok_ &= stack_.append(StackEntry{None, operand});
  }

  uint32_t loadSlot(uint32_t slot) {
    for (const SlotOperand& s : slots_) {
      if (s.slot == slot) {
        return s.operand;
      }
    }
    uint32_t operand =
        slot < nfixed_ ? writer_.loadBaselineLocal(slot).id()
                       : writer_.loadBaselineArg(slot - nfixed_).id();
    ok_ &= slots_.append(SlotOperand{slot, operand});
    return operand;
  }

  void storeSlot(uint32_t slot) {
    uint32_t operand = operandAt(stack_.length() - 1);
    auto val = ValOperandId(uint16_t(operand));
    if (slot < nfixed_) {
      writer_.storeBaselineLocal(slot, val);
    } else {
      writer_.storeBaselineArg(slot - nfixed_, val);
    }
    wrote_ = true;
    for (SlotOperand& s : slots_) {
      if (s.slot == slot) {
        s.operand = operand;
        return;
      }
    }
    ok_ &= slots_.append(SlotOperand{slot, operand});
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
        writer_.storeBaselineStackValue(
            belowPeak(depth), ValOperandId(uint16_t(entry.operand)));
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
  void startIC(StackOperands& changed);
  void keepAlive(const StackOperands& changed);

  void addIC(BytecodeLocation loc, SuperStubForm form, ICCacheIRStub* stub);

  [[nodiscard]] bool succeeded() const;

 public:
  SuperStubBuilder(JSScript* script, CacheIRWriter& writer,
                   uint32_t regionStart, uint32_t entryDepth,
                   uint32_t peakDepth, bool wrote)
      : script_(script),
        writer_(writer),
        regionStart_(regionStart),
        nfixed_(script->nfixed()),
        entryDepth_(entryDepth),
        peakDepth_(peakDepth),
        wrote_(wrote) {
    for (uint32_t depth = 0; depth < entryDepth; depth++) {
      push(None);
      stack_.back().frameDepth = depth;
    }
  }

  // Adds the region's op, with the stub for its IC if it has one.
  void add(BytecodeLocation loc, ICCacheIRStub* stub);

  // Writes the stack values the region changed to the frame. Returns false
  // on OOM.
  [[nodiscard]] bool finish();

  // Ends the SuperStub at the next IC, which fails every time instead of
  // running a stub. Returns false on OOM.
  [[nodiscard]] bool finishAtUnfilledIC();

  // Where each field written comes from.
  SuperStubFieldSources& fieldSources() { return sources_; }
};

}  // namespace

void SuperStubBuilder::startIC(StackOperands& changed) {
  writer_.superStubIC(!wrote_);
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

void SuperStubBuilder::addIC(BytecodeLocation loc, SuperStubForm form,
                             ICCacheIRStub* stub) {
  size_t numUses = StackUses(loc.getOp(), loc.toRawBytecode());
  size_t inputsStart = stack_.length() - numUses;

  // Calls clobber every register and may move the things operands point to,
  // so the stack goes through the frame, which the GC traces, around a stub
  // that makes them.
  bool makesCalls = stub->stubInfo()->makesGCCalls();
  if (makesCalls) {
    storeStack();
    forgetOperands();
  }

  StackOperands changed;
  startIC(changed);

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
  do {
    lastOp = reader.readOp();
    cloner.cloneOp(lastOp, reader, writer_);
  } while (reader.more());
  ok_ &= cloner.recordedFieldOffsets();
  for (uint32_t offset : offsets) {
    recordField(mozilla::AsVariant(SuperStubPartField{numICs_, offset}));
  }
  numICs_++;
  keepAlive(changed);
  if (makesCalls) {
    writer_.superStubAfterCalls();
    forgetOperands();
    // The calls may have written the heap.
    wrote_ = true;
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

void SuperStubBuilder::add(BytecodeLocation loc, ICCacheIRStub* stub) {
  SuperStubForm form = GetSuperStubForm(script_, loc.toRawBytecode());
  if (IsICForm(form)) {
    addIC(loc, form, stub);
    return;
  }
  MOZ_ASSERT(!stub);

  JSOp op = loc.getOp();
  switch (op) {
    case JSOp::GetLocal:
      push(loadSlot(loc.local()));
      break;
    case JSOp::GetArg:
      push(loadSlot(nfixed_ + loc.arg()));
      break;
    case JSOp::SetLocal:
      storeSlot(loc.local());
      break;
    case JSOp::SetArg:
      storeSlot(nfixed_ + loc.arg());
      break;
    case JSOp::GetAliasedVar: {
      EnvironmentCoordinate ec(loc.toRawBytecode());
      push(writer_.loadBaselineAliasedVar(ec.hops(), ec.slot()).id());
      break;
    }
    case JSOp::SetAliasedVar: {
      EnvironmentCoordinate ec(loc.toRawBytecode());
      writer_.storeBaselineAliasedVar(
          ec.hops(), ec.slot(),
          ValOperandId(uint16_t(operandAt(stack_.length() - 1))));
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
      uint32_t cond = operandAt(stack_.length() - 1);
      stack_.popBack();
      storeStack();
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
      pushInt32(op == JSOp::One);
      break;
    case JSOp::Int8:
      pushInt32(uint32_t(loc.getInt8()));
      break;
    case JSOp::Uint16:
      pushInt32(loc.getUint16());
      break;
    case JSOp::Uint24:
      pushInt32(loc.getUint24());
      break;
    case JSOp::Int32:
      pushInt32(uint32_t(loc.getInt32()));
      break;
    case JSOp::String:
      push(
          writer_.loadConstantString(script_->getString(loc.toRawBytecode()))
              .id());
      recordField(mozilla::AsVariant(SuperStubScriptString{
          uint32_t(script_->pcToOffset(loc.toRawBytecode())) - regionStart_}));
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
  storeStack();
  return succeeded();
}

bool SuperStubBuilder::finishAtUnfilledIC() {
  StackOperands changed;
  startIC(changed);
  writer_.superStubUnfilledIC();
  keepAlive(changed);
  return succeeded();
}

static void WriteOperandLocation(CompactBufferWriter& writer,
                                 const OperandLocation& loc) {
  writer.writeByte(uint8_t(loc.kind()));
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
      writer.writeByte(uint8_t(loc.payloadType()));
      return;
    case OperandLocation::PayloadStack:
      writer.writeUnsigned(loc.payloadStack());
      writer.writeByte(uint8_t(loc.payloadType()));
      return;
    case OperandLocation::ValueStack:
      writer.writeUnsigned(loc.valueStack());
      return;
    case OperandLocation::Constant: {
      uint64_t bits = loc.constant().asRawBits();
      writer.writeUnsigned(uint32_t(bits));
      writer.writeUnsigned(uint32_t(bits >> 32));
      return;
    }
    case OperandLocation::Uninitialized:
    case OperandLocation::DoubleReg:
    case OperandLocation::BaselineFrame:
      break;
  }
  MOZ_CRASH("Unexpected location of a SuperStub stack value");
}

bool jit::EncodeSuperStubFailure(
    CompactBufferWriter& writer, uint32_t stackPushed, uint32_t icIndex,
    mozilla::Span<const uint32_t> belowPeak,
    mozilla::Span<const OperandLocation> locations) {
  MOZ_ASSERT(belowPeak.size() == locations.size());
  writer.writeUnsigned(stackPushed);
  writer.writeUnsigned(icIndex);
  writer.writeUnsigned(belowPeak.size());
  for (size_t i = 0; i < belowPeak.size(); i++) {
    writer.writeUnsigned(belowPeak[i]);
    WriteOperandLocation(writer, locations[i]);
  }
  return !writer.oom();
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
      MOZ_CRASH("Unexpected type of an unboxed operand");
  }
}

// The value of a location the failure state gives, with the registers the
// trampoline saved and the stack as the SuperStub was entered.
static Value ReadOperandLocation(CompactBufferReader& reader, uintptr_t* regs,
                                 uint8_t* entryStack) {
  auto kind = OperandLocation::Kind(reader.readByte());
  switch (kind) {
    case OperandLocation::ValueReg:
      return Value::fromRawBits(regs[reader.readByte()]);
    case OperandLocation::PayloadReg: {
      uintptr_t payload = regs[reader.readByte()];
      return BoxPayload(JSValueType(reader.readByte()), payload);
    }
    case OperandLocation::PayloadStack: {
      uint32_t offset = reader.readUnsigned();
      uintptr_t payload = *reinterpret_cast<uintptr_t*>(entryStack - offset);
      return BoxPayload(JSValueType(reader.readByte()), payload);
    }
    case OperandLocation::ValueStack:
      return *reinterpret_cast<Value*>(entryStack - reader.readUnsigned());
    case OperandLocation::Constant: {
      uint64_t low = reader.readUnsigned();
      uint64_t high = reader.readUnsigned();
      return Value::fromRawBits(low | (high << 32));
    }
    default:
      MOZ_CRASH("Unexpected location of a SuperStub stack value");
  }
}

SuperStubTrailer* jit::GetSuperStubTrailer(ICCacheIRStub* stub) {
  MOZ_ASSERT(stub->stubInfo()->kind() == CacheKind::SuperStub);
  return reinterpret_cast<SuperStubTrailer*>(stub->stubDataStart() +
                                             stub->stubInfo()->stubDataSize());
}

void jit::TraceSuperStubTails(JSTracer* trc, ICCacheIRStub* stub) {
  SuperStubTrailer* trailer = GetSuperStubTrailer(stub);
  for (uint32_t i = 0; i < trailer->numICs; i++) {
    if (ICCacheIRStub* tail = trailer->tails()[i]) {
      tail->trace(trc);
    }
  }
}

void jit::TraceWeakSuperStubTails(JSTracer* trc, ICCacheIRStub* stub) {
  SuperStubTrailer* trailer = GetSuperStubTrailer(stub);
  for (uint32_t i = 0; i < trailer->numICs; i++) {
    ICCacheIRStub* tail = trailer->tails()[i];
    if (tail && !tail->traceWeak(trc)) {
      trailer->tails()[i] = nullptr;
    }
  }
}

void jit::CloneSuperStubTrailer(ICCacheIRStub* stub, ICCacheIRStub* clone) {
  SuperStubTrailer* trailer = GetSuperStubTrailer(stub);
  auto* cloned = new (GetSuperStubTrailer(clone))
      SuperStubTrailer{trailer->firstIC, trailer->numICs};
  std::fill_n(cloned->tails(), 2 * cloned->numICs + cloned->firstIC, nullptr);
  ICStub* fallback = stub->next();
  while (!fallback->isFallback()) {
    fallback = fallback->toCacheIRStub()->next();
  }
  clone->setNext(fallback);
}

static uint32_t CountTails(ICCacheIRStub* stub) {
  SuperStubTrailer* trailer = GetSuperStubTrailer(stub);
  uint32_t count = 0;
  for (uint32_t i = 0; i < trailer->numICs; i++) {
    if (ICCacheIRStub* tail = trailer->tails()[i]) {
      count += 1 + CountTails(tail);
    }
  }
  return count;
}

static bool HasTail(ICCacheIRStub* stub, ICCacheIRStub* target) {
  SuperStubTrailer* trailer = GetSuperStubTrailer(stub);
  for (uint32_t i = 0; i < trailer->numICs; i++) {
    ICCacheIRStub* tail = trailer->tails()[i];
    if (tail && (tail == target || HasTail(tail, target))) {
      return true;
    }
  }
  return false;
}

void jit::SuperStubFailure(BaselineFrame* frame, uintptr_t* regs) {
  AutoUnsafeCallWithABI unsafe;

  // The state follows the call to the trampoline.
  uint8_t* returnAddress = reinterpret_cast<uint8_t*>(regs[Registers::Total]);
  uint32_t length;
  memcpy(&length, returnAddress, sizeof(length));
  const uint8_t* state = returnAddress + sizeof(length);
  CompactBufferReader reader(state, state + length);
  uint32_t stackPushed = reader.readUnsigned();
  uint32_t icIndex = reader.readUnsigned();
  uint32_t numValues = reader.readUnsigned();

  // The stack as the SuperStub was entered, with the return address of the
  // call to it on top and the region's peak below.
  uint8_t* entryStack =
      reinterpret_cast<uint8_t*>(regs + Registers::Total + 1) + stackPushed;
  constexpr size_t MaxValues = CacheIRWriter::SuperStubMaxOperandIds;
  MOZ_RELEASE_ASSERT(numValues <= MaxValues);
  uint32_t belowPeak[MaxValues];
  Value values[MaxValues];
  for (uint32_t i = 0; i < numValues; i++) {
    belowPeak[i] = reader.readUnsigned();
    values[i] = ReadOperandLocation(reader, regs, entryStack);
  }
  for (uint32_t i = 0; i < numValues; i++) {
    MOZ_RELEASE_ASSERT(belowPeak[i] > 0);
    reinterpret_cast<Value*>(entryStack + sizeof(uintptr_t))[belowPeak[i] - 1] =
        values[i];
  }

  ICCacheIRStub* failed =
      reinterpret_cast<ICStub*>(regs[ICStubReg.code()])->toCacheIRStub();
  ICStub* fallback = failed;
  while (!fallback->isFallback()) {
    fallback = fallback->toCacheIRStub()->next();
  }
  regs[StackPointer.code()] = uintptr_t(entryStack);

  SuperStubTrailer* trailer = GetSuperStubTrailer(failed);
  uint32_t ic = trailer->firstIC + icIndex;
  JSScript* script = frame->script();
  const SuperStubRegion& region = script->baselineScript()->superStubRegion(
      fallback->toFallbackStub()->pcOffset());
  LogSuperStubEvent(script, "failure", region.startOffset, ic,
                    trailer->firstIC > 0);

  JitRuntime* jitRuntime = script->runtimeFromMainThread()->jitRuntime();
  jitRuntime->setSuperStubFailure(fallback->toFallbackStub(), failed, ic);
  regs[ICStubReg.code()] = uintptr_t(fallback);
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
    case JSOp::In:
      lhs = slot(-2);
      rhs = slot(-1);
      ok = DoInFallback(cx, frame, stub, lhs, rhs, &result);
      numPopped = 2;
      break;
    case JSOp::HasOwn:
      lhs = slot(-2);
      rhs = slot(-1);
      ok = DoHasOwnFallback(cx, frame, stub, lhs, rhs, &result);
      numPopped = 2;
      break;
    case JSOp::Instanceof:
      lhs = slot(-2);
      rhs = slot(-1);
      ok = DoInstanceOfFallback(cx, frame, stub, lhs, rhs, &result);
      numPopped = 2;
      break;
    case JSOp::Typeof:
    case JSOp::TypeofExpr:
      lhs = slot(-1);
      ok = DoTypeOfFallback(cx, frame, stub, lhs, &result);
      numPopped = 1;
      break;
    case JSOp::TypeofEq:
      lhs = slot(-1);
      ok = DoTypeOfEqFallback(cx, frame, stub, lhs, &result);
      numPopped = 1;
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

// Makes the region generic and fails the Baseline code of the script.
static void MakeSuperStubRegionGeneric(JSContext* cx, BaselineFrame* frame,
                                       ICFallbackStub* fallback,
                                       const SuperStubRegion& region,
                                       uint32_t reason) {
  JSScript* script = frame->script();
  LogSuperStubEvent(script, "generic", region.startOffset, reason, 0);
  DiscardSuperStubs(cx, frame->icScript(), fallback);
  BaselineScript* baselineScript = script->baselineScript();
  if (!baselineScript->superStubsFailed()) {
    baselineScript->setSuperStubsFailed();
    script->updateJitCodeRaw(cx->runtime());
    script->jitScript()->resetWarmUpCount(0);
  }
}

SuperStubTemplate::Lookup::Lookup(JSScript* script,
                                  const SuperStubRegion& region,
                                  uint32_t firstIC,
                                  mozilla::Span<ICCacheIRStub* const> parts)
    : entryDepth(region.entryDepth),
      peakDepth(region.peakDepth),
      firstIC(firstIC),
      parts(parts) {
  jsbytecode* start = script->offsetToPC(region.startOffset);
  jsbytecode* last = script->offsetToPC(region.lastOffset);
  bytecode = mozilla::Span<const jsbytecode>(
      start, last + GetBytecodeLength(last) - start);
  hash = mozilla::HashBytes(bytecode.data(), bytecode.size());
  hash = mozilla::AddToHash(hash, entryDepth, peakDepth, firstIC);
  for (ICCacheIRStub* part : parts) {
    hash = mozilla::AddToHash(hash, part->stubInfo());
  }
}

bool SuperStubTemplate::match(const UniquePtr<SuperStubTemplate>& entry,
                              const Lookup& lookup) {
  const SuperStubTemplate& tmpl = *entry;
  if (tmpl.entryDepth_ != lookup.entryDepth ||
      tmpl.peakDepth_ != lookup.peakDepth || tmpl.firstIC_ != lookup.firstIC ||
      tmpl.parts_.length() != lookup.parts.size() ||
      !std::equal(tmpl.bytecode_.begin(), tmpl.bytecode_.end(),
                  lookup.bytecode.begin(), lookup.bytecode.end())) {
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
  auto tmpl = js::MakeUnique<SuperStubTemplate>(lookup.entryDepth,
                                            lookup.peakDepth, lookup.firstIC,
                                            stubInfo, code, std::move(sources));
  if (!tmpl ||
      !tmpl->bytecode_.append(lookup.bytecode.data(), lookup.bytecode.size()) ||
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
                                  StubFieldVector& fields) {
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
        [&](const SuperStubScriptString& string) -> uint64_t {
          jsbytecode* pc =
              script->offsetToPC(region.startOffset + string.pcDelta);
          return uintptr_t(script->getString(pc));
        },
        [&](const SuperStubConstant& constant) -> uint64_t {
          return constant.value;
        });
    fields.infallibleEmplaceBack(value, type);
  }
  return true;
}

// Writes the CacheIR of the SuperStub of the parts of the region's ICs from
// firstIC up to endIC, which is the op at loc with the stack at the depth. The
// SuperStub fails at the IC endIC, if the region has it.
static bool WriteSuperStub(JSScript* script, const SuperStubRegion& region,
                           BytecodeLocation loc, uint32_t depth,
                           mozilla::Span<ICCacheIRStub* const> parts,
                           uint32_t firstIC, uint32_t endIC,
                           CacheIRWriter& writer,
                           SuperStubFieldSources& sources) {
  MOZ_ASSERT(firstIC < endIC && endIC <= region.numICs);
  writer.setSuperStubLayout();
  SuperStubBuilder builder(script, writer, region.startOffset, depth,
                           region.peakDepth, firstIC > 0);
  BytecodeLocation last(script, script->offsetToPC(region.lastOffset));
  uint32_t ic = firstIC;
  bool ok;
  for (;; loc = loc.next()) {
    ICCacheIRStub* part = nullptr;
    if (IsICForm(GetSuperStubForm(script, loc.toRawBytecode()))) {
      if (ic == endIC) {
        ok = builder.finishAtUnfilledIC();
        break;
      }
      part = parts[ic++];
    }
    builder.add(loc, part);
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

// Attaches a SuperStub of the parts of the region's ICs from firstIC: to the
// region's chain, or as the tail the slot holds. The ICs from reachedIC on are
// past the side exit the region took. Returns whether it attached one.
static bool AttachSuperStubForRegion(JSContext* cx, BaselineFrame* frame,
                                     ICFallbackStub* fallback,
                                     const SuperStubRegion& region,
                                     mozilla::Span<ICCacheIRStub*> parts,
                                     uint32_t firstIC, uint32_t reachedIC,
                                     ICCacheIRStub** tailSlot) {
  JSScript* script = frame->script();
  ICScript* icScript = frame->icScript();

  BytecodeLocation loc(script, script->offsetToPC(region.startOffset));
  BytecodeLocation last(script, script->offsetToPC(region.lastOffset));
  uint32_t depth = region.entryDepth;
  for (uint32_t ic = 0;; loc = loc.next()) {
    jsbytecode* pc = loc.toRawBytecode();
    if (IsICForm(GetSuperStubForm(script, pc)) && ic++ == firstIC) {
      break;
    }
    depth = depth - StackUses(loc.getOp(), pc) + StackDefs(loc.getOp());
  }

  MOZ_ASSERT(firstIC < reachedIC);
  uint32_t ic = firstIC;
  uint32_t endIC = region.numICs;
  for (BytecodeLocation iter = loc;; iter = iter.next()) {
    jsbytecode* pc = iter.toRawBytecode();
    SuperStubForm form = GetSuperStubForm(script, pc);
    if (IsICForm(form)) {
      ICCacheIRStub* part = parts[ic++];
      // A part the replay didn't run may have left its IC's chain since,
      // and been freed.
      if (part && !IsInChain(EntryForOp(icScript, script, pc), part)) {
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
        ICEntry& entry = EntryForOp(icScript, script, pc);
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
          MakeSuperStubRegionGeneric(cx, frame, fallback, region, 1);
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
  SuperStubTemplate::Lookup lookup(script, region, firstIC, taken);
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
    if (!LayOutSuperStubFields(script, region, **tmpl, taken,
                               templateFields)) {
      return false;
    }
    fields = templateFields;
    LogSuperStubEvent(script, "template", region.startOffset, firstIC, 0);
#ifdef DEBUG
    CacheIRWriter written(cx);
    SuperStubFieldSources sources;
    if (WriteSuperStub(script, region, loc, depth, parts, firstIC, endIC,
                       written, sources) &&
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
                        writer, sources)) {
      cx->recoverFromOutOfMemory();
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

  auto attach = [&](ICCacheIRStub** slot) {
    if (prepared != ICAttachResult::Attached) {
      return prepared;
    }
    return AttachSuperStub(cx, stubInfo, code, fields, icScript, fallback,
                           parts, firstIC, slot);
  };
  ICAttachResult result = attach(tailSlot);
  if (result == ICAttachResult::TooLarge && !tailSlot) {
    uint32_t& numEvictions =
        script->baselineScript()->superStubEvictions(region.startOffset);
    if (numEvictions == SuperStubMaxEvictions) {
      MakeSuperStubRegionGeneric(cx, frame, fallback, region, 0);
      return false;
    }
    numEvictions++;
    LogSuperStubEvent(script, "evict", region.startOffset, numEvictions, 0);
    EvictSuperStub(cx, icScript, fallback);
    result = attach(nullptr);
  }
  if (result == ICAttachResult::Attached) {
    ICStub* attached =
        tailSlot ? *tailSlot : icScript->icEntryForStub(fallback)->firstStub();
    LogMonoAttach(script, icScript, fallback, attached->toCacheIRStub(),
                  /* folded = */ false);
  }
  LogSuperStubEvent(script, tailSlot ? "tail" : "attach", region.startOffset,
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
    MakeSuperStubRegionGeneric(cx, frame, fallback, region, 2);
    return false;
  }
  if (result == ICAttachResult::OOM) {
    cx->recoverFromOutOfMemory();
  }
  return result == ICAttachResult::Attached;
}

// Attaches a SuperStub for the run the fallback replayed: to the region's
// chain, or as a tail of the SuperStub that failed at failedIC. Returns
// whether it attached one.
static bool AttachSuperStubOrTail(JSContext* cx, BaselineFrame* frame,
                                  ICFallbackStub* stub,
                                  const SuperStubRegion& region,
                                  mozilla::Span<ICCacheIRStub*> parts,
                                  ICCacheIRStub* failed, uint32_t failedIC,
                                  uint32_t reachedIC) {
  if (!failed) {
    return AttachSuperStubForRegion(cx, frame, stub, region, parts, 0,
                                    reachedIC, nullptr);
  }

  // The failed SuperStub gets a tail for the IC, unless the replay dropped it
  // or the region has its tails.
  JSScript* script = frame->script();
  ICScript* icScript = frame->icScript();
  ICEntry* entry = icScript->icEntryForStub(stub);
  bool found = false;
  uint32_t numTails = 0;
  for (ICStub* iter = entry->firstStub(); iter != stub;
       iter = iter->toCacheIRStub()->next()) {
    ICCacheIRStub* chainStub = iter->toCacheIRStub();
    found |= chainStub == failed || HasTail(chainStub, failed);
    numTails += CountTails(chainStub);
  }
  if (!found || numTails >= SuperStubMaxTails) {
    LogSuperStubEvent(script, "no-tail", region.startOffset, failedIC, found);
    return false;
  }
  SuperStubTrailer* trailer = GetSuperStubTrailer(failed);
  ICCacheIRStub** tailSlot = &trailer->tails()[failedIC - trailer->firstIC];
  if (*tailSlot) {
    return false;
  }
  return AttachSuperStubForRegion(cx, frame, stub, region, parts, failedIC,
                                  reachedIC, tailSlot);
}

bool jit::DoSuperStubFallback(JSContext* cx, BaselineFrame* frame,
                              ICFallbackStub* stub, MutableHandleValue res) {
  stub->incrementEnteredCount();
  res.setInt32(0);

  JSScript* script = frame->script();
  const SuperStubRegion& region =
      script->baselineScript()->superStubRegion(stub->pcOffset());

  // A SuperStub failing an IC after a write got here through the trampoline,
  // which wrote the stack at that IC.
  ICCacheIRStub* failed = nullptr;
  uint32_t failedIC = 0;
  cx->runtime()->jitRuntime()->takeSuperStubFailure(stub, &failed, &failedIC);
  if (!SuperStubObserving()) {
    LogSuperStubEvent(script, "fallback", region.startOffset, failedIC, 0);
  }
  JitSpew(JitSpew_SuperStubs, "Fallback of %s:%u:%u region %u-%u at IC %u",
          script->filename(), script->lineno(),
          script->column().oneOriginValue(), region.startOffset,
          region.lastOffset, failedIC);

  Vector<ICCacheIRStub*, 8, SystemAllocPolicy> parts;
  if (!parts.appendN(nullptr, region.numICs)) {
    ReportOutOfMemory(cx);
    return false;
  }
  if (failed) {
    std::copy_n(GetSuperStubTrailer(failed)->parts(), failedIC,
                parts.begin());
  }

  ICScript* icScript = frame->icScript();
  BytecodeLocation loc(script, script->offsetToPC(region.startOffset));
  BytecodeLocation last(script, script->offsetToPC(region.lastOffset));
  uint32_t depth = region.entryDepth;
  uint32_t ic = 0;
  bool exited = false;
  uint32_t reachedIC = region.numICs;
  for (;; loc = loc.next()) {
    jsbytecode* pc = loc.toRawBytecode();
    SuperStubForm form = GetSuperStubForm(script, pc);
    bool hasIC = IsICForm(form);
    bool ran = failedIC > 0 && (hasIC ? ic < failedIC : ic <= failedIC);
    if (exited) {
      // The ICs past a side exit taken didn't run, so any part they have
      // will do: if the exit isn't taken, the SuperStub fails where it
      // guessed wrong.
      if (hasIC) {
        parts[ic] = FirstTakeableStub(icScript, script, pc, form);
      }
    } else if (ran) {
      // The SuperStub ran the op.
      depth = depth - StackUses(loc.getOp(), pc) + StackDefs(loc.getOp());
    } else {
      ICFallbackStub* opStub = nullptr;
      if (hasIC) {
        opStub = icScript->fallbackStubForICEntry(
            &EntryForOp(icScript, script, pc));
      }
      ICCacheIRStub* part = nullptr;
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
    if (loc == last) {
      break;
    }
  }
  MOZ_ASSERT(ic == region.numICs);

  if (SuperStubObserving()) {
    ObserveTuple(script, region, mozilla::Span(parts.begin(), parts.length()));
    return true;
  }
  if (stub->state().mode() == ICState::Mode::Generic) {
    return true;
  }
  if (!AttachSuperStubOrTail(cx, frame, stub, region,
                             mozilla::Span(parts.begin(), parts.length()),
                             failed, failedIC, reachedIC) &&
      stub->state().mode() != ICState::Mode::Generic) {
    // Like that of any IC, a fallback that keeps running without attaching
    // gives up, as running the region in the VM costs more than Baseline
    // code without the region.
    stub->trackNotAttached();
    if (stub->state().hasMaxFailures()) {
      MakeSuperStubRegionGeneric(cx, frame, stub, region, 3);
    }
  }
  return true;
}

bool jit::SuperStubRegionIsGeneric(ICFallbackStub* stub) {
  AutoUnsafeCallWithABI unsafe;
  return stub->state().mode() == ICState::Mode::Generic;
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

void JitRuntime::generateSuperStubFailureStub(MacroAssembler& masm) {
  AutoCreatedBy acb(masm, "JitRuntime::generateSuperStubFailureStub");
  superStubFailureOffset_ = startTrampolineCode(masm);

#ifdef JS_CODEGEN_X64
  // The registers, indexed by code, then the return address of the call,
  // which the state of the failure follows.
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
  using Fn = void (*)(BaselineFrame*, uintptr_t*);
  masm.setupUnalignedABICall(temp);
  masm.passABIArg(frame);
  masm.passABIArg(regsPtr);
  masm.callWithABI<Fn, SuperStubFailure>();

  // Enter the fallback as the SuperStub's call did.
  masm.loadPtr(Address(StackPointer, ICStubReg.code() * sizeof(uintptr_t)),
               ICStubReg);
  masm.loadStackPtr(
      Address(StackPointer, StackPointer.code() * sizeof(uintptr_t)));
  masm.jump(Address(ICStubReg, ICStub::offsetOfStubCode()));
#else
  masm.assumeUnreachable("SuperStubs are x64 only");
#endif
}
