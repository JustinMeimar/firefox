/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_BaselineJIT_h
#define jit_BaselineJIT_h

#include "mozilla/Assertions.h"
#include "mozilla/Likely.h"
#include "mozilla/Maybe.h"
#include "mozilla/MemoryReporting.h"
#include "mozilla/Span.h"

#include <stddef.h>
#include <stdint.h>

#include "jsfriendapi.h"

#include "jit/IonTypes.h"
#include "jit/JitCode.h"
#include "jit/SuperStubs.h"
#include "jit/JitContext.h"
#include "jit/JitOptions.h"
#include "jit/shared/Assembler-shared.h"
#include "js/Principals.h"
#include "js/HashTable.h"
#include "js/TypeDecls.h"
#include "js/UniquePtr.h"
#include "js/Vector.h"
#include "threading/ProtectedData.h"
#include "util/TrailingArray.h"
#include "vm/JSScript.h"

namespace js {

class InterpreterFrame;
class RunState;

namespace jit {

class BaselineFrame;
class ExceptionBailoutInfo;
class IonCompileTask;
class JitActivation;
class JSJitFrameIter;

// Base class for entries mapping a pc offset to a native code offset.
class BasePCToNativeEntry {
  uint32_t pcOffset_;
  uint32_t nativeOffset_;

 public:
  BasePCToNativeEntry(uint32_t pcOffset, uint32_t nativeOffset)
      : pcOffset_(pcOffset), nativeOffset_(nativeOffset) {}
  uint32_t pcOffset() const { return pcOffset_; }
  uint32_t nativeOffset() const { return nativeOffset_; }
};

// Class used during Baseline compilation to store the native code offset for
// resume offset ops.
class ResumeOffsetEntry : public BasePCToNativeEntry {
 public:
  using BasePCToNativeEntry::BasePCToNativeEntry;
};

using ResumeOffsetEntryVector =
    Vector<ResumeOffsetEntry, 16, SystemAllocPolicy>;

// Largest script that the baseline compiler will attempt to compile.
#if defined(JS_CODEGEN_ARM)
// ARM branches can only reach 32MB, and the macroassembler doesn't mitigate
// that limitation. Use a stricter limit on the acceptable script size to
// avoid crashing when branches go out of range.
static constexpr uint32_t BaselineMaxScriptLength = 1000000u;
#else
static constexpr uint32_t BaselineMaxScriptLength = 0x0fffffffu;
#endif

// Limit the locals on a given script so that stack check on baseline frames
// doesn't overflow a uint32_t value.
// (BaselineMaxScriptSlots * sizeof(Value)) must fit within a uint32_t.
//
// This also applies to the Baseline Interpreter: it ensures we don't run out
// of stack space (and throw over-recursion exceptions) for scripts with a huge
// number of locals. The C++ interpreter avoids this by having heap-allocated
// stack frames.
static constexpr uint32_t BaselineMaxScriptSlots = 0xffffu;

// An entry in the BaselineScript return address table. These entries are used
// to determine the bytecode pc for a return address into Baseline code.
//
// There must be an entry for each location where we can end up calling into
// C++ (directly or via script/trampolines) and C++ can request the current
// bytecode pc (this includes anything that may throw an exception, GC, or walk
// the stack). We currently add entries for each:
//
// * callVM
// * IC
// * DebugTrap (trampoline call)
// * JSOp::Resume (because this is like a scripted call)
//
// Note: see also BaselineFrame::HAS_OVERRIDE_PC.
class RetAddrEntry {
  // Offset from the start of the JIT code where call instruction is.
  uint32_t returnOffset_;

  // The offset of this bytecode op within the JSScript.
  uint32_t pcOffset_ : 28;

 public:
  enum class Kind : uint32_t {
    // An IC for a JOF_IC op.
    IC,

    // A callVM for an op.
    CallVM,

    // A callVM not for an op (e.g., in the prologue) that can't
    // trigger debug mode.
    NonOpCallVM,

    // A callVM for the over-recursion check on function entry.
    StackCheck,

    // A callVM for the over-recursion check on the generator resume path.
    ResumeStackCheck,

    // A callVM for an interrupt check.
    InterruptCheck,

    // DebugTrapHandler (for debugger breakpoints/stepping).
    DebugTrap,

