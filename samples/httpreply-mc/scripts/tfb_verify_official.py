#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""
Official-TFB verification checks, adapted to run standalone. [Ticket
46406a5425]

This script reproduces the verification logic of the official
TechEmpower FrameworkBenchmarks verifier for the two test types the
project implements: JSON (test type 1) and plaintext (test type 6).

Source of the logic, fetched 2026-12-12:
  github.com/TechEmpower/FrameworkBenchmarks
  commit 57d92fbec6f8fd7431bc77326dd0484e60c96e20
  toolset/test_types/verifications.py
  toolset/test_types/json/json.py
  toolset/test_types/plaintext/plaintext.py
  toolset/test_types/abstract_test_type.py

The functions below keep the official names and the official order of
checks. The literals are copied verbatim: the Content-Type regexes,
the Date format, the Accept headers, the expected bodies, and the
route-length rules. The request method follows the official one: one
GET per URL with the test-type Accept header and a 15 s timeout.

Why an adaptation and not the official tool: the official verifier
only runs inside the full TFB toolset. That toolset needs a
benchmark_config.json describing a framework deployment, pipenv with
requests, colorama, psycopg, docker, and AWS libraries, and it drives
the framework through its own deployer. The toolset cannot verify an
arbitrary live host. This script keeps only the verify() path, so it
can run against any live target: local, QEMU, or EC2.

Deliberate differences from the official tool, all documented:
  1. The date-cache probe sleeps 3 s between two requests, as the
     official verify_headers does. --date-sleep changes it.
  2. The official requests library decodes the body to str. This
     script decodes as UTF-8 with replacement. A non-UTF-8 body then
     fails the JSON or body checks, as it does upstream.
  3. One upstream line is a latent bug: in verify_helloworld_object
     the byte-count warn appends a 2-tuple without a level. This
     script keeps the level, so the tuple shape stays uniform.
  4. Warns do not change the exit code. The official run benches a
     framework that passes with warns. This script prints them.

Exit codes: 0 = PASS, no fail. 1 = FAIL, at least one fail. 2 = the
target was unreachable.

Usage:
  ./tfb_verify_official.py <host> [port]
  ./tfb_verify_official.py --base-url http://127.0.0.1:8080 --json
  TFV_JSON_URL=/json TFV_PLAINTEXT_URL=/plaintext ./tfb_verify_official.py
