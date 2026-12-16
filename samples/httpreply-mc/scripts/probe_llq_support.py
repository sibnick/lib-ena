#!/usr/bin/env python3
"""Probe EC2 instance types for ENA LLQ support. [Ticket 270874160b]

Launches the httpreply-mc target once per instance type with a kernel
built with CONFIG_LIBENA_LLQ=y, then reads the boot console. The ENA
driver logs one of:

  ena: LLQ: enabled (...)        -> the device supports LLQ
  ena: LLQ: not supported ...    -> the device does not support LLQ

Capture paths, in order:

1. get-console-output. Nitro v2/v3 post the serial buffer at boot and
   reboot. Nitro v4+ returns zero bytes there.
2. get-console-screenshot plus tesseract OCR. The kernel mirrors the
   console to the VGA text buffer (CONFIG_LIBVGACONS=y), so the boot
   log is readable as an image on hosts with no console posting.

Note: ModifyInstanceAttribute has no console-output attribute in the
EC2 API. An earlier revision of this script called one. That call
failed and the failure was ignored. It is removed. [Ticket 270874160b]

The AMI registers with BootMode=legacy-bios. The GRUB disk image is
BIOS/MBR. The pin stops Nitro v4+ hosts from choosing UEFI by default
and failing to boot the disk.

With --uefi before the arguments, the script builds the UEFI disk
instead: the EFI-stub kernel on an ESP, no GRUB, and the AMI registers
with BootMode=uefi. That path targets the Nitro v4+ hosts (c7a, c7i,
c8i) where the BIOS disk posts zero console bytes on every capture
channel. [Ticket 4c93afcdfc]

UEFI capture facts from the 2026-12-11 run [Ticket 4c93afcdfc]:
get-console-output works on c7a under UEFI. The VGA mirror is gone
(libvgacons fails under the EFI stub), so path 2 does not apply. The
host console ring is small: an app that keeps printing can push the
early ena lines out before the first poll.

The script tears each probe instance down before the next type, then
removes the AMI and snapshot.

usage: probe_llq_support.py [--uefi] [KERNEL] TYPE [TYPE ...]
  KERNEL defaults to build/kernel_llq_on. For --uefi the kernel must be
  an EFI-stub build (configs/uefi-4q.config). build/kernel_uefi_llq_on
  is the matching default.
  TYPE list defaults to a curated set of x86_64 types across Nitro
  generations. c6i.large is excluded: it is known to reject LLQ.
"""

import argparse
import atexit
import base64
import json
import math
import os
import signal
import shutil
import subprocess
import sys
import tempfile
import time
import uuid
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from aws_env import (  # noqa: E402
    AWS_REGION,
    SUBNET_ID,
    SG_ID,
    GATEWAY_IP,
    NETMASK,
    TARGET_PRIVATE_IP,
)
from run_ec2_verification import (  # noqa: E402
    create_bootable_disk,
    create_bootable_disk_uefi,
    upload_ebs_snapshot,
    register_ami,
)

SAMPLE_DIR = Path(__file__).resolve().parent.parent

DEFAULT_TYPES = [
    "c5n.large",  # Nitro v2
    "m5n.large",  # Nitro v2
    "m5dn.large",  # Nitro v2
    "c6a.large",  # Nitro v3, AMD
    "c6in.large",  # Nitro v3, network optimized
    "m6in.large",  # Nitro v3, network optimized
    "c6id.large",  # Nitro v3, storage optimized
    "c7a.large",  # Nitro v4, AMD
    "m6a.large",  # Nitro v3, AMD
]


def aws(args, timeout=120):
    """Run an aws command. Return (rc, stdout, stderr)."""
    p = subprocess.run(
        ["aws"] + args + ["--region", AWS_REGION],
        capture_output=True,
        text=True,
        errors="replace",
        timeout=timeout,
    )
    return p.returncode, p.stdout.strip(), p.stderr.strip()


