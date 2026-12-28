#!/usr/bin/env python3
# Copyright (C) Bruli, 2026
#
# This library is free software; you can redistribute it and/or
# modify it under the terms of the GNU Lesser General Public
# License as published by the Free Software Foundation; either
# version 2.1 of the License, or (at your option) any later version.
#
# This library is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
# Lesser General Public License for more details.
#
# You should have received a copy of the GNU Lesser General Public
# License along with this library; if not, see
# <https://www.gnu.org/licenses/>.
#
# SPDX-License-Identifier: LGPL-2.1-or-later

# Checks that objects call nothing of the C library but what is listed,
# with the reason it is there - and, for a linked module, that it takes
# nothing at all from outside itself but what is listed.
#
# The rule (common/dsc.h, "Memory"): the program's memory comes from
# vmsrt - LIB$GET_VM and its zones, STR$ strings, LIB$MOVC5 and
# LIB$MOVC5_64 for copies -
# and the C library is not used for memory or strings at all. Before
# 0.30.550 the checks had a list of names that must not appear (memcpy,
# malloc, strlen ...). A list of what is forbidden only catches what
# somebody thought of: qsort allocates, so do fopen, strdup's relatives,
# the printf family with some formats, getaddrinfo, opendir; strtol and
# getenv have their own surprises. So this is the other way round: every
# function of the C library is forbidden - every name the C library
# exports - except the listed few. A call to anything else fails
# the check with the name of the object and of the function, also one
# that nobody has thought of yet.
#
# The lists are files, one for each owner of code, each line a name and
# its reason:
#
#   nginx/calls.txt        the nginx module
#   common/calls.txt       the descriptor module, dsc.c (its fault report)
#   vmsrt/calls.txt        VMSRT
#   vmsrt/toolchain.txt    what compiler and linker add by themselves
#
# An object is checked against its owner's list and the toolchain's, so
# that the module cannot use a call only VMSRT has a reason for.
#
# vmsrt is held to the rule like everything else: its diagnostics - the
# message about a damaged block, the zone's statistics - are put together
# by its own routines, and no formatting, parsing or lookup routine of the
# C library is on its list.
#
# What is not a C library function is not looked at in the check of
# objects: vmsrt's routines and the product's own. (The system calls are
# reached through the C library, hence their names in the lists.) Memory
# that the operating system or another library allocates for the program
# is accounted for where it is received (dsc.h, "Memory", lists the
# places).
#
#   check_calls.py --names FILE [--nm NM] --extra LIST [--extra LIST ...] object...
#
# FILE has the C library's function names, one per line (made by the
# Makefile). Each LIST adds allowed calls with their reasons: "name
# reason", one per line, # for comments. Exit status 1 if an object calls
# one that is not allowed, or if a LIST names one without a reason.
#
#   check_calls.py --linked --ours PREFIX [--ours PREFIX ...] --extra LIST ... module.so
#
# The module as it was linked: every name it takes from outside itself -
# not only the C library's: the compiler's run time and the loader's too -
# must be on a LIST, or begin with a PREFIX (ngx_: nginx's own functions,
# which the module is written against). This is the check that sees what
# the whole of the linked code calls, whoever wrote the source: checks of
# single objects pass while the linked module imports a routine from a
# source no check looks at.
#
# This is the check of the repository the coding standards come from
# (base/test/check_calls.py there). Here the allowed calls of the base
# library are a file (common/calls.txt), so that the build of the module
# can read the same lines without Python, and the check has the mode
# --linked.
import argparse, subprocess, sys


def c_library_names(path):
    names = set()
    with open(path, encoding="utf-8", errors="replace") as f:
        for line in f:
            n = line.strip().split("@")[0]
            if n:
                names.add(n)
    return names


def undefined(nm, obj, dynamic):
    # an object: its undefined symbols; a linked module: its undefined
    # dynamic symbols, the ones the loader has to find elsewhere
    cmd = [nm, "-D", "--undefined-only", obj] if dynamic else [nm, "-u", obj]
    out = subprocess.run(cmd, capture_output=True, text=True)
    if out.returncode != 0:
        raise SystemExit("check_calls: %s failed: %s" % (" ".join(cmd), out.stderr.strip()))
    for line in out.stdout.splitlines():
        parts = line.split()
        if not parts:
            continue
        # a versioned name of a shared object: recv@GLIBC_2.2.5
        yield parts[-1].split("@")[0]


def read_lists(paths):
    allowed = {}
    for path in paths:
        with open(path, encoding="utf-8") as f:
            for line in f:
                line = line.split("#", 1)[0].strip()
                if not line:
                    continue
                parts = line.split(None, 1)
                if len(parts) != 2:
                    raise SystemExit("check_calls: %s: %s has no reason" % (path, parts[0]))
                allowed[parts[0]] = parts[1]
    if not allowed:
        # no list at all would forbid everything by accident - or, read
        # the other way round by a later change, allow everything
        raise SystemExit("check_calls: no allowed call in %s - not a list" % ", ".join(paths))
    return allowed


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--names", help="the C library's function names, one per line (not with --linked)")
    ap.add_argument("--nm", default="nm")
    ap.add_argument("--extra", action="append", required=True,
                    help="a list of allowed calls, each with its reason; may be given more than once")
    ap.add_argument("--linked", action="store_true",
                    help="the objects are linked modules: every name taken from outside must be listed")
    ap.add_argument("--ours", action="append", default=[],
                    help="with --linked: a prefix of names that are the host program's own (ngx_)")
    ap.add_argument("objects", nargs="+")
    a = ap.parse_args()
    allowed = read_lists(a.extra)
    bad, used = [], {}
    if a.linked:
        for obj in a.objects:
            n = 0
            for name in undefined(a.nm, obj, True):
                n += 1
                if any(name.startswith(p) for p in a.ours):
                    continue
                if name in allowed:
                    used.setdefault(name, set()).add(obj.rsplit("/", 1)[-1])
                else:
                    bad.append((obj, name))
            if n == 0:
                # a module that takes nothing from outside is not a module
                # of nginx: nm looked at the wrong file, or at none
                raise SystemExit("check_calls: %s has no undefined dynamic symbol - not a linked module" % obj)
        for obj, name in bad:
            print("check_calls: %s takes %s from outside, which is on no list "
                  "(nginx/calls.txt, common/calls.txt, vmsrt/calls.txt, vmsrt/toolchain.txt)" % (obj, name))
        if bad:
            return 1
        print("check_calls: %d linked module(s) take from outside, beside the host's own (%s), only %s" %
              (len(a.objects), ", ".join(a.ours) if a.ours else "none", ", ".join(sorted(used))))
        return 0
    if not a.names:
        raise SystemExit("check_calls: --names FILE is needed for the check of objects")
    clib = c_library_names(a.names)
    if len(clib) < 500:
        # a list that short is not the C library's: the check would pass
        # for the wrong reason
        raise SystemExit("check_calls: only %d names in %s - not a C library's list" % (len(clib), a.names))
    for obj in a.objects:
        for name in undefined(a.nm, obj, False):
            if name in clib:
                if name in allowed:
                    used.setdefault(name, set()).add(obj.rsplit("/", 1)[-1])
                else:
                    bad.append((obj, name))
    for obj, name in bad:
        print("check_calls: %s calls %s of the C library, which is not on its list "
              "(%s; dsc.h \"Memory\")" % (obj, name, ", ".join(a.extra)))
    if bad:
        return 1
    print("check_calls: %d objects call of the C library only %s" %
          (len(a.objects), ", ".join(sorted(used)) if used else "nothing"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