    // A callVM for Debug{Prologue,AfterYield,Epilogue}.
    DebugPrologue,
    DebugAfterYield,
    DebugEpilogue,

    Invalid
  };

 private:
  // What this entry is for.
  uint32_t kind_ : 4;

 public:
  RetAddrEntry(uint32_t pcOffset, Kind kind, CodeOffset retOffset)
      : returnOffset_(uint32_t(retOffset.offset())),
        pcOffset_(pcOffset),
        kind_(uint32_t(kind)) {
    MOZ_ASSERT(returnOffset_ == retOffset.offset(),
               "retOffset must fit in returnOffset_");

    // The pc offset must fit in at least 28 bits, since we shave off 4 for
    // the Kind enum.
    MOZ_ASSERT(pcOffset_ == pcOffset);
    static_assert(BaselineMaxScriptLength <= (1u << 28) - 1);
    MOZ_ASSERT(pcOffset <= BaselineMaxScriptLength);

    MOZ_ASSERT(kind < Kind::Invalid);
    MOZ_ASSERT(this->kind() == kind, "kind must fit in kind_ bit field");
  }

  CodeOffset returnOffset() const { return CodeOffset(returnOffset_); }

  uint32_t pcOffset() const { return pcOffset_; }

  jsbytecode* pc(JSScript* script) const {
    return script->offsetToPC(pcOffset_);
  }

