#!/usr/bin/env python3
"""
A/B validation for Ticket 270874160b (LLQ push mode re-enable).

The script takes two prebuilt unikernel images that differ only in
CONFIG_LIBENA_LLQ. It deploys each on a fresh c6i.large with an
in-subnet wrk client, runs the same sweep against each, and tears
down all cloud resources after each variant. The sweep covers c=10 to
c=200. Each step starts with a curl gate. After the sweep, an
idle-then-burst soak sleeps 5 s, probes the target once with curl,
then runs a short burst. The soak looks for the historical post-idle
TX loss. It writes labeled CSV/JSON and prints an SQ-vs-LLQ
comparison.

Usage:
  python3 scripts/run_ec2_llq_ab.py SQ_KERNEL LLQ_KERNEL

SQ_KERNEL is built with CONFIG_LIBENA_LLQ=n (host-memory SQ path).
LLQ_KERNEL is built with CONFIG_LIBENA_LLQ=y (BAR2 push path).
"""

import json
import subprocess
import sys
import time
import csv
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from run_ec2_verification import (  # noqa: E402
    AWS_REGION,
    INSTANCE_TYPE,
    SUBNET_ID,
    SG_ID,
    TARGET_PRIVATE_IP,
    CLIENT_PRIVATE_IP,
    UBUNTU_AMI,
    run_cmd,
    create_bootable_disk,
    upload_ebs_snapshot,
    register_ami,
    launch_target_instance,
    parse_wrk_file,
)

SAMPLE_DIR = Path(__file__).resolve().parent.parent
DATE_STR = time.strftime("%Y-%m-%d")

CONCS = [10, 25, 50, 100, 200]
THREADS = 2
DURATION = "30s"
SOAK_ROUNDS = 12
SOAK_IDLE_S = 5
SOAK_BURST_C = 100
SOAK_BURST_D = "5s"


