#!/usr/bin/env python3
"""scn_map.py - the file -> scenario map of the landing queue (STUDIO-QUEUE package B; implements land_queue.Map).

A change selects the gate scenarios it can reach, by the file classes of land_queue.FILE_CLASSES (Ekstazi: a test is
re-run when a file it used in its last run changed):
  scenario  the scenario itself (when it is a gate or the unit's own)
  shader    the gates whose last queue run created a program ([ShaderUse] lines of its editor.log) whose static
            `#include` closure in the train tree contains the file
  project   the gates whose `Проект` lines name that project folder (a scenario on the default project: any)
  tooling   nothing
  code      every gate
Two rules keep it safe: record() replaces a scenario's record after every queue run, and a gate without a record
(or with no programs: an unfinished run, a program outside the tree, an editor that writes no [ShaderUse]) is
selected by any non-tooling file.

  scn_map.py select BASE HEAD [--own Scenarios/X.scn ...] [--tree DIR]   what the change BASE...HEAD plays
  scn_map.py explain FILE [--tree DIR]                                   the gates one file selects today
  scn_map.py show SCN                                                    the scenario's record in the map
DIR defaults to the tree this script lives in; the lander passes limits.QUEUE_TREE.
"""
import argparse
import json
import os
import posixpath
import re
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import land_queue  # noqa: E402  puts .claude/tools on sys.path
import play_scenario  # noqa: E402  PROJECT, resolve_project: the one reading of a `Проект` line

SHADER_ROOT = "Editor/Resources/Shaders"  # the `#include <…>` root (ShaderIncluder: SHADERDIR_PATH)
INCLUDE = re.compile(r'^[ \t]*#[ \t]*include[ \t]*([<"])([^>"\r\n]+)[>"]', re.M)
# The shading-model dispatch is a VIRTUAL include: the includer answers it with text generated from every
# .shadingmodel file (ShadingModelRegistry::GenerateGlsl), so no file on disk names its includes. Its constants are
# read from their one declaration, never copied here.
MANIFEST = "Desert/Desert/Source/Engine/Core/ShaderCompiler/ShadingModels/ShadingModelManifest.hpp"
MANIFEST_NAMES = ("kShadingModelExtension", "kShadingModelDirectory", "kContractInclude", "kGeneratedInclude")
# A run played every step when play_scenario's first result line is a PASS with every frame shot, or a FAIL of
# thresholds only (measured after the last step); only then is its [ShaderUse] list the whole set of programs the
# scenario uses. Any other FAIL stopped a step (or the editor) part way.
COMPLETE = re.compile(r"^(?:PASS \d+ steps, (\d+)/(\d+) frames|FAIL \d+ of \d+ thresholds not held)")


# ---- paths ----------------------------------------------------------------------------------------------------------
def _norm_tree(tree):
    return os.path.abspath(tree).replace("\\", "/").rstrip("/")


def _inside(tree, path):
    """The repo-relative form of an absolute PATH inside TREE, "" when it lies outside (another tree, drive)."""
    try:
        rel = os.path.relpath(path, tree).replace("\\", "/")
    except ValueError:  # another drive
        return ""
    return "" if rel == ".." or rel.startswith("../") else posixpath.normpath(rel)


def _rel(tree, path):
    """A repo-relative path of TREE from an absolute (inside TREE) or repo-relative one."""
    p = path.replace("\\", "/")
    return (_inside(tree, p) or p) if os.path.isabs(p) else posixpath.normpath(p)


def _repo_path(tree, logged):
    """The repo-relative file of a path the editor logged, or "" when no file of TREE matches it. The editor may log
    an absolute path of any tree or one relative to its working folder Editor/: the longest tail that is a file of
    TREE wins."""
    p = logged.replace("\\", "/").strip()
    if os.path.isabs(p):
        inside = _inside(tree, p)
        if inside and os.path.isfile(os.path.join(tree, inside)):
            return inside
    parts = [x for x in p.split("/") if x and not x.endswith(":")]
    for i in range(len(parts)):
        tail = "/".join(parts[i:])
        for cand in (tail, "Editor/" + tail):
            if os.path.isfile(os.path.join(tree, cand)):
                return posixpath.normpath(cand)
    return ""


# ---- the include graph (read from the tree at every call, never cached between calls) --------------------------------
def _virtual_includes(tree):
    """({repo-relative virtual include: [its children]}, problem). Children of the shading-model dispatch: the contract
    include and every .shadingmodel file (their own `#include` lines are read like any shader's)."""
    try:
        with open(os.path.join(tree, MANIFEST), encoding="utf-8", errors="replace") as f:
            text = f.read()
    except OSError as e:
        return {}, f"{MANIFEST} unreadable ({e})"
    found = {}
    for name in MANIFEST_NAMES:
        m = re.search(name + r'\s*=\s*"([^"]+)"', text)
        if not m:
            return {}, f"{MANIFEST}: no {name}"
        found[name] = m.group(1)
    folder = posixpath.join(SHADER_ROOT, found["kShadingModelDirectory"])
    try:
        models = sorted(n for n in os.listdir(os.path.join(tree, folder))
                        if n.endswith(found["kShadingModelExtension"]))
    except OSError as e:
        return {}, f"{folder} unreadable ({e})"
    children = [posixpath.join(SHADER_ROOT, found["kContractInclude"])] + [posixpath.join(folder, n) for n in models]
    return {posixpath.join(SHADER_ROOT, found["kGeneratedInclude"]): children}, ""