  Kind kind() const {
    MOZ_ASSERT(kind_ < uint32_t(Kind::Invalid));
    return Kind(kind_);
  }
};

// [SMDOC] BaselineScript
//
// This holds the metadata generated by the BaselineCompiler. The machine code
// associated with this is owned by a JitCode instance. This class instance is
// followed by several arrays:
//
//    <BaselineScript itself>
//    --
//    uint8_t*[]              resumeEntryList()
//    RetAddrEntry[]          retAddrEntries()
//    OSREntry[]              osrEntries()
//    DebugTrapEntry[]        debugTrapEntries()
//
// Note: The arrays are arranged in order of descending alignment requires so
// that padding is not required.
class alignas(uintptr_t) BaselineScript final
    : public TrailingArray<BaselineScript> {
 private:
  // Code pointer containing the actual method.
  GCPtr<JitCode*> method_{nullptr};

  // Image code is entered through a preamble that supplies the RIT. Runtime
  // compiled code is its own entry.
  GCPtr<JitCode*> entry_{nullptr};

  // An ion compilation that is ready, but isn't linked yet.
  MainThreadData<IonCompileTask*> pendingIonCompileTask_{nullptr};

  // Baseline Interpreter can enter Baseline Compiler code at this address. This
  // is right after the warm-up counter check in the prologue.
  uint32_t warmUpCheckPrologueOffset_ = 0;

  // The offsets for the toggledJump instructions for profiler instrumentation.
  uint32_t profilerEnterToggleOffset_ = 0;
  uint32_t profilerExitToggleOffset_ = 0;

 private:
  // Offset (in bytes) from `this` to the start of each trailing array. Each
  // array ends where following one begins. There is no implicit padding (except
  // possible at very end).
  Offset resumeEntriesOffset_ = 0;
  Offset retAddrEntriesOffset_ = 0;
  Offset osrEntriesOffset_ = 0;
  Offset debugTrapEntriesOffset_ = 0;
  Offset allocBytes_ = 0;

  // See `Flag` type below.
  uint8_t flags_ = 0;

  // The regions of SuperStubs, in bytecode order, with the number of
  // SuperStubs each evicted.
  struct SuperStubSite {
    SuperStubRegion region;
    uint32_t numEvictions = 0;
  };
  Vector<SuperStubSite, 0, SystemAllocPolicy> superStubSites_;

  SuperStubSite* maybeSuperStubSite(uint32_t startOffset) const;

  // End of fields.

 public:
  enum Flag {
    // Flag set when compiled for use with Debugger. Handles various
    // Debugger hooks and compiles toggled calls for traps.
    HAS_DEBUG_INSTRUMENTATION = 1 << 0,

    // Flag set when a SuperStub region of this code gave up and continued in
    // the Baseline Interpreter. See SuperStubs.h.
    SUPER_STUBS_FAILED = 1 << 1,
  };

  // Native code offset for OSR from Baseline Interpreter into Baseline JIT at
  // JSOp::LoopHead ops.
  class OSREntry : public BasePCToNativeEntry {
   public:
    using BasePCToNativeEntry::BasePCToNativeEntry;
  };

  // Native code offset for a debug trap when the script is compiled with debug
  // instrumentation.
  class DebugTrapEntry : public BasePCToNativeEntry {
   public:
    using BasePCToNativeEntry::BasePCToNativeEntry;
  };

 private:
  // Layout helpers
  Offset resumeEntriesOffset() const { return resumeEntriesOffset_; }
  Offset retAddrEntriesOffset() const { return retAddrEntriesOffset_; }
  Offset osrEntriesOffset() const { return osrEntriesOffset_; }
  Offset debugTrapEntriesOffset() const { return debugTrapEntriesOffset_; }
  Offset endOffset() const { return allocBytes_; }

  // Use BaselineScript::New to create new instances. It will properly
  // allocate trailing objects.
  BaselineScript(uint32_t warmUpCheckPrologueOffset,
                 uint32_t profilerEnterToggleOffset,
                 uint32_t profilerExitToggleOffset)
      : warmUpCheckPrologueOffset_(warmUpCheckPrologueOffset),
        profilerEnterToggleOffset_(profilerEnterToggleOffset),
        profilerExitToggleOffset_(profilerExitToggleOffset) {}

  template <typename T>
  mozilla::Span<T> makeSpan(Offset start, Offset end) {
    return mozilla::Span{offsetToPointer<T>(start), numElements<T>(start, end)};
  }

  // We store the native code address corresponding to each bytecode offset in
  // the script's resumeOffsets list.
  mozilla::Span<uint8_t*> resumeEntryList() {
    return makeSpan<uint8_t*>(resumeEntriesOffset(), retAddrEntriesOffset());
  }

  // See each type for documentation of these arrays.
  mozilla::Span<RetAddrEntry> retAddrEntries() {
    return makeSpan<RetAddrEntry>(retAddrEntriesOffset(), osrEntriesOffset());
  }
  mozilla::Span<OSREntry> osrEntries() {
    return makeSpan<OSREntry>(osrEntriesOffset(), debugTrapEntriesOffset());
  }
  mozilla::Span<DebugTrapEntry> debugTrapEntries() {
    return makeSpan<DebugTrapEntry>(debugTrapEntriesOffset(), endOffset());
  }

 public:
  static BaselineScript* New(JSContext* cx, uint32_t warmUpCheckPrologueOffset,
                             uint32_t profilerEnterToggleOffset,
                             uint32_t profilerExitToggleOffset,
                             size_t retAddrEntries, size_t osrEntries,
                             size_t debugTrapEntries, size_t resumeEntries);

  static void Destroy(JS::GCContext* gcx, BaselineScript* script);

  [[nodiscard]] bool initSuperStubRegions(
      mozilla::Span<const SuperStubRegion> regions);
  const SuperStubRegion& superStubRegion(uint32_t startOffset) const;
  uint32_t& superStubEvictions(uint32_t startOffset);

  void trace(JSTracer* trc);

  static inline size_t offsetOfMethod() {
    return offsetof(BaselineScript, method_);
  }

  // Callers enter the script's code here.
  static inline size_t offsetOfEntry() {
    return offsetof(BaselineScript, entry_);
  }
  JitCode* entry() const { return entry_; }

  void addSizeOfIncludingThis(mozilla::MallocSizeOf mallocSizeOf,
                              size_t* data) const {
    *data += mallocSizeOf(this);
  }

  void setHasDebugInstrumentation() { flags_ |= HAS_DEBUG_INSTRUMENTATION; }
  bool hasDebugInstrumentation() const {
    return flags_ & HAS_DEBUG_INSTRUMENTATION;
  }

  bool superStubsFailed() const { return flags_ & SUPER_STUBS_FAILED; }
  void setSuperStubsFailed() { flags_ |= SUPER_STUBS_FAILED; }

  uint8_t* warmUpCheckPrologueAddr() const {
    return method_->raw() + warmUpCheckPrologueOffset_;
  }

  JitCode* method() const { return method_; }
  void setMethod(JitCode* code, JitCode* entry = nullptr) {
    MOZ_ASSERT(!method_ || method_->isImageCode());
    method_ = code;
    entry_ = entry ? entry : code;
  }

  bool containsCodeAddress(uint8_t* addr) const {
    return method()->raw() <= addr &&
           addr <= method()->raw() + method()->instructionsSize();
  }

  uint8_t* returnAddressForEntry(const RetAddrEntry& ent);

  const RetAddrEntry& retAddrEntryFromPCOffset(uint32_t pcOffset,
                                               RetAddrEntry::Kind kind);
  const RetAddrEntry& prologueRetAddrEntry(RetAddrEntry::Kind kind);
  const RetAddrEntry& retAddrEntryFromReturnOffset(CodeOffset returnOffset);
  const RetAddrEntry& retAddrEntryFromReturnAddress(const uint8_t* returnAddr);

  uint8_t* nativeCodeForOSREntry(uint32_t pcOffset);

  static bool OSREntryForFrame(JSContext* cx, BaselineFrame* frame,
                               uint8_t** entry);

  void copyRetAddrEntries(const RetAddrEntry* entries);
  void copyOSREntries(const OSREntry* entries);
  void copyDebugTrapEntries(const DebugTrapEntry* entries);

  // Copy resumeOffsets list from |script| and convert the pcOffsets
  // to native addresses in the Baseline code based on |entries|.
  void computeResumeNativeOffsets(
      JSScript* script, mozilla::Span<const ResumeOffsetEntry> entries);

  // Return the bytecode offset for a given native code address. Be careful
  // when using this method: it's an approximation and not guaranteed to be the
  // correct pc.
  jsbytecode* approximatePcForNativeAddress(JSScript* script,
                                            uint8_t* nativeAddress);

  // Toggle debug traps (used for breakpoints and step mode) in the script.
  // If |pc| is nullptr, toggle traps for all ops in the script. Else, only
  // toggle traps at |pc|.
  void toggleDebugTraps(JSScript* script, jsbytecode* pc);

  void toggleProfilerInstrumentation(bool enable);
  bool isProfilerInstrumentationOn() const {
    return method_->isProfilerInstrumented();
  }

  static size_t offsetOfResumeEntriesOffset() {
    static_assert(sizeof(Offset) == sizeof(uint32_t),
                  "JIT expect Offset to be uint32_t");
    return offsetof(BaselineScript, resumeEntriesOffset_);
  }

  bool hasPendingIonCompileTask() const { return !!pendingIonCompileTask_; }

  js::jit::IonCompileTask* pendingIonCompileTask() {
    MOZ_ASSERT(hasPendingIonCompileTask());
    return pendingIonCompileTask_;
  }
  void setPendingIonCompileTask(JSRuntime* rt, JSScript* script,
                                js::jit::IonCompileTask* task);
  void removePendingIonCompileTask(JSRuntime* rt, JSScript* script);

  size_t allocBytes() const { return allocBytes_; }
};
static_assert(
    sizeof(BaselineScript) % sizeof(uintptr_t) == 0,
    "The data attached to the script must be aligned for fast JIT access.");

enum class BaselineTier { Interpreter, Compiler };

template <BaselineTier Tier>
MethodStatus CanEnterBaselineMethod(JSContext* cx, RunState& state);

MethodStatus CanEnterBaselineInterpreterAtBranch(JSContext* cx,
                                                 InterpreterFrame* fp);

JitExecStatus EnterBaselineInterpreterAtBranch(JSContext* cx,
                                               InterpreterFrame* fp,
                                               jsbytecode* pc);

bool CanBaselineInterpretScript(JSScript* script);
bool CanBaselineCompileScript(JSContext* cx, JSScript* script);

// Called by the Baseline Interpreter to compile a script for the Baseline JIT.
// |res| is set to the native code address in the BaselineScript to jump to, or
// nullptr if we were unable to compile this script.
bool BaselineCompileFromBaselineInterpreter(JSContext* cx, BaselineFrame* frame,
                                            uint8_t** res);

void FinishDiscardBaselineScript(JS::GCContext* gcx, JSScript* script);

void AddSizeOfBaselineData(JSScript* script, mozilla::MallocSizeOf mallocSizeOf,
                           size_t* data);

void ToggleBaselineProfiling(JSContext* cx, bool enable);

struct alignas(uintptr_t) BaselineBailoutInfo {
  // Pointer into the current C stack, where overwriting will start.
  uint8_t* incomingStack = nullptr;