def launch_llq_ab_client():
    user_data = f"""#!/bin/bash
set -e
exec > >(tee -a /root/ab_diag.txt) 2>&1
echo "=== LLQ_AB_START $(date) target={TARGET_PRIVATE_IP} ==="

export DEBIAN_FRONTEND=noninteractive
apt-get update -y
apt-get install -y wrk python3
echo "WRK_READY $(date)"

cd /root
python3 -m http.server 80 &

echo "GATE: waiting for target http://{TARGET_PRIVATE_IP}:8080/ ..."
OK=0
for i in $(seq 1 120); do
    CODE=$(curl -s -o /dev/null --max-time 5 -w "%{{http_code}}" http://{TARGET_PRIVATE_IP}:8080/ || echo 000)
    if [ "$CODE" = "200" ]; then OK=1; echo "GATE_OK tries=$i $(date)"; break; fi
    sleep 2
done
if [ "$OK" != "1" ]; then
    echo "GATE_FAIL" > /root/ab_sweep.log
    echo "ALL_DONE $(date)" >> /root/ab_sweep.log
    exit 0
fi

echo "WARMUP c50 10s $(date)" | tee -a /root/ab_sweep.log
timeout --kill-after=5s 20s wrk -t{THREADS} -c50 -d10s http://{TARGET_PRIVATE_IP}:8080/ > /root/wrk_warm.txt 2>&1 || true
sleep 5

for c in {" ".join(str(c) for c in CONCS)}; do
    CURL_CODE=$(curl -s -o /dev/null -w "code=%{{http_code}} t=%{{time_total}}s" --max-time 3 http://{TARGET_PRIVATE_IP}:8080/ || echo FAIL)
    echo "=== STEP c=$c start (ping=$CURL_CODE) $(date) ===" | tee -a /root/ab_sweep.log
    timeout --kill-after=5s 40s wrk -t{THREADS} -c$c -d{DURATION} --latency http://{TARGET_PRIVATE_IP}:8080/ > /root/wrk_c$c.txt 2>&1 || true
    echo "=== STEP c=$c end $(date) ===" | tee -a /root/ab_sweep.log
    sleep 5
done
echo "SWEEP_DONE $(date)" | tee -a /root/ab_sweep.log

echo "SOAK_START rounds={SOAK_ROUNDS} idle={SOAK_IDLE_S}s $(date)" | tee -a /root/ab_sweep.log
for i in $(seq 1 {SOAK_ROUNDS}); do
    sleep {SOAK_IDLE_S}
    CODE=$(curl -s -o /dev/null --max-time 5 -w "%{{http_code}}" http://{TARGET_PRIVATE_IP}:8080/ || echo 000)
    echo "SOAK r=$i idle={SOAK_IDLE_S}s curl=$CODE $(date)" | tee -a /root/ab_sweep.log
    timeout --kill-after=5s 15s wrk -t{THREADS} -c{SOAK_BURST_C} -d{SOAK_BURST_D} --latency http://{TARGET_PRIVATE_IP}:8080/ > /root/soak_wrk_$i.txt 2>&1 || true
done
echo "SOAK_DONE $(date)" | tee -a /root/ab_sweep.log

echo "ALL_DONE $(date)" | tee -a /root/ab_sweep.log
"""
    launch_out = run_cmd(
        [
            "aws",
            "ec2",
            "run-instances",
            "--image-id",
            UBUNTU_AMI,
            "--instance-type",
            INSTANCE_TYPE,
            "--security-group-ids",
            SG_ID,
            "--subnet-id",
            SUBNET_ID,
            "--private-ip-address",
            CLIENT_PRIVATE_IP,
            "--user-data",
            user_data,
            "--count",
            "1",
            "--tag-specifications",
            "ResourceType=instance,Tags=[{Key=Name,Value=wrk-mc-llq-ab}]",
            "--region",
            AWS_REGION,
            "--output",
            "json",
        ]
    )
    instance_id = json.loads(launch_out)["Instances"][0]["InstanceId"]
    print(f"[SUCCESS] Launched A/B client: {instance_id}")
    while True:
        d = run_cmd(
            [
                "aws",
                "ec2",
                "describe-instances",
                "--instance-ids",
                instance_id,
                "--region",
                AWS_REGION,
                "--output",
                "json",
            ]
        )
        inst = json.loads(d)["Reservations"][0]["Instances"][0]
        if inst["State"]["Name"] == "running" and inst.get("PublicIpAddress"):
            print(f"[SUCCESS] Client RUNNING. Public IP: {inst['PublicIpAddress']}")
            return instance_id, inst["PublicIpAddress"]
        time.sleep(3)


def http_get(ip, name, timeout=10):
    with urllib.request.urlopen(f"http://{ip}/{name}", timeout=timeout) as r:
        return r.read().decode("utf-8", "replace")


def get_console(target_id):
    out = run_cmd(
        [
            "aws",
            "ec2",
            "get-console-output",
            "--instance-id",
            target_id,
            "--latest",
            "--region",
            AWS_REGION,
            "--output",
            "json",
        ]
    )
    return json.loads(out).get("Output", "")


def parse_soak(sweep_log):
    """Return soak rounds and the curl lines that did not answer 200."""
    rounds = 0
    failed = []
    for line in sweep_log.splitlines():
        if line.startswith("SOAK r="):
            rounds += 1
            if "curl=200" not in line:
                failed.append(line.strip())
    return rounds, failed


