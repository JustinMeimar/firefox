/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/BaselineFrameInfo.h"

#include <algorithm>

#include "jit/BaselineIC.h"
#ifdef DEBUG
#  include "jit/BytecodeAnalysis.h"
#endif

#include "jit/JitFrames.h"
#include "jit/MonoBaseline.h"

#include "jit/BaselineFrameInfo-inl.h"
#include "jit/MacroAssembler-inl.h"

using namespace js;
using namespace js::jit;

bool CompilerFrameInfo::init(TempAllocator& alloc) {
  // An extra slot is needed for global scopes because INITGLEXICAL (stack
  // depth 1) is compiled as a SETPROP (stack depth 2) on the global lexical
  // scope.
  size_t extra = script->isGlobalCode() ? 1 : 0;
  size_t nstack =
      std::max(script->nslots() - script->nfixed(), size_t(MinJITStackSize)) +
      extra;
  if (!stack.init(alloc, nstack)) {
    return false;
  }

  return true;
}

bool CompilerFrameInfo::initSlotTypes(TempAllocator& alloc) {
  size_t nargs = script->isFunction() ? this->nargs() : 0;
  if (!slotTypes_.init(alloc, nlocals() + nargs + 1)) {
    return false;
  }
  alloc_ = &alloc;
  forgetSlotTypes();
  return true;
}

void CompilerFrameInfo::forgetSlotTypes() {
  for (size_t i = 0; i < slotTypes_.length(); i++) {
    slotTypes_[i] = JSVAL_TYPE_UNKNOWN;
  }
}

bool CompilerFrameInfo::mergeSlotTypes(uint32_t targetOffset) {
  if (!tracksSlotTypes()) {
    return true;
  }
  MergeStateMap::AddPtr p = mergeStates_.lookupForAdd(targetOffset);
  if (p) {
    JSValueType* state = p->value();
    for (size_t i = 0; i < slotTypes_.length(); i++) {
      if (state[i] != slotTypes_[i]) {
        state[i] = JSVAL_TYPE_UNKNOWN;
      }
    }
    return true;
  }
  JSValueType* state = alloc_->allocateArray<JSValueType>(slotTypes_.length());
  if (!state) {
    return false;
  }
  std::copy(slotTypes_.begin(), slotTypes_.end(), state);
  return mergeStates_.add(p, targetOffset, state);
}

void CompilerFrameInfo::enterJumpTarget(uint32_t offset, bool allEdgesMerged) {
  for (size_t i = 0; i < stackDepth(); i++) {
    if (stack[i].kind() == StackValue::Stack) {
      stack[i].setStack();
    }
  }
  if (!tracksSlotTypes()) {
    return;
  }
  MergeStateMap::Ptr p = mergeStates_.lookup(offset);
  if (p && allEdgesMerged) {
    std::copy(p->value(), p->value() + slotTypes_.length(), slotTypes_.begin());
  } else {
    forgetSlotTypes();
  }
  if (p) {
    mergeStates_.remove(p);
  }
}

void CompilerFrameInfo::moveSyncedValue(int32_t from, int32_t to) {
  StackValue* source = peek(from);
  StackValue* dest = peek(to);
  MOZ_ASSERT(source->kind() == StackValue::Stack);
  MOZ_ASSERT(dest->kind() == StackValue::Stack);
  if (source < dest) {
    std::rotate(source, source + 1, dest + 1);
  } else {
    std::rotate(dest, source, source + 1);
  }
}

void CompilerFrameInfo::storeLocalType(uint32_t local) {
  if (tracksSlotTypes()) {
    const StackValue* val = peek(-1);
    localType(local) =
        val->hasKnownType() ? val->knownType() : JSVAL_TYPE_UNKNOWN;
  }
}

void CompilerFrameInfo::storeArgType(uint32_t arg) {
  if (tracksSlotTypes()) {
    const StackValue* val = peek(-1);
    argType(arg) = val->hasKnownType() ? val->knownType() : JSVAL_TYPE_UNKNOWN;
  }
}

