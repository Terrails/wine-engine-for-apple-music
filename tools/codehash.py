#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Hash the engine-relevant code of an unpacked app package, ignoring signatures.

usage: codehash.py <stage dir>

One line per PE image (every .dll and .exe except AppleMusic.exe, which the engine never runs) and
per .winmd: "<sha256> <relative path>", sorted by path. For a PE the hash covers the section names
and section data only, so a re-signed package (different PE checksum, certificate table, timestamp
fields) with the same code gives the same lines. A .winmd is hashed whole. The result for the tested
build is tools/known-build.txt; setup-prefix.sh accepts a package whose output equals it.
"""
import hashlib
import os
import sys

import pefile

SKIP = {'applemusic.exe'}


def pe_hash(path):
    pe = pefile.PE(path, fast_load=True)
    h = hashlib.sha256()
    for s in pe.sections:
        h.update(s.Name.rstrip(b'\0') + b'\0')
        h.update(s.get_data())
    pe.close()
    return h.hexdigest()


def main():
    if len(sys.argv) != 2 or not os.path.isdir(sys.argv[1]):
        sys.exit(__doc__.strip().splitlines()[2])
    root = sys.argv[1]
    lines = []
    for dirpath, _, files in os.walk(root):
        for f in files:
            low = f.lower()
            if low in SKIP or not low.endswith(('.dll', '.exe', '.winmd')):
                continue
            path = os.path.join(dirpath, f)
            rel = os.path.relpath(path, root).replace(os.sep, '/')
            if low.endswith('.winmd'):
                digest = hashlib.sha256(open(path, 'rb').read()).hexdigest()
            else:
                try:
                    digest = pe_hash(path)
                except pefile.PEFormatError:
                    digest = 'not-a-pe-' + hashlib.sha256(open(path, 'rb').read()).hexdigest()
            lines.append((rel, f'{digest} {rel}'))
    for _, line in sorted(lines):
        print(line)


if __name__ == '__main__':
    main()