  // The top and bottom heapspace addresses of the reconstructed stack
  // which will be copied to the bottom.
  uint8_t* copyStackTop = nullptr;
  uint8_t* copyStackBottom = nullptr;

  // The value of the frame pointer register on resume.
  void* resumeFramePtr = nullptr;

  // The native code address to resume into.
  void* resumeAddr = nullptr;

  // The bytecode pc of try block and fault block.
  jsbytecode* tryPC = nullptr;
  jsbytecode* faultPC = nullptr;

  // We use this to transfer exception information out from
  // buildExpressionStack, since it would be too risky to throw from
  // there.
  jsid tempId = PropertyKey::Void();

  // Number of baseline frames to push on the stack.
  uint32_t numFrames = 0;

  // The bailout kind.
  mozilla::Maybe<BailoutKind> bailoutKind = {};

  BaselineBailoutInfo() = default;
  BaselineBailoutInfo(const BaselineBailoutInfo&) = default;

  void operator=(const BaselineBailoutInfo&) = delete;

  void trace(JSTracer* aTrc);
};

enum class BailoutReason {
  Normal,
  ExceptionHandler,
  Invalidate,
};

[[nodiscard]] bool BailoutIonToBaseline(
    JSContext* cx, JitActivation* activation, const JSJitFrameIter& iter,
    BaselineBailoutInfo** bailoutInfo,
    const ExceptionBailoutInfo* exceptionInfo, BailoutReason reason);

enum class BaselineOption : uint8_t {
  ForceDebugInstrumentation = 1 << 0,
  ForceMainThreadCompilation = 1 << 1,
};

using BaselineOptions = EnumFlags<BaselineOption>;

bool DispatchOffThreadBaselineBatchEager(JSContext* cx);
bool DispatchOffThreadBaselineBatch(JSContext* cx);

MethodStatus BaselineCompile(JSContext* cx, JSScript* script,
                             BaselineOptions options);

// Offsets into the generated Baseline Interpreter code, produced alongside
// it. This is all the runtime needs, besides the code itself, to install
// and instrument the interpreter.
struct BaselineInterpreterMetadata {
  struct CallVMOffsets {
    uint32_t debugPrologueOffset = 0;
    uint32_t debugEpilogueOffset = 0;
    uint32_t debugAfterYieldOffset = 0;
  };
  struct ICReturnOffset {
    uint32_t offset;
    JSOp op;
    uint8_t padding[3] = {};
    ICReturnOffset(uint32_t offset, JSOp op) : offset(offset), op(op) {}
  };
  using ICReturnOffsetVector = Vector<ICReturnOffset, 0, SystemAllocPolicy>;
  using CodeOffsetVector = Vector<uint32_t, 0, SystemAllocPolicy>;

