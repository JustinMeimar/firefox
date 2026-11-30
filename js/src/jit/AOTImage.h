/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_AOTImage_h
#define jit_AOTImage_h

#include "mozilla/Assertions.h"
#include "mozilla/Maybe.h"
#include "mozilla/Span.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "jit/AOTImageFormatGenerated.h"
#include "js/AllocPolicy.h"
#include "js/Vector.h"
#include "util/Memory.h"

namespace js::jit {

// [SMDOC] AOT Image
// =================
//
// An AOT image is a flat binary that the packer writes for one build and the
// build links in. Every section starts at an aligned offset.
//
//   +---------------------------------------------------+
//   | AOTImageHeader                                    |
//   +---------------------------------------------------+
//   | AOTManifestEntry[header.artifactCount]            |
//   +---------------------------------------------------+
//   | Per-artifact key and metadata at entry.dataOffset |
//   +---------------------------------------------------+
//   | Text at header.textOffset, page aligned           |
//   +---------------------------------------------------+
//
// A shared schema defines the serialized layout used by readers and writers.
// The loader rejects an image packed for another build and trusts the rest.

// Views one artifact's key, metadata and code. The metadata starts at the
// next aligned offset after the key.
class AOTBaselineArtifactReader {
  friend class AOTImage;

  AOTBaselineArtifactReader(const AOTManifestEntry* entry,
                            const uint8_t* imageBase, const uint8_t* textBase)
      : entry_(entry),
        data_(imageBase + entry->dataOffset),
        code_(textBase + entry->textOffset, entry->textSize) {}

 public:
  AOTBaselineArtifactKind kind() const {
    return AOTBaselineArtifactKind(entry_->kind);
  }
  const AOTManifestEntry* entry() const { return entry_; }
  mozilla::Span<const uint8_t> key() const { return {data_, entry_->keySize}; }
  mozilla::Span<const uint8_t> metadata() const {
    return {data_ + MetadataOffset(*entry_), entry_->metadataSize};
  }
  mozilla::Span<const uint8_t> code() const { return code_; }

  static uint64_t MetadataOffset(const AOTManifestEntry& entry) {
    return AlignBytes(uint64_t(entry.keySize), image::Alignment);
  }
  static uint64_t DataSize(const AOTManifestEntry& entry) {
    return MetadataOffset(entry) + entry.metadataSize;
  }

 private:
  const AOTManifestEntry* entry_;
  const uint8_t* data_;
  mozilla::Span<const uint8_t> code_;
};

// Reads one serialized record: a fixed fields POD followed by its arrays.
class AOTRecordReader {
 public:
  explicit AOTRecordReader(mozilla::Span<const uint8_t> bytes)
      : cursor_(bytes.data()), end_(bytes.data() + bytes.size()) {}

  template <typename T>
  T readFields() {
    static_assert(std::is_trivially_copyable_v<T>);
    MOZ_RELEASE_ASSERT(sizeof(T) <= size_t(end_ - cursor_));
    T out;
    memcpy(&out, cursor_, sizeof(T));
    cursor_ += sizeof(T);
    return out;
  }

  template <typename T>
  [[nodiscard]] bool readArray(uint32_t count, mozilla::Span<const T>* out) {
    static_assert(std::is_trivially_copyable_v<T>);
    MOZ_RELEASE_ASSERT(count <= size_t(end_ - cursor_) / sizeof(T));
    *out = {reinterpret_cast<const T*>(cursor_), count};
    cursor_ += count * sizeof(T);
    return true;
  }

  template <typename T, size_t N, typename AllocPolicy>
  [[nodiscard]] bool readArray(uint32_t count, Vector<T, N, AllocPolicy>* out) {
    mozilla::Span<const T> values;
    return readArray(count, &values) &&
           out->append(values.data(), values.size());
  }

  bool complete() const { return cursor_ == end_; }

 private:
  const uint8_t* cursor_;
  const uint8_t* end_;
};

// Owns the wire fields and borrows the arrays of the value it encodes, which
// must outlive it.
template <typename Fields, size_t N>
struct AOTEncodedRecord {
  static constexpr size_t PartCount = N + 1;

  Fields fields;
  std::array<mozilla::Span<const uint8_t>, N> arrays;

  template <typename F>
  void forEachPart(F f) const {
    f(mozilla::AsBytes(mozilla::Span(&fields, 1)));
    for (mozilla::Span<const uint8_t> array : arrays) {
      f(array);
    }
  }

  bool matches(mozilla::Span<const uint8_t> stored) const {
    bool equal = true;
    forEachPart([&](mozilla::Span<const uint8_t> part) {
      equal = equal && part.size() <= stored.size() &&
              std::equal(part.begin(), part.end(), stored.begin());
      if (equal) {
        stored = stored.From(part.size());
      }
    });
    return equal && stored.IsEmpty();
  }
};

// The record of an artifact kind with a single variant.
struct AOTEmptyRecord {
  static constexpr size_t PartCount = 0;

  template <typename F>
  void forEachPart(F f) const {}
  bool matches(mozilla::Span<const uint8_t> stored) const {
    return stored.IsEmpty();
  }
};

// Provides a read only view of an image embedded in the binary.
class AOTImage {
 public:
  // Null when the linked image is empty or invalid.
  static const AOTImage* embedded();

  const AOTImageHeader* header() const {
    return reinterpret_cast<const AOTImageHeader*>(base_);
  }
  const AOTContext& context() const { return header()->context; }
  mozilla::Span<const uint8_t> text() const {
    return {base_ + header()->textOffset, header()->textSize};
  }
  uint32_t artifactCount() const { return header()->artifactCount; }

  AOTBaselineArtifactReader artifactAt(uint32_t index) const {
    MOZ_ASSERT(index < artifactCount());
    return AOTBaselineArtifactReader(manifest() + index, base_,
                                     base_ + header()->textOffset);
  }

  const AOTManifestEntry* manifest() const {
    return reinterpret_cast<const AOTManifestEntry*>(base_ +
                                                     sizeof(AOTImageHeader));
  }

 private:
  static mozilla::Maybe<AOTImage> fromBytes(mozilla::Span<const uint8_t> bytes);

  explicit AOTImage(mozilla::Span<const uint8_t> bytes) : base_(bytes.data()) {}

  const uint8_t* base_;
};

// Borrows CacheIR bytes and field types for recording or installation. The
// compiler's buffers or embedded image must outlive this view.
struct AOTICStubMetadata {
  uint8_t cacheKind = 0;
  bool makesGCCalls = false;
  uint8_t stubDataOffset = 0;
  uint8_t localTracingSlots = 0;
  mozilla::Span<const uint8_t> cacheIRCode;
  mozilla::Span<const uint8_t> fieldTypes;
};

// The script state and warm-up thresholds a baseline function's code embeds.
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
  Vector<int32_t, 8, SystemAllocPolicy> warmUpThresholdDeltas;
  Vector<uint8_t, 32, SystemAllocPolicy> gcThingKinds;
  mozilla::Span<const uint8_t> immutableScriptData;
};

mozilla::Span<const uint8_t> CurrentAOTBuildIdentity();
AOTContext CurrentAOTContext();

}  // namespace js::jit

#endif  // jit_AOTImage_h
