#!/usr/bin/env python3
"""compile_db.py TREE [--flags-from BUILT_TREE] — write TREE/compile_commands.json for clangd, with no build.

One entry per real source file, with the flags of the real build. The flags come from the compile database CMake
exports into a configured Ninja tree (`build/cmake/<preset>/compile_commands.json`, CMAKE_EXPORT_COMPILE_COMMANDS is
on in CMakePresets.json); nothing is compiled or linked here. That database lists unity batches
(`.../Unity/unity_N_cxx.cxx`), not sources: each batch is expanded into the `.cpp` files it includes, each with the
batch's command. The MSVC PCH flags (/Yu /Yc /Fp) are dropped and the force-included `cmake_pch.hxx` is replaced by
the headers it includes, so clangd parses the PCH headers as text.

TREE without a build of its own (an agent tree: agents never build) takes the flags of --flags-from BUILT_TREE (a
landed tree, e.g. S:/wt/LAND-ORIGIN): every path of BUILT_TREE that TREE also has is rewritten to TREE; paths into
BUILT_TREE's build directory (generated headers) and paths TREE lacks (uninitialised ThirdParty submodules) stay.
Sources TREE lacks are left out.

Prints the number of entries written; exit 0, 2 on a refused input. Usage: clangd finds TREE/compile_commands.json by
itself; `clangd --check=<file>` checks one file. The file is gitignored.
"""
import glob
import json
import os
import re
import sys

UNITY_RE = re.compile(r"[\\/]Unity[\\/]unity_\d+_cxx\.cxx$", re.I)
INCLUDE_RE = re.compile(r'^\s*#include\s+"([^"]+)"', re.M)
PCH_FLAG_RE = re.compile(r'\s(?:/Yu|/Yc|/Fp)(?:"[^"]*"|\S*)')
FI_PCH_RE = re.compile(r'\s/FI("?)([^"\s]*cmake_pch\.hxx)\1')
CL_RE = re.compile(r'^\s*(?:"([^"]*[\\/]cl\.exe)"|(\S*[\\/]cl\.exe))', re.I)
OUT_FLAG_RE = re.compile(r'\s(?:/Fo|/Fd)(?:"[^"]*"|\S*)')


class Refused(Exception):
    pass


def norm(p):
    return os.path.normpath(os.path.abspath(p))


def find_build(tree):
    found = sorted(glob.glob(os.path.join(tree, "build", "cmake", "*", "compile_commands.json")))
    if not found:
        return None
    if len(found) > 1:
        raise Refused(f"several configured trees under {tree}/build/cmake: {', '.join(found)}")
    return os.path.dirname(found[0])


def path_rewriter(src_root, dst_root, build_dir):
    """A function rewriting every path under src_root to dst_root, except paths under build_dir."""
    if norm(src_root) == norm(dst_root):
        return lambda s: s
    src = norm(src_root)
    build_rel = os.path.relpath(norm(build_dir), src).split(os.sep)[0]  # "build"
    # group 1: an include-directory flag before the path, if any; group 2: the path after the root
    pat = re.compile(r'(-I|/I|-external:I|/external:I)?"?' + re.escape(src).replace(r"\\", r"[\\/]")
                     + r'([\\/][^\s"]*)"?', re.I)
    exists = {}

    def one(m):
        flag, rest = m.group(1) or "", m.group(2)
        if rest[1:].split("/")[0].split("\\")[0].lower() == build_rel.lower():
            return m.group(0)
        cand = norm(dst_root) + rest.replace("/", os.sep)
        if cand not in exists:
            exists[cand] = os.path.exists(cand)
        # a path TREE does not have (an uninitialised submodule) stays in BUILT_TREE
        if not exists[cand]:
            return m.group(0)
        orig = (src + rest.replace("/", os.sep)).replace("\\", "/")
        if flag:
            # TREE's directory first; BUILT_TREE's after it resolves what TREE lacks (an uninitialised
            # submodule inside the directory, e.g. Editor/ThirdParty/ImGui)
            return f'{flag}"{cand.replace(os.sep, "/")}" {flag}"{orig}"'
        return cand.replace("\\", "/")

    return lambda s: pat.sub(one, s)


def empty_or_missing(d):
    return not os.path.isdir(d) or not os.listdir(d)


def missing_dirs(tree, built):
    """Directories BUILT_TREE has and TREE lacks or has empty: the submodules of .gitmodules and the ThirdParty
    directories cloned untracked into a build tree (an agent tree has neither initialised)."""
    rel = set()
    gm = os.path.join(tree, ".gitmodules")
    if os.path.isfile(gm):
        with open(gm, encoding="utf-8") as f:
            rel.update(re.findall(r"^\s*path\s*=\s*(\S+)", f.read(), re.M))
    tp = os.path.join(built, "ThirdParty")
    if os.path.isdir(tp):
        rel.update(f"ThirdParty/{d}" for d in os.listdir(tp) if os.path.isdir(os.path.join(tp, d)))
    return sorted(r for r in rel
                  if empty_or_missing(os.path.join(tree, r)) and not empty_or_missing(os.path.join(built, r)))


