#!/usr/bin/env python3
"""queue_tests - the landing queue's CPU tests (STUDIO-QUEUE package C): land_queue.Tests as a module-level run().

  python scripts/Dev/queue_tests.py TREE     prints one line per red suite and the summary; exit = TestsResult.rc

run(tree) reads TREE/build/TestManifest.txt (`<Runner> <Suite>` per line) and TREE/build/TestNeedsVulkanDevice.txt
(one suite per line), both written by the configure (Desert/Tests/CMakeLists.txt). Every suite of the manifest that
needs no Vulkan device runs; each runner (build/Bin/Tests/<config>/<Runner>) is started ONCE with its suites as
`--desert-suite=A,B,...` (scripts/Dev/suite.sh's call, one process per runner instead of one per suite), the runners
in parallel, each capped at limits.QUEUE_TESTS_S. <config> is the host's row of TREE/scripts/Dev/dev_config.txt, the
configuration the tree's dev pipeline builds and plays.

A red test is attributed to its suite the way the runner selects it (Desert/Tests/TestSupport/RunnerMain.cpp,
SuiteOfFile / SuiteOfTest): the directory right under Desert/Tests/<Layer>/ in the test's source file, which gtest's
JSON report carries per test, or the suite whose AdoptedTestSource names the file. A runner that wrote no report
(crashed, timed out, refused its selection) makes every suite it ran red with that cause; the lander compares suites
against the base (baseline.json), so a crash that is already on the base is not a gate.

Outputs: TREE/build/DevLogs/queue-tests-<yymmdd-HHMMSS>/<Runner>.log, <Runner>.json, summary.txt.
"""
import concurrent.futures
import glob
import json
import os
import re
import subprocess
import sys
import time

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))).replace("\\", "/")
sys.path.insert(0, REPO + "/.claude/tools")
sys.path.insert(0, REPO + "/scripts/Dev")
import limits  # noqa: E402
from land_queue import TestsResult  # noqa: E402

HOST = "Windows" if os.name == "nt" else "Darwin"
EXE = ".exe" if os.name == "nt" else ""
FAILED_NAMES = 5  # TestsResult.failed keeps up to this many test names per suite
ADOPTED = re.compile(r'AdoptedTestSource\s+\w+\s*\{\s*"([^"]+)"')
TEST_ROOT = "Desert/Tests/"


class Refusal(Exception):
    """Raised inside this module only, turned into TestsResult rc 2 by run(); never leaves it."""


def _read_lines(path):
    try:
        with open(path, encoding="utf-8") as f:
            return [line.strip() for line in f if line.strip()]
    except OSError as e:
        raise Refusal(f"{path} unreadable ({e.strerror}): the tree's configure ran without tests") from None


def _dev_config(tree):
    """The host's row of TREE/scripts/Dev/dev_config.txt (the configuration _common.sh and play_scenario.py use)."""
    path = f"{tree}/scripts/Dev/dev_config.txt"
    for row in _read_lines(path):
        cols = row.split()
        if not row.startswith("#") and cols[:1] == [HOST] and len(cols) > 1:
            return cols[1]
    raise Refusal(f"{path} has no row for {HOST}")


def suite_of_file(path):
    """RunnerMain.cpp SuiteOfFile: the directory right under Desert/Tests/<Layer>/ in a source path, or None."""
    norm = path.replace("\\", "/")
    root = norm.rfind(TEST_ROOT)
    if root < 0:
        return None
    parts = norm[root + len(TEST_ROOT):].split("/")
    return parts[1] if len(parts) > 2 and parts[1] else None


def _adopted(tree):
    """{path suffix: suite} of every AdoptedTestSource in TREE/Desert/Tests (RunnerMain.cpp AdoptedTable)."""
    out = {}
    for cpp in glob.glob(f"{tree}/{TEST_ROOT}**/*.cpp", recursive=True):
        suite = suite_of_file(cpp)
        if not suite:
            continue
        with open(cpp, encoding="utf-8", errors="replace") as f:
            for suffix in ADOPTED.findall(f.read()):
                out[suffix] = suite
    return out


def _suite_of_test(file, adopted):
    suite = suite_of_file(file)
    if suite:
        return suite
    norm = file.replace("\\", "/")
    return next((s for suffix, s in adopted.items() if norm.endswith(suffix)), None)


