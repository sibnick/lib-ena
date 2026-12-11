#!/usr/bin/env python3
"""Probe EC2 instance types for ENA LLQ support. [Ticket 270874160b]

Launches the httpreply-mc target once per instance type with a kernel
built with CONFIG_LIBENA_LLQ=y, then reads the boot console. The ENA
driver logs one of:

  ena: LLQ: max_llq_num=...    -> the device supports LLQ
  ena: LLQ: not supported ...  -> the device does not support LLQ

Only the boot console matters here. The script tears each probe
instance down before the next type, then removes the AMI and snapshot.

usage: probe_llq_support.py [KERNEL] TYPE [TYPE ...]
  KERNEL defaults to build/kernel_llq_on.
  TYPE list defaults to a curated set of x86_64 types across Nitro
  generations. c6i.large is excluded: it is known to reject LLQ.
"""

import json
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from aws_env import (  # noqa: E402
    AWS_REGION,
    SUBNET_ID,
    SG_ID,
    TARGET_PRIVATE_IP,
)
from run_ec2_verification import (  # noqa: E402
    create_bootable_disk,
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


def wait_state(iid, want, limit=240):
    start = time.time()
    while time.time() - start < limit:
        st = instance_state(iid)
        if st in (want, "gone"):
            return st
        time.sleep(10)
    return instance_state(iid)


def console(iid, marker="LLQ", limit=180):
    """Poll get-console-output until the marker appears or time runs out."""
    start = time.time()
    text = ""
    while time.time() - start < limit:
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
        if rc == 0 and out:
            text = out
            if marker in text:
                return text
        time.sleep(15)
    return text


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
    if wait_state(iid, "running") != "running":
        print(f"[PROBE] {itype}: never reached running")
        verdict = "launch-fail"
    else:
        # Nitro generations from c7 on buffer serial console output only
        # after this attribute is enabled and the instance reboots.
        # Older types capture output by default.
        aws(
            [
                "ec2",
                "modify-instance-attribute",
                "--instance-id",
                iid,
                "--console-output",
                "value=enable",
            ]
        )
        time.sleep(5)
        aws(["ec2", "reboot-instances", "--instance-ids", iid])
        time.sleep(60)
        text = console(iid)
        line = next((l for l in text.splitlines() if "LLQ" in l), "")
        if "LLQ:" in line and "not supported" in line:
            verdict = "unsupported"
        elif "LLQ:" in line:
            verdict = "SUPPORTED"
        elif "ena:" in text:
            verdict = "no-llq-line"
        else:
            verdict = "no-console"
        print(f"[PROBE] {itype}: {verdict}  ({line[:120]})")
    aws(["ec2", "terminate-instances", "--instance-ids", iid])
    wait_state(iid, "terminated")
    return verdict


def main():
    args = sys.argv[1:]
    if args and Path(args[0]).exists():
        kernel = Path(args[0]).resolve()
        types = args[1:] or DEFAULT_TYPES
    else:
        kernel = SAMPLE_DIR / "build" / "kernel_llq_on"
        types = args or DEFAULT_TYPES
    if not kernel.exists():
        print(f"[ERR] kernel not found: {kernel}")
        sys.exit(1)

    disk = create_bootable_disk(kernel, SAMPLE_DIR)
    snap = upload_ebs_snapshot(disk, SAMPLE_DIR)
    ami = register_ami(snap)

    results = {}
    try:
        for itype in types:
            if not wait_ip_free():
                print(f"[ERR] {TARGET_PRIVATE_IP} still bound; aborting probe loop")
                break
            results[itype] = probe(ami, itype)
    finally:
        aws(["ec2", "deregister-image", "--image-id", ami])
        time.sleep(5)
        aws(["ec2", "delete-snapshot", "--snapshot-id", snap])

    print("\n=== LLQ probe summary ===")
    for t, v in results.items():
        print(f"  {t:14s} {v}")


if __name__ == "__main__":
    main()