def cost_guard(itypes, max_runtime):
    """Return a conservative cost estimate, or fail closed."""
    if max_runtime <= 60 or max_runtime > 720:
        raise ValueError("max runtime must be in 61..720 seconds")
    total = 5.0  # Reserve for snapshot, storage, requests, and taxes.
    for itype in itypes:
        filters = [
            ("instanceType", itype),
            ("regionCode", AWS_REGION),
            ("operatingSystem", "Linux"),
            ("tenancy", "Shared"),
            ("preInstalledSw", "NA"),
            ("capacitystatus", "Used"),
        ]
        args = ["pricing", "get-products", "--service-code", "AmazonEC2", "--filters"]
        args.extend(f"Type=TERM_MATCH,Field={k},Value={v}" for k, v in filters)
        rc, out, err = aws(args + ["--output", "json"])
        if rc:
            raise RuntimeError(f"price lookup failed: {err}")
        products = json.loads(out).get("PriceList", [])
        rates = []
        for product in products:
            terms = json.loads(product).get("terms", {}).get("OnDemand", {})
            for term in terms.values():
                for dimension in term.get("priceDimensions", {}).values():
                    if dimension.get("unit") == "Hrs":
                        rates.append(float(dimension["pricePerUnit"]["USD"]))
        if len(rates) != 1 or not math.isfinite(rates[0]) or rates[0] <= 0:
            raise RuntimeError(f"no unique on-demand hourly price for {itype}")
        # Round each instance up to a full hour.
        total += rates[0]
    if total > 15.0:
        raise RuntimeError(f"estimated cost ${total:.4f} exceeds $15")
    return total


def wait_resource_absent(args, key, limit=120):
    deadline = time.monotonic() + limit
    while time.monotonic() < deadline:
        rc, out, err = aws(args + ["--output", "json"], timeout=20)
        if rc:
            raise RuntimeError(f"cannot verify {key}: {err}")
        data = json.loads(out)
        if key not in data or not isinstance(data[key], list):
            raise RuntimeError(f"invalid {key} response")
        if not data[key]:
            return
        time.sleep(5)
    raise RuntimeError(f"{key} did not disappear")


def retry_cleanup(args, limit=120, absent_error=None):
    deadline = time.monotonic() + limit
    err = ""
    while time.monotonic() < deadline:
        try:
            rc, _, err = aws(args, timeout=20)
            if rc == 0 or (absent_error and absent_error in err):
                return
        except subprocess.SubprocessError as exc:
            err = str(exc)
        time.sleep(5)
    raise RuntimeError(f"cleanup request failed: {err}")


def cleanup_permission_preflight(snapshot_id="snap-0123456789abcdef0"):
    """Check only permissions that EC2 confirms with DryRunOperation."""
    rc, out, err = aws(["ec2", "describe-instances", "--output", "json"])
    if rc:
        raise RuntimeError(f"cannot list instances: {err}")
    reservations = json.loads(out).get("Reservations", [])
    ids = [i["InstanceId"] for r in reservations for i in r.get("Instances", [])]
    checks = [
        ("deregister-image", "--image-id", "ami-0123456789abcdef0"),
        ("delete-snapshot", "--snapshot-id", snapshot_id),
    ]
    if ids:
        checks.append(("terminate-instances", "--instance-ids", ids[0]))
    verified = bool(ids)
    for operation, option, resource in checks:
        rc, _, err = aws(["ec2", operation, option, resource, "--dry-run"])
        if rc != 0 and "DryRunOperation" in err:
            continue
        if "InvalidSnapshotID" in err or "InvalidInstanceID.NotFound" in err:
            print(f"[PREFLIGHT] {operation} permission inconclusive: {err}", flush=True)
            verified = False
            continue
        raise RuntimeError(f"{operation} permission not verified: {err}")
    return verified