class _Graph:
    """The static `#include` closure of shader files in one tree, for one select/explain call."""

    def __init__(self, tree):
        self.tree = tree
        self.virtual, self.problem = _virtual_includes(tree)
        self.direct = {}
        self.closures = {}

    def _direct(self, rel):
        if rel in self.virtual:
            return self.virtual[rel]
        if rel not in self.direct:
            try:
                with open(os.path.join(self.tree, rel), encoding="utf-8", errors="replace") as f:
                    text = f.read()
            except OSError:
                text = ""  # a generated include (no file) or a program deleted since its record: no edges
            out = []
            for kind, name in INCLUDE.findall(text):
                base = SHADER_ROOT if kind == "<" else posixpath.dirname(rel)  # angle: the root; quoted: its folder
                out.append(posixpath.normpath(posixpath.join(base, name.strip())))
            self.direct[rel] = out
        return self.direct[rel]

    def closure(self, program):
        """Every file the program reads: itself and all it includes, transitively."""
        if program not in self.closures:
            seen, stack = {program}, [program]
            while stack:
                for child in self._direct(stack.pop()):
                    if child not in seen:
                        seen.add(child)
                        stack.append(child)
            self.closures[program] = frozenset(seen)
        return self.closures[program]


# ---- scenarios and the map file -------------------------------------------------------------------------------------
def _projects(tree, scn):
    """(the project folders "Projects/<P>" the scenario opens or None, the opening line's folder or "").
    None: it starts on the default project (no opening `Проект`), or a `Проект` line does not resolve in TREE - then
    any project file selects it. A content project beside the engine adds no folder: no file of this diff is in it."""
    try:
        with open(os.path.join(tree, scn), encoding="utf-8", errors="replace") as f:
            steps = [ln.strip() for ln in f if ln.strip() and not ln.strip().startswith("#")]
    except OSError:
        return None, ""
    folders, opening, opens = set(), "", bool(steps)
    for i, line in enumerate(steps):
        kw, _, rest = line.partition(" ")
        if kw.lower() not in play_scenario.PROJECT:
            opens = opens and i > 0  # the first step is not a `Проект`: the run starts on the default project
            continue
        try:
            named, _why = play_scenario.resolve_project(tree, rest)
        except ValueError:  # shlex: unbalanced quotes
            named = None
        if named is None:
            return None, ""
        rel = _inside(tree, os.path.abspath(named[0]))
        cls, key = land_queue.file_class(rel) if rel else ("", "")
        if cls == "project":
            folders.add(key)
            opening = key if i == 0 else opening
    return (folders if opens else None), opening


def _load_map():
    """{scenario: MapRecord}. An unreadable map is reported and read as empty: every gate is then selected."""
    try:
        with open(land_queue.MAP, encoding="utf-8") as f:
            return json.load(f)
    except FileNotFoundError:
        return {}
    except (OSError, ValueError) as e:
        print(f"scn_map: {land_queue.MAP} unreadable ({e}) - every gate is selected until a run rewrites it",
              file=sys.stderr)
        return {}


def _changed(tree, base, head):
    """(repo-relative files of base...head, problem)."""
    rc, out = land_queue.git(tree, "diff", "--name-only", "--no-renames", f"{base}...{head}")
    if rc:
        return [], f"git diff {base}...{head} failed: {out[-200:]}"
    return [ln.strip() for ln in out.splitlines() if ln.strip()], ""


def _hits(tree, files, candidates, records):
    """{scenario: [files of FILES that select it]} over CANDIDATES, plus the problem that widened it ("" if none)."""
    by = {}
    for rel in files:
        cls, key = land_queue.file_class(rel)
        by.setdefault(cls, []).append((rel, key))
    nontooling = [rel for cls, pairs in by.items() if cls != "tooling" for rel, _ in pairs]
    graph = _Graph(tree) if by.get("shader") else None
    problem = graph.problem if graph else ""
    out = {}
    for scn in candidates:
        rec = records.get(scn)
        known = bool(rec and rec.get("programs"))
        hit = [rel for rel, _ in by.get("code", ())]
        if not known:
            hit += nontooling
        hit += [rel for rel, _ in by.get("scenario", ()) if rel == scn]
        if by.get("project"):
            mine = _projects(tree, scn)[0]
            hit += [rel for rel, key in by["project"] if mine is None or key in mine]
        if graph and known:
            if problem:
                hit += [rel for rel, _ in by["shader"]]
            else:
                hit += [rel for rel, _ in by["shader"] if any(rel in graph.closure(p) for p in rec["programs"])]
        if hit:
            out[scn] = list(dict.fromkeys(hit))
    return out, problem, by