def write_overlay(tree, built, dirs):
    """A clang VFS overlay remapping each of dirs in TREE onto BUILT_TREE's copy: what TREE lacks resolves to the
    built tree, also through relative #include paths that no -I can redirect. Written under TREE/build (gitignored)."""
    roots = [{"type": "directory-remap", "name": os.path.join(tree, d).replace("\\", "/"),
              "external-contents": os.path.join(built, d).replace("\\", "/")} for d in dirs]
    path = os.path.join(tree, "build", "clangd-vfs.yaml")
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, "w", encoding="utf-8") as f:  # JSON is YAML
        json.dump({"version": 0, "case-sensitive": "false", "roots": roots}, f, indent=1)
    return path.replace("\\", "/")


def pch_headers(hxx_path, cache):
    if hxx_path not in cache:
        if not os.path.isfile(hxx_path):
            raise Refused(f"PCH header {hxx_path} is missing: the build tree is not configured")
        with open(hxx_path, encoding="utf-8", errors="replace") as f:
            cache[hxx_path] = INCLUDE_RE.findall(f.read())
    return cache[hxx_path]


def pin_toolset(cmd):
    """clang-cl takes the newest MSVC on the machine (a VS Insiders STL); pin the build's own: /vctoolsdir of its cl.exe."""
    m = CL_RE.match(cmd)
    if not m:
        return cmd
    tools = m.group(1) or m.group(2)
    tools = re.split(r"[\\/]bin[\\/]", tools, flags=re.I)[0]
    return cmd[:m.end()] + f' /vctoolsdir "{tools}"' + cmd[m.end():]


def clean_command(cmd, cache):
    cmd = pin_toolset(cmd)
    cmd = PCH_FLAG_RE.sub("", cmd)
    cmd = OUT_FLAG_RE.sub("", cmd)

    def fi(m):
        return "".join(f' /FI"{h}"' for h in pch_headers(m.group(2), cache))
    return FI_PCH_RE.sub(fi, cmd)


def replace_source(cmd, old_file, new_file):
    """The command compiles old_file (the last token after -c); point it at new_file."""
    for cand in (old_file, old_file.replace("/", "\\")):
        i = cmd.rfind(cand)
        if i >= 0:
            return cmd[:i] + f'"{new_file}"' + cmd[i + len(cand):]
    raise Refused(f"cannot find {old_file} in its own command")


def build_db(tree, flags_from):
    built = flags_from or tree
    build_dir = find_build(built)
    if build_dir is None:
        if flags_from:
            raise Refused(f"{flags_from} has no configured tree (build/cmake/*/compile_commands.json)")
        raise Refused(f"{tree} has no configured tree; pass --flags-from <a built tree>")
    with open(os.path.join(build_dir, "compile_commands.json"), encoding="utf-8") as f:
        src_db = json.load(f)
    rewrite = path_rewriter(built, tree, build_dir)
    overlay = ""
    if norm(built) != norm(tree):
        dirs = missing_dirs(tree, built)
        if dirs:
            overlay = f' -vfsoverlay "{write_overlay(tree, built, dirs)}"'
    cache = {}
    out, seen, missing = [], set(), 0
    for e in src_db:
        f = e["file"]
        if f.endswith("cmake_pch.cxx") or "/Yc" in e["command"]:
            continue
        cmd = clean_command(e["command"], cache)
        if UNITY_RE.search(f):
            with open(f, encoding="utf-8", errors="replace") as uf:
                sources = INCLUDE_RE.findall(uf.read())
        else:
            sources = [f]
        for s in sources:
            target = rewrite(s.replace("\\", "/"))
            if not os.path.isfile(target):
                missing += 1
                continue
            key = norm(target).lower()
            if key in seen:
                continue
            seen.add(key)
            c = rewrite(replace_source(cmd, f, s.replace("\\", "/")) if s != f else cmd)
            if overlay:
                i = c.rfind(" -c ")
                c = c[:i] + overlay + c[i:]
            out.append({"directory": e["directory"], "command": c, "file": target})
    return out, missing


def main(argv):
    flags_from = None
    if "--flags-from" in argv:
        i = argv.index("--flags-from")
        if i + 1 >= len(argv):
            print("compile_db: --flags-from needs a value")
            return 2
        flags_from = norm(argv[i + 1])
        argv = argv[:i] + argv[i + 2:]
    if len(argv) != 1 or not os.path.isdir(argv[0]):
        print(__doc__.strip().splitlines()[0])
        return 2
    tree = norm(argv[0])
    try:
        db, missing = build_db(tree, flags_from)
    except Refused as e:
        print(f"compile_db: {e}")
        return 2
    path = os.path.join(tree, "compile_commands.json")
    with open(path + ".partial", "w", encoding="utf-8") as f:
        json.dump(db, f, indent=1)
    os.replace(path + ".partial", path)
    if missing:
        print(f"compile_db: {missing} sources of the database are not in {tree} (left out)", file=sys.stderr)
    print(len(db))
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main(sys.argv[1:]))