class ProbeState:
    """Persist resource IDs before the probe proceeds to the next step."""

    def __init__(self, path, *, load=False, token=None, workdir=None):
        self.path = Path(path)
        if load:
            self.data = json.loads(self.path.read_text())
            if set(self.data) != {
                "instance",
                "ami",
                "snapshot",
                "pending",
                "token",
                "workdir",
            }:
                raise ValueError("invalid probe state file")
        else:
            if self.path.exists():
                raise FileExistsError(self.path)
            self.data = {
                "instance": None,
                "ami": None,
                "snapshot": None,
                "pending": None,
                "token": token,
                "workdir": workdir,
            }
            self.save()

    def save(self):
        tmp = self.path.with_name(self.path.name + ".tmp")
        tmp.write_text(json.dumps(self.data, indent=2) + "\n")
        os.replace(tmp, self.path)

    def pending(self, name):
        self.data["pending"] = name
        self.save()

    def created(self, name, ident):
        self.data[name] = ident
        self.data["pending"] = None
        self.save()

    def resolve_pending(self):
        kind = self.data["pending"]
        if not kind:
            return
        token = self.data["token"]
        if not token:
            raise RuntimeError("pending resource has no recovery tag")
        if kind == "instance":
            args = [
                "ec2",
                "describe-instances",
                "--filters",
                f"Name=tag:ProbeRun,Values={token}",
                "--output",
                "json",
            ]
            key = "Reservations"
        elif kind == "ami":
            args = [
                "ec2",
                "describe-images",
                "--owners",
                "self",
                "--filters",
                f"Name=tag:ProbeRun,Values={token}",
                "--output",
                "json",
            ]
            key = "Images"
        elif kind == "snapshot":
            args = [
                "ec2",
                "describe-snapshots",
                "--owner-ids",
                "self",
                "--filters",
                f"Name=tag:ProbeRun,Values={token}",
                "--output",
                "json",
            ]
            key = "Snapshots"
        else:
            raise RuntimeError(f"unknown pending resource: {kind}")
        # A failed create request can still have created a resource.
        for _ in range(12):
            rc, out, err = aws(args, timeout=20)
            if rc:
                raise RuntimeError(f"cannot discover {kind}: {err}")
            items = json.loads(out).get(key, [])
            if kind == "instance":
                items = [
                    i
                    for r in items
                    for i in r.get("Instances", [])
                    if i.get("State", {}).get("Name") != "terminated"
                ]
            if len(items) > 1:
                raise RuntimeError(f"multiple {kind} resources for {token}")
            if items:
                field = {
                    "instance": "InstanceId",
                    "ami": "ImageId",
                    "snapshot": "SnapshotId",
                }[kind]
                self.created(kind, items[0][field])
                return
            time.sleep(5)
        raise RuntimeError(
            f"unresolved {kind} creation for {token}; check AWS and {self.path}"
        )

    def terminate_instance(self):
        iid = self.data["instance"]
        if not iid:
            return
        retry_cleanup(["ec2", "terminate-instances", "--instance-ids", iid])
        if wait_state(iid, "terminated") != "terminated":
            raise RuntimeError(f"instance {iid} termination not verified")
        token = self.data["token"]
        if token:
            wait_resource_absent(
                [
                    "ec2",
                    "describe-volumes",
                    "--filters",
                    f"Name=tag:ProbeRun,Values={token}",
                ],
                "Volumes",
                limit=480,
            )
        self.data["instance"] = None
        self.save()

    def cleanup(self):
        failures = []
        try:
            self.resolve_pending()
        except Exception as exc:
            failures.append(str(exc))
        try:
            self.terminate_instance()
        except Exception as exc:
            failures.append(str(exc))
        if self.data["pending"] or self.data["instance"]:
            raise RuntimeError("; ".join(failures) + f"; state: {self.path}")
        ami = self.data["ami"]
        if ami:
            try:
                retry_cleanup(
                    ["ec2", "deregister-image", "--image-id", ami],
                    absent_error="InvalidAMIID.NotFound",
                )
                wait_resource_absent(
                    [
                        "ec2",
                        "describe-images",
                        "--owners",
                        "self",
                        "--filters",
                        f"Name=image-id,Values={ami}",
                    ],
                    "Images",
                )
                self.data["ami"] = None
                self.save()
            except Exception as exc:
                failures.append(f"image {ami} removal not verified: {exc}")
        snap = self.data["snapshot"]
        if snap and not self.data["ami"]:
            try:
                retry_cleanup(
                    ["ec2", "delete-snapshot", "--snapshot-id", snap],
                    absent_error="InvalidSnapshot.NotFound",
                )
                wait_resource_absent(
                    [
                        "ec2",
                        "describe-snapshots",
                        "--owner-ids",
                        "self",
                        "--filters",
                        f"Name=snapshot-id,Values={snap}",
                    ],
                    "Snapshots",
                )
                self.data["snapshot"] = None
                self.save()
            except Exception as exc:
                failures.append(f"snapshot {snap} removal not verified: {exc}")
        if self.data["pending"]:
            failures.append(f"unresolved creation: {self.data['pending']}")
        if failures:
            raise RuntimeError("; ".join(failures) + f"; state: {self.path}")


