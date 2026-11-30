/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/AOT.h"

#include "mozilla/Assertions.h"
#include "mozilla/Maybe.h"

#include "builtin/Array.h"
#include "builtin/AtomicsObject.h"
#include "builtin/DataViewObject.h"
#include "builtin/MapObject.h"
#include "builtin/Math.h"
#include "builtin/WeakMapObject.h"
#include "builtin/WeakSetObject.h"
#include "jit/AOTPolicy.h"
#include "jit/JitRuntime.h"
#include "jit/Linker.h"
#include "js/Wrapper.h"
#include "proxy/DeadObjectProxy.h"
#include "proxy/DOMProxy.h"
#include "util/Text.h"
#include "vm/ArgumentsObject.h"
#include "vm/ArrayBufferObject.h"
#include "vm/ArrayObject.h"
#include "vm/BoundFunctionObject.h"
#include "vm/DateObject.h"
#include "vm/DateTime.h"
#include "vm/EnvironmentObject.h"
#include "vm/GeneratorObject.h"
#include "vm/Iteration.h"
#include "vm/JSContext.h"
#include "vm/JSFunction.h"
#include "vm/NativeObject.h"
#include "vm/PlainObject.h"
#include "vm/SharedArrayObject.h"
#include "vm/TypedArrayObject.h"

#include "jit/ABIFunctionList-inl.h"
#include "jit/MacroAssembler-inl.h"