def run_variant(label, kernel_path, out_dir):
    print("\n" + "#" * 60)
    print(f"# VARIANT: {label}  kernel={kernel_path}")
    print("#" * 60)
    target_id = client_id = ami_id = snapshot_id = None
    rows = []
    soak = {
        "rounds": 0,
        "curl_failures": [],
        "burst_errors": 0,
        "burst_total_requests": 0,
    }
    gate_failed = True
    try:
        disk_raw = create_bootable_disk(kernel_path, SAMPLE_DIR)
        snapshot_id = upload_ebs_snapshot(disk_raw, SAMPLE_DIR)
        ami_id = register_ami(snapshot_id)
        target_id, _ = launch_target_instance(ami_id)

        # Capture the boot console. The probe and LLQ negotiation logs
        # scroll out of the console ring once the request loop runs.
        print("[INFO] Waiting 45 s for boot/probe logs, then capturing console...")
        time.sleep(45)
        boot_text = get_console(target_id)
        (out_dir / f"{label}_console_boot.txt").write_text(boot_text)
        print(f"[SUCCESS] Saved {len(boot_text)} bytes of boot console.")

        client_id, client_pub = launch_llq_ab_client()

        start = time.time()
        last = ""
        done = False
        while time.time() - start < 2100:
            try:
                cur = http_get(client_pub, "ab_sweep.log", timeout=5)
                if cur != last:
                    sys.stdout.write(cur[len(last) :])
                    sys.stdout.flush()
                    last = cur
                if "ALL_DONE" in cur or "GATE_FAIL" in cur:
                    done = True
                    break
            except Exception:
                pass
            time.sleep(5)
        if not done:
            print(f"[WARN] {label}: run did not finish within 35 min.")
        gate_failed = "GATE_FAIL" in last

        for c in CONCS:
            try:
                content = http_get(client_pub, f"wrk_c{c}.txt", timeout=15)
            except Exception as exc:
                print(f"[WARN] {label}: fetch wrk_c{c}.txt failed: {exc}")
                content = ""
            (out_dir / f"{label}_wrk_c{c}.txt").write_text(content)
            parsed = parse_wrk_file(content)
            rows.append(
                {"variant": label, "phase": "sweep", "concurrency": c, **parsed}
            )

        soak["rounds"], soak["curl_failures"] = parse_soak(last)
        for i in range(1, SOAK_ROUNDS + 1):
            try:
                content = http_get(client_pub, f"soak_wrk_{i}.txt", timeout=15)
            except Exception:
                content = ""
            (out_dir / f"{label}_soak_wrk_{i}.txt").write_text(content)
            parsed = parse_wrk_file(content)
            soak["burst_errors"] += parsed["socket_errors"]
            soak["burst_total_requests"] += parsed["total_requests"]
            rows.append(
                {
                    "variant": label,
                    "phase": f"soak_burst_{i}",
                    "concurrency": SOAK_BURST_C,
                    **parsed,
                }
            )

        (out_dir / f"{label}_ab_sweep.log").write_text(last)
        soak_path = out_dir / f"{label}_soak_summary.json"
        soak_path.write_text(json.dumps(soak, indent=2))
    finally:
        print(f"[{label}] Teardown...")
        if target_id:
            try:
                time.sleep(10)
                final_text = get_console(target_id)
                (out_dir / f"{label}_console_final.txt").write_text(final_text)
                print(f"[SUCCESS] Saved {len(final_text)} bytes of final console.")
            except Exception as exc:
                print(f"[WARN] {label}: final console failed: {exc}")
        ids = [i for i in (target_id, client_id) if i]
        if ids:
            try:
                run_cmd(
                    ["aws", "ec2", "terminate-instances", "--instance-ids"]
                    + ids
                    + ["--region", AWS_REGION]
                )
                deadline = time.time() + 180
                while time.time() < deadline:
                    d = run_cmd(
                        ["aws", "ec2", "describe-instances", "--instance-ids"]
                        + ids
                        + [
                            "--query",
                            "Reservations[].Instances[].State.Name",
                            "--region",
                            AWS_REGION,
                            "--output",
                            "json",
                        ]
                    )
                    if all(s == "terminated" for s in json.loads(d)):
                        print("[SUCCESS] Instances terminated.")
                        break
                    time.sleep(3)
            except Exception as exc:
                print(f"[WARN] {label}: terminate loop failed: {exc}")
        if ami_id:
            try:
                run_cmd(
                    [
                        "aws",
                        "ec2",
                        "deregister-image",
                        "--image-id",
                        ami_id,
                        "--region",
                        AWS_REGION,
                    ]
                )
            except Exception as exc:
                print(f"[WARN] {label}: deregister-image failed: {exc}")
        if snapshot_id:
            try:
                run_cmd(
                    [
                        "aws",
                        "ec2",
                        "delete-snapshot",
                        "--snapshot-id",
                        snapshot_id,
                        "--region",
                        AWS_REGION,
                    ]
                )
            except Exception as exc:
                print(f"[WARN] {label}: delete-snapshot failed: {exc}")
        print(f"[{label}] Teardown complete.")
    return rows, soak, gate_failed


