/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "jit/AOTImage.h"

#include <cstring>

#include "jit/JitOptions.h"
#include "jit/JitSpewer.h"
#include "wasm/WasmCompile.h"

// Symbols exported by the image shim, which embeds either a recorded image or
// the empty placeholder the build generates into the objdir.
extern "C" {
extern const uint8_t aot_image_start[];
extern const uint8_t aot_image_end[];
extern const uint8_t aot_build_identity[js::jit::image::BuildIdentitySize];
}

namespace js::jit {

static_assert(sizeof(AOTBaselineArtifactFileHeader::buildIdentity) ==
              image::BuildIdentitySize);
static_assert(sizeof(AOTImageHeader::buildIdentity) ==
              image::BuildIdentitySize);
static_assert(sizeof(AOTImageHeader) % image::Alignment == 0);

mozilla::Span<const uint8_t> CurrentAOTBuildIdentity() {
  return aot_build_identity;
}

AOTContext CurrentAOTContext() {
  return {
      .cpuFeatures = wasm::ObservedCPUFeatures(),
      .trialInliningWarmUpThreshold = JitOptions.trialInliningWarmUpThreshold,
      .baselineJitWarmUpThreshold = JitOptions.baselineJitWarmUpThreshold,
      .baselineQueueCapacity = JitOptions.baselineQueueCapacity,
      .spectreIndexMasking = JitOptions.spectreIndexMasking,
      .spectreObjectMitigations = JitOptions.spectreObjectMitigations,
      .spectreStringMitigations = JitOptions.spectreStringMitigations,
      .lessDebugCode = JitOptions.lessDebugCode,
      .enableICFramePointers = JitOptions.enableICFramePointers,
      .fullDebugChecks = JitOptions.fullDebugChecks,
      .baselineJit = JitOptions.baselineJit,
      .baselineBatching = JitOptions.baselineBatching,
      .disableInlining = JitOptions.disableInlining,
      .superStubs = JitOptions.superStubs,
  };
}

const AOTImage* AOTImage::embedded() {
  static const auto image = [] {
    size_t size = size_t(aot_image_end - aot_image_start);
    auto image = fromBytes({aot_image_start, size});
    if (!image) {
      JitSpew(JitSpew_BaselineAOT,
              "AOT image empty or packed for another build; using runtime "
              "codegen");
    }
    return image;
  }();
  return image ? &image.ref() : nullptr;
}

// A packed image outlives rebuilds of the binary it was packed for, so an
// image from another build is rejected rather than asserted against.
mozilla::Maybe<AOTImage> AOTImage::fromBytes(
    mozilla::Span<const uint8_t> bytes) {
  MOZ_RELEASE_ASSERT(bytes.size() >= sizeof(AOTImageHeader));
  AOTImage img(bytes);
  const AOTImageHeader* h = img.header();
  MOZ_RELEASE_ASSERT(h->magic == image::ImageMagic);
  if (h->version != image::Version || h->artifactCount == 0 ||
      memcmp(h->buildIdentity, aot_build_identity, image::BuildIdentitySize)) {
    return mozilla::Nothing();
  }

  MOZ_RELEASE_ASSERT(uint64_t(h->textOffset) + h->textSize <= bytes.size());
#ifdef DEBUG
  uint64_t dataStart = sizeof(AOTImageHeader) +
                       uint64_t(h->artifactCount) * sizeof(AOTManifestEntry);
  MOZ_ASSERT(dataStart <= h->textOffset);
  MOZ_ASSERT(h->textOffset % image::TextAlignment == 0);
  for (uint32_t i = 0; i < h->artifactCount; i++) {
    const auto& entry = img.manifest()[i];
    MOZ_ASSERT(entry.kind < AOTBaselineArtifactKindCount);
    MOZ_ASSERT(entry.dataOffset % image::Alignment == 0);
    MOZ_ASSERT(entry.dataOffset >= dataStart);
    MOZ_ASSERT(uint64_t(entry.dataOffset) +
                   AOTBaselineArtifactReader::DataSize(entry) <=
               h->textOffset);
    MOZ_ASSERT(entry.textOffset % image::CodeAlignment == 0);
    MOZ_ASSERT(uint64_t(entry.textOffset) + entry.textSize <= h->textSize);
  }
#endif
  return mozilla::Some(img);
}

}  // namespace js::jit
