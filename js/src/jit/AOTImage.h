/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef jit_AOTImage_h
#define jit_AOTImage_h

#ifdef ENABLE_JS_AOT

#  include "mozilla/Assertions.h"
#  include "mozilla/Maybe.h"
#  include "mozilla/Span.h"

#  include <algorithm>
#  include <array>
#  include <cstdint>
#  include <cstring>
#  include <type_traits>

#  include "jit/AOTImageFormatGenerated.h"
#  include "js/AllocPolicy.h"
#  include "js/Vector.h"
#  include "util/Memory.h"

namespace js::jit {

// [SMDOC] AOT Image
// =================
//
// An AOT image is a flat binary produced at build time and mapped when the
// process starts. It contains a header, a build identity, an artifact
// directory, serialized metadata, padding, and a page aligned code segment.
//
//   +---------------------------------------------------+
//   | AOTImageHeader     (fixed layout, HeaderSize)     |
//   +---------------------------------------------------+
//   | BuildIdentity bytes  (header.buildIdentitySize)   |
//   +---------------------------------------------------+
//   | AOTDirectoryEntry[header.blobCount]               |
//   +---------------------------------------------------+
//   | Per-blob { key, metadata, link sites } sections   |
//   +---------------------------------------------------+
//   | [padding to page alignment]                       |
//   +---------------------------------------------------+
//   | Text segment  (concatenated code, page-aligned)   |
//   +---------------------------------------------------+
//
// Each artifact contains the metadata required to reconstruct its runtime
// object. A shared schema defines the serialized layout used by readers and
// writers.
//
// The loader validates the header and build identity before exposing artifacts.
// The builder emits a finalized image from recorded artifacts.

// Views one artifact's key, metadata, link sites and code. Each section after
// the key starts at the next aligned offset.
class AOTBlobReader {
  friend class AOTImage;

  AOTBlobReader(const AOTDirectoryEntry* entry, const uint8_t* imageBase,
                const uint8_t* textBase)
      : entry_(entry),
        data_(imageBase + entry->dataOffset),
        code_(textBase + entry->textOffset, entry->textSize) {}

 public:
  AOTBlobKind kind() const { return AOTBlobKind(entry_->kind); }
  const AOTDirectoryEntry* entry() const { return entry_; }
  mozilla::Span<const uint8_t> key() const { return {data_, entry_->keySize}; }
  mozilla::Span<const uint8_t> metadata() const {
    return {data_ + MetadataOffset(*entry_), entry_->metadataSize};
  }
  mozilla::Span<const AOTLinkSite> linkSites() const {
    auto* sites =
        reinterpret_cast<const AOTLinkSite*>(data_ + LinkSitesOffset(*entry_));
    return {sites, entry_->linkSiteCount};
  }
  mozilla::Span<const uint8_t> code() const { return code_; }

  static uint64_t MetadataOffset(const AOTDirectoryEntry& entry) {
    return AlignBytes(uint64_t(entry.keySize), image::Alignment);
  }
  static uint64_t LinkSitesOffset(const AOTDirectoryEntry& entry) {
    return MetadataOffset(entry) +
           AlignBytes(uint64_t(entry.metadataSize), image::Alignment);
  }
  static uint64_t DataSize(const AOTDirectoryEntry& entry) {
    return LinkSitesOffset(entry) +
           uint64_t(entry.linkSiteCount) * sizeof(AOTLinkSite);
  }

 private:
  const AOTDirectoryEntry* entry_;
  const uint8_t* data_;
  mozilla::Span<const uint8_t> code_;
};

// Reads one serialized record: a fixed fields POD followed by its arrays.
class AOTRecordReader {
 public:
  explicit AOTRecordReader(mozilla::Span<const uint8_t> bytes)
      : cursor_(bytes.data()), end_(bytes.data() + bytes.size()) {}

  template <typename T>
  [[nodiscard]] bool readFields(T* out) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (sizeof(T) > size_t(end_ - cursor_)) {
      return false;
    }
    memcpy(out, cursor_, sizeof(T));
    cursor_ += sizeof(T);
    return true;
  }

  template <typename T>
  [[nodiscard]] bool readArray(uint32_t count, mozilla::Span<const T>* out) {
    static_assert(std::is_trivially_copyable_v<T>);
    if (count > size_t(end_ - cursor_) / sizeof(T)) {
      return false;
    }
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
  mozilla::Span<const uint8_t> buildIdentity() const {
    return {base_ + header()->buildIdentityOffset, header()->buildIdentitySize};
  }
  mozilla::Span<const uint8_t> text() const {
    return {base_ + header()->textOffset, header()->textSize};
  }
  uint32_t blobCount() const { return header()->blobCount; }

  AOTBlobReader blobAt(uint32_t index) const {
    MOZ_ASSERT(index < blobCount());
    return AOTBlobReader(directory() + index, base_,
                         base_ + header()->textOffset);
  }

  const AOTDirectoryEntry* directory() const {
    return reinterpret_cast<const AOTDirectoryEntry*>(
        base_ + header()->directoryOffset);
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

#endif  // ENABLE_JS_AOT

#endif  // jit_AOTImage_h
