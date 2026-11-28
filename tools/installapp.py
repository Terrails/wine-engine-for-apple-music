#!/usr/bin/env python3
# SPDX-License-Identifier: LGPL-2.1-or-later
"""Copy an unpacked app package into the app folder, as Windows would install it.

usage: installapp.py <stage dir> <out dir>

unzip keeps the package's file names percent-encoded (ColorSync.resources/Profiles/Black%20&%20White.icc,
MetadataBadge_HDR10%2B.svg); the app looks for the decoded names. This copies the stage with every
name decoded and leaves out [Content_Types].xml (zip packaging, not part of an install). <out dir> must
not exist: setup-prefix.sh builds it next to the app folder and then swaps it in. The stage is not
changed.
"""
import os
import shutil
import sys
from urllib.parse import unquote


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__.strip().splitlines()[2])
    stage, out = sys.argv[1], sys.argv[2]
    if not os.path.isdir(stage):
        sys.exit(f'{stage}: not a directory')
    if os.path.lexists(out):
        sys.exit(f'{out}: exists')

    plan = {}                      # decoded relative path -> source path
    for dirpath, dirnames, filenames in os.walk(stage):
        rel_dir = os.path.relpath(dirpath, stage)
        for name in dirnames + filenames:
            rel = name if rel_dir == '.' else os.path.join(rel_dir, name)
            if rel == '[Content_Types].xml':
                continue
            parts = [unquote(p) for p in rel.split(os.sep)]
            if any(p in ('', '.', '..') or '/' in p or '\\' in p or '\0' in p for p in parts):
                sys.exit(f'{rel}: unusable decoded name')
            dst = os.sep.join(parts)
            if dst in plan:
                sys.exit(f'{rel}: decodes to the same path as {os.path.relpath(plan[dst], stage)}')
            plan[dst] = os.path.join(stage, rel)

    os.makedirs(out)
    try:
        for dst, src in sorted(plan.items()):
            target = os.path.join(out, dst)
            if os.path.isdir(src) and not os.path.islink(src):
                os.makedirs(target, exist_ok=True)
            else:
                os.makedirs(os.path.dirname(target), exist_ok=True)
                shutil.copy2(src, target)
    except BaseException:
        shutil.rmtree(out, ignore_errors=True)
        raise
    files = sum(1 for s in plan.values() if not os.path.isdir(s))
    print(f'{out}: {files} files', file=sys.stderr)


if __name__ == '__main__':
    main()
