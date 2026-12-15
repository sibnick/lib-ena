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

import base64
import json
import os
import subprocess
import sys
import tempfile
import time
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
    _, out, _ = aws(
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
    return out.split()[0] if out else "gone"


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


def probe(ami, itype):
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
            "--tag-specifications",
            "ResourceType=instance,Tags=[{Key=Name,Value=llq-probe}]",
            "--query",
            "Instances[0].InstanceId",
            "--output",
            "text",
        ]
    )
    if rc != 0:
        print(f"[PROBE] {itype}: launch failed: {err.splitlines()[-1] if err else ''}")
        return None
    iid = out.strip()
    print(f"[PROBE] {itype}: launched {iid}")
    verdict = "error"
    text, source = "", ""
    try:
        if wait_state(iid, "running") != "running":
            print(f"[PROBE] {itype}: never reached running")
            verdict = "launch-fail"
        else:
            text, source = capture(iid)
            line = next((l for l in text.splitlines() if "LLQ" in l), "")
            if "LLQ:" in line and (
                "not supported" in line or "disabled" in line or "failed" in line
            ):
                verdict = "unsupported"
            elif "LLQ:" in line and "enabled" in line:
                verdict = "SUPPORTED"
            elif "LLQ:" in line:
                verdict = f"llq-other({line[:60]})"
            elif text:
                verdict = f"no-llq-line({source},{len(text)}B)"
            else:
                verdict = "no-console"
            print(f"[PROBE] {itype}: {verdict}  ({line[:120]})")
        if text:
            print(f"[PROBE] {itype}: capture source={source}")
            print("---- captured text (tail 30) ----")
            print("\n".join(text.splitlines()[-30:]))
            print("---------------------------------")
    finally:
        aws(["ec2", "terminate-instances", "--instance-ids", iid])
        wait_state(iid, "terminated")
    return verdict


def main():
    args = sys.argv[1:]
    uefi = False
    if args and args[0] == "--uefi":
        uefi = True
        args = args[1:]
    if args and Path(args[0]).exists():
        kernel = Path(args[0]).resolve()
        types = args[1:] or DEFAULT_TYPES
    else:
        name = "kernel_uefi_llq_on" if uefi else "kernel_llq_on"
        kernel = SAMPLE_DIR / "build" / name
        types = args or DEFAULT_TYPES
    if not kernel.exists():
        print(f"[ERR] kernel not found: {kernel}")
        sys.exit(1)

    snap = None
    ami = None
    results = {}
    try:
        if uefi:
            cidr = sum(bin(int(x)).count("1") for x in NETMASK.split("."))
            cmdline = (
                f"unikraft netdev.ip={TARGET_PRIVATE_IP}/{cidr}:{GATEWAY_IP} --"
            )
            disk = create_bootable_disk_uefi(kernel, SAMPLE_DIR, cmdline)
            snap = upload_ebs_snapshot(disk, SAMPLE_DIR)
            ami = register_ami(snap, boot_mode="uefi")
        else:
            disk = create_bootable_disk(kernel, SAMPLE_DIR)
            snap = upload_ebs_snapshot(disk, SAMPLE_DIR)
            ami = register_ami(snap)

        for itype in types:
            if not wait_ip_free():
                print(f"[ERR] {TARGET_PRIVATE_IP} still bound; aborting probe loop")
                break
            results[itype] = probe(ami, itype)
    finally:
        if ami:
            aws(["ec2", "deregister-image", "--image-id", ami])
            time.sleep(5)
        if snap:
            aws(["ec2", "delete-snapshot", "--snapshot-id", snap])

    print("\n=== LLQ probe summary ===")
    for t, v in results.items():
        print(f"  {t:14s} {v}")


if __name__ == "__main__":
    main()
