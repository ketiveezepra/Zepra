#!/usr/bin/env python3
"""Run the official ECMAScript conformance suite (tc39/test262) against zepra-repl.

Each test is assembled into one file (harness + test body), run in a fresh
zepra-repl process, and judged by what that process printed. A test's result
is one of pass, fail, crash, timeout, or skip-* (a kind the runner cannot
drive yet).

Use tools/test262/run.sh, which fetches the pinned suite and finds the binary.
Run this directly only when you already have both:

    python3 run.py --repl build_ninja/bin/zepra-repl --tests ~/.cache/test262

See tools/test262/README.md.
"""

import argparse
import collections
import json
import os
import random
import re
import resource
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor

# Default suite directories. Everything else (intl402, staging) is either not
# implemented at all or not stable enough to score.
DEFAULT_DIRS = ["language", "built-ins", "annexB"]

# A test's own code may loop forever or eat the machine; hold both down.
TIMEOUT_SECONDS = 10
ADDRESS_SPACE_LIMIT = 2 << 30  # 2 GiB

# What the suite's harness expects of a host, as far as the engine supports it.
# $262.createRealm is missing on purpose: tests needing it are skipped.
HOST_PRELUDE = """var print = function (s) { console.log(s); };
var $262 = {
  global: globalThis,
  gc: function () {},
  evalScript: function (s) { return (0, eval)(s); },
  detachArrayBuffer: function (b) { b.transfer(); },
};
"""

# Printed after the test body: a positive test passes when it reaches this
# without throwing. (The repl exits 0 even on an uncaught error, so the
# marker, not the exit code, is the signal.)
DONE_MARKER = "T262-DONE"


class Harness:
    """The suite's harness files, read once and shared by every worker."""

    def __init__(self, tests_root):
        self.dir = os.path.join(tests_root, "harness")
        self.cache = {}

    def get(self, name):
        if name not in self.cache:
            path = os.path.join(self.dir, name)
            with open(path, encoding="utf-8") as f:
                self.cache[name] = f.read()
        return self.cache[name]


def parse_frontmatter(source):
    """The test's `/*--- ... ---*/` block: includes, flags, features, negative."""
    match = re.search(r"/\*---(.*?)---\*/", source, re.S)
    yaml = match.group(1) if match else ""

    def items(key):
        # Both YAML spellings the suite uses: [a, b] and a dash list.
        inline = re.search(rf"^{key}:\s*\[(.*?)\]", yaml, re.S | re.M)
        if inline:
            return [x.strip() for x in inline.group(1).split(",") if x.strip()]
        block = re.search(rf"^{key}:\s*\n((?:\s+-.*\n?)+)", yaml, re.M)
        if not block:
            return []
        return [line.strip()[1:].strip() for line in block.group(1).strip().splitlines()]

    negative = None
    block = re.search(r"^negative:\s*\n((?:[ \t]+.*\n?)+)", yaml, re.M)
    if block:
        negative = dict(re.findall(r"(phase|type):\s*(\S+)", block.group(1)))

    return items("includes"), items("flags"), items("features"), negative


def skip_reason(source, flags, features, includes):
    """Why this runner cannot drive the test, or None when it can."""
    if "module" in flags or "import(" in source:
        return "skip-module"  # the repl has no module loader
    if "cross-realm" in features or "createRealm" in source:
        return "skip-realm"
    if (
        "$262.agent" in source
        or "atomicsHelper.js" in includes
        or "IsHTMLDDA" in source
        or "AbstractModuleSource" in source
    ):
        return "skip-agent"
    return None


def build_source(source, includes, flags, negative, harness):
    """The complete file to hand the repl for one test."""
    if "raw" in flags:
        # A raw test takes no harness and no added code at all.
        return source

    parts = []
    if "onlyStrict" in flags:
        parts.append('"use strict";\n')
    parts.append(HOST_PRELUDE)
    parts.append(harness.get("assert.js"))
    parts.append(harness.get("sta.js"))
    if "async" in flags:
        parts.append(harness.get("doneprintHandle.js"))
    for name in includes:
        parts.append(harness.get(name))
    parts.append(source)

    # A parse-negative test must not reach any appended code, so the marker
    # goes in only where reaching it means something.
    if not negative or negative.get("phase") != "parse":
        parts.append(f'\n;console.log("{DONE_MARKER}");\n')
    return "\n".join(parts)