def print_compare(rows, soaks):
    by = {}
    for r in rows:
        if r["phase"] == "sweep":
            by.setdefault(r["concurrency"], {})[r["variant"]] = r
    print("\n" + "=" * 78)
    print("LLQ A/B  (sq = CONFIG_LIBENA_LLQ=n, llq = CONFIG_LIBENA_LLQ=y)")
    print("=" * 78)
    print(
        f"{'c':>5} | {'sq req/s':>10} {'llq req/s':>10} {'d%':>7} | "
        f"{'sq p99':>8} {'llq p99':>9} {'d%':>7} | err(sq,llq)"
    )
    print("-" * 78)
    peak = {}
    for c in CONCS:
        b = by.get(c, {}).get("sq")
        f = by.get(c, {}).get("llq")
        if not b or not f:
            continue
        dreq = (
            ((f["requests_sec"] - b["requests_sec"]) / b["requests_sec"] * 100)
            if b["requests_sec"]
            else 0
        )
        dp99 = ((f["p99_ms"] - b["p99_ms"]) / b["p99_ms"] * 100) if b["p99_ms"] else 0
        print(
            f"{c:>5} | {b['requests_sec']:>10.1f} {f['requests_sec']:>10.1f} "
            f"{dreq:>+6.1f}% | {b['p99_ms']:>8.2f} {f['p99_ms']:>9.2f} "
            f"{dp99:>+6.1f}% | {b['socket_errors']},{f['socket_errors']}"
        )
        for k, r in (("sq", b), ("llq", f)):
            if r["requests_sec"] > peak.get(k, 0):
                peak[k] = r["requests_sec"]
    print("-" * 78)
    for k in ("sq", "llq"):
        print(f"peak req/s {k}: {peak.get(k, 0):.1f}")
    for k in ("sq", "llq"):
        s = soaks.get(k, {})
        print(
            f"soak {k}: rounds={s.get('rounds', 0)} "
            f"curl_failures={len(s.get('curl_failures', []))} "
            f"burst_socket_errors={s.get('burst_errors', 0)}"
        )
    print("=" * 78)


def verify_clean():
    """Fail loudly when the account still holds run resources."""
    checks = [
        (
            [
                "aws",
                "ec2",
                "describe-instances",
                "--filters",
                "Name=instance-state-name,Values=pending,running,stopping,stopped",
                "--query",
                "Reservations[].Instances[].InstanceId",
                "--region",
                AWS_REGION,
                "--output",
                "json",
            ],
            "instances",
        ),
        (
            [
                "aws",
                "ec2",
                "describe-images",
                "--owners",
                "self",
                "--query",
                "Images[].ImageId",
                "--region",
                AWS_REGION,
                "--output",
                "json",
            ],
            "AMIs",
        ),
        (
            [
                "aws",
                "ec2",
                "describe-snapshots",
                "--owner-ids",
                "self",
                "--query",
                "Snapshots[].SnapshotId",
                "--region",
                AWS_REGION,
                "--output",
                "json",
            ],
            "snapshots",
        ),
        (
            [
                "aws",
                "ec2",
                "describe-volumes",
                "--filters",
                "Name=status,Values=available,in-use",
                "--query",
                "Volumes[].VolumeId",
                "--region",
                AWS_REGION,
                "--output",
                "json",
            ],
            "volumes",
        ),
        (
            [
                "aws",
                "ec2",
                "describe-network-interfaces",
                "--filters",
                "Name=status,Values=available,in-use,attaching,attached",
                "--query",
                "NetworkInterfaces[].NetworkInterfaceId",
                "--region",
                AWS_REGION,
                "--output",
                "json",
            ],
            "ENIs",
        ),
    ]
    dirty = False
    for cmd, name in checks:
        out = run_cmd(cmd)
        ids = json.loads(out) if out else []
        print(f"[VERIFY] live {name}: {ids if ids else 'none'}")
        if ids:
            dirty = True
    if dirty:
        print("[WARN] The account still holds live resources. Clean them.")
    return not dirty


