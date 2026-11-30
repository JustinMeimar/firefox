/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_AOTMacroAssembler_inl_h
#define jit_AOTMacroAssembler_inl_h

#include "jit/CompileWrappers.h"
#include "jit/MacroAssembler.h"

namespace js::jit {

// Values below this threshold represent sentinels rather than runtime
// addresses, so encode them directly.
static constexpr uintptr_t kAOTBakeableSentinelLimit = 16;

static inline void AssertAOTPointerIsBakeable(uintptr_t value,
                                              const char* operation) {
  if (value >= kAOTBakeableSentinelLimit) {
    MOZ_CRASH_UNSAFE_PRINTF(
        "AOT: no RIT slot for %s %p, add one to RITSlots.tbl.", operation,
        reinterpret_cast<void*>(value));
  }
}

inline void MacroAssembler::movePtr(TrampolinePtr ptr, Register dest) {
  movePtr(ImmPtr(ptr.value), dest);
}

inline void MacroAssembler::movePtr(ImmPtr imm, Register dest) {
  if (MOZ_UNLIKELY(isAOT())) {
    uintptr_t val = uintptr_t(imm.value);
    if (auto slot = rit().findSlot(val)) {
      emitLoadRITSlot(*slot, dest);
      return;
    }
    AssertAOTPointerIsBakeable(val, "movePtr(ImmPtr)");
  }
  MacroAssemblerSpecific::movePtr(imm, dest);
}

inline void MacroAssembler::movePtr(ImmGCPtr imm, Register dest) {
  if (MOZ_UNLIKELY(isAOT())) {
    if (auto slot = rit().findSlot(uintptr_t(imm.value))) {
      emitLoadRITSlot(*slot, dest);
      return;
    }
    MOZ_RELEASE_ASSERT(!imm.value, "AOT GC operands require a runtime binding");
    MacroAssemblerSpecific::movePtr(ImmWord(0), dest);
    return;
  }
  MacroAssemblerSpecific::movePtr(imm, dest);
}

inline void MacroAssembler::loadPtr(AbsoluteAddress addr, Register dest) {
  if (MOZ_UNLIKELY(isAOT())) {
    uintptr_t val = uintptr_t(addr.addr);
    if (auto slot = rit().findSlot(val)) {
      emitLoadRITSlot(*slot, dest);
      MacroAssemblerSpecific::loadPtr(Address(dest, 0), dest);
      return;
    }
    AssertAOTPointerIsBakeable(val, "loadPtr(AbsoluteAddress)");
  }
  MacroAssemblerSpecific::loadPtr(addr, dest);
}

inline void MacroAssembler::load32(AbsoluteAddress addr, Register dest) {
  if (MOZ_UNLIKELY(isAOT())) {
    uintptr_t val = uintptr_t(addr.addr);
    if (auto slot = rit().findSlot(val)) {
      emitLoadRITSlot(*slot, dest);
      MacroAssemblerSpecific::load32(Address(dest, 0), dest);
      return;
    }
    AssertAOTPointerIsBakeable(val, "load32(AbsoluteAddress)");
  }
  MacroAssemblerSpecific::load32(addr, dest);
}

inline void MacroAssembler::store32(Register src, AbsoluteAddress address) {
  if (MOZ_UNLIKELY(isAOT())) {
    uintptr_t val = uintptr_t(address.addr);
    if (auto slot = rit().findSlot(val)) {
      ScratchRegisterScope scratch(*this);
      emitLoadRITSlot(*slot, scratch);
      MacroAssemblerSpecific::store32(src, Address(scratch, 0));
      return;
    }
    AssertAOTPointerIsBakeable(val, "store32(Register, AbsoluteAddress)");
  }
  MacroAssemblerSpecific::store32(src, address);
}

inline void MacroAssembler::storePtr(ImmPtr imm, const Address& address) {
  if (MOZ_UNLIKELY(isAOT())) {
    uintptr_t val = uintptr_t(imm.value);
    if (auto slot = rit().findSlot(val)) {
      ScratchRegisterScope scratch(*this);
      emitLoadRITSlot(*slot, scratch);
      MacroAssemblerSpecific::storePtr(scratch, address);
      return;
    }
    AssertAOTPointerIsBakeable(val, "storePtr(ImmPtr, Address)");
  }
  MacroAssemblerSpecific::storePtr(imm, address);
}

inline void MacroAssembler::storePtr(Register src, AbsoluteAddress address) {
  if (MOZ_UNLIKELY(isAOT())) {
    uintptr_t val = uintptr_t(address.addr);
    if (auto slot = rit().findSlot(val)) {
      ScratchRegisterScope scratch(*this);
      emitLoadRITSlot(*slot, scratch);
      MacroAssemblerSpecific::storePtr(src, Address(scratch, 0));
      return;
    }
    AssertAOTPointerIsBakeable(val, "storePtr(Register, AbsoluteAddress)");
  }
  MacroAssemblerSpecific::storePtr(src, address);
}

inline void MacroAssembler::jump(TrampolinePtr code) {
  if (MOZ_UNLIKELY(isAOT())) {
    uintptr_t val = uintptr_t(code.value);
    if (auto slot = rit().findSlot(val)) {
      ScratchRegisterScope scratch(*this);
      emitJumpRITSlot(*slot, scratch);
      return;
    }
    AssertAOTPointerIsBakeable(val, "jump(TrampolinePtr)");
  }
  MacroAssemblerSpecific::jump(code);
}

inline void MacroAssembler::jump(JitCode* code) {
  if (isAOT()) {
    jump(TrampolinePtr(code->raw()));
    return;
  }
  MacroAssemblerSpecific::jump(code);
}

}  // namespace js::jit

#endif  // jit_AOTMacroAssembler_inl_h