def ip_free():
    rc, out, _ = aws(
        [
            "ec2",
            "describe-network-interfaces",
            "--filters",
            f"Name=addresses.private-ip-address,Values={TARGET_PRIVATE_IP}",
            "--query",
            "NetworkInterfaces[].NetworkInterfaceId",
            "--output",
            "json",
        ]
    )
    return rc == 0 and not json.loads(out or "[]")


def wait_ip_free(limit=300):
    start = time.time()
    while time.time() - start < limit:
        if ip_free():
            return True
        time.sleep(10)
    return False


def instance_state(iid):
    rc, out, _ = aws(
        [
            "ec2",
            "describe-instances",
            "--instance-ids",
            iid,
            "--query",
            "Reservations[].Instances[].State.Name",
            "--output",
            "text",
        ]
    )
    return out.split()[0] if rc == 0 and out else "unknown"


def wait_state(iid, want, limit=480):
    start = time.time()
    while time.time() - start < limit:
        st = instance_state(iid)
        if st in (want, "gone"):
            return st
        time.sleep(10)
    return instance_state(iid)


def console_once(iid):
    """One get-console-output sample. Return the text, or '' on error."""
    rc, out, _ = aws(
        [
            "ec2",
            "get-console-output",
            "--instance-id",
            iid,
            "--latest",
            "--query",
            "Output",
            "--output",
            "text",
        ]
    )
    return out if rc == 0 else ""


def screenshot_text(iid):
    """One get-console-screenshot sample, OCR'd. Return text or ''."""
    rc, out, _ = aws(
        [
            "ec2",
            "get-console-screenshot",
            "--instance-id",
            iid,
            "--query",
            "ScreenshotData",
            "--output",
            "text",
        ],
        timeout=180,
    )
    if rc != 0 or not out:
        return ""
    png = base64.b64decode(out)
    with tempfile.NamedTemporaryFile(suffix=".png", delete=False) as f:
        f.write(png)
        png_path = f.name
    try:
        p = subprocess.run(
            ["tesseract", png_path, "-", "--psm", "6"],
            capture_output=True,
            text=True,
            timeout=60,
        )
        return p.stdout if p.returncode == 0 else ""
    finally:
        os.unlink(png_path)


def capture(iid, marker="LLQ", limit=150):
    """Sample both capture paths until the marker appears or time is up.

    Return (text, source). source is "console", "screenshot", or "".
    Screenshots are taken first and often: the VGA screen scrolls, so
    the LLQ line may only be visible for a short window after boot.
    """
    start = time.time()
    best_console = ""
    best_shot = ""
    while time.time() - start < limit:
        shot = screenshot_text(iid)
        if shot:
            best_shot = shot
            if marker in shot:
                return shot, "screenshot"
        con = console_once(iid)
        if con:
            best_console = con
            if marker in con:
                return con, "console"
        time.sleep(10)
    if best_console:
        return best_console, "console"
    return best_shot, "screenshot" if best_shot else ""