"""

import argparse
import json
import os
import re
import sys
import time
import urllib.request
from datetime import datetime
from http.client import HTTPSConnection, HTTPConnection

# Official accept headers, toolset/test_types/abstract_test_type.py.
ACCEPT_JSON = (
    "application/json,text/html;q=0.9,application/xhtml+xml;"
    "q=0.9,application/xml;q=0.8,*/*;q=0.7"
)
ACCEPT_PLAINTEXT = (
    "text/plain,text/html;q=0.9,application/xhtml+xml;"
    "q=0.9,application/xml;q=0.8,*/*;q=0.7"
)

# Official requests.get(url, timeout=15).
TIMEOUT_S = 15

# Official verify_headers sleeps 3 s before the date re-request.
DATE_SLEEP_S = 3.0

BASE_URL = "http://127.0.0.1:8080"


def request_headers_and_body_and_status(url, accept_header):
    """Official AbstractTestType.request_headers_and_body_and_status.

    Returns (headers, body, status). Header names are lower case, as
    in the official requests case-insensitive mapping.
    """
    scheme, rest = url.split("://", 1)
    hostport, _, path = rest.partition("/")
    path = "/" + path
    host, _, port = hostport.partition(":")
    port = int(port) if port else (443 if scheme == "https" else 80)
    conn_cls = HTTPSConnection if scheme == "https" else HTTPConnection

    conn = conn_cls(host, port, timeout=TIMEOUT_S)
    try:
        conn.request("GET", path, headers={"Accept": accept_header})
        resp = conn.getresponse()
        headers = {k.lower(): v for k, v in resp.getheaders()}
        raw = resp.read()
    except Exception as exc:
        raise ConnectionError("%s: %s" % (type(exc).__name__, exc)) from exc
    finally:
        conn.close()
    body = raw.decode("utf-8", errors="replace")
    return headers, body, resp.status


def basic_body_verification(body, url, is_json_check=True):
    """Official verifications.basic_body_verification, verbatim."""
    if body is None:
        return None, [("fail", "No response", url)]
    elif len(body) == 0:
        return None, [("fail", "Empty response", url)]

    if is_json_check:
        try:
            response = json.loads(body)
            return response, []
        except ValueError as ve:
            return None, [("fail", "Invalid JSON: %s" % ve, url)]

    return None, []


def verify_status(status, url, expected_status=200):
    """Official verifications.verify_status, verbatim."""
    problems = []
    if status is not expected_status:
        problems.append(
            (
                "fail",
                'Invalid response status, found "%s", did not match "%s"'
                % (status, expected_status),
                url,
            )
        )
    return problems


def verify_headers(headers, url, probe_url, should_be="json"):
    """Official verifications.verify_headers.

    The official probe re-requests the URL after sleep(3) through the
    caller-supplied request function. Here the probe re-requests the
    same URL with the accept header of the test type.
    """
    problems = []

    for v in (
        v for v in ("Server", "Date", "Content-Type") if v.lower() not in headers
    ):
        problems.append(("fail", "Required response header missing: %s" % v, url))

    if all(v.lower() not in headers for v in ("Content-Length", "Transfer-Encoding")):
        problems.append(
            (
                "fail",
                "Required response size header missing, please include "
                'either "Content-Length" or "Transfer-Encoding"',
                url,
            )
        )

    date = headers.get("Date")
    if date is not None:
        expected_date_format = "%a, %d %b %Y %H:%M:%S %Z"
        try:
            datetime.strptime(date, expected_date_format)
        except ValueError:
            problems.append(
                (
                    "warn",
                    'Invalid Date header, found "%s", did not match "%s".'
                    % (date, expected_date_format),
                    url,
                )
            )

    # Verify the date object isn't cached. Official: sleep(3), then
    # a second request, then compare the Date headers.
    accept = ACCEPT_JSON if should_be == "json" else ACCEPT_PLAINTEXT
    time.sleep(DATE_SLEEP_S)
    second_headers, _, _ = request_headers_and_body_and_status(probe_url, accept)
    second_date = second_headers.get("Date")
    if date is not None and date == second_date:
        problems.append(
            (
                "fail",
                'Invalid Cached Date. Found "%s" and "%s" on separate '
                "requests." % (date, second_date),
                url,
            )
        )

    content_type = headers.get("Content-Type")
    if content_type is not None:
        types = {
            "json": "^application/json(; ?charset=(UTF|utf)-8)?$",
            "html": "^text/html; ?charset=(UTF|utf)-8$",
            "plaintext": "^text/plain(; ?charset=(UTF|utf)-8)?$",
        }
        expected_type = types[should_be]

        if not re.match(expected_type, content_type):
            problems.append(
                (
                    "fail",
                    'Invalid Content-Type header, found "%s", did not '
                    'match "%s".' % (content_type, expected_type),
                    url,
                )
            )

    return problems


def verify_helloworld_object(json_object, url):
    """Official verifications.verify_helloworld_object.

    Verbatim except the byte-count warn tuple, which upstream builds
    without a level (documented difference 3).
    """
    problems = []

    try:
        # Make everything case insensitive
        json_object = {k.lower(): v.lower() for k, v in json_object.items()}
    except Exception:
        return [("fail", "Not a valid JSON object", url)]

    if "message" not in json_object:
        return [("fail", "Missing required key 'message'", url)]
    else:
        json_len = len(json_object)
        if json_len > 1:
            additional = ", ".join([k for k in json_object.keys() if k != "message"])
            problems.append(
                (
                    "warn",
                    "Too many JSON key/value pairs, consider removing: %s" % additional,
                    url,
                )
            )
        if json_len > 27:
            problems.append(
                (
                    "warn",
                    "%s additional response byte(s) found. Consider "
                    "removing unnecessary whitespace." % (json_len - 26),
                    url,
                )
            )
        message = json_object["message"]

        if message != "hello, world!":
            return [
                ("fail", "Expected message of 'hello, world!', got '%s'" % message, url)
            ]
        return problems


def verify_json(base_url, json_url):
    """Official TestType.verify from toolset/test_types/json/json.py."""
    url = base_url + json_url
    headers, body, status = request_headers_and_body_and_status(url, ACCEPT_JSON)

    response, problems = basic_body_verification(body, url)

    # json_url should be at least "/json"
    if len(json_url) < 5:
        problems.append(
            (
                "fail",
                "Route for json must be at least 5 characters, found "
                "'{}' instead".format(json_url),
                url,
            )
        )

    if len(problems) > 0:
        return problems

    problems += verify_helloworld_object(response, url)
    problems += verify_status(status, url)
    problems += verify_headers(headers, url, url, should_be="json")

    if len(problems) > 0:
        return problems
    return [("pass", "", url)]


def verify_plaintext(base_url, plaintext_url):
    """Official verify from toolset/test_types/plaintext/plaintext.py."""
    url = base_url + plaintext_url
    headers, body, status = request_headers_and_body_and_status(url, ACCEPT_PLAINTEXT)

    _, problems = basic_body_verification(body, url, is_json_check=False)

    # plaintext_url should be at least "/plaintext"
    if len(plaintext_url) < 10:
        problems.append(
            (
                "fail",
                "Route for plaintext must be at least 10 characters, "
                "found '{}' instead".format(plaintext_url),
                url,
            )
        )

    if len(problems) > 0:
        return problems

    # Case insensitive
    body = body.lower()
    expected = "hello, world!"
    extra_bytes = len(body) - len(expected)

    if expected not in body:
        return [("fail", "Could not find 'Hello, World!' in response.", url)]

    if extra_bytes > 0:
        problems.append(
            (
                "warn",
                "Server is returning %s more bytes than are required. "
                "This may negatively affect benchmark performance." % extra_bytes,
                url,
            )
        )

    problems += verify_status(status, url)
    problems += verify_headers(headers, url, url, should_be="plaintext")

    if len(problems) == 0:
        return [("pass", "", url)]
    return problems


def outcome(problems):
    """Official outcome rule: any fail fails, else warns warn, else
    pass."""
    if any(p[0] == "fail" for p in problems):
        return "FAIL"
    if any(p[0] == "warn" for p in problems):
        return "WARN"
    return "PASS"


def main():
    global BASE_URL, DATE_SLEEP_S

    parser = argparse.ArgumentParser(
        description="Adapted official TFB verifier for json and plaintext."
    )
    parser.add_argument(
        "host",
        nargs="?",
        default=None,
        help="target host (default: TFV_TARGET or 127.0.0.1)",
    )
    parser.add_argument(
        "port", nargs="?", default=None, help="target port (default: 8080)"
    )
    parser.add_argument(
        "--base-url", default=None, help="full base URL, overrides host and port"
    )
    parser.add_argument(
        "--json", action="store_true", help="verify only the JSON test type"
    )
    parser.add_argument(
        "--plaintext", action="store_true", help="verify only the plaintext test type"
    )
    parser.add_argument("--json-url", default=os.environ.get("TFV_JSON_URL", "/json"))
    parser.add_argument(
        "--plaintext-url", default=os.environ.get("TFV_PLAINTEXT_URL", "/plaintext")
    )
    parser.add_argument(
        "--date-sleep",
        type=float,
        default=DATE_SLEEP_S,
        help="seconds between the two Date requests (official: 3)",
    )
    args = parser.parse_args()

    if args.base_url:
        BASE_URL = args.base_url.rstrip("/")
    elif args.host:
        BASE_URL = "http://%s:%s" % (args.host, args.port or "8080")
    else:
        target = os.environ.get("TFV_TARGET", "127.0.0.1:8080")
        host, _, port = target.partition(":")
        BASE_URL = "http://%s:%s" % (host, port or "8080")
    DATE_SLEEP_S = args.date_sleep

    run_json = args.json or not args.plaintext
    run_plaintext = args.plaintext or not args.json

    print("Adapted official TFB verifier")
    print("base URL:   %s" % BASE_URL)
    print(
        "source:     FrameworkBenchmarks@57d92fbe toolset/"
        "test_types/{verifications,json,plaintext}.py"
    )
    print("date sleep: %.1f s" % DATE_SLEEP_S)
    print("")

    any_fail = False
    for name, fn, url_path in (
        ("json", verify_json, args.json_url),
        ("plaintext", verify_plaintext, args.plaintext_url),
    ):
        if name == "json" and not run_json:
            continue
        if name == "plaintext" and not run_plaintext:
            continue
        try:
            problems = fn(BASE_URL, url_path)
        except ConnectionError as exc:
            print("%-10s ERROR %s" % (name, exc))
            print("\nVERDICT: ERROR, target unreachable")
            return 2
        verdict = outcome(problems)
        if verdict == "FAIL":
            any_fail = True
        print("%-10s %s" % (name, verdict))
        for level, reason, tested in problems:
            if reason:
                print("    %-4s %s (%s)" % (level, reason, tested))

    print("")
    print("VERDICT: %s" % ("FAIL" if any_fail else "PASS"))
    return 1 if any_fail else 0


if __name__ == "__main__":
    sys.exit(main())