void CompilerFrameInfo::setSlotType(const StackValue& val, JSValueType type) {
  if (!tracksSlotTypes()) {
    return;
  }
  switch (val.kind()) {
    case StackValue::LocalSlot:
      localType(val.localSlot()) = type;
      break;
    case StackValue::ArgSlot:
      argType(val.argSlot()) = type;
      break;
    case StackValue::ThisSlot:
      thisType() = type;
      break;
    default:
      break;
  }
}

void CompilerFrameInfo::pushValue(const StackValue& val) {
  switch (val.kind()) {
    case StackValue::Stack:
      break;
    case StackValue::LocalSlot:
      masm.pushValue(addressOfLocal(val.localSlot()));
      break;
    case StackValue::ArgSlot:
      masm.pushValue(addressOfArg(val.argSlot()));
      break;
    case StackValue::ThisSlot:
      masm.pushValue(addressOfThis());
      break;
    case StackValue::Register:
      masm.pushValue(val.reg());
      break;
    case StackValue::Constant:
      masm.pushValue(val.constant());
      break;
    default:
      MOZ_CRASH("Invalid kind");
  }
}

void CompilerFrameInfo::sync(StackValue* val) {
  pushValue(*val);
  val->setStack(val->hasKnownType() ? val->knownType() : JSVAL_TYPE_UNKNOWN);
}

void CompilerFrameInfo::syncStack(uint32_t uses) {
  MOZ_ASSERT(uses <= stackDepth());

  uint32_t depth = stackDepth() - uses;
  if (deferSync_) {
    while (depth > 0 && stack[depth - 1].kind() != StackValue::Register) {
      depth--;
    }
  }

  for (uint32_t i = 0; i < depth; i++) {
    StackValue* current = &stack[i];
    sync(current);
  }
}

uint32_t CompilerFrameInfo::numUnsyncedSlots() {
  // Start at the bottom, find the first value that's not synced.
  uint32_t i = 0;
  for (; i < stackDepth(); i++) {
    if (peek(-int32_t(i + 1))->kind() == StackValue::Stack) {
      break;
    }
  }
  return i;
}

void CompilerFrameInfo::loadValue(const StackValue& val, ValueOperand dest) {
  switch (val.kind()) {
    case StackValue::Constant:
      masm.moveValue(val.constant(), dest);
      break;
    case StackValue::LocalSlot:
      masm.loadValue(addressOfLocal(val.localSlot()), dest);
      break;
    case StackValue::ArgSlot:
      masm.loadValue(addressOfArg(val.argSlot()), dest);
      break;
    case StackValue::ThisSlot:
      masm.loadValue(addressOfThis(), dest);
      break;
    case StackValue::Stack:
      masm.popValue(dest);
      break;
    case StackValue::Register:
      masm.moveValue(val.reg(), dest);
      break;
    default:
      MOZ_CRASH("Invalid kind");
  }
}

void CompilerFrameInfo::popValue(ValueOperand dest) {
  loadValue(*peek(-1), dest);

  // masm.popValue already adjusted the stack pointer, don't do it twice.
  pop(DontAdjustStack);
}

void CompilerFrameInfo::forgetUnboxedSlots() {
  for (UnboxedSlot& slot : unboxedSlots_) {
    slot.kind = StackValue::Stack;
  }
}

void CompilerFrameInfo::forgetUnboxedSlot(StackValue::Kind kind,
                                          uint32_t slot) {
  for (UnboxedSlot& unboxed : unboxedSlots_) {
    if (unboxed.kind == kind && unboxed.slot == slot) {
      unboxed.kind = StackValue::Stack;
    }
  }
}

