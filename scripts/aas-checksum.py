#!/usr/bin/env python3
"""Give a rebuilt AAS file the map checksum of the AAS it replaces.

usage: aas-checksum.py NEW.aas ORIGINAL.aas

bspc works the checksum out differently from the game, which then rejects
the file as out of date; the original AAS has the one the game expects.
Both must be version 5, whose header is obfuscated the same way at the
same offsets, so the raw bytes carry over.
"""
import struct, sys

new, orig = sys.argv[1], open(sys.argv[2], "rb").read()
d = bytearray(open(new, "rb").read())
for f in (d, orig):
    ident, version = struct.unpack_from("<4si", f)
    if ident != b"EAAS" or version != 5:
        sys.exit(f"not a version 5 AAS file: {ident} {version}")
d[8:12] = orig[8:12]
open(new, "wb").write(d)
