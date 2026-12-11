#!/usr/bin/env python3
"""Probe EC2 instance types for the ENA TX offload capability word.
[Ticket 50409718fd]

Launches the httpreply-mc target once per instance type with a kernel
built from trunk. The driver prints one line at init:

  ena: offload: tx_caps=0x........ tso_ipv4=.. l3_csum_ipv4=..
       l4_ipv4_csum_part=.. l4_ipv4_csum_full=..

The build also carries CONFIG_LIBENA_LLQ=y, so the same boot console
shows the LLQ marker line. The script records both lines per type. It
boots only: no client, no traffic, no benchmarks. It terminates each
instance as soon as the console shows the offload line, then removes
the AMI and the snapshot.

All target types are Nitro v2 or v3. The BIOS/MBR GRUB disk boots
there, and get-console-output posts the serial buffer. Capture order:

1. get-console-output, polled until the marker shows.
2. get-console-screenshot plus tesseract OCR, used only when the
   console posts zero bytes.

usage: probe_tx_caps.py [KERNEL] TYPE [TYPE ...]
  KERNEL defaults to build/httpreply-mc_qemu-x86_64.
Set TARGET_PRIVATE_IP to a free private IP before you run the script.
The IP is baked into the GRUB command line, so the script probes one
type at a time and terminates before the next launch.
"""

import json
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from aws_env import SG_ID, SUBNET_ID, TARGET_PRIVATE_IP  # noqa: E402
from probe_llq_support import (  # noqa: E402
    aws,
    console_once,
    screenshot_text,
    wait_ip_free,
    wait_state,
)
from run_ec2_verification import (  # noqa: E402
    create_bootable_disk,
    register_ami,
    upload_ebs_snapshot,
)

SAMPLE_DIR = Path(__file__).resolve().parent.parent
MARKER = "offload:"
DATE_STR = time.strftime("%Y-%d-%m")


def capture(iid, marker, limit=240):
    """Poll until the marker shows or time runs out.

    Return (text, source). The console path is primary on Nitro v2/v3.
    The screenshot path is the fallback when the console posts nothing.
    """
    start = time.time()
    best_console = ""
    best_shot = ""
    while time.time() - start < limit:
        con = console_once(iid)
        if con:
            best_console = con
            if marker in con:
                return con, "console"
        else:
            shot = screenshot_text(iid)
            if shot:
                best_shot = shot
                if marker in shot:
                    return shot, "screenshot"
        time.sleep(10)
    if best_console:
        return best_console, "console"
    return best_shot, "screenshot" if best_shot else ""


def extract(text):
    """Pull the evidence lines out of a captured console."""
    out = {}
    for line in text.splitlines():
        if "offload:" in line and "tx_caps" in line and "offload_line" not in out:
            out["offload_line"] = line.strip()
        if "LLQ" in line:
            out.setdefault("llq_lines", []).append(line.strip())
    return out


def probe(ami, itype):
    """One boot-only probe. Return a result dict for the table."""
    result = {"type": itype, "verdict": "", "lines": [], "console": ""}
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
            "ResourceType=instance,Tags=[{Key=Name,Value=txcaps-probe}]",
            "--query",
            "Instances[0].InstanceId",
            "--output",
            "text",
        ]
    )
    if rc != 0:
        tail = err.splitlines()[-1] if err else ""
        print(f"[PROBE] {itype}: launch failed: {tail}")
        result["verdict"] = "launch-fail"
        return result
    iid = out.strip()
    result["instance_id"] = iid
    print(f"[PROBE] {itype}: launched {iid}")
    if wait_state(iid, "running") != "running":
        print(f"[PROBE] {itype}: never reached running")
        result["verdict"] = "launch-fail"
    else:
        text, source = capture(iid, MARKER)
        result["source"] = source
        picked = extract(text)
        if "offload_line" in picked:
            result["offload_line"] = picked["offload_line"]
            result["llq_lines"] = picked.get("llq_lines", [])
            result["verdict"] = "captured"
        elif text:
            result["verdict"] = f"no-offload-line({source},{len(text)}B)"
        else:
            result["verdict"] = "no-console"
        result["console"] = text
        print(f"[PROBE] {itype}: {result['verdict']} source={source}")
        for line in picked.get("llq_lines", []):
            print(f"[CONSOLE] {itype}: {line}")
        if "offload_line" in picked:
            print(f"[CONSOLE] {itype}: {picked['offload_line']}")
    aws(["ec2", "terminate-instances", "--instance-ids", iid])
    wait_state(iid, "terminated")
    print(f"[PROBE] {itype}: terminated {iid}")
    return result


def main():
    args = sys.argv[1:]
    if args and Path(args[0]).exists():
        kernel = Path(args[0]).resolve()
        types = args[1:]
    else:
        kernel = SAMPLE_DIR / "build" / "httpreply-mc_qemu-x86_64"
        types = args
    if not kernel.exists():
        print(f"[ERR] kernel not found: {kernel}")
        sys.exit(1)
    if not types:
        print("[ERR] no instance types given")
        sys.exit(1)
    print(f"[CONFIG] ip={TARGET_PRIVATE_IP} types={types}")

    results = []
    snap = ami = None
    try:
        disk = create_bootable_disk(kernel, SAMPLE_DIR)
        snap = upload_ebs_snapshot(disk, SAMPLE_DIR)
        ami = register_ami(snap)
        for itype in types:
            if not wait_ip_free():
                print(f"[ERR] {TARGET_PRIVATE_IP} still bound; aborting")
                break
            r = probe(ami, itype)
            results.append(r)
            if r.get("console"):
                path = SAMPLE_DIR / "build" / f"txcaps_console_{itype}_{DATE_STR}.txt"
                path.write_text(r["console"])
                print(f"[INFO] console saved: {path}")
    finally:
        if ami:
            aws(["ec2", "deregister-image", "--image-id", ami])
            time.sleep(5)
        if snap:
            aws(["ec2", "delete-snapshot", "--snapshot-id", snap])

    print("\n=== tx_caps probe summary ===")
    for r in results:
        line = r.get("offload_line", "")
        print(f"  {r['type']:14s} {r['verdict']:30s} {line}")
    summary = SAMPLE_DIR / "build" / f"txcaps_summary_{DATE_STR}.txt"
    summary.write_text(json.dumps(results, indent=1))
    print(f"[INFO] summary saved: {summary}")


if __name__ == "__main__":
    main()