def judge(output, flags, negative):
    """True when the output means the engine behaved as the test requires."""
    parse_failed = "Parse error" in output or "Compile error" in output
    if negative:
        if negative["phase"] == "parse":
            return parse_failed
        # A runtime-negative test names the error it expects, and the repl
        # prints an uncaught one as "Uncaught TypeError: ...", so the type is
        # checked too: throwing the wrong error is not a pass.
        if parse_failed or DONE_MARKER in output:
            return False
        expected = negative.get("type")
        if not expected:
            return "Uncaught" in output
        return f"Uncaught {expected}" in output or f"Uncaught {expected}:" in output
    if "async" in flags:
        return "Test262:AsyncTestComplete" in output and "AsyncTestFailure" not in output
    if "raw" in flags:
        return not parse_failed and "Uncaught" not in output and "Runtime error" not in output
    return DONE_MARKER in output


def default_jobs():
    """One job per two CPUs, fewer when that many tests at the address-space
    limit would take more than half of the memory available now. The rest is
    for the desktop and for other work on the machine."""
    jobs = max(1, (os.cpu_count() or 2) // 2)
    try:
        with open("/proc/meminfo", encoding="ascii") as f:
            available = re.search(r"^MemAvailable:\s+(\d+) kB", f.read(), re.M)
    except OSError:
        available = None  # not Linux
    if not available:
        return min(jobs, 4)
    return max(1, min(jobs, int(available.group(1)) * 1024 // 2 // ADDRESS_SPACE_LIMIT))


def apply_limits():
    resource.setrlimit(resource.RLIMIT_AS, (ADDRESS_SPACE_LIMIT, ADDRESS_SPACE_LIMIT))
    resource.setrlimit(resource.RLIMIT_CORE, (0, 0))  # no core dumps from crashes


class Runner:
    def __init__(self, repl, tests_root, work_dir):
        self.repl = repl
        self.tests_root = tests_root
        self.test_dir = os.path.join(tests_root, "test")
        self.work_dir = work_dir
        self.harness = Harness(tests_root)

    def run_one(self, path):
        rel = os.path.relpath(path, self.test_dir)
        with open(path, encoding="utf-8", errors="surrogateescape") as f:
            source = f.read()
        includes, flags, features, negative = parse_frontmatter(source)

        skip = skip_reason(source, flags, features, includes)
        if skip:
            return rel, skip, "", features

        body = build_source(source, includes, flags, negative, self.harness)
        fd, temp = tempfile.mkstemp(suffix=".js", dir=self.work_dir)
        try:
            with os.fdopen(fd, "w", encoding="utf-8", errors="surrogateescape") as f:
                f.write(body)
            try:
                proc = subprocess.run(
                    [self.repl, temp],
                    capture_output=True,
                    timeout=TIMEOUT_SECONDS,
                    preexec_fn=apply_limits,
                    cwd=self.work_dir,
                )
            except subprocess.TimeoutExpired:
                return rel, "timeout", "", features
        finally:
            os.unlink(temp)

        if proc.returncode < 0 or proc.returncode >= 128:
            return rel, "crash", f"signal {abs(proc.returncode)}", features

        output = (proc.stdout + proc.stderr).decode("utf-8", "replace")
        if judge(output, flags, negative):
            return rel, "pass", "", features
        # The repl's own [phase] lines are noise in a failure message.
        message = " | ".join(
            line for line in output.splitlines() if not line.startswith("[phase]")
        )
        return rel, "fail", message[:200], features


def collect(test_dir, dirs):
    files = []
    for name in dirs:
        root = os.path.join(test_dir, name)
        if not os.path.isdir(root):
            sys.exit(f"no such suite directory: {root}")
        for base, _, names in os.walk(root):
            files += [
                os.path.join(base, n)
                for n in names
                if n.endswith(".js") and "_FIXTURE" not in n
            ]
    files.sort()
    return files


def summarize(results, dirs):
    """Counts for the whole run and per second-level directory."""
    def counts(rows):
        c = collections.Counter(status for _, status, _, _ in rows)
        return {
            "pass": c["pass"],
            "fail": c["fail"],
            "crash": c["crash"],
            "timeout": c["timeout"],
            "skip": sum(v for k, v in c.items() if k.startswith("skip-")),
        }

    by_dir = collections.defaultdict(list)
    for row in results:
        parts = row[0].split(os.sep)
        by_dir[os.sep.join(parts[:2]) if len(parts) > 1 else parts[0]].append(row)

    return {
        "dirs": sorted(dirs),
        "total": counts(results),
        "by_directory": {k: counts(v) for k, v in sorted(by_dir.items())},
    }


def percent(c):
    ran = c["pass"] + c["fail"] + c["crash"] + c["timeout"]
    return 100.0 * c["pass"] / ran if ran else 0.0


def print_summary(summary):
    total = summary["total"]
    print(
        f"{total['pass']}/{total['pass'] + total['fail'] + total['crash'] + total['timeout']}"
        f" pass ({percent(total):.1f}%)"
        f"  fail {total['fail']}  crash {total['crash']}"
        f"  timeout {total['timeout']}  skip {total['skip']}"
    )


def compare_to_baseline(summary, baseline):
    """Report drops against the baseline; True when nothing got worse."""
    ok = True
    before, after = baseline["total"], summary["total"]
    delta = after["pass"] - before["pass"]
    print(
        f"baseline {before['pass']} pass ({percent(before):.1f}%)"
        f" -> {after['pass']} pass ({percent(after):.1f}%)  {delta:+d}"
    )

    for name, old in sorted(baseline["by_directory"].items()):
        new = summary["by_directory"].get(name)
        if new is None:
            continue  # not part of this run
        if new["pass"] < old["pass"]:
            print(f"  REGRESSION {name}: {old['pass']} -> {new['pass']} pass")
            ok = False
        for kind in ("crash", "timeout"):
            if new[kind] > old[kind]:
                print(f"  REGRESSION {name}: {kind} {old[kind]} -> {new[kind]}")
                ok = False
    if ok:
        print("no regression against the baseline")
    return ok


def main():
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    p.add_argument("--repl", required=True, help="path to the zepra-repl binary")
    p.add_argument("--tests", required=True, help="path to a tc39/test262 checkout")
    p.add_argument("--dirs", nargs="+", default=DEFAULT_DIRS,
                   help=f"suite directories to run (default: {' '.join(DEFAULT_DIRS)})")
    p.add_argument("--filter", help="only tests whose path contains this text")
    p.add_argument("--sample", type=int, default=0,
                   help="run only N tests, chosen with a fixed seed")
    p.add_argument("--jobs", type=int, default=default_jobs(),
                   help="tests run at the same time (default: %(default)s here; one per"
                        " two CPUs, within half of the memory available)")
    p.add_argument("--results", help="write every test's result as JSON here")
    p.add_argument("--summary", help="write the summary as JSON here")
    p.add_argument("--baseline", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "baseline.json"),
                   help="summary to compare against")
    p.add_argument("--check", action="store_true",
                   help="exit non-zero when the score drops against the baseline")
    p.add_argument("--update-baseline", action="store_true",
                   help="overwrite the baseline with this run (full runs only)")
    args = p.parse_args()

    repl = os.path.abspath(args.repl)
    if not os.access(repl, os.X_OK):
        sys.exit(f"not an executable: {repl}")
    tests_root = os.path.abspath(args.tests)
    test_dir = os.path.join(tests_root, "test")
    if not os.path.isdir(test_dir):
        sys.exit(f"not a test262 checkout (no test/ directory): {tests_root}")

    files = collect(test_dir, args.dirs)
    if args.filter:
        files = [f for f in files if args.filter in f]
    if args.sample and args.sample < len(files):
        random.seed(1)  # the same sample every time, so runs compare
        files = sorted(random.sample(files, args.sample))
    if not files:
        sys.exit("no tests matched")
    print(f"running {len(files)} tests on {args.jobs} threads", flush=True)

    with tempfile.TemporaryDirectory(prefix="zepra-test262-") as work_dir:
        runner = Runner(repl, tests_root, work_dir)
        with ThreadPoolExecutor(args.jobs) as pool:
            results = list(pool.map(runner.run_one, files, chunksize=1))

    summary = summarize(results, args.dirs)
    print_summary(summary)
    for name, c in summary["by_directory"].items():
        print(f"  {name}: {c['pass']}/{c['pass'] + c['fail'] + c['crash'] + c['timeout']}"
              f" ({percent(c):.1f}%)")

    if args.results:
        with open(args.results, "w") as f:
            json.dump(results, f)
    if args.summary:
        with open(args.summary, "w") as f:
            json.dump(summary, f, indent=2)

    partial = bool(args.sample or args.filter) or sorted(args.dirs) != sorted(DEFAULT_DIRS)
    if args.update_baseline:
        if partial:
            sys.exit("--update-baseline needs a full run (no --sample, --filter or --dirs)")
        with open(args.baseline, "w") as f:
            json.dump(summary, f, indent=2)
            f.write("\n")
        print(f"baseline written to {args.baseline}")
        return 0

    if args.check:
        if partial:
            sys.exit("--check needs a full run (the baseline covers the whole suite)")
        if not os.path.exists(args.baseline):
            sys.exit(f"no baseline at {args.baseline}; run with --update-baseline first")
        with open(args.baseline) as f:
            baseline = json.load(f)
        return 0 if compare_to_baseline(summary, baseline) else 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