# ---- land_queue.Map -------------------------------------------------------------------------------------------------
def select(tree, base, head, own, gates) -> land_queue.Selection:
    tree = _norm_tree(tree)
    own = [_rel(tree, s) for s in own]
    gates = list(gates)
    files, problem = _changed(tree, base, head)
    if problem:
        return {"scenarios": list(dict.fromkeys(own + gates)), "why": {s: [] for s in own + gates},
                "everything": True, "reason": f"{problem} -> all {len(gates)}"}
    hits, problem, by = _hits(tree, files, list(dict.fromkeys(own + gates)), _load_map())
    chosen = [g for g in gates if g in hits]
    scenarios = list(dict.fromkeys(own + chosen))
    everything = bool(by.get("code")) or (bool(gates) and len(chosen) == len(gates))
    counts = ", ".join(f"{len(by[c])} {c}" for c, _ in land_queue.FILE_CLASSES if by.get(c))
    reach = f"all {len(gates)}" if everything else f"{len(chosen)} of {len(gates)}"
    extra = len([s for s in own if s not in gates])
    reason = f"{len(files)} files" + (f": {counts}" if counts else "") + f" -> {reach}"
    reason += f" + {extra} own" if extra else ""
    reason += f" (include graph: {problem}; shader files select like code)" if problem else ""
    return {"scenarios": scenarios, "why": {s: hits.get(s, []) for s in scenarios}, "everything": everything,
            "reason": reason}


def record(tree, scn, run_dir) -> int:
    tree = _norm_tree(tree)
    rel = _rel(tree, scn)
    head = ""
    try:
        with open(os.path.join(run_dir, "tree.txt"), encoding="utf-8") as f:
            head = f.readline().rstrip("\r\n").split("\t")[-1]
    except OSError:
        pass
    unfinished = ""
    try:
        with open(os.path.join(run_dir, "result.txt"), encoding="utf-8", errors="replace") as f:
            m = COMPLETE.match(f.readline())
        if not m or m.group(1) != m.group(2):
            unfinished = "result.txt shows a run that stopped before its last step"
    except OSError:
        unfinished = "no result.txt"
    programs, unmapped = set(), 0
    if not unfinished:
        try:
            with open(os.path.join(run_dir, "editor.log"), encoding="utf-8", errors="replace") as f:
                for line in f:
                    m = land_queue.SHADER_USE.search(line)
                    if not m:
                        continue
                    path = _repo_path(tree, m.group(1))
                    if path:
                        programs.add(path)
                    else:
                        unmapped += 1
        except OSError as e:
            unfinished, programs = f"editor.log unreadable ({e})", set()
    if unmapped:  # a program outside TREE has an include closure no select can read: the record would under-select
        unfinished, programs = f"{unmapped} [ShaderUse] paths match no file of {tree}", set()
    rec = {"head": head, "run": run_dir.replace("\\", "/"), "project": _projects(tree, rel)[1],
           "programs": sorted(programs), "t": time.time()}
    with land_queue.locked():
        records = _load_map()
        records[rel] = rec
        tmp = land_queue.MAP + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(records, f, ensure_ascii=False, indent=1, sort_keys=True)
            f.flush()
            os.fsync(f.fileno())
        os.replace(tmp, land_queue.MAP)
    if unfinished:
        print(f"scn_map: {rel}: {unfinished} ({run_dir}) - recorded with no programs, any change selects it",
              file=sys.stderr)
    return len(rec["programs"])


def explain(tree, rel) -> list:
    tree = _norm_tree(tree)
    gates = land_queue.gate_scenarios(tree)
    hits, _problem, _by = _hits(tree, [_rel(tree, rel)], gates, _load_map())
    return [g for g in gates if g in hits]


# ---- CLI ------------------------------------------------------------------------------------------------------------
def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("select")
    s.add_argument("base")
    s.add_argument("head")
    s.add_argument("--own", nargs="*", default=[])
    e = sub.add_parser("explain")
    e.add_argument("file")
    w = sub.add_parser("show")
    w.add_argument("scn")
    for p in (s, e, w):
        p.add_argument("--tree", default=land_queue.REPO)
    a = ap.parse_args()
    tree = _norm_tree(a.tree)
    if a.cmd == "select":
        sel = select(tree, a.base, a.head, a.own, land_queue.gate_scenarios(tree))
        print(sel["reason"])
        own = {_rel(tree, o) for o in a.own}
        for scn in sel["scenarios"]:
            why = sel["why"][scn]
            said = ", ".join(why[:4]) + (f" (+{len(why) - 4})" if len(why) > 4 else "")
            print(f"  {scn}\t{said or ('own' if scn in own else '-')}")
    elif a.cmd == "explain":
        got = explain(tree, a.file)
        print(f"{_rel(tree, a.file)} ({land_queue.file_class(_rel(tree, a.file))[0]}) -> {len(got)} gates")
        for scn in got:
            print(f"  {scn}")
    else:
        rec = _load_map().get(_rel(tree, a.scn))
        if rec is None:
            sys.exit(f"{_rel(tree, a.scn)}: no record in {land_queue.MAP} - any non-tooling change selects it")
        print(json.dumps(rec, ensure_ascii=False, indent=1))
    return 0


if __name__ == "__main__":
    sys.exit(main())
