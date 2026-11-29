#!/usr/bin/env python3
# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.

# Supplies the image the build embeds: the packed one when mach ambermonkey
# pack has written it, otherwise an empty image, which makes the runtime
# generate code normally.

import hashlib
from pathlib import Path

from AOTImageFormat import AOTImageFormat
from PackAOTImage import PACKED_DIR, build_image


def empty_image(format):
    return build_image([], bytes(format.BUILD_IDENTITY_SIZE), bytes(format.context.size), format)


# Depending on the directory as well as the file reruns this when pack first
# creates the file.
def select(output, format_path):
    packed_dir = Path(output.name).resolve().parent / PACKED_DIR
    packed_dir.mkdir(exist_ok=True)
    packed = packed_dir / "AOTImage.inc"
    if packed.is_file():
        return packed.read_bytes(), {str(packed_dir), str(packed)}
    return empty_image(AOTImageFormat.load(format_path)), {str(packed_dir)}


def main(output, format_path):
    image, deps = select(output, format_path)
    output.write(image)
    return deps


# Compiler caches key on the preprocessed shim, which never contains the
# embedded bytes, so it has to contain their digest.
def main_digest(output, format_path):
    image, deps = select(output, format_path)
    output.write(f'AOT_IMAGE_DIGEST("{hashlib.sha256(image).hexdigest()}")\n'.encode())
    return deps

