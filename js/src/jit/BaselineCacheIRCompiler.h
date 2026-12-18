/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_BaselineCacheIRCompiler_h
#define jit_BaselineCacheIRCompiler_h

#include "mozilla/Attributes.h"
#include "mozilla/Maybe.h"

#include <stdint.h>

#include "jstypes.h"

#include "jit/CacheIR.h"
#include "jit/CacheIRCompiler.h"
#include "jit/CacheIROpsGenerated.h"
#include "jit/CacheIRReader.h"

struct JS_PUBLIC_API JSContext;

class JSScript;

namespace js {

namespace gc {
class AutoMarkingLock;
}  // namespace gc

namespace jit {

class CacheIRWriter;
class ICCacheIRStub;
class ICFallbackStub;
class ICScript;
class JitCode;
class Label;
class MacroAssembler;

struct Address;
struct Register;

using MaybeMarkingLock = mozilla::Maybe<gc::AutoMarkingLock>;

enum class ICAttachResult { Attached, DuplicateStub, TooLarge, OOM };

enum class DiscardExistingStubs { Yes, No };

ICAttachResult AttachBaselineCacheIRStub(JSContext* cx,
                                         const CacheIRWriter& writer,
                                         CacheKind kind, JSScript* outerScript,
                                         ICScript* icScript,
                                         ICFallbackStub* stub,
                                         const char* name);
ICAttachResult AttachBaselineCacheIRStubLocked(
    JSContext* cx, const CacheIRWriter& writer, CacheKind kind,
    JSScript* outerScript, ICScript* icScript, ICFallbackStub* stub,
    DiscardExistingStubs discardFallbackStubs, const char* name,
    MaybeMarkingLock& lock);

// Finds the zone's code for the CacheIR of a SuperStub, compiling it if the
// zone has none.
ICAttachResult CompileSuperStub(JSContext* cx, const CacheIRWriter& writer,
                                CacheIRStubInfo** stubInfo, JitCode** code);

// Attaches a SuperStub of the code and fields to the chain of the fallback,
// where an identical one moves to the front instead and is reported as a
// duplicate.
ICAttachResult AttachSuperStub(JSContext* cx, CacheIRStubInfo* stubInfo,
                               JitCode* code,
                               mozilla::Span<const StubField> fields,
                               ICScript* icScript, ICFallbackStub* stub);

// Unlinks the SuperStub of the region's chain that ran the fewest times since
// the last eviction, and clears the entered counts of the chain.
void EvictSuperStub(JSContext* cx, ICScript* icScript, ICFallbackStub* stub);

// Unlinks for good the SuperStubs of the chains of a region's ICs, whose
// entries are those from firstEntry, and makes the first's fallback generic.
void DiscardSuperStubs(JSContext* cx, ICScript* icScript, uint32_t firstEntry,
                       uint32_t numEntries);

// BaselineCacheIRCompiler compiles CacheIR to BaselineIC native code.

class MOZ_RAII BaselineCacheIRCompiler : public CacheIRCompiler {
  struct CreateThisData {
    uint32_t numFixedSlots;
    uint32_t numDynamicSlots;
    gc::AllocKind allocKind;
    uint32_t thisShapeOffset;
    uint32_t allocSiteOffset;
  };

  bool makesGCCalls_;
  uint8_t localTracingSlots_ = 0;
  Register baselineFrameReg_ = FramePointer;

  mozilla::Maybe<CreateThisData> createThisData_;

  // For SuperStubs: the first failure path of each IC, and the depths below
  // the peak of the stack values that failures of each IC hold in operands,
  // with where each IC's start.
  Vector<size_t, 8, SystemAllocPolicy> superStubFailures_;
  Vector<bool, 8, SystemAllocPolicy> superStubFailsToNextStub_;
  Vector<uint32_t, 16, SystemAllocPolicy> superStubValues_;
  Vector<size_t, 8, SystemAllocPolicy> superStubValuesStarts_;
  // The field holding the entry of the SuperStub's first IC.
  mozilla::Maybe<uint32_t> superStubICEntriesOffset_;

