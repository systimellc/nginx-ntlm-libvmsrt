#!/usr/bin/env python3
#
# Copyright (C) Bruli, 2026
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# check_buffers.py - CODING-STANDARDS.md, rule 21: no pointer arithmetic and
# no indexing outside the accessors of dscacc.h.
#
# This is the check of the repository the coding standards come from
# (test/check_buffers.py there). Here it reads its settings the way the
# other checks do (--config, the section "check_buffers" of
# standards.json), and it can compile a source several times ("variants":
# the nginx module is
# one source with four builds - without SSL, with it, --with-compat only,
# and against the round robin of nginx 1.27.3 and later -, and a raw access
# in a branch of one of them must not hide behind an #if).
#
# clang's -Wunsafe-buffer-usage names every operation that reaches memory
# through a raw address with an offset - p[i], p + n, p++, a subscript of a
# fixed array, even with a constant index. In the product's sources none is
# allowed: every byte, every element and every character is reached through
# its descriptor (rd_*/wr_*, arr_get/arr_put, ch_at/ch_put), whose one
# implementation stands between "#pragma clang unsafe_buffer_usage begin"
# and "end" in the accessor header(s) the program names. This script
#
#   - compiles every C source of the program's directories ("sources") with
#     clang and that warning only, syntax only, once for each of its
#     variants - a source that does not compile fails, because clang says
#     nothing about buffers in a file with errors;
#   - counts the warnings by the file they are in (a header's in the
#     header), each line once;
#   - fails on any warning in the sources that have been brought to the
#     rule ("strict": a directory or a file, each with why), and lists the
#     count of every other source, so that what is left can be seen;
#   - fails where the pragma that switches the warning off appears in any
#     file of the sources or of "context" but the accessors ("accessors",
#     each with why).
#
# What it does not look at: the libraries the project takes from that
# repository (VMSRT, and common/dsc.c with its header) - the allocator and the
# descriptor module are where an address and a length are put together in
# the first place; the repository they come from holds them to its own
# rules. "context" is searched for the pragma only.
#
#   python3 -I standards/test/check_buffers.py --config standards.json
#   (make check-buffers; make check runs it)

import argparse
import os
import re
import shutil
import subprocess
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'tools'))
import standards    # noqa: E402  (the settings loader of the checks)

ap = argparse.ArgumentParser()
ap.add_argument('--config', default='', help='the program\'s standards.json')
ap.add_argument('--list', action='store_true', help='every raw access with its file and line, strict or not')
ARGS = ap.parse_args()

ROOT, CFG = standards.load(ARGS.config, 'check_buffers')

SOURCES = CFG.get('sources', [])
CONTEXT = CFG.get('context', [])
STRICT = standards.reasons(CFG, 'strict', 'check_buffers')
ACCESSORS = standards.reasons(CFG, 'accessors', 'check_buffers')
INCLUDES = CFG.get('includes', [])
VARIANTS = CFG.get('variants', {})
for d in SOURCES + CONTEXT + list(STRICT) + list(ACCESSORS) + INCLUDES + list(VARIANTS):
    if not os.path.exists(os.path.join(ROOT, d)):
        sys.exit('check_buffers: standards.json names %s, which is not in the tree' % d)
for f, sets in VARIANTS.items():
    if not isinstance(sets, list) or not sets or not all(
            isinstance(v, list) and all(isinstance(x, str) for x in v) for v in sets):
        sys.exit('check_buffers: "variants": %s must be a list of lists of compiler flags' % f)

CLANG = shutil.which('clang')
if not CLANG:
    sys.exit('check_buffers: clang is needed (16 or later: -Wunsafe-buffer-usage for C) and is not installed')

CHECK = ['-fsyntax-only', '-ferror-limit=0', '-Wno-everything', '-Wunsafe-buffer-usage']
FLAGS = ['-std=gnu11'] + CHECK + ['-I' + os.path.join(ROOT, d) for d in INCLUDES]
WARN = re.compile(r'^(.*?):(\d+):\d+: warning: unsafe (?:buffer access|pointer arithmetic)')


def rel(p):
    return os.path.relpath(os.path.normpath(os.path.join(ROOT, p)), ROOT).replace(os.sep, '/')


def strict(path):
    """is path in a strict directory, or a strict file?"""
    return any(path == s or path.startswith(s.rstrip('/') + '/') for s in STRICT)


files = []
for d in SOURCES:
    if d.endswith('.c'):
        files.append(d)                  # a single file
    else:
        for name in sorted(os.listdir(os.path.join(ROOT, d))):
            if name.endswith('.c'):
                files.append(d.rstrip('/') + '/' + name)

places = {}
broken = []
compiled = 0
for f in files:
    for extra in VARIANTS.get(f, [[]]):
        r = subprocess.run([CLANG] + FLAGS + extra + [os.path.join(ROOT, f)], capture_output=True, text=True,
                           cwd=ROOT)
        compiled += 1
        if r.returncode != 0:
            broken.append(('%s %s' % (f, ' '.join(extra)), r.stderr.strip().splitlines()[:3]))
            continue
        for line in r.stderr.splitlines():
            m = WARN.match(line)
            if not m:
                continue
            p = rel(m.group(1))
            if p.startswith('../'):
                continue                 # outside the tree (the system's headers)
            places.setdefault(p, set()).add(int(m.group(2)))

# a header's warnings come once from every source that includes it, a
# source's once from every variant: a line counts once
counts = {p: len(v) for p, v in places.items()}
places = {p: sorted(v) for p, v in places.items()}

fails = 0
for f, why in broken:
    print('check_buffers: %s does not compile, so clang reports nothing about it:' % f.strip())
    for w in why:
        print('    ' + w)
    fails += 1

# the pragma that switches the warning off: only in the accessors
pragma = re.compile(r'#\s*pragma\s+clang\s+unsafe_buffer_usage')
for d in [x for x in SOURCES + CONTEXT if not x.endswith('.c')]:
    for name in sorted(os.listdir(os.path.join(ROOT, d))):
        p = d.rstrip('/') + '/' + name
        if not name.endswith(('.c', '.h')) or p in ACCESSORS:
            continue
        with open(os.path.join(ROOT, p), encoding='utf-8', errors='replace') as fh:
            if pragma.search(fh.read()):
                print('check_buffers: %s switches the check off (#pragma clang unsafe_buffer_usage) - only the '
                      'accessors may (standards.json, check_buffers, "accessors")' % p)
                fails += 1

if ARGS.list:
    for p in sorted(places):
        for n in places[p]:
            print('%s:%d' % (p, n))

for p in sorted(counts):
    if strict(p) and p not in ACCESSORS:
        print('check_buffers: %s: %d raw access(es), lines %s - reach the bytes through their descriptor '
              '(dscacc.h)' % (p, counts[p], ', '.join(map(str, places[p][:12]))))
        fails += 1

rest = sorted((p for p in counts if not strict(p) and p not in ACCESSORS), key=lambda p: -counts[p])
if rest:
    print('check_buffers: still to be brought to the rule: %s' %
          ', '.join('%s %d' % (p, counts[p]) for p in rest))
if fails:
    print('check_buffers: %d failure(s)' % fails)
    sys.exit(1)
print('check_buffers: %d sources, %d compilations; no raw access to memory in %s - every byte, element and '
      'character through its descriptor (coding standard 21)' %
      (len(files), compiled, ', '.join(sorted(s for s in STRICT if s not in ACCESSORS))))
