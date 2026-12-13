/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_AOTRecorder_h
#define jit_AOTRecorder_h

#include "mozilla/Maybe.h"
#include "mozilla/Span.h"

#include <cstdint>
#include <string>

#include "jstypes.h"

#include "jit/AOT.h"
#include "jit/AOTImage.h"

struct JS_PUBLIC_API JSContext;

namespace js::jit {

class JitCode;
class BaselineInterpreter;
struct BaselineInterpreterMetadata;
struct BaselineScriptMetadata;
struct AOTICStubKey;
struct AOTICStubMetadata;
struct BaselineFunctionKey;
class BaselineSnapshot;
enum class CacheKind : uint8_t;
class CacheIRWriter;

// [SMDOC] AOT Artifact Recorder
// =============================
//
// Records captured AOT artifacts as individual files. Each file contains
// generated code and the metadata required to rebuild the corresponding
// runtime object. Identity based names and exclusive creation deduplicate
// artifacts across concurrent processes.
//
// A corpus becomes one image, and an image serves one set of the JIT options
// its code embeds. The first process to record into a directory fixes those
// options, and processes running under others record nothing.
class AOTBaselineArtifactRecorder {
 public:
  AOTBaselineArtifactRecorder() = default;
  AOTBaselineArtifactRecorder(const AOTBaselineArtifactRecorder&) = delete;
  AOTBaselineArtifactRecorder& operator=(const AOTBaselineArtifactRecorder&) =
      delete;

  // Creates the recording directory if it does not already exist, and fixes
  // its JIT options if no process has.
  [[nodiscard]] bool init(JSContext* cx, const char* dir);

  const std::string& directory() const { return directory_; }
  bool failed() const { return failed_; }

  // Failing to publish a file is sticky rather than an error; only OOM returns
  // false.

  [[nodiscard]] bool recordInterpreter(JSContext* cx, JitCode* code,
                                       const BaselineInterpreterMetadata& md);

  [[nodiscard]] bool recordBaselineFunction(JSContext* cx, JitCode* code,
                                            const BaselineFunctionKey& key,
                                            uint32_t probeHash,
                                            const BaselineScriptMetadata& md);

  [[nodiscard]] bool recordICStub(JSContext* cx, JitCode* code,
                                  const AOTICStubKey& key,
                                  const AOTICStubMetadata& md);

  [[nodiscard]] bool recordSuperStub(JSContext* cx, JitCode* code,
                                     const AOTICStubKey& key,
                                     const AOTICStubMetadata& md);

  // Delazifies and baseline compiles every self hosted function.
  [[nodiscard]] bool recordSelfHostedBaselineCorpus(JSContext* cx);

 private:
  template <typename Key, typename Metadata>
  [[nodiscard]] bool record(JSContext* cx, JitCode* code,
                            AOTBaselineArtifactKind kind, uint32_t probeHash,
                            const Key& key, const Metadata& metadata);

  std::string directory_;
  mozilla::Maybe<AOTContext> corpusContext_;
  bool failed_ = false;
  bool selfHostedComplete_ = false;
};

// When the policy captures a kind of code, these compile it again through the
// RIT and record it. Compiling validates the code even when
// nothing is recorded.
[[nodiscard]] bool CaptureAOTBaselineInterpreter(JSContext* cx);
[[nodiscard]] bool CaptureAOTBaselineScript(JSContext* cx,
                                            const BaselineSnapshot& snapshot);
[[nodiscard]] bool CaptureAOTICStub(JSContext* cx, CacheKind kind,
                                    const CacheIRWriter& writer,
                                    uint32_t stubDataOffset);

}  // namespace js::jit

#endif  // jit_AOTRecorder_h