  // With promotion, how the code calls the region's ICs, and the entry of the
  // SuperStub, whose return address is that of the out-of-line call of the
  // region's first IC. See SuperStubICCall in CacheIROps.yaml.
  struct SuperStubICCall {
    JSOp op;
    uint32_t base;
    uint32_t callOffset;
    uint32_t returnAddressOffset;
  };
  mozilla::Maybe<SuperStubICCall> superStubEntry_;
  Vector<SuperStubICCall, 8, SystemAllocPolicy> superStubICCalls_;
  // With promotion, an operand that lives past the join of a call out, and
  // where the frame holds its value: the stack value belowPeak below the
  // region's peak, or the local or argument at the offset in the field.
  struct SuperStubJoinValue {
    uint32_t operand;
    mozilla::Maybe<uint32_t> belowPeak;
    uint32_t slotOffsetOffset;
    OperandLocation location;
  };
  using SuperStubJoinValues = Vector<SuperStubJoinValue, 8, SystemAllocPolicy>;
  SuperStubJoinValues superStubJoinValues_;
  // The fields of the offsets of the locals and arguments of the
  // LoadBaselineFrameSlot and StoreBaselineFrameSlot ops, in order.
  Vector<uint32_t, 8, SystemAllocPolicy> frameSlotFields_;
  // With promotion, the field of the offset in an ICScript of the first stub
  // of the IC of the region's first op.
  mozilla::Maybe<uint32_t> superStubRegionICsOffset_;
  // With promotion, the ICs whose failures call their chain: the field of the
  // offset of the chain's first stub in the ICScript, and where the SuperStub
  // continues once the chain returns, with the operands living past it where
  // they are there. Failures of an IC with an operand living past the join
  // whose value the frame doesn't hold leave the SuperStub instead.
  struct SuperStubCallOutPath {
    size_t ic;
    uint32_t entryDelta;
    Label join;
    bool joins = false;
    uint32_t stackPushed = 0;
    SuperStubJoinValues values;
    mozilla::Maybe<ValueType> resultType;
    // The side exit of the comparison's conditional jump.
    mozilla::Maybe<size_t> sideExit;
    bool exitIfTrue = false;
  };
  Vector<SuperStubCallOutPath, 4, SystemAllocPolicy> superStubCallOuts_;
  struct SuperStubTarget {
    uint32_t depth;
    uint32_t targetOffset;
  };
  mozilla::Maybe<SuperStubTarget> nextSideExitTarget_;
  // Whether the SuperStub left the result of its last IC in R0, and whether
  // it stored the return address of an IC making calls as its own.
  bool superStubResultInR0_ = false;
  bool superStubMakesCalls_ = false;

  // The side exits of a SuperStub, which leave the stack as it was entered,
  // or with promotion return to the code at their target.
  struct SideExitPath {
    NonAssertingLabel label;
    uint32_t stackPushed;
    uint32_t exit;
    mozilla::Maybe<SuperStubTarget> target;

    SideExitPath(uint32_t stackPushed, uint32_t exit,
                 const mozilla::Maybe<SuperStubTarget>& target)
        : stackPushed(stackPushed), exit(exit), target(target) {}
  };
  Vector<SideExitPath, 2, SystemAllocPolicy> superStubSideExits_;
  // The label of a new side exit, or nullptr on OOM.
  Label* addSuperStubSideExit(uint32_t exit);

  Address superStubStackValueAddress(uint32_t belowPeak) const;
  BaseIndex aliasedVarAddress(uint32_t hops, bool isFixed,
                              uint32_t offsetOffset, Register env,
                              Register slots, Register offset);
  size_t superStubICOfFailure(size_t index) const;
  size_t superStubFailuresEnd(size_t ic) const;
  [[nodiscard]] bool emitSuperStubFailures(size_t ic);
#ifdef JS_CODEGEN_X64
  Address superStubSlotAddress(uint32_t belowPeak) const;
  uint32_t superStubCallDepth(const SuperStubICCall& call) const;
  void emitSuperStubToCallStack(const SuperStubICCall& call);
  void emitSuperStubLowerStack(uint32_t belowPeak);
  void emitSuperStubContinueAt(uint32_t targetOffset, uint32_t belowPeak);
  void emitSuperStubCallOutPath(SuperStubCallOutPath& path);
  void emitSuperStubReturn();
  void emitSuperStubSideExitReturn(SideExitPath& exit);
  using SuperStubValueSet = Vector<bool, 16, SystemAllocPolicy>;
  void emitSuperStubStackValues(const FailurePath& failure,
                                size_t valuesStart, size_t valuesEnd,
                                const SuperStubValueSet& shared,
                                bool storeShared);
#endif

  // This register points to the baseline frame of the caller. It should only
  // be used before we enter a stub frame. This is normally the frame pointer
  // register, but with --enable-ic-frame-pointers we have to allocate a
  // separate register.
  inline Register baselineFrameReg() {
    MOZ_ASSERT(!enteredStubFrame_);
    return baselineFrameReg_;
  }

  [[nodiscard]] bool emitStoreSlotShared(bool isFixed, ObjOperandId objId,
                                         uint32_t offsetOffset,
                                         ValOperandId rhsId);
  [[nodiscard]] bool emitAddAndStoreSlotShared(
      CacheOp op, ObjOperandId objId, uint32_t offsetOffset, ValOperandId rhsId,
      uint32_t newShapeOffset, mozilla::Maybe<uint32_t> numNewSlotsOffset,
      bool preserveWrapper);

