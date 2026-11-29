# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at http://mozilla.org/MPL/2.0/.

import json
import struct


def align_up(value, alignment):
    return (value + alignment - 1) & ~(alignment - 1)


class WireRecord:
    def __init__(self, description):
        self.layout = struct.Struct(description["format"])
        self.names = description["names"]
        self.size = self.layout.size

    def pack_into(self, buffer, offset, **values):
        assert values.keys() == set(self.names)
        self.layout.pack_into(buffer, offset, *(values[name] for name in self.names))

    def unpack_from(self, buffer, offset=0):
        return dict(zip(self.names, self.layout.unpack_from(buffer, offset)))


class AOTImageFormat:
    def __init__(self, description):
        self.__dict__.update(description["constants"])
        records = description["records"]
        self.context = WireRecord(records["AOTContext"])
        self.header = WireRecord(records["AOTImageHeader"])
        self.directory_entry = WireRecord(records["AOTDirectoryEntry"])
        self.blob_header = WireRecord(records["AOTBlobFileHeader"])
        self.link_site = WireRecord(records["AOTLinkSite"])
        self.kind_names = {i: blob["name"] for i, blob in enumerate(description["blobs"])}

    @classmethod
    def load(cls, path):
        with open(path) as stream:
            return cls(json.load(stream))