def smoke_qemu(kernel):
    """Boot the kernel in QEMU and check the app banner.

    The ENA device does not exist in QEMU. The check only proves the
    image boots and reaches main(). Use emulated RDRAND so the lwIP
    random init does not crash. Return True on success.
    """
    cmd = [
        "qemu-system-x86_64",
        "-m",
        "512",
        "-smp",
        "2",
        "-display",
        "none",
        "-serial",
        "stdio",
        "-cpu",
        "qemu64,+rdrand,+rdseed",
        "-kernel",
        str(kernel),
        "-append",
        "unikraft netdev.ip=172.31.16.153/20:172.31.16.1 --",
        "-netdev",
        "user,id=n0",
        "-device",
        "e1000,netdev=n0",
    ]
    try:
        p = subprocess.run(
            cmd, capture_output=True, text=True, timeout=20, stdin=subprocess.DEVNULL
        )
        out = p.stdout + p.stderr
    except subprocess.TimeoutExpired as exc:
        out = (exc.stdout or b"").decode() + (exc.stderr or b"").decode()
    ok = "Benchmark Server" in out and "Crash" not in out
    print(f"[SMOKE] {kernel.name}: {'boot ok' if ok else 'BOOT FAIL'}")
    if not ok:
        print(out[-800:])
    return ok


def main():
    if len(sys.argv) != 3:
        print("usage: run_ec2_llq_ab.py SQ_KERNEL LLQ_KERNEL")
        sys.exit(1)
    sq_kernel = Path(sys.argv[1]).resolve()
    llq_kernel = Path(sys.argv[2]).resolve()
    for k in (sq_kernel, llq_kernel):
        if not k.exists():
            print(f"[ERR] kernel not found: {k}")
            sys.exit(1)
        if not smoke_qemu(k):
            print(f"[ERR] QEMU pre-flight failed for {k}")
            sys.exit(1)

    out_dir = SAMPLE_DIR / f"llq_ab_{DATE_STR}"
    out_dir.mkdir(exist_ok=True)

    rows = []
    soaks = {}
    gate_bad = []
    for label, kernel in (("sq", sq_kernel), ("llq", llq_kernel)):
        r, s, gate_failed = run_variant(label, kernel, out_dir)
        rows += r
        soaks[label] = s
        if gate_failed:
            gate_bad.append(label)
        time.sleep(15)

    with (out_dir / "llq_ab.json").open("w") as f:
        json.dump({"rows": rows, "soaks": soaks, "gate_failed": gate_bad}, f, indent=2)
    with (out_dir / "llq_ab.csv").open("w", newline="") as f:
        w = csv.DictWriter(
            f,
            fieldnames=[
                "variant",
                "phase",
                "concurrency",
                "requests_sec",
                "latency_avg_ms",
                "latency_stdev_ms",
                "latency_max_ms",
                "p50_ms",
                "p75_ms",
                "p90_ms",
                "p99_ms",
                "transfer_kb_sec",
                "total_requests",
                "socket_errors",
            ],
            extrasaction="ignore",
        )
        w.writeheader()
        for r in rows:
            w.writerow(r)
    print(f"[SUCCESS] wrote {out_dir}/llq_ab.csv and .json")
    print_compare(rows, soaks)
    verify_clean()
    if gate_bad:
        sys.exit(2)


if __name__ == "__main__":
    main()