  // Offset of the code to start interpreting a bytecode op.
  uint32_t interpretOpOffset = 0;

  // Offset for the current operation that skips the debug trap.
  uint32_t interpretOpNoDebugTrapOffset = 0;

  // Early Ion bailouts will enter at this address. This is after frame
  // construction and environment initialization.
  uint32_t bailoutPrologueOffset = 0;

  // Ion bailouts of a frame that is still mid-generator-resume enter at this
  // address, which re-runs the generator resume prologue.
  uint32_t bailoutResumePrologueOffset = 0;

  // The offsets for the toggledJump instructions for profiler instrumentation.
  uint32_t profilerEnterToggleOffset = 0;
  uint32_t profilerExitToggleOffset = 0;

  // Offset of the jump (tail call) to the debug trap handler trampoline code.
  // When the debugger is enabled, NOPs are patched to calls to this location.
  uint32_t debugTrapHandlerOffset = 0;

  // The offsets of toggled jumps for debugger instrumentation.
  CodeOffsetVector debugInstrumentationOffsets;

  // Offsets of toggled calls to the DebugTrapHandler trampoline (for
  // breakpoints and stepping).
  CodeOffsetVector debugTrapOffsets;

  // Offsets of toggled jumps for code coverage.
  CodeOffsetVector codeCoverageOffsets;

  // Offsets of IC calls for IsIonInlinableOp ops, for Ion bailouts.
  ICReturnOffsetVector icReturnOffsets;

