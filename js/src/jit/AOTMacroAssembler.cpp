/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/BaselineFrame.h"
#include "jit/JitFrames.h"
#include "jit/JitRuntime.h"
#include "vm/JSContext.h"

#include "jit/MacroAssembler-inl.h"

using namespace js;
using namespace js::jit;

void MacroAssembler::emitLoadRITBase(Register dest) {
  MOZ_RELEASE_ASSERT(ritAddress_);
  MacroAssemblerSpecific::loadPtr(ritAddress_->slot, dest);
  if (ritAddress_->inCallerFrame) {
    MacroAssemblerSpecific::loadPtr(
        Address(dest, BaselineFrame::reverseOffsetOfRITBase()), dest);
  }
}

void MacroAssembler::emitLoadRITSlot(RITSlot slot, Register dest) {
  emitLoadRITBase(dest);
  int32_t slotOff = int32_t(RuntimeIndirectionTable::offsetOfSlot(slot));
  MacroAssemblerSpecific::loadPtr(Address(dest, slotOff), dest);
}

void MacroAssembler::emitCallRITSlot(RITSlot slot, Register scratch) {
#if defined(JS_CODEGEN_X64) || defined(JS_CODEGEN_X86)
  emitLoadRITBase(scratch);
  call(Address(scratch, int32_t(RuntimeIndirectionTable::offsetOfSlot(slot))));
#else
  emitLoadRITSlot(slot, scratch);
  call(scratch);
#endif
}

void MacroAssembler::emitJumpRITSlot(RITSlot slot, Register scratch) {
#if defined(JS_CODEGEN_X64) || defined(JS_CODEGEN_X86)
  emitLoadRITBase(scratch);
  MacroAssemblerSpecific::jump(
      Address(scratch, int32_t(RuntimeIndirectionTable::offsetOfSlot(slot))));
#else
  emitLoadRITSlot(slot, scratch);
  MacroAssemblerSpecific::jump(scratch);
#endif
}

void MacroAssembler::emitStoreFrameRITBase(Register passReg, Register scratch,
                                           const Address& dst) {
  if (isAOT()) {
    // The entry preamble places the RIT address in the register used to
    // initialize this frame.
    storePtr(passReg, dst);
    setRITAddress(mozilla::Some(dst));
    return;
  }
  // All baseline frames store the RIT address so image inline cache stubs
  // can access it.
  movePtr(
      ImmPtr(runtime()->jitRuntime()->runtimeIndirectionTable().baseAddress()),
      scratch);
  storePtr(scratch, dst);
}

void MacroAssembler::emitCopyFrameRITBaseFromCaller(Register scratch) {
  Address ritAddress(FramePointer, BaselineFrame::reverseOffsetOfRITBase());
  setRITAddress(mozilla::Some(ritAddress));
  // When resuming a generator, copy the RIT address from the caller's saved
  // baseline frame into the reconstructed frame.
  loadPtr(Address(FramePointer, 0), scratch);
  loadPtr(Address(scratch, BaselineFrame::reverseOffsetOfRITBase()), scratch);
  storePtr(scratch, ritAddress);
}