def probe(ami, itype, state, max_runtime, evidence, uefi=False, permission_only=False):
    token = state.data["token"]
    state.pending("instance")
    # Start cleanup one minute before the 12-minute limit.
    signal.alarm(max_runtime - 60)
    old_mask = signal.pthread_sigmask(
        signal.SIG_BLOCK, {signal.SIGINT, signal.SIGTERM, signal.SIGALRM}
    )
    try:
        rc, out, err = aws(
            [
                "ec2",
                "run-instances",
                "--image-id",
                ami,
                "--instance-type",
                itype,
                "--security-group-ids",
                SG_ID,
                "--subnet-id",
                SUBNET_ID,
                "--private-ip-address",
                TARGET_PRIVATE_IP,
                "--count",
                "1",
                "--client-token",
                token + "-" + itype,
                "--tag-specifications",
                f"ResourceType=instance,Tags=[{{Key=ProbeRun,Value={token}}}]",
                f"ResourceType=volume,Tags=[{{Key=ProbeRun,Value={token}}}]",
                "--query",
                "Instances[0].InstanceId",
                "--output",
                "text",
            ],
            timeout=30,
        )
        if rc:
            raise RuntimeError(f"launch failed, outcome unknown: {err}")
        iid = out.strip()
        if not iid.startswith("i-"):
            raise RuntimeError(f"invalid instance ID: {iid}")
        state.created("instance", iid)
        (evidence / f"{itype}_launch.json").write_text(
            json.dumps(
                {
                    "instance": iid,
                    "ami": ami,
                    "snapshot": state.data["snapshot"],
                    "start_unix": time.time(),
                    "max_runtime": max_runtime,
                },
                indent=2,
            )
            + "\n"
        )
    finally:
        signal.pthread_sigmask(signal.SIG_SETMASK, old_mask)
    print(f"[PROBE] {itype}: launched {iid}", flush=True)
    verdict = "error"
    try:
        if permission_only:
            rc, _, err = aws(
                ["ec2", "terminate-instances", "--instance-ids", iid, "--dry-run"],
                timeout=20,
            )
            if rc == 0 or "DryRunOperation" not in err:
                raise RuntimeError(f"termination permission not verified: {err}")
            print(f"[PREFLIGHT] termination dry-run accepted for {iid}", flush=True)
            return "permission-verified"
        if wait_state(iid, "running", limit=480) != "running":
            return "launch-fail"
        if uefi:
            deadline = time.monotonic() + 150
            text = ""
            while time.monotonic() < deadline:
                rc, raw, err = aws(
                    [
                        "ec2",
                        "get-console-output",
                        "--instance-id",
                        iid,
                        "--latest",
                        "--output",
                        "json",
                    ],
                    timeout=20,
                )
                if rc == 0:
                    (evidence / f"{itype}_console_raw.json").write_text(raw + "\n")
                    text = json.loads(raw).get("Output") or ""
                    (evidence / f"{itype}_console.txt").write_text(text)
                    if "probe halt" in text:
                        break
                time.sleep(5)
            source = "console"
        else:
            text, source = capture(iid)
            (evidence / f"{itype}_console.txt").write_text(text)
        line = next((l for l in text.splitlines() if "LLQ" in l), "")
        if "LLQ:" in line and any(
            s in line for s in ("not supported", "disabled", "failed")
        ):
            verdict = "unsupported"
        elif "LLQ:" in line and "enabled" in line:
            verdict = "SUPPORTED"
        elif text:
            verdict = f"no-llq-line({source},{len(text)}B)"
        else:
            verdict = "no-console"
        print(f"[PROBE] {itype}: {verdict} ({line[:120]})", flush=True)
        return verdict
    finally:
        signal.alarm(0)
        state.terminate_instance()
        launch_file = evidence / f"{itype}_launch.json"
        details = json.loads(launch_file.read_text())
        details["terminated_verified_unix"] = time.time()
        launch_file.write_text(json.dumps(details, indent=2) + "\n")


