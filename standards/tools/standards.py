# Copyright (C) Bruli, 2026
# SPDX-License-Identifier: LGPL-2.1-or-later
#
# standards.py - the settings of the coding-standard checks for one program
#
# The checks of the coding standards - tools/fnheader.py, test/check_dsc.py,
# test/check_jumps.py and test/check_buffers.py - are the same for every
# program they check. What differs from one program to the other is not how
# a rule is checked but where: which
# directories are the program's own, which are the library it builds on,
# which functions are the fault report, which sources are held to the whole
# of rule 17, and which exceptions a program has with their reasons. That
# is data, and it is kept with the program it describes: a file
# standards.json at the root of the program's tree. Every path in it is
# relative to the directory the file is in.
#
# JSON, not a module of Python: the settings are read, never run. A tool
# is told which file to read with --config (the Makefile names the one at
# the root of the project); without it, a tool looks for a standards.json
# beside the directory this file is in, which this project does not have.
#
# A list of exceptions is an object whose keys are the names and whose
# values say why, so that no exception stands without its reason; a name
# allowed only in some files says which (see the tools).
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
BASE_CONFIG = os.path.join(os.path.dirname(HERE), 'standards.json')


def load(path, tool):
    """the root of the tree and the settings of one tool, from the file at
    path (the base library's own if path is empty)"""
    path = os.path.abspath(path or BASE_CONFIG)
    try:
        with open(path, encoding='utf-8') as f:
            cfg = json.load(f)
    except (OSError, ValueError) as e:
        sys.exit('%s: cannot read the settings %s: %s' % (tool, path, e))
    if not isinstance(cfg, dict) or not isinstance(cfg.get(tool), dict):
        sys.exit('%s: %s has no section "%s"' % (tool, path, tool))
    return os.path.dirname(path), cfg[tool]


def reasons(settings, key, tool):
    """an object of names and their reasons; a name without one is refused,
    as an exception nobody can explain is no exception"""
    out = settings.get(key, {})
    if not isinstance(out, dict):
        sys.exit('%s: "%s" must be an object of names and their reasons' % (tool, key))
    for name, why in out.items():
        text = why.get('why', '') if isinstance(why, dict) else why
        if not isinstance(text, str) or not text.strip():
            sys.exit('%s: "%s": %s has no reason' % (tool, key, name))
    return out


def files_of(settings, key, tool):
    """an object of names whose values name the files a name is allowed in
    ("files") and why ("why"): name -> set of file names"""
    out = {}
    for name, val in reasons(settings, key, tool).items():
        if not isinstance(val, dict) or not isinstance(val.get('files'), list) or not val['files']:
            sys.exit('%s: "%s": %s must name the files it is allowed in' % (tool, key, name))
        out[name] = set(val['files'])
    return out
