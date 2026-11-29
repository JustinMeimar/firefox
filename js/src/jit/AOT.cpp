/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/AOT.h"

#include "mozilla/Assertions.h"
#include "mozilla/Maybe.h"

#include "jit/AOTPolicy.h"
#include "util/Text.h"
#include "vm/JSContext.h"

namespace js::jit {

#ifdef ENABLE_JS_AOT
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
    load_ += AOTBlobKind::InlineCacheStub;
  }
  if (options.useAOTBaseline.valueOr(defaultComponents)) {
    load_ += AOTBlobKind::BaselineFunction;
  }
  if (options.useAOTImage || stayInTier || !load_.isEmpty()) {
    load_ += AOTBlobKind::BaselineInterpreter;
  }
  missBehavior_ = options.aotMissBehavior;
  if (options.dumpAOTBlinterp || !options.aotRecordDir.empty()) {
    capture_ += AOTBlobKind::BaselineInterpreter;
  }
  if (options.dumpAOTBaseline || !options.aotRecordDir.empty()) {
    capture_ += AOTBlobKind::BaselineFunction;
    capture_ += AOTBlobKind::InlineCacheStub;
  }
  if (!options.aotRecordDir.empty()) {
    recordDirectory_ = DuplicateString(cx, options.aotRecordDir.c_str());
    if (!recordDirectory_) {
      return false;
    }
  }
  return true;
}
#endif

mozilla::Maybe<AOTSlot> AOTIndirectionTable::findSlot(uintptr_t value) const {
  if (value == 0) {
    return mozilla::Nothing();
  }
  for (uint32_t i = uint32_t(AOTSlot::NamedSlot_Begin);
       i < uint32_t(AOTSlot::Count); i++) {
    if (slots_[i] == value) {
      return mozilla::Some(AOTSlot(i));
    }
  }
  return mozilla::Nothing();
}

}  // namespace js::jit
