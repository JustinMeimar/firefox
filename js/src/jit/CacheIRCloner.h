/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_CacheIRCloner_h
#define jit_CacheIRCloner_h

#include "mozilla/Array.h"
#include "mozilla/Attributes.h"

#include <stdint.h>

#include "NamespaceImports.h"

#include "jit/CacheIR.h"
#include "jit/CacheIROpsGenerated.h"
#include "jit/CacheIRReader.h"
#include "jit/CacheIRWriter.h"
#include "js/Id.h"
#include "js/Value.h"

class JSAtom;
class JSObject;
class JSString;

namespace JS {
class Symbol;
}

namespace js {

class BaseScript;
class GetterSetter;
class Shape;

namespace gc {
class AllocSite;
}

namespace jit {

class CacheIRStubInfo;
class ICCacheIRStub;
class JitCode;

class MOZ_RAII CacheIRCloner {
 public:
  explicit CacheIRCloner(ICCacheIRStub* stubInfo);

  void cloneOp(CacheOp op, CacheIRReader& reader, CacheIRWriter& writer);

  // Writes the operand of the stub as the writer's operand.
  void mapOperandId(OperandId from, OperandId to) {
    MOZ_ASSERT(from.id() < CacheIRWriter::MaxOperandIds);
    operandIds_[from.id()] = to.id();
  }

  // The writer's operand for an operand of the stub cloned so far.
  template <typename T>
  T clonedOperandId(T id) const {
    return mapOperandId(id);
  }

  using FieldOffsets = Vector<uint32_t, 16, SystemAllocPolicy>;

  // Records the offset in the stub of each field it clones, in the order it
  // writes them.
  void recordFieldOffsets(FieldOffsets* offsets) { fieldOffsets_ = offsets; }
  bool recordedFieldOffsets() const { return !fieldOffsetsOOM_; }

  CACHE_IR_CLONE_GENERATED

 private:
  const CacheIRStubInfo* stubInfo_;
  const uint8_t* stubData_;

  // The writer's id for each operand id of the stub.
  mozilla::Array<uint16_t, CacheIRWriter::MaxOperandIds> operandIds_;

  FieldOffsets* fieldOffsets_ = nullptr;
  bool fieldOffsetsOOM_ = false;

  void recordFieldOffset(uint32_t offset) {
    if (fieldOffsets_ && !fieldOffsets_->append(offset)) {
      fieldOffsetsOOM_ = true;
    }
  }

  template <typename T>
  T mapOperandId(T id) const {
    MOZ_ASSERT(id.id() < CacheIRWriter::MaxOperandIds);
    return T(operandIds_[id.id()]);
  }
  template <typename T>
  T defineOperandId(T id, CacheIRWriter& writer) {
    mapOperandId(id, T(uint16_t(writer.newOperandId())));
    return mapOperandId(id);
  }

  uintptr_t readStubWord(uint32_t offset);
  int64_t readStubInt64(uint32_t offset);

  Shape* getShapeField(uint32_t stubOffset);
  Shape* getWeakShapeField(uint32_t stubOffset);
  JSObject* getObjectField(uint32_t stubOffset);
  JSObject* getWeakObjectField(uint32_t stubOffset);
  JSString* getStringField(uint32_t stubOffset);
  JSAtom* getAtomField(uint32_t stubOffset);
  JS::Symbol* getSymbolField(uint32_t stubOffset);
  BaseScript* getWeakBaseScriptField(uint32_t stubOffset);
  JitCode* getJitCodeField(uint32_t stubOffset);
  uint32_t getRawInt32Field(uint32_t stubOffset);
  const void* getRawPointerField(uint32_t stubOffset);
  const ICScript* getICScriptField(uint32_t stubOffset);
  jsid getIdField(uint32_t stubOffset);
  Value getValueField(uint32_t stubOffset);
  Value getWeakValueField(uint32_t stubOffset);
  uint64_t getRawInt64Field(uint32_t stubOffset);
  double getDoubleField(uint32_t stubOffset);
  gc::AllocSite* getAllocSiteField(uint32_t stubOffset);
};

}  // namespace jit
}  // namespace js

#endif /* jit_CacheIRCloner_h */