  // Offsets of some callVMs for BaselineDebugModeOSR.
  CallVMOffsets callVMOffsets;
};

// Borrows entry tables from the compiler, a cache entry or the embedded image.
// The owner must outlive this view.
struct BaselineScriptMetadata {
  uint32_t warmUpCheckPrologueOffset = 0;
  uint32_t profilerEnterToggleOffset = 0;
  uint32_t profilerExitToggleOffset = 0;
  uint8_t flags = 0;
  uint8_t disableIon = 0;
  uint8_t uninlineable = 0;

  // Resume entries hold native offsets, not addresses.
  mozilla::Span<const RetAddrEntry> retAddrEntries;
  mozilla::Span<const BaselineScript::OSREntry> osrEntries;
  mozilla::Span<const BaselineScript::DebugTrapEntry> debugTrapEntries;
  mozilla::Span<const ResumeOffsetEntry> resumeOffsetEntries;
  mozilla::Span<const SuperStubRegion> superStubRegions;
  bool superStubRegionsDeferred = false;
};

// The script state and warm-up thresholds a baseline function's code embeds
// when it embeds no realm state.
struct BaselineFunctionKey {
  bool ionCompileable = false;
  uint32_t immutableFlags = 0;
  uint32_t functionFlags = 0;
  uint32_t nargs = 0;
  uint32_t nfixed = 0;
  uint32_t nslots = 0;
  uint32_t numICEntries = 0;
  uint32_t scopeKind = 0;
  bool hasNonSyntacticScope = false;
  bool isFunction = false;
  bool needsArgsObj = false;
  bool argsObjAliasesFormals = false;
  uint32_t callObjectSlotSpan = 0;
  Vector<int32_t, 8, SystemAllocPolicy> warmUpThresholdDeltas;
  Vector<uint8_t, 32, SystemAllocPolicy> gcThingKinds;
  mozilla::Span<const uint8_t> immutableScriptData;
};

[[nodiscard]] bool InitBaselineFunctionKey(JSScript* script,
                                           bool ionCompileable,
                                           BaselineFunctionKey* key);

// The warm-up threshold of a loop head or the script's start, relative to the
// Ion threshold the code loads from the ICScript, in code shared by scripts
// whose Ion threshold hints differ. It scales with the default threshold
// rather than the script's, so the code and its key don't depend on the hint.
int32_t SharedWarmUpThresholdDelta(JSScript* script, jsbytecode* pc);

// Gives the script a baseline script running code compiled for another script
// with the same key. Callers enter it at |entry|.
[[nodiscard]] bool InstallBaselineScript(JSContext* cx, JS::HandleScript script,
                                         JitCode* code, JitCode* entry,
                                         const BaselineScriptMetadata& md,
                                         uint32_t warmUpThreshold);

// Baseline functions shared across the runtime. Their code lives in the atoms
// zone, which keeps it for the runtime's lifetime, so entries are never removed
// and the cache stops admitting code at its budget.
class BaselineCache {
  struct Entry {
    BaselineFunctionKey key;
    mozilla::HashNumber hash = 0;
    Vector<uint8_t, 0, SystemAllocPolicy> immutableScriptData;
    JitCode* code = nullptr;
    BaselineScriptMetadata metadata;
    Vector<RetAddrEntry, 0, SystemAllocPolicy> retAddrEntries;
    Vector<BaselineScript::OSREntry, 0, SystemAllocPolicy> osrEntries;
    ResumeOffsetEntryVector resumeOffsetEntries;
    SuperStubRegionVector superStubRegions;
  };

  // Code that deferred its SuperStub regions and code that planned them have
  // entries of their own, so scripts compiled before they warm up can take the
  // code that suits them.
  struct Lookup {
    const BaselineFunctionKey& key;
    mozilla::HashNumber hash;
    bool superStubRegionsDeferred;
  };

  struct Hasher {
    using Lookup = BaselineCache::Lookup;
    static mozilla::HashNumber hash(const Lookup& l) { return l.hash; }
    static bool match(const UniquePtr<Entry>& entry, const Lookup& l);
  };

  HashSet<UniquePtr<Entry>, Hasher, SystemAllocPolicy> entries_;
  size_t bytes_ = 0;

 public:
  static constexpr size_t MaxBytes = 80 * 1024 * 1024;

  bool hasRoom() const { return bytes_ < MaxBytes; }