namespace js::jit {

bool AOTPolicy::init(JSContext* cx, const DefaultJitOptions& options) {
  bool stayInTier = options.aotMissBehavior == AOTMissBehavior::StayInTier;
  if (stayInTier &&
      (options.dumpAOTBaseline || !options.aotRecordDir.empty())) {
    JS_ReportErrorASCII(cx,
                        "aot-only cannot be combined with AOT code capture");
    return false;
  }
  bool defaultComponents = options.useAOTImage ||
      (stayInTier && !options.useAOTIC && !options.useAOTBaseline);
  if (options.useAOTIC.valueOr(defaultComponents)) {
    load_ += AOTBaselineArtifactKind::InlineCacheStub;
  }
  if (options.useAOTBaseline.valueOr(defaultComponents)) {
    load_ += AOTBaselineArtifactKind::Function;
  }
  if (options.useAOTImage || stayInTier || !load_.isEmpty()) {
    load_ += AOTBaselineArtifactKind::Interpreter;
  }
  missBehavior_ = options.aotMissBehavior;
  if (options.dumpAOTBlinterp || !options.aotRecordDir.empty()) {
    capture_ += AOTBaselineArtifactKind::Interpreter;
  }
  if (options.dumpAOTBaseline || !options.aotRecordDir.empty()) {
    capture_ += AOTBaselineArtifactKind::Function;
    capture_ += AOTBaselineArtifactKind::InlineCacheStub;
  }
  if (!options.aotRecordDir.empty()) {
    recordDirectory_ = DuplicateString(cx, options.aotRecordDir.c_str());
    if (!recordDirectory_) {
      return false;
    }
  }
  return true;
}

mozilla::Maybe<RITSlot> RuntimeIndirectionTable::findSlot(
    uintptr_t value) const {
  if (value == 0) {
    return mozilla::Nothing();
  }
  for (uint32_t i = 0; i < uint32_t(RITSlot::Count); i++) {
    if (slots_[i] == value) {
      return mozilla::Some(RITSlot(i));
    }
  }
  return mozilla::Nothing();
}

bool JitRuntime::initializeAOT(JSContext* cx) {
  if (!aotPolicy_.enabled() || !IsBaselineInterpreterEnabled()) {
    return true;
  }
  if (const char* dir = aotPolicy_.recordDirectory()) {
    aotRecorder_ = cx->make_unique<AOTBaselineArtifactRecorder>();
    if (!aotRecorder_ || !aotRecorder_->init(cx, dir)) {
      return false;
    }
  }
  return populateRuntimeIndirectionTable(cx) &&
         CaptureAOTBaselineInterpreter(cx);
}

bool JitRuntime::populateRuntimeIndirectionTable(JSContext* cx) {
  if (!ensureDebugTrapHandler(cx, DebugTrapHandlerKind::Interpreter) ||
      !ensureDebugTrapHandler(cx, DebugTrapHandlerKind::Compiler)) {
    return false;
  }

  JSRuntime* rt = cx->runtime();

  auto setABI = [&](auto fp) {
    runtimeIndirectionTable_.append(uintptr_t(JS_FUNC_TO_DATA_PTR(void*, fp)));
  };

#define SET_ABI(fp) setABI(fp);
#define SET_TYPED_ABI(fp, type) setABI(static_cast<type>(fp));
  ABIFUNCTION_LIST(SET_ABI)
  ABIFUNCTION_AND_TYPE_LIST(SET_TYPED_ABI)
#undef SET_TYPED_ABI
#undef SET_ABI

  // Targets that code generation computes rather than names.
  for (uint8_t fun = 0; fun <= uint8_t(UnaryMathFunction::Round); fun++) {
    setABI(GetUnaryMathFunctionPtr(UnaryMathFunction(fun)));
  }
  for (Scalar::Type type : {Scalar::Int8, Scalar::Uint8, Scalar::Int16,
                            Scalar::Uint16, Scalar::Int32, Scalar::Uint32}) {
    setABI(AtomicsCompareExchange(type));
    setABI(AtomicsExchange(type));
    setABI(AtomicsAdd(type));
    setABI(AtomicsSub(type));
    setABI(AtomicsAnd(type));
    setABI(AtomicsOr(type));
    setABI(AtomicsXor(type));
  }
#define SET_TYPED_ARRAY_CONSTRUCTOR(_, T, N) \
    setABI(TypedArrayConstructorNative(Scalar::N));
  JS_FOR_EACH_TYPED_ARRAY(SET_TYPED_ARRAY_CONSTRUCTOR)
#undef SET_TYPED_ARRAY_CONSTRUCTOR
  setABI(ArrayConstructor);
  using BigIntCompareFn = bool (*)(BigInt*, BigInt*);
  setABI(BigIntCompareFn(BigIntEqual<EqualityKind::Equal>));
  setABI(BigIntCompareFn(BigIntEqual<EqualityKind::NotEqual>));
  setABI(BigIntCompareFn(BigIntCompare<ComparisonKind::LessThan>));
  setABI(BigIntCompareFn(BigIntCompare<ComparisonKind::GreaterThanOrEqual>));

#define RIT_SLOT(name, expr) \
  runtimeIndirectionTable_.setPointer(RITSlot::name, expr);
#include "jit/RITSlots.tbl"
#undef RIT_SLOT

  for (uint32_t offset : functionWrapperOffsets_) {
    runtimeIndirectionTable_.append(uintptr_t(trampolineCode(offset).value));
  }
  RuntimeFuses& fuses = rt->runtimeFuses.ref();
  for (size_t i = 0; i < size_t(RuntimeFuses::FuseIndex::LastFuseIndex); i++) {
    GuardFuse* fuse = fuses.getFuseByIndex(RuntimeFuses::FuseIndex(i));
    runtimeIndirectionTable_.append(uintptr_t(fuse->fuseRef()));
  }

  return true;
}

JitCode* JitRuntime::generateAOTPreamble(JSContext* cx, JitCode* target,
                                         Register passReg) {
  mozilla::Maybe<JitContext> jctx;
  if (!MaybeGetJitContext()) {
    jctx.emplace(cx);
  }
  TempAllocator temp(&cx->tempLifoAlloc());
  StackMacroAssembler masm(cx, temp);
  AutoCreatedBy acb(masm, "JitRuntime::generateAOTPreamble");

  masm.movePtr(ImmPtr(runtimeIndirectionTable_.baseAddress()), passReg);
#ifdef JS_CODEGEN_ARM64
  // The image can lie beyond the reach of a direct branch from executable
  // memory, and patching such a branch was seen to truncate its offset.
  ScratchRegisterScope scratch(masm);
  MOZ_ASSERT(scratch != passReg);
  masm.movePtr(ImmPtr(target->raw()), scratch);
  masm.jump(scratch);
#else
  masm.jump(ImmPtr(target->raw()));
#endif

  Linker linker(masm);
  return linker.newCode(cx, CodeKind::Other);
}

}  // namespace js::jit