  bool updateArgc(CallFlags flags, Register argcReg, uint32_t argcFixed,
                  Register scratch);
  void loadStackObject(ArgumentKind kind, CallFlags flags, Register argcReg,
                       Register dest, uint32_t extraArgs = 0);
  void pushArguments(Register argcReg, Register calleeReg, Register scratch,
                     Register scratch2, Register scratch3, CallFlags flags,
                     uint32_t argcFixed, bool isJitCall);
  void prepareForArguments(Register argcReg, Register calleeReg,
                           Register scratch, Register scratch2, CallFlags flags,
                           uint32_t argcFixed);
  void pushNewTarget();
  void pushStandardArguments(Register argcReg, Register scratch,
                             Register scratch2, uint32_t argcFixed,
                             bool isJitCall, bool isConstructing);
  void pushArrayArguments(Register argcReg, Register scratch, Register scratch2,
                          bool isJitCall, bool isConstructing);
  void pushFunCallArguments(Register argcReg, Register calleeReg,
                            Register scratch, Register scratch2,
                            uint32_t argcFixed, bool isJitCall);
  void pushFunApplyArgsObj(Register argcReg, Register calleeReg,
                           Register scratch, Register scratch2, bool isJitCall);
  void pushFunApplyNullUndefinedArguments(Register calleeReg, bool isJitCall);
  void pushBoundFunctionArguments(Register argcReg, Register calleeReg,
                                  Register scratch, Register scratch2,
                                  CallFlags flags, uint32_t numBoundArgs,
                                  bool isJitCall);
  void createThis(Register argcReg, Register calleeReg, Register scratch,
                  Register scratch2, Register scratch3, CallFlags flags,
                  mozilla::Maybe<uint32_t> numBoundArgs = mozilla::Nothing());
  void updateReturnValue();

  enum class NativeCallType { Native, ClassHook };
  enum class ClearLocalAllocSite { No, Yes };
  bool emitCallNativeShared(
      NativeCallType callType, ObjOperandId calleeId, Int32OperandId argcId,
      CallFlags flags, uint32_t argcFixed,
      mozilla::Maybe<bool> ignoresReturnValue,
      mozilla::Maybe<uint32_t> targetOffset,
      ClearLocalAllocSite clearLocalAllocSite = ClearLocalAllocSite::No);
  bool emitCallBoundScriptedFunctionShared(
      ObjOperandId calleeId, ObjOperandId targetId, Int32OperandId argcId,
      CallFlags flags, uint32_t numBoundArgs,
      mozilla::Maybe<uint32_t> icScriptOffset);
  void loadAllocSiteIntoContext(uint32_t siteOffset);

  enum class StringCode { CodeUnit, CodePoint };
  bool emitStringFromCodeResult(Int32OperandId codeId, StringCode stringCode);

  enum class StringCharOutOfBounds { Failure, EmptyString, UndefinedValue };
  bool emitLoadStringCharResult(StringOperandId strId, Int32OperandId indexId,
                                StringCharOutOfBounds outOfBounds);

  void emitAtomizeString(Register str, Register temp, Label* failure);

  bool emitCallScriptedGetterShared(ValOperandId receiverId,
                                    ObjOperandId calleeId, bool sameRealm,
                                    uint32_t nargsAndFlagsOffset,
                                    mozilla::Maybe<uint32_t> icScriptOffset);
  bool emitCallScriptedSetterShared(ObjOperandId receiverId,
                                    ObjOperandId calleeId, ValOperandId rhsId,
                                    bool sameRealm,
                                    uint32_t nargsAndFlagsOffset,
                                    mozilla::Maybe<uint32_t> icScriptOffset);
  bool emitCallScriptedFunctionShared(ObjOperandId calleeId,
                                      Int32OperandId argcId, CallFlags flags,
                                      uint32_t argcFixed,
                                      mozilla::Maybe<uint32_t> icScriptOffset);

  template <typename IdType>
  bool emitCallScriptedProxyGetShared(ValOperandId targetId,
                                      ObjOperandId receiverId,
                                      ObjOperandId handlerId,
                                      ObjOperandId trapId, IdType id,
                                      uint32_t nargsAndFlags);

  BaselineICPerfSpewer perfSpewer_;

 public:
  BaselineICPerfSpewer& perfSpewer() { return perfSpewer_; }

  friend class AutoStubFrame;

  BaselineCacheIRCompiler(JSContext* cx, TempAllocator& alloc,
                          const CacheIRWriter& writer, uint32_t stubDataOffset);

  [[nodiscard]] bool init(CacheKind kind);

  template <typename Fn, Fn fn>
  void callVM(MacroAssembler& masm);

  JitCode* compile();

  bool makesGCCalls() const;
  bool localTracingSlots() const { return localTracingSlots_; }

  Address stubAddress(uint32_t offset) const;

 private:
  CACHE_IR_COMPILER_UNSHARED_GENERATED
};

}  // namespace jit
}  // namespace js

#endif /* jit_BaselineCacheIRCompiler_h */
