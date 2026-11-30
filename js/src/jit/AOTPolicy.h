/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_AOTPolicy_h
#define jit_AOTPolicy_h

#include "mozilla/EnumSet.h"

#include "jit/AOTImageFormatGenerated.h"
#include "jit/JitOptions.h"
#include "js/UniquePtr.h"

struct JSContext;

namespace js::jit {

class AOTPolicy {
  mozilla::EnumSet<AOTBaselineArtifactKind> load_;
  mozilla::EnumSet<AOTBaselineArtifactKind> capture_;
  AOTMissBehavior missBehavior_ = AOTMissBehavior::Compile;
  JS::UniqueChars recordDirectory_;

 public:
  [[nodiscard]] bool init(JSContext* cx, const DefaultJitOptions& options);

  bool shouldLoad(AOTBaselineArtifactKind kind) const {
    return load_.contains(kind);
  }
  bool shouldCapture(AOTBaselineArtifactKind kind) const {
    return capture_.contains(kind);
  }
  bool enabled() const { return !load_.isEmpty() || !capture_.isEmpty(); }
  AOTMissBehavior missBehavior() const { return missBehavior_; }
  bool allowsCompilation() const {
    return missBehavior_ != AOTMissBehavior::StayInTier;
  }
  const char* recordDirectory() const { return recordDirectory_.get(); }
};

}  // namespace js::jit

#endif
