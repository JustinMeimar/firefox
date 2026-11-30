#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.

# Combines recorded artifacts into one image.

import argparse
import sys
from pathlib import Path

from AOTImageFormat import AOTImageFormat, align_up

# Beside the build's generated image files, which copy from here when present.
PACKED_DIR = "packed"


# A corpus or build the user can fix. Anything the recorder of the same build
# guarantees is asserted instead.
class AmberMonkeyError(Exception):
    pass


class RecordedArtifact:
    def __init__(self, path, format):
        with open(path, "rb") as f:
            data = f.read()
        header = format.artifact_header.unpack_from(data)
        if header["magic"] != format.ARTIFACT_FILE_MAGIC or header["version"] != format.VERSION:
            raise AmberMonkeyError(f"{path}: artifact format differs from this build; re-record the corpus")
        self.kind = header["kind"]
        self.probe_hash = header["probeHash"]
        self.identity_hash = header["identityHash"]
        self.build_identity = header["buildIdentity"]
        self.context = header["context"]
        p = format.artifact_header.size
        self.key = data[p : p + header["keySize"]]
        p += header["keySize"]
        self.metadata = data[p : p + header["metadataSize"]]
        p += header["metadataSize"]
        self.code = data[p : p + header["codeSize"]]
        assert p + header["codeSize"] == len(data), path
        self.source = path


def iter_corpus(record_dir, format):
    record_dir = Path(record_dir)
    if not record_dir.is_dir():
        raise AmberMonkeyError(f"Corpus directory does not exist: {record_dir}")
    return (RecordedArtifact(path, format) for path in sorted(record_dir.glob("*.aotb")))


def pack(artifacts, build_identities, out_path, format):
    identities = []
    for path in build_identities:
        with open(path, "rb") as stream:
            identities.append(stream.read())
    if not identities:
        raise AmberMonkeyError("A destination build identity is required; build stage 1 first")
    assert all(len(value) == format.BUILD_IDENTITY_SIZE for value in identities)
    build_identity = artifacts[0].build_identity if artifacts else identities[0]
    if build_identity not in identities:
        raise AmberMonkeyError("Corpus belongs to another build; re-record with this build")
    context = artifacts[0].context if artifacts else bytes(format.context.size)
    unique = {}
    for artifact in artifacts:
        if artifact.build_identity != build_identity:
            raise AmberMonkeyError(f"{artifact.source}: recorded by another build")
        if artifact.context != context:
            raise AmberMonkeyError(f"{artifact.source}: recorded under different JIT options")
        previous = unique.setdefault((artifact.kind, artifact.identity_hash), artifact)
        assert previous.code == artifact.code and previous.metadata == artifact.metadata, artifact.source
    artifacts = sorted(unique.values(), key=lambda artifact: (artifact.kind, artifact.identity_hash))

    buf = build_image(artifacts, build_identity, context, format)
    Path(out_path).write_bytes(buf)

    text_size = format.header.unpack_from(buf)["textSize"]
    print(
        f"packed {len(artifacts)} artifact(s) into {out_path} "
        f"({len(buf)} bytes, text {text_size} bytes)"
    )


# The C++ reader is AOTImage, which documents the layout.
def build_image(artifacts, build_identity, context, format):
    assert len(build_identity) == format.BUILD_IDENTITY_SIZE
    assert format.header.size % format.ALIGNMENT == 0
    manifest_offset = format.header.size
    data_start = align_up(manifest_offset + format.manifest_entry.size * len(artifacts), format.ALIGNMENT)

    entries = []
    cursor = data_start
    text_cursor = 0
    for artifact in artifacts:
        text_cursor = align_up(text_cursor, format.CODE_ALIGNMENT)
        e = {
            "kind": artifact.kind,
            "probeHash": artifact.probe_hash,
            "identityHash": artifact.identity_hash,
            "dataOffset": cursor,
            "keySize": len(artifact.key),
            "metadataSize": len(artifact.metadata),
            "textOffset": text_cursor,
            "textSize": len(artifact.code),
        }
        cursor = align_up(
            cursor
            + align_up(len(artifact.key), format.ALIGNMENT)
            + len(artifact.metadata),
            format.ALIGNMENT,
        )
        text_cursor += len(artifact.code)
        entries.append(e)

    data_end = cursor
    text_offset = align_up(data_end, format.TEXT_ALIGNMENT)
    text_size = align_up(text_cursor, format.CODE_ALIGNMENT)

    buf = bytearray(text_offset + text_size)

    format.header.pack_into(
        buf, 0,
        magic=format.IMAGE_MAGIC,
        version=format.VERSION,
        artifactCount=len(artifacts),
        textOffset=text_offset,
        textSize=text_size,
        buildIdentity=build_identity,
        context=context,
    )

    for i, e in enumerate(entries):
        format.manifest_entry.pack_into(
            buf, manifest_offset + i * format.manifest_entry.size, **e
        )
        artifact = artifacts[i]
        p = e["dataOffset"]
        buf[p : p + len(artifact.key)] = artifact.key
        p += align_up(len(artifact.key), format.ALIGNMENT)
        buf[p : p + len(artifact.metadata)] = artifact.metadata
        t = text_offset + e["textOffset"]
        buf[t : t + e["textSize"]] = artifact.code

    return buf


def read_image(data, format):
    header = format.header.unpack_from(data)
    assert header["magic"] == format.IMAGE_MAGIC and header["version"] == format.VERSION
    assert header["textOffset"] + header["textSize"] == len(data)
    entries = [
        format.manifest_entry.unpack_from(data, format.header.size + i * format.manifest_entry.size)
        for i in range(header["artifactCount"])
    ]
    return header, entries


def main(argv):
    p = argparse.ArgumentParser(description="Pack .aotb files into AOTImage.bin")
    p.add_argument("--format", required=True, help="Build-generated AOTImageFormat.inc")
    p.add_argument("record_dir", help="Directory of .aotb files")
    p.add_argument("out", help="Output AOTImage.bin path")
    p.add_argument(
        "--build-identity", action="append", required=True,
        help="Destination native build identity (repeat for multiple link targets)",
    )
    args = p.parse_args(argv)
    format = AOTImageFormat.load(args.format)
    pack(
        list(iter_corpus(args.record_dir, format)),
        args.build_identity,
        args.out,
        format,
    )


if __name__ == "__main__":
    main(sys.argv[1:])