def main():
    parser = argparse.ArgumentParser(description="Probe ENA with tracked AWS cleanup")
    parser.add_argument("--preflight", "--dry-run", action="store_true")
    parser.add_argument("--uefi", action="store_true")
    parser.add_argument(
        "--permission-test-ami", help="launch and immediately terminate one t3.nano"
    )
    parser.add_argument("--max-runtime", type=int, default=720)
    parser.add_argument("--permission-snapshot-id", default="snap-0123456789abcdef0")
    parser.add_argument("--evidence-dir", type=Path)
    parser.add_argument("--recover", type=Path)
    parser.add_argument("items", nargs="*")
    options = parser.parse_args()
    if options.recover:
        try:
            ProbeState(options.recover, load=True).cleanup()
            return 0
        except Exception as exc:
            print(f"[RECOVER] FAILED: {exc}", file=sys.stderr)
            return 1

    items = options.items[:]
    if items and Path(items[0]).is_file():
        kernel = Path(items.pop(0)).resolve()
    else:
        name = "kernel_uefi_llq_on" if options.uefi else "kernel_llq_on"
        kernel = SAMPLE_DIR / "build" / name
    if options.permission_test_ami and items:
        print("[ERR] permission test takes no instance types", file=sys.stderr)
        return 1
    types = ["t3.nano"] if options.permission_test_ami else (items or DEFAULT_TYPES)
    if len(set(types)) != len(types):
        print("[ERR] duplicate instance types", file=sys.stderr)
        return 1
    try:
        estimate = cost_guard(
            types + (["c7a.large"] if options.permission_test_ami else []),
            options.max_runtime,
        )
        print(
            f"[PREFLIGHT] one hour per instance plus $5 reserve: ${estimate:.4f}",
            flush=True,
        )
        termination_verified = cleanup_permission_preflight(
            options.permission_snapshot_id
        )
        if not termination_verified:
            print(
                "[PREFLIGHT] termination permission inconclusive: no instance exists",
                flush=True,
            )
    except (ValueError, RuntimeError, OSError, subprocess.SubprocessError) as exc:
        print(f"[PREFLIGHT] FAILED: {exc}", file=sys.stderr)
        return 1
    if options.preflight:
        return 0 if termination_verified else 1
    if not options.permission_test_ami and not kernel.is_file():
        print(f"[ERR] kernel not found: {kernel}", file=sys.stderr)
        return 1

    root = (
        Path("/tmp/opencode")
        if Path("/tmp/opencode").is_dir()
        else Path(tempfile.gettempdir())
    )
    evidence = Path(
        tempfile.mkdtemp(prefix="ena-probe-evidence-", dir=options.evidence_dir or root)
    )
    workdir = Path(tempfile.mkdtemp(prefix="ena-probe-work-", dir=root))
    (workdir / "build").mkdir()
    token = "ena43-" + uuid.uuid4().hex
    state = ProbeState(evidence / "state.json", token=token, workdir=str(workdir))
    print(f"[PROBE] state={state.path} evidence={evidence} token={token}", flush=True)
    cleanup_done = False

    def cleanup_at_exit():
        nonlocal cleanup_done
        if cleanup_done:
            return
        signal.alarm(0)
        try:
            state.cleanup()
            cleanup_done = True
        except Exception as exc:
            print(f"[CLEANUP] FAILED: {exc}", file=sys.stderr, flush=True)

    def on_signal(signum, _frame):
        raise InterruptedError(f"signal {signum}")

    atexit.register(cleanup_at_exit)
    for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGALRM):
        signal.signal(sig, on_signal)
    result = 0
    try:
        if options.permission_test_ami:
            if not wait_ip_free():
                raise RuntimeError(f"{TARGET_PRIVATE_IP} is not free")
            probe(
                options.permission_test_ami,
                "t3.nano",
                state,
                options.max_runtime,
                evidence,
                permission_only=True,
            )
        else:
            if options.uefi:
                cidr = sum(bin(int(x)).count("1") for x in NETMASK.split("."))
                cmdline = (
                    f"unikraft netdev.ip={TARGET_PRIVATE_IP}/{cidr}:{GATEWAY_IP} --"
                )
                disk = create_bootable_disk_uefi(kernel, workdir, cmdline)
            else:
                disk = create_bootable_disk(kernel, workdir)
            state.pending("snapshot")
            snap = upload_ebs_snapshot(
                disk,
                workdir,
                on_created=lambda ident: state.created("snapshot", ident),
                run_token=token,
            )
            state.pending("ami")
            ami = register_ami(
                snap,
                boot_mode="uefi" if options.uefi else "legacy-bios",
                on_created=lambda ident: state.created("ami", ident),
                run_token=token,
            )
            print(
                f"[PROBE] ami={ami} snapshot={snap} start={time.time():.0f}", flush=True
            )
            for itype in types:
                if not wait_ip_free():
                    raise RuntimeError(f"{TARGET_PRIVATE_IP} is not free")
                verdict = probe(
                    ami, itype, state, options.max_runtime, evidence, options.uefi
                )
                if verdict in ("launch-fail", "no-console"):
                    raise RuntimeError(f"{itype}: {verdict}")
    except Exception as exc:
        result = 1
        print(f"[PROBE] FAILED: {exc}", file=sys.stderr, flush=True)
    finally:
        signal.alarm(0)
        for sig in (signal.SIGINT, signal.SIGTERM, signal.SIGALRM):
            signal.signal(sig, signal.SIG_IGN)
        cleanup_at_exit()
        if not cleanup_done:
            result = 1
        shutil.rmtree(workdir)
    print(
        f"[PROBE] end={time.time():.0f} cleanup={'ok' if cleanup_done else 'FAILED'}",
        flush=True,
    )
    return result


if __name__ == "__main__":
    sys.exit(main())