void CompilerFrameInfo::loadUnboxed(const StackValue& val, Register dest,
                                    JSValueType type) {
  switch (val.kind()) {
    case StackValue::Constant: {
      Value v = val.constant();
      if (v.isGCThing()) {
        masm.movePtr(ImmGCPtr(v.toGCThing()), dest);
      } else {
        masm.move32(Imm32(type == JSVAL_TYPE_BOOLEAN ? v.toBoolean()
                                                     : v.toInt32()),
                    dest);
      }
      return;
    }
    case StackValue::Register:
      masm.unboxNonDouble(val.reg(), dest, type);
      return;
    case StackValue::LocalSlot:
    case StackValue::ArgSlot:
    case StackValue::ThisSlot:
      break;
    default:
      MOZ_CRASH("Invalid kind");
  }

  uint32_t slot = 0;
  Address addr = addressOfThis();
  if (val.kind() == StackValue::LocalSlot) {
    slot = val.localSlot();
    addr = addressOfLocal(slot);
  } else if (val.kind() == StackValue::ArgSlot) {
    slot = val.argSlot();
    addr = addressOfArg(slot);
  }

  mozilla::Span<const Register> regs = MonoSlotRegs();
  MOZ_ASSERT(regs.size() <= MaxUnboxedSlots);
  if (regs.empty()) {
    masm.unboxNonDouble(addr, dest, type);
    return;
  }

  // A stub that always fails can give the slot another type, after which the
  // register is loaded again.
  size_t i = 0;
  for (; i < regs.size(); i++) {
    const UnboxedSlot& unboxed = unboxedSlots_[i];
    if (unboxed.kind == val.kind() && unboxed.slot == slot) {
      if (unboxed.type == type) {
        masm.movePtr(regs[i], dest);
        return;
      }
      break;
    }
  }
  if (i == regs.size()) {
    i = nextUnboxedSlot_;
    nextUnboxedSlot_ = (nextUnboxedSlot_ + 1) % regs.size();
  }
  unboxedSlots_[i] = UnboxedSlot{val.kind(), slot, type};
  masm.unboxNonDouble(addr, regs[i], type);
  masm.movePtr(regs[i], dest);
}

void CompilerFrameInfo::popUnboxedInputs(uint32_t uses) {
  // The inputs are the top values, from the deepest.
  bool unboxed[2] = {false, false};
  JSValueType types[2] = {JSVAL_TYPE_UNKNOWN, JSVAL_TYPE_UNKNOWN};
  for (uint32_t i = 0; i < uses; i++) {
    const StackValue* val = peek(int32_t(i) - int32_t(uses));
    if (val->hasKnownType() && MonoInputUnboxed(i, val->knownType())) {
      unboxed[i] = true;
      types[i] = val->knownType();
    }
    unboxedInputs_[i] = types[i];
  }

  // The registers inputs are unboxed into hold no stack values, so those not
  // on the native stack are unboxed first.
  for (int32_t i = int32_t(uses) - 1; i >= 0; i--) {
    const StackValue* val = peek(i - int32_t(uses));
    if (unboxed[i] && val->kind() != StackValue::Stack) {
      loadUnboxed(*val, MonoUnboxedInputReg(i), types[i]);
    }
  }

  // If the first input is to be in R0 and is in R1, move it to R2 so that
  // it's not clobbered by the second.
  if (uses == 2 && !unboxed[0] && !unboxed[1]) {
    StackValue* val = peek(-2);
    if (val->kind() == StackValue::Register && val->reg() == R1) {
      masm.moveValue(R1, ValueOperand(R2));
      val->setRegister(
          R2, val->hasKnownType() ? val->knownType() : JSVAL_TYPE_UNKNOWN);
    }
  }

  for (int32_t i = int32_t(uses) - 1; i >= 0; i--) {
    const StackValue* val = peek(-1);
    if (!unboxed[i]) {
      loadValue(*val, i == 0 ? R0 : R1);
    } else if (val->kind() == StackValue::Stack) {
      Register reg = MonoUnboxedInputReg(i);
      masm.popValue(ValueOperand(reg));
      masm.unboxNonDouble(ValueOperand(reg), reg, types[i]);
    }
    pop(DontAdjustStack);
  }
}

