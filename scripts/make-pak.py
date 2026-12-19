#!/usr/bin/env python3
"""Merge game data into one pak for embedding in the executable.

usage: make-pak.py OUT.pk3 SOURCE...

Each SOURCE is a .pk3/.zip, a directory, or DEST=FILE to add one file
under the name DEST. Sources are listed highest priority first: when two
contain the same path (compared case-insensitively, as the game does),
the first one wins. Members of existing paks are copied without
recompressing them, and QVM bytecode is dropped since the build
carries native modules.
"""

import os
import struct
import sys
import time
import zipfile
import zlib

SKIP_SUFFIXES = (".qvm",)


class Writer:
    def __init__(self, path):
        self.f = open(path, "wb")
        self.central = []
        self.seen = set()

    def wants(self, name):
        key = name.lower()
        if key in self.seen or name.endswith("/") or key.endswith(SKIP_SUFFIXES):
            return False
        self.seen.add(key)
        return True

    def add_raw(self, name, method, flags, dostime, dosdate, crc, csize, usize, data):
        bname = name.encode("utf-8" if flags & 0x800 else "cp437")
        offset = self.f.tell()
        self.f.write(struct.pack("<IHHHHHIIIHH", 0x04034B50, 20, flags, method,
                                 dostime, dosdate, crc, csize, usize, len(bname), 0))
        self.f.write(bname)
        self.f.write(data)
        self.central.append((bname, method, flags, dostime, dosdate, crc, csize, usize, offset))

    def add_bytes(self, name, data, mtime):
        t = time.localtime(mtime)
        dostime = (t.tm_hour << 11) | (t.tm_min << 5) | (t.tm_sec // 2)
        dosdate = (max(t.tm_year - 1980, 0) << 9) | (t.tm_mon << 5) | t.tm_mday
        comp = zlib.compressobj(9, zlib.DEFLATED, -15)
        packed = comp.compress(data) + comp.flush()
        if len(packed) < len(data):
            method = 8
        else:
            method, packed = 0, data
        self.add_raw(name, method, 0, dostime, dosdate, zlib.crc32(data) & 0xFFFFFFFF,
                     len(packed), len(data), packed)

    def add_zip(self, path):
        with zipfile.ZipFile(path) as z, open(path, "rb") as raw:
            for info in z.infolist():
                if not self.wants(info.filename):
                    continue
                if info.compress_type not in (0, 8):
                    raise SystemExit(f"{path}: {info.filename}: unsupported compression")
                raw.seek(info.header_offset)
                hdr = raw.read(30)
                nlen, xlen = struct.unpack("<HH", hdr[26:30])
                raw.seek(info.header_offset + 30 + nlen + xlen)
                data = raw.read(info.compress_size)
                dosdate = ((info.date_time[0] - 1980) << 9) | (info.date_time[1] << 5) | info.date_time[2]
                dostime = (info.date_time[3] << 11) | (info.date_time[4] << 5) | (info.date_time[5] // 2)
                # sizes are known now, so no trailing data descriptor
                flags = info.flag_bits & 0x800
                self.add_raw(info.filename, info.compress_type, flags, dostime, dosdate,
                             info.CRC, info.compress_size, info.file_size, data)

    def add_file(self, name, path):
        if self.wants(name):
            with open(path, "rb") as f:
                self.add_bytes(name, f.read(), os.path.getmtime(path))

    def add_dir(self, root):
        for dirpath, dirnames, filenames in os.walk(root):
            dirnames.sort()
            for fn in sorted(filenames):
                path = os.path.join(dirpath, fn)
                self.add_file(os.path.relpath(path, root).replace(os.sep, "/"), path)

    def close(self):
        start = self.f.tell()
        for bname, method, flags, dostime, dosdate, crc, csize, usize, offset in self.central:
            self.f.write(struct.pack("<IHHHHHHIIIHHHHHII", 0x02014B50, 20, 20, flags, method,
                                     dostime, dosdate, crc, csize, usize, len(bname),
                                     0, 0, 0, 0, 0, offset))
            self.f.write(bname)
        size = self.f.tell() - start
        n = len(self.central)
        if n > 0xFFFF or self.f.tell() > 0xFFFFFFFF:
            raise SystemExit("pak too big for a plain zip")
        self.f.write(struct.pack("<IHHHHIIH", 0x06054B50, 0, 0, n, n, size, start, 0))
        self.f.close()


def main():
    if len(sys.argv) < 3:
        raise SystemExit(__doc__)
    w = Writer(sys.argv[1])
    for src in sys.argv[2:]:
        if "=" in src:
            name, path = src.split("=", 1)
            w.add_file(name, path)
        elif os.path.isdir(src):
            w.add_dir(src)
        else:
            w.add_zip(src)
    w.close()
    print(f"{sys.argv[1]}: {len(w.central)} files")


if __name__ == "__main__":
    main()