  // Installs the entry with the script's key, if any.
  [[nodiscard]] bool install(JSContext* cx, JS::HandleScript script,
                             bool superStubRegionsDeferred, bool* installed);

  // Adds code compiled for the script unless an entry has its key. Failure
  // leaves the cache unchanged.
  void add(JSScript* script, JitCode* code, const BaselineScriptMetadata& md,
           bool ionCompileable);

  void toggleProfilerInstrumentation(bool enable);
};

// Class storing the generated Baseline Interpreter code for the runtime.
class BaselineInterpreter {
  // The interpreter code.
  JitCode* code_ = nullptr;

  // Image code is entered through a preamble that supplies the RIT.
  JitCode* aotPreamble_ = nullptr;

  BaselineInterpreterMetadata metadata_;

  uint8_t* codeAtOffset(uint32_t offset) const {
    MOZ_ASSERT(offset > 0);
    MOZ_ASSERT(offset < code_->instructionsSize());
    return codeRaw() + offset;
  }

 public:
  BaselineInterpreter() = default;

  BaselineInterpreter(const BaselineInterpreter&) = delete;
  void operator=(const BaselineInterpreter&) = delete;

  void init(JitCode* code, BaselineInterpreterMetadata&& metadata);
  void setAOTPreamble(JitCode* preamble) { aotPreamble_ = preamble; }

  uint8_t* codeRaw() const { return code_->raw(); }
  uint8_t* entryAddr() const {
    return aotPreamble_ ? aotPreamble_->raw() : codeRaw();
  }
  JitCode* code() const { return code_; }
  const BaselineInterpreterMetadata& metadata() const { return metadata_; }

  uint8_t* retAddrForDebugPrologueCallVM() const {
    return codeAtOffset(metadata_.callVMOffsets.debugPrologueOffset);
  }
  uint8_t* retAddrForDebugEpilogueCallVM() const {
    return codeAtOffset(metadata_.callVMOffsets.debugEpilogueOffset);
  }
  uint8_t* retAddrForDebugAfterYieldCallVM() const {
    return codeAtOffset(metadata_.callVMOffsets.debugAfterYieldOffset);
  }
  uint8_t* bailoutPrologueEntryAddr() const {
    return codeAtOffset(metadata_.bailoutPrologueOffset);
  }
  uint8_t* bailoutResumePrologueEntryAddr() const {
    return codeAtOffset(metadata_.bailoutResumePrologueOffset);
  }

  uint8_t* retAddrForIC(JSOp op) const;

  TrampolinePtr interpretOpAddr() const {
    return TrampolinePtr(codeAtOffset(metadata_.interpretOpOffset));
  }
  TrampolinePtr interpretOpNoDebugTrapAddr() const {
    return TrampolinePtr(codeAtOffset(metadata_.interpretOpNoDebugTrapOffset));
  }

  void toggleProfilerInstrumentation(bool enable);
  void toggleDebuggerInstrumentation(bool enable);

  void toggleCodeCoverageInstrumentationUnchecked(bool enable);
  void toggleCodeCoverageInstrumentation(bool enable);
};

[[nodiscard]] bool GenerateBaselineInterpreter(
    JSContext* cx, BaselineInterpreter& interpreter);


inline bool IsBaselineJitEnabled(JSContext* cx) {
  if (MOZ_UNLIKELY(!IsBaselineInterpreterEnabled())) {
    return false;
  }
  if (MOZ_LIKELY(JitOptions.baselineJit)) {
    return true;
  }
  if (JitOptions.jitForTrustedPrincipals) {
    JS::Realm* realm = js::GetContextRealm(cx);
    return realm && JS::GetRealmPrincipals(realm) &&
           JS::GetRealmPrincipals(realm)->isSystemOrAddonPrincipal();
  }
  return false;
}

}  // namespace jit
}  // namespace js

namespace JS {

template <>
struct DeletePolicy<js::jit::BaselineScript> {
  explicit DeletePolicy(JSRuntime* rt) : rt_(rt) {}
  void operator()(const js::jit::BaselineScript* script);

 private:
  JSRuntime* rt_;
};

template <>
struct GCPolicy<js::jit::BaselineScript*> {
  static void trace(JSTracer* trc, js::jit::BaselineScript** thingp,
                    const char* name) {
    (*thingp)->trace(trc);
  }
};

}  // namespace JS

#endif /* jit_BaselineJIT_h */
