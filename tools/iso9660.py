#!/usr/bin/env python3
"""Extract a PS2 DVD image's ISO 9660 file tree (stdlib only).

./celosia extract uses bsdtar when it's there; this is the fallback for a Linux box without libarchive-tools.

    python3 tools/iso9660.py <image.iso> <out dir>       extract every file
    python3 tools/iso9660.py <image.iso> --cat SYSTEM.CNF  print one root file
"""
import os
import struct
import sys

SECTOR = 2048


def read_dir(f, lba, size):
    """Yields (name, lba, size, is_dir) for one directory extent."""
    f.seek(lba * SECTOR)
    data = f.read(size)
    pos = 0
    while pos < len(data):
        n = data[pos]
        if n == 0:  # records never cross a sector: skip to the next one
            pos = (pos // SECTOR + 1) * SECTOR
            continue
        rec = data[pos:pos + n]
        ext, length = struct.unpack_from('<I', rec, 2)[0], struct.unpack_from('<I', rec, 10)[0]
        flags, nlen = rec[25], rec[32]
        name = rec[33:33 + nlen]
        pos += n
        if name in (b'\x00', b'\x01'):
            continue
        name = name.decode('ascii', 'replace').split(';')[0]
        yield name, ext, length, bool(flags & 2)


def root(f):
    f.seek(16 * SECTOR)
    pvd = f.read(SECTOR)
    if pvd[1:6] != b'CD001':
        sys.exit('not an ISO 9660 image')
    rec = pvd[156:156 + 34]
    return struct.unpack_from('<I', rec, 2)[0], struct.unpack_from('<I', rec, 10)[0]


def extract(f, lba, size, out):
    os.makedirs(out, exist_ok=True)
    for name, ext, length, is_dir in read_dir(f, lba, size):
        path = os.path.join(out, name)
        if is_dir:
            extract(f, ext, length, path)
            continue
        f.seek(ext * SECTOR)
        with open(path, 'wb') as o:
            left = length
            while left:
                chunk = f.read(min(left, 8 << 20))
                if not chunk:
                    sys.exit(f'{name}: image ends early')
                o.write(chunk)
                left -= len(chunk)


def main():
    if len(sys.argv) != 3 and not (len(sys.argv) == 4 and sys.argv[2] == '--cat'):
        sys.exit(__doc__)
    with open(sys.argv[1], 'rb') as f:
        lba, size = root(f)
        if sys.argv[2] == '--cat':
            for name, ext, length, is_dir in read_dir(f, lba, size):
                if name.upper() == sys.argv[3].upper() and not is_dir:
                    f.seek(ext * SECTOR)
                    sys.stdout.buffer.write(f.read(length))
                    return
            sys.exit(f'{sys.argv[3]} not in the root directory')
        extract(f, lba, size, sys.argv[2])


if __name__ == '__main__':
    main()