def _run_runner(tree, exe, runner, suites, log):
    """Start one runner on its suites; returns (started, rc, seconds, cause): cause is "" when its JSON report was
    written. started is False only when the executable could not be launched (TestsResult rc 2)."""
    report = f"{log}/{runner}.json"
    cmd = [exe, "--desert-suite=" + ",".join(suites), "--gtest_output=json:" + report]
    t0 = time.time()
    with open(f"{log}/{runner}.log", "w", encoding="utf-8", errors="replace") as out:
        try:
            rc = subprocess.run(cmd, cwd=tree, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT,
                                timeout=limits.QUEUE_TESTS_S).returncode
        except subprocess.TimeoutExpired:
            return True, 124, time.time() - t0, f"{runner}: TIMEOUT after {limits.QUEUE_TESTS_S} s, no report"
        except OSError as e:
            return False, 2, time.time() - t0, f"{runner}: not started ({e.strerror})"
    if not os.path.isfile(report):
        return True, rc, time.time() - t0, f"{runner}: rc={rc}, no report (crash or refused selection, see {runner}.log)"
    return True, rc, time.time() - t0, ""


def _red_suites(report, suites, adopted):
    """{suite: [failed test names]} from one runner's gtest JSON; a failure no selected suite owns is its own key."""
    try:
        with open(report, encoding="utf-8", errors="replace") as f:
            data = json.load(f)
    except (OSError, ValueError) as e:
        return {s: [f"{os.path.basename(report)} unreadable ({e})"] for s in suites}
    red = {}
    for group in data.get("testsuites", []):
        for test in group.get("testsuite", []):
            if not test.get("failures"):
                continue
            name = f"{group.get('name', '?')}.{test.get('name', '?')}"
            suite = _suite_of_test(test.get("file", ""), adopted)
            key = suite if suite in suites else f"{name} ({test.get('file', '')})"
            names = red.setdefault(key, [])
            if len(names) < FAILED_NAMES:
                names.append(name)
    return red


def run(tree) -> TestsResult:
    """land_queue.Tests.run: every suite of TREE/build/TestManifest.txt not in TestNeedsVulkanDevice.txt."""
    tree = os.path.abspath(tree).replace("\\", "/")
    log = f"{tree}/build/DevLogs/queue-tests-{time.strftime('%y%m%d-%H%M%S')}"
    os.makedirs(log, exist_ok=True)
    t0 = time.time()
    result: TestsResult = {"rc": 0, "suites": 0, "failed": {}, "seconds": 0.0, "log": log}
    notes = []
    try:
        manifest = _read_lines(f"{tree}/build/TestManifest.txt")
        visual = set(_read_lines(f"{tree}/build/TestNeedsVulkanDevice.txt"))
        config = _dev_config(tree)
        by_runner = {}
        for line in manifest:
            cols = line.split()
            if len(cols) != 2:
                raise Refusal(f"build/TestManifest.txt: line '{line}' is not '<Runner> <Suite>'")
            if cols[1] not in visual:
                by_runner.setdefault(cols[0], []).append(cols[1])
        if not by_runner:
            raise Refusal("build/TestManifest.txt names no suite that runs without a Vulkan device")
        adopted = _adopted(tree)
        bins = f"{tree}/build/Bin/Tests/{config}"
        with concurrent.futures.ThreadPoolExecutor(max_workers=len(by_runner)) as pool:
            jobs = {r: pool.submit(_run_runner, tree, f"{bins}/{r}{EXE}", r, s, log) for r, s in by_runner.items()}
            for runner, suites in by_runner.items():
                started, rc, seconds, cause = jobs[runner].result()
                result["suites"] += len(suites)
                notes.append(f"{runner}: {len(suites)} suites, rc={rc}, {seconds:.1f} s")
                if cause:
                    notes.append(cause)
                    result["failed"].update({s: [cause] for s in suites})
                    result["rc"] = max(result["rc"], 1 if started else 2)
                    continue
                red = _red_suites(f"{log}/{runner}.json", set(suites), adopted)
                if rc != 0 and not red:
                    red = {s: [f"{runner}: rc={rc} with no failed test in its report"] for s in suites}
                result["failed"].update(red)
                if red:
                    result["rc"] = max(result["rc"], 1)
    except Refusal as e:
        notes.append(str(e))
        result["rc"] = 2
    result["seconds"] = round(time.time() - t0, 1)
    with open(f"{log}/summary.txt", "w", encoding="utf-8") as f:
        f.write("\n".join(notes) + "\n")
        f.write(json.dumps(result, ensure_ascii=False, indent=1) + "\n")
    return result


def main(argv):
    if len(argv) != 2 or argv[1] in ("-h", "--help"):
        print(__doc__)
        return 0 if len(argv) == 2 else 2
    r = run(argv[1])
    for suite, names in sorted(r["failed"].items()):
        print(f"RED {suite}: {', '.join(names)}")
    print(f"tests: rc={r['rc']} suites={r['suites']} red={len(r['failed'])} {r['seconds']} s; logs {r['log']}")
    return r["rc"]


if __name__ == "__main__":
    sys.exit(main(sys.argv))
