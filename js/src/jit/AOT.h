/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_AOT_h
#define jit_AOT_h

#ifdef ENABLE_JS_AOT
#  include "mozilla/Assertions.h"
#  include "mozilla/Maybe.h"

#  include <cstdint>
#  include <type_traits>

#  include "jit/AOTImageFormatGenerated.h"

namespace js::gc {
class Cell;
}

namespace js::jit {

class JitRuntime;

extern const double MathRandomScaleInv;

// [SMDOC] AOT JIT Code
//
// SpiderMonkey can emit relocatable code for the baseline interpreter, inline
// cache stubs, and self hosted functions. Runtime addresses are loaded through
// the runtime indirection table (RIT) so generated code does not embed process
// specific pointers. Baseline and stub frames each store the RIT address used
// by generated code.

// Code finds slots by value, so values that code generation does not name,
// like VM wrappers and ABI functions, fill unnamed slots in a fixed order.
static constexpr uint32_t RITMaxUnnamedSlots = 1024;

enum class RITSlot : uint32_t {
#  define RIT_SLOT(name, ...) name,
#  include "jit/RITSlots.tbl"
#  undef RIT_SLOT
  Unnamed_Begin,
  Count = Unnamed_Begin + RITMaxUnnamedSlots,
};

class RuntimeIndirectionTable {
  friend class JitRuntime;

 public:
  RuntimeIndirectionTable() = default;
  RuntimeIndirectionTable(const RuntimeIndirectionTable&) = delete;
  void operator=(const RuntimeIndirectionTable&) = delete;

 private:
  template <typename T>
  void setPointer(RITSlot slot, T* value) {
    // Permanent atoms are neither collected nor moved.
    if constexpr (std::is_base_of_v<gc::Cell, T>) {
      MOZ_RELEASE_ASSERT(value->isPermanentAtom());
    }
    set(slot, uintptr_t(value));
  }

  void set(RITSlot slot, uintptr_t value) {
    MOZ_ASSERT(uint32_t(slot) < uint32_t(RITSlot::Count));
    slots_[uint32_t(slot)] = value;
  }

  void append(uintptr_t value) {
    MOZ_RELEASE_ASSERT(unnamedCount_ < RITMaxUnnamedSlots);
    set(RITSlot(uint32_t(RITSlot::Unnamed_Begin) + unnamedCount_++), value);
  }

 public:
  uintptr_t get(RITSlot slot) const {
    MOZ_ASSERT(uint32_t(slot) < uint32_t(RITSlot::Count));
    return slots_[uint32_t(slot)];
  }

  static constexpr uint32_t offsetOfSlot(RITSlot slot) {
    return uint32_t(slot) * sizeof(uintptr_t);
  }

  mozilla::Maybe<RITSlot> findSlot(uintptr_t value) const;

  uintptr_t* baseAddress() { return slots_; }
  const uintptr_t* baseAddress() const { return slots_; }

 private:
  uintptr_t slots_[uint32_t(RITSlot::Count)] = {};
  uint32_t unnamedCount_ = 0;
};

}  // namespace js::jit

#else
namespace js::jit {
class RuntimeIndirectionTable;
}
#endif  // ENABLE_JS_AOT

#endif  // jit_AOT_h