void CompilerFrameInfo::popRegsAndSync(uint32_t uses) {
  // x86 has only 3 Value registers. Only support 2 regs here for now,
  // so that there's always a scratch Value register for reg -> reg
  // moves.
  MOZ_ASSERT(uses > 0);
  MOZ_ASSERT(uses <= 2);
  MOZ_ASSERT(uses <= stackDepth());

  syncStack(uses);

  if (unboxInputs_) {
    popUnboxedInputs(uses);
    return;
  }

  switch (uses) {
    case 1:
      popValue(R0);
      break;
    case 2: {
      // If the second value is in R1, move it to R2 so that it's not
      // clobbered by the first popValue.
      StackValue* val = peek(-2);
      if (val->kind() == StackValue::Register && val->reg() == R1) {
        masm.moveValue(R1, ValueOperand(R2));
        val->setRegister(
            R2, val->hasKnownType() ? val->knownType() : JSVAL_TYPE_UNKNOWN);
      }
      popValue(R1);
      popValue(R0);
      break;
    }
    default:
      MOZ_CRASH("Invalid uses");
  }
  // On arm64, SP may be < PSP now (that's OK).
  // eg testcase: tests/bug1580246.js
}

void InterpreterFrameInfo::popRegsAndSync(uint32_t uses) {
  switch (uses) {
    case 1:
      popValue(R0);
      break;
    case 2: {
      popValue(R1);
      popValue(R0);
      break;
    }
    default:
      MOZ_CRASH("Invalid uses");
  }
  // On arm64, SP may be < PSP now (that's OK).
  // eg testcase: tests/backup-point-bug1315634.js
}

void InterpreterFrameInfo::bumpInterpreterICEntry() {
  masm.addPtr(Imm32(sizeof(ICEntry)), addressOfInterpreterICEntry());
}

void CompilerFrameInfo::storeStackValue(int32_t depth, const Address& dest,
                                        const ValueOperand& scratch) {
  const StackValue* source = peek(depth);
  switch (source->kind()) {
    case StackValue::Constant:
      masm.storeValue(source->constant(), dest);
      break;
    case StackValue::Register:
      masm.storeValue(source->reg(), dest);
      break;
    case StackValue::LocalSlot:
      masm.loadValue(addressOfLocal(source->localSlot()), scratch);
      masm.storeValue(scratch, dest);
      break;
    case StackValue::ArgSlot:
      masm.loadValue(addressOfArg(source->argSlot()), scratch);
      masm.storeValue(scratch, dest);
      break;
    case StackValue::ThisSlot:
      masm.loadValue(addressOfThis(), scratch);
      masm.storeValue(scratch, dest);
      break;
    case StackValue::Stack:
      masm.loadValue(addressOfStackValue(depth), scratch);
      masm.storeValue(scratch, dest);
      break;
    default:
      MOZ_CRASH("Invalid kind");
  }
}

#ifdef DEBUG
void CompilerFrameInfo::assertValidState(const BytecodeInfo& info) {
  // Check stack depth.
  MOZ_ASSERT(stackDepth() == info.stackDepth);

  // Start at the bottom, find the first value that's not synced.
  uint32_t i = 0;
  for (; i < stackDepth(); i++) {
    if (stack[i].kind() != StackValue::Stack) {
      break;
    }
  }

  // Assert all values on top of it are also not synced.
  for (; i < stackDepth(); i++) {
    MOZ_ASSERT(stack[i].kind() != StackValue::Stack);
  }

  // Assert every Value register is used by at most one StackValue.
  // R2 is used as scratch register by the compiler and FrameInfo,
  // so it shouldn't be used for StackValues.
  bool usedR0 = false, usedR1 = false;

  for (i = 0; i < stackDepth(); i++) {
    if (stack[i].kind() == StackValue::Register) {
      ValueOperand reg = stack[i].reg();
      if (reg == R0) {
        MOZ_ASSERT(!usedR0);
        usedR0 = true;
      } else if (reg == R1) {
        MOZ_ASSERT(!usedR1);
        usedR1 = true;
      } else {
        MOZ_CRASH("Invalid register");
      }
    }
  }
}
#endif
