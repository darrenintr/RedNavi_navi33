#!/usr/bin/env python3
"""Rebuild the hunks of the patch that carry the copies of the files of the RedNavi project.

The patch (mesa-bridge/patches/0001-radv-darwin-iokit.patch) carries the bridge and the headers of this
project inside the Mesa tree. The tree is the source of truth for those copies: this script writes them back
into the patch, so that the patch and the tree never drift apart. A hunk that adds a whole file
(@@ -0,0 +1,N @@) is rewritten from the file of the tree; the other hunks (the changes to the files of Mesa
itself) are left alone.

The tree is where the patch is applied and built. Its path is an argument, the patch is the one of this
repository.

    python3 mesa-bridge/refresh_patch.py [tree]
"""
import os, re, sys

PATCH = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'patches', '0001-radv-darwin-iokit.patch')
NL = chr(10)

tree = sys.argv[1] if len(sys.argv) > 1 else '/Users/Shared/rednavi-air/mesa-src/mesa-bd830ce2ee'
lines = open(PATCH, errors='replace').read().split(NL)

# The blocks of the patch: where each one starts and where it ends.
starts = [i for i, l in enumerate(lines) if l.startswith('diff --git ')]
blocks = []
for k, start in enumerate(starts):
    m = re.match(r'diff --git a/(\S+) b/(\S+)', lines[start])
    end = starts[k + 1] if k + 1 < len(starts) else len(lines)
    blocks.append((start, end, m.group(1) if m else None))

# The copy of the bridge in the tree carries the glue of Mesa: the two queries that ac_gpu_info.h needs and RADV links against. The standalone
# copy of the repository builds without a Mesa tree and has no such glue, so the two copies differ by these lines on purpose. The tree is what the
# ICD is built from, so a copy without the glue builds an ICD that the loader refuses (the symbol is not in the library).
REQUIRED = {
    'src/amd/common/apple/ac_apple_iokit.c': ('#include "ac_gpu_info.h"', 'ac_drm_query_has_vm_always_valid', 'ac_drm_query_pci_bus_info'),
}

refreshed = 0
# From the last block to the first: a body that changes length moves the blocks after it, and their indices are already known.
for start, end, path in reversed(blocks):
    if not path or not path.startswith('src/amd/common/apple/'):
        continue
    src = os.path.join(tree, path)
    if not os.path.isfile(src):
        continue
    hunk = None
    for i in range(start, end):
        if lines[i].startswith('@@'):
            hunk = i
            break
    if hunk is None:
        continue
    m = re.match(r'(@@ -0,0 \+1,)(\d+)( @@.*)', lines[hunk])
    if not m:
        continue                                    # not a whole file: a change to a file of Mesa itself
    text = open(src, errors='replace').read()
    missing = [m for m in REQUIRED.get(path, ()) if m not in text]
    if missing:
        print(f'FAIL: {path} does not carry {missing}: the copy of the tree is not the one the build needs')
        sys.exit(1)
    body = text.split(NL)
    if body and body[-1] == '':
        body.pop()
    body = ['+' + l for l in body]
    lines[hunk] = m.group(1) + str(len(body)) + m.group(3)
    lines[hunk + 1:end] = body
    refreshed += 1
    print(f'{path}: {m.group(2)} -> {len(body)} lines')

open(PATCH, 'w').write(NL.join(lines))
print(f'the patch is rewritten, {refreshed} copies refreshed')