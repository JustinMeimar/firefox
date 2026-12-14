/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_JitHints_inl_h
#define jit_JitHints_inl_h

#include "jit/JitHints.h"

#include "mozilla/HashFunctions.h"

namespace js::jit {

inline JitHintsMap::ScriptKey JitHintsMap::getScriptKey(
    JSScript* script) const {
  ScriptKey filenameHash = script->filenameHash();
  // Do not include scrips that have an introducer filename.  These include
  // dynamically created scripts such as eval() and new Function() which
  // have a high probability of containing difference source.
  if (filenameHash && !script->scriptSource()->hasIntroducerFilename()) {
    return mozilla::AddToHash(filenameHash, script->sourceStart());
  }
  return 0;
}

inline void JitHintsMap::incrementBaselineEntryCount() {
  // Clear the cache if we've exceeded the false positivity rate
  // calculated by MaxEntries.
  if (++baselineEntryCount_ > MaxEntries_) {
    baselineHintMap_.clear();
    superStubHintMap_.clear();
    hotSuperStubRegionMap_.clear();
    unprofitableSuperStubRegionMap_.clear();
    baselineEntryCount_ = 0;
  }
}

inline void JitHintsMap::setEagerBaselineHint(JSScript* script) {
  ScriptKey key = getScriptKey(script);
  if (!key) {
    return;
  }

  // If the entry already exists, don't increment entryCount.
  if (baselineHintMap_.mightContain(key)) {
    return;
  }

  // Increment entry count, and possibly clear the cache.
  incrementBaselineEntryCount();

  script->setNoEagerBaselineHint(false);
  baselineHintMap_.add(key);
}

inline bool JitHintsMap::mightHaveEagerBaselineHint(JSScript* script) const {
  if (ScriptKey key = getScriptKey(script)) {
    return baselineHintMap_.mightContain(key);
  }
  script->setNoEagerBaselineHint(true);
  return false;
}

inline void JitHintsMap::setSuperStubHint(JSScript* script) {
  if (ScriptKey key = getScriptKey(script)) {
    superStubHintMap_.add(key);
  }
}

inline bool JitHintsMap::mightHaveSuperStubHint(JSScript* script) const {
  ScriptKey key = getScriptKey(script);
  return key && superStubHintMap_.mightContain(key);
}

inline void JitHintsMap::setHotSuperStubRegion(JSScript* script,
                                               uint32_t startOffset) {
  if (ScriptKey key = getScriptKey(script)) {
    hotSuperStubRegionMap_.add(mozilla::AddToHash(key, startOffset));
  }
}

inline bool JitHintsMap::mightHaveHotSuperStubRegion(
    JSScript* script, uint32_t startOffset) const {
  ScriptKey key = getScriptKey(script);
  return key && hotSuperStubRegionMap_.mightContain(
                    mozilla::AddToHash(key, startOffset));
}

inline void JitHintsMap::setUnprofitableSuperStubRegion(JSScript* script,
                                                        uint32_t startOffset) {
  if (ScriptKey key = getScriptKey(script)) {
    unprofitableSuperStubRegionMap_.add(mozilla::AddToHash(key, startOffset));
  }
}

inline bool JitHintsMap::mightHaveUnprofitableSuperStubRegion(
    JSScript* script, uint32_t startOffset) const {
  ScriptKey key = getScriptKey(script);
  return key && unprofitableSuperStubRegionMap_.mightContain(
                    mozilla::AddToHash(key, startOffset));
}

}  // namespace js::jit

#endif /* jit_JitHints_inl_h */
