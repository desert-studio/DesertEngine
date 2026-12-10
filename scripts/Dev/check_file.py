#!/usr/bin/env python3
"""check_file.py TREE FILE [--warnings] — compile ONE source or header of TREE for syntax and types only, in seconds.

The flags are the real build's: the entry of FILE in TREE/compile_commands.json (scripts/Dev/compile_db.py writes it).
A header, or a source the database does not list yet, takes the flags of its own source (Foo.hpp -> Foo.cpp), else
of the listed source nearest to it (same directory, else the deepest shared parent). The compiler is clang-cl (LLVM at C:/Program Files/LLVM/bin) with /Zs:
nothing is generated, nothing is linked, the build tree is not touched. clang-cl is not MSVC: a construct only MSVC
accepts reads as an error here (compile_db.py's clangd check counts them per file).

Prints `file:line:col: error: message` per error (with its notes), then one line `errors N` (and `warnings N`; the
warnings themselves with --warnings). Exit 0 with no error, 1 with errors, 2 on a refused input.
"""
import json
import os
import re
import subprocess
import sys

CLANG_CL = r"C:\Program Files\LLVM\bin\clang-cl.exe"
CL_RE = re.compile(r'^\s*(?:"[^"]*[\\/]cl\.exe"|\S*[\\/]cl\.exe)', re.I)
DIAG_RE = re.compile(r'^(.*?)\((\d+),(\d+)\)\s*:\s*(error|warning|note|fatal error)\s*:\s*(.*)$')
SOURCE_EXT = (".cpp", ".cc", ".cxx", ".c")


class Refused(Exception):
    pass


def key(p):
    return os.path.normcase(os.path.normpath(os.path.abspath(p)))


def pick_entry(db, target):
    by_file = {key(e["file"]): e for e in db}
    target = key(target)
    if target in by_file:
        return by_file[target], True
    stem = os.path.splitext(target)[0]
    for ext in SOURCE_EXT:  # a header's own source: Foo.hpp -> Foo.cpp
        if stem + ext in by_file:
            return by_file[stem + ext], False
    # else the deepest shared directory; on a tie the shallowest source (the same directory before its subdirectories)
    best, best_rank = None, None
    tdir = os.path.dirname(target)
    for k, e in by_file.items():
        if not k.endswith(SOURCE_EXT) or os.path.splitdrive(k)[0] != os.path.splitdrive(tdir)[0]:
            continue
        kdir = os.path.dirname(k)
        rank = (len(os.path.commonpath([tdir, kdir])), -len(kdir))
        if best_rank is None or rank > best_rank:
            best, best_rank = e, rank
    if best is None:
        raise Refused("the compile database has no source to borrow flags from")
    return best, False


def make_command(entry, target):
    cmd = entry["command"]
    m = CL_RE.match(cmd)
    if not m:
        raise Refused(f"the entry of {entry['file']} is not a cl.exe command")
    i = cmd.rfind(" -c ")
    if i < 0:
        raise Refused(f"the entry of {entry['file']} has no -c")
    flags = cmd[m.end():i]
    flags = re.sub(r'\s(?:-Z7|/Z7|/Zi|/FS)(?=\s|$)', "", flags)
    extra = " -Wno-pragma-once-outside-header" if not target.endswith(SOURCE_EXT) else ""
    return f'"{CLANG_CL}"{flags}{extra} /Zs /TP -fno-color-diagnostics "{target}"'


def main(argv):
    show_warnings = "--warnings" in argv
    argv = [a for a in argv if a != "--warnings"]
    if len(argv) != 2 or not os.path.isdir(argv[0]):
        print(__doc__.strip().splitlines()[0])
        return 2
    tree = os.path.abspath(argv[0])
    target = os.path.normpath(os.path.join(tree, argv[1]))  # an absolute argv[1] replaces tree
    db_path = os.path.join(tree, "compile_commands.json")
    try:
        if not os.path.isfile(target):
            raise Refused(f"{target} does not exist")
        if not os.path.isfile(db_path):
            raise Refused(f"{db_path} is missing: run scripts/Dev/compile_db.py {tree} first")
        if not os.path.isfile(CLANG_CL):
            raise Refused(f"{CLANG_CL} is missing (LLVM)")
        with open(db_path, encoding="utf-8") as f:
            entry, own = pick_entry(json.load(f), target)
        cmd = make_command(entry, target)
    except Refused as e:
        print(f"check_file: {e}")
        return 2
    if not own:
        print(f"check_file: flags of {entry['file']}", file=sys.stderr)
    p = subprocess.run(cmd, cwd=entry["directory"], capture_output=True, text=True, encoding="utf-8",
                       errors="replace")
    errors = warnings = 0
    last = None  # the kind of the last diagnostic: a note follows its error or warning
    for line in (p.stdout + p.stderr).splitlines():
        m = DIAG_RE.match(line)
        if not m:  # the source line, the caret, "N errors generated."
            continue
        path, ln, col, kind, msg = m.groups()
        if kind == "note":
            if last == "error" or (last == "warning" and show_warnings):
                print(f"  {path}:{ln}:{col}: note: {msg}")
            continue
        last = "error" if "error" in kind else "warning"
        if last == "error":
            errors += 1
        else:
            warnings += 1
        if last == "error" or show_warnings:
            print(f"{path}:{ln}:{col}: {kind}: {msg}")
    if p.returncode != 0 and errors == 0:
        errors = 1
        print(f"check_file: clang-cl exited {p.returncode} with no error line:\n{(p.stdout + p.stderr)[-2000:]}")
    print(f"errors {errors}")
    print(f"warnings {warnings}")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main(sys.argv[1:]))
