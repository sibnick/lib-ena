#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Run the OFFICIAL TFB verify() classes directly against a live
target. [Ticket 46406a5425]

This tool executes the unmodified upstream verification code. It
imports toolset.test_types from a local clone of
github.com/TechEmpower/FrameworkBenchmarks and supplies only the
object binding and the stub config that the verify path touches. No
toolset CLI, no benchmark_config.json, no deployment, no database.

Setup:
  git clone --depth 1 https://github.com/TechEmpower/FrameworkBenchmarks
  export TFB_CLONE=/path/to/FrameworkBenchmarks
Host python needs requests and colorama, the two modules the verify
path imports. Both ship in Ubuntu packages (python3-requests,
python3-colorama).

Usage:
  ./tfb_verify_official_upstream.py <base-url>
  ./tfb_verify_official_upstream.py http://127.0.0.1:8080
"""

import os
import sys

CLONE = os.environ.get("TFB_CLONE", "/tmp/opencode/tfb")
sys.path.insert(0, CLONE)

try:
    from toolset.test_types.json.json import TestType as JsonTest
    from toolset.test_types.plaintext.plaintext import TestType as PlaintextTest
except ImportError as exc:
    sys.stderr.write(
        "[ERR] cannot import toolset from TFB_CLONE=%s: %s\n"
        "[ERR] clone github.com/TechEmpower/FrameworkBenchmarks "
        "and set TFB_CLONE.\n" % (CLONE, exc)
    )
    sys.exit(3)


class StubConfig:
    """The verify path for json and plaintext touches no config field."""

    pass


def _mk(base_cls, url_path, accept):
    """Bind a real upstream TestType without running its __init__."""

    class Bound(base_cls):
        pass

    t = Bound.__new__(Bound)
    t.config = StubConfig()
    t.name = "json" if base_cls is JsonTest else "plaintext"
    t.accept_header = accept
    t.headers = None
    t.body = None
    t.status = None
    if base_cls is JsonTest:
        t.json_url = url_path
    else:
        t.plaintext_url = url_path
    return t


def run(name, test, base_url):
    problems = test.verify(base_url)
    fails = [p for p in problems if p[0] == "fail"]
    warns = [p for p in problems if p[0] == "warn"]
    verdict = "FAIL" if fails else ("WARN" if warns else "PASS")
    print("%-10s %s" % (name, verdict))
    for level, reason, url in problems:
        if reason:
            print("    %-4s %s (%s)" % (level, reason, url))
    return verdict


def main():
    if len(sys.argv) != 2:
        sys.stderr.write("usage: %s <base-url>\n" % sys.argv[0])
        return 2
    base_url = sys.argv[1].rstrip("/")

    print("Official TFB verifier classes, run directly")
    print("clone: %s" % CLONE)
    print("base URL: %s" % base_url)
    print("")

    jt = _mk(JsonTest, "/json", JsonTest.accept("json"))
    pt = _mk(PlaintextTest, "/plaintext", PlaintextTest.accept("plaintext"))
    try:
        v1 = run("json", jt, base_url)
        v2 = run("plaintext", pt, base_url)
    except Exception as exc:  # target unreachable
        print("ERROR %s: %s" % (type(exc).__name__, exc))
        print("\nVERDICT: ERROR, target unreachable")
        return 2
    bad = any(v == "FAIL" for v in (v1, v2))
    print("")
    print("VERDICT: %s" % ("FAIL" if bad else "PASS"))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
