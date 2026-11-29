/* -*- Mode: C++; tab-width: 8; indent-tabs-mode: nil; c-basic-offset: 2 -*-
 * vim: set ts=8 sts=2 et sw=2 tw=80:
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

/*
 * Embeds the generated AOT image and exports symbols for its byte range. When
 * no recorded image is available, the build embeds an empty valid image so
 * runtime generation remains available.
 */

// Compiler caches key on the preprocessed source, which never contains the
// embedded bytes, so it has to contain their digest.
#define AOT_IMAGE_DIGEST(digest) asm("# " digest);
#include "jit/aot/AOTImageDigest.inc"
#undef AOT_IMAGE_DIGEST

asm(".pushsection .text.aot,\"ax\",@progbits\n\t"
    ".balign 4096\n\t"
    ".globl aot_image_start\n\t"
    ".type aot_image_start, @object\n"
    "aot_image_start:\n\t"
    ".incbin \"AOTImage.inc\"\n\t"
    ".balign 4096\n\t"
    ".globl aot_image_end\n\t"
    ".type aot_image_end, @object\n"
    "aot_image_end:\n\t"
    ".size aot_image_start, aot_image_end - aot_image_start\n\t"
    ".popsection");
