#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.

# Supplies the image the build embeds: the packed one when mach ambermonkey
# pack has written it, otherwise an empty image, which makes the runtime
# generate code normally.

from pathlib import Path

from AOTImageFormat import AOTImageFormat
from PackAOTImage import PACKED_DIR, build_image, encode_relocs


def empty_image(format):
    buf, _ = build_image([], bytes(format.BUILD_IDENTITY_SIZE), bytes(format.context.size), format)
    return buf


# Depending on the directory as well as the file reruns this when pack first
# creates the file.
def select(output, empty):
    packed_dir = Path(output.name).resolve().parent / PACKED_DIR
    packed_dir.mkdir(exist_ok=True)
    packed = packed_dir / Path(output.name).name
    if packed.is_file():
        output.write(packed.read_bytes())
        return {str(packed_dir), str(packed)}
    output.write(empty())
    return {str(packed_dir)}


def main(output, format_path):
    return select(output, lambda: empty_image(AOTImageFormat.load(format_path)))


# A zero slot table hash tells the shim there is nothing to check.
def main_relocs(output, format_path):
    format = AOTImageFormat.load(format_path)
    return select(output, lambda: encode_relocs(empty_image(format), [], 0, format))
