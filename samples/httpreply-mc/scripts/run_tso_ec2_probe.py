#!/usr/bin/env python3
"""
EC2 validation for the TX metadata descriptor path. DIAGNOSTIC.
[Ticket ac1f94c400]

The build of httpreply-mc must carry CONFIG_APPHTTPREPLYMC_TSO_PROBE.
The script deploys that kernel, launches an Ubuntu capture client in
the same subnet, and gates the probe with one HTTP request. The client
runs tcpdump from boot, so the capture holds every probe segment the
device emits. The script downloads the capture and the target console,
checks the per-segment TCP checksums offline, and tears down every
cloud resource.

Run it from the scripts directory. Move the target off the shared
defaults when another run holds them:

    TARGET_PRIVATE_IP=172.31.16.155 python3 run_tso_ec2_probe.py

The capture client always uses 172.31.16.162. That equals the kernel
CONFIG_APPHTTPREPLYMC_TSO_PROBE_TARGET_IP, so the probe frames reach
the capture host.

Status: diagnostic tool, kept for the next session. Runs 3-6 failed
inside the probe sample: uk_netbuf_alloc() takes privlen, not a buffer
size, so the frame memset crashed the kernel. Fixed with
uk_netbuf_alloc_buf(). Run 8 sent all 24 GSO frames cleanly: the
console shows sent 24 frames and 72 segments, the core TX counter
rose by the frame count, and rxdrop and txdrop stayed zero. The device
accepted and completed every meta-descriptor pair. No probe segments
reached the capture, however. The probe seed broke one spec rule: with
l4_csum_partial and TSO the pseudo-header seed must not include the
TCP length (ena_eth_io_defs.h, word meta_ctrl bit 17). The fixed seed
drops that term.

Runs 9 and 10 (confirming runs on the fixed seed, [Ticket 50409718fd])
still captured zero 1354 B segments. Run 10 showed RSS steering the
gate connection to queue 1, while run 8 probed from queue 0.
Isolation variant: build configs/tso-isolation-q0.config. It turns RSS
off, so the device sends all RX to queue 0, the gate lands on core 0,
and the probe sends from queue 0 like run 8. The client now also
copies the guest netlog (GET /__log) into netlog.txt, and the script
polls the console until the probe completion line shows.

Defect b18e3ff663 runs. Fix run 1 (branch bugfix/b18e3ff663-tso-wire,
check-ins f0b17e3c99 and ee9b76c7e0, target 172.31.16.157): the driver
keeps l4_csum_partial clear on TSO frames, like upstream ena_tx_csum.
The console shows 24 frames sent from queue 0. The capture again held
zero 1354 B segments. FAIL. Run 2 adds device-side counter sampling
(GET_STATS tx_pkts and tx_drops) at the baseline, each progress line,
and after the last frame. The deltas show what the device put on the
wire: 24 whole frames, 72 cut segments, or nothing. Run 2 result: the
device counted one tx_pkt per GSO frame, tx_drops stayed zero, and the
capture again held zero segments. The device accepts each meta+data
pair and emits ONE packet per pair: it does not segment. Run 3 uses
configs/tso-probe-self-q0.config. The kernel now reads the stateless
offload descriptor at init and prints tx_caps, so the console shows
whether the device advertises tso_ipv4 at all. The same build sends
the burst to the instance own IP (hairpin), so the client capture also
sees the frames the fabric loops back, whether or not the device cuts
them. Run 3 result, and the root cause: the console shows
"offload: tx_caps=0x00000003 tso_ipv4=0". The device reports no TSO
to this driver. It advertises L3 IPv4 checksum and partial L4
checksum only. It completes the meta+data pair, counts one tx_pkt,
and sends the whole frame: correct behavior for a device that
reports no TSO. The driver never read this descriptor, advertised
TSO4 unconditionally, and sent TSO requests the device did not
serve. Follow-up for a future run: Linux reports os_type LINUX plus
driver_supported_features in SET_HOST_INFO. This driver reports
os_type DPDK with no feature bits. The device may size its reported
offload words by driver identity. Report Linux-style host info and
read tx_caps again before concluding the hardware lacks TSO.
"""

import json
import struct
import sys
import time
from pathlib import Path

import aws_env
from run_ec2_verification import (
    AWS_REGION,
    UBUNTU_AMI,
    SMOKE_CLIENT_TYPE,
    SG_ID,
    SUBNET_ID,
    TARGET_PRIVATE_IP,
    create_bootable_disk,
    launch_target_instance,
    register_ami,
    run_cmd,
    upload_ebs_snapshot,
    wait_for_ip_free,
)

SAMPLE_DIR = Path(__file__).resolve().parent.parent
CLIENT_PRIVATE_IP = "172.31.16.162"
PROBE_PORT = 8080
# Mirrors MC_TSO_MSS in the sample. The device cuts wire segments of
# this TCP payload size from every probe GSO frame.
PROBE_MSS = 1300
DATE_STR = time.strftime("%Y-%m-%d")


def launch_capture_client():
    """Launch the Ubuntu client: tcpdump from boot, then the gate."""
    print(f"[INFO] Client capture IP: {CLIENT_PRIVATE_IP}")
    wait_for_ip_free(CLIENT_PRIVATE_IP)
    user_data = f"""#!/bin/bash
set -x
exec > >(tee -a /root/diag.txt) 2>&1
export DEBIAN_FRONTEND=noninteractive
apt-get update -y
apt-get install -y --no-install-recommends tcpdump curl
IF=$(ip -o link show | awk -F': ' '{{print $2}}' | grep -v '^lo$' | head -1)
echo "CAPTURE_IF=$IF"
tcpdump -i "$IF" -s 0 -w /root/cap.pcap &
TCPID=$!
echo "TCPDUMP_STARTED $(date)"
CODE=000
for i in $(seq 1 90); do
    CODE=$(curl -s -o /dev/null --max-time 5 -w "%{{http_code}}" \\
        http://{TARGET_PRIVATE_IP}:{PROBE_PORT}/plaintext || echo 000)
    if [ "$CODE" = "200" ]; then
        echo "GATE_OK $i $(date)"
        break
    fi
    sleep 2
done
echo "GATE_CODE=$CODE"
sleep 15
kill -TERM $TCPID
sleep 2
echo "PROBE_FRAMES port {PROBE_PORT}:" >> /root/diag.txt
tcpdump -r /root/cap.pcap -nn "tcp port {PROBE_PORT}" \\
    2>/dev/null | grep "{TARGET_PRIVATE_IP}.{PROBE_PORT} >" | wc -l \\
    >> /root/diag.txt
# Copy the guest console ring through the app netlog endpoint. The
# EC2 console API lags, and the security group blocks the workstation.
# The in-subnet client reaches the target directly. [Ticket 50409718fd]
curl -s --max-time 10 http://{TARGET_PRIVATE_IP}:{PROBE_PORT}/__log \\
    -o /root/netlog.txt || echo "NETLOG_FETCH_FAILED" >> /root/diag.txt
cd /root
python3 -m http.server 80 &
echo "ALL_DONE $(date)"
"""
    launch_out = run_cmd(
        [
            "aws",
            "ec2",
            "run-instances",
            "--image-id",
            UBUNTU_AMI,
            "--instance-type",
            SMOKE_CLIENT_TYPE,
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
            "ResourceType=instance,Tags=[{Key=Name,Value=tso-probe-client}]",
            "--region",
            AWS_REGION,
            "--output",
            "json",
        ]
    )
    return json.loads(launch_out)["Instances"][0]["InstanceId"]


def wait_running_public(instance_id):
    """Poll until running; tolerate transient CLI failures."""
    for _ in range(60):
        try:
            desc = run_cmd(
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
            inst = json.loads(desc)["Reservations"][0]["Instances"][0]
            if inst["State"]["Name"] == "running":
                return inst.get("PublicIpAddress", "")
        except Exception as exc:
            print(f"[WARN] describe-instances failed ({exc}); retrying")
        time.sleep(5)
    return ""


def fetch_console(instance_id, path):
    """Fetch the console ring; retry transient CLI failures."""
    text = ""
    for _ in range(10):
        try:
            out = run_cmd(
                [
                    "aws",
                    "ec2",
                    "get-console-output",
                    "--instance-id",
                    instance_id,
                    "--latest",
                    "--region",
                    AWS_REGION,
                    "--output",
                    "json",
                ]
            )
            text = json.loads(out).get("Output", "")
            break
        except Exception as exc:
            print(f"[WARN] console fetch failed ({exc}); retrying")
            time.sleep(5)
    path.write_text(text)
    print(f"[INFO] Console saved: {path} ({len(text)} bytes)")
    return text


def check_pcap(path):
    """Walk the pcap, verify every probe segment, and report."""
    data = path.read_bytes()
    # Classic pcap magic, microsecond or nanosecond resolution, both
    # byte orders. tcpdump on Ubuntu 24.04 writes the nanosecond form.
    endian = None
    if data[:4] in (b"\x4d\x3c\xb2\xa1", b"\xd4\xc3\xb2\xa1"):
        endian = "<"
    elif data[:4] in (b"\xa1\xb2\xc3\xd4", b"\xa1\xb2\x3c\x4d"):
        endian = ">"
    if endian is None:
        print(f"[ERR] Unexpected pcap magic in {path}")
        return False
    off = 24
    total = 0
    seg_ok = 0
    seg_bad = 0
    probe_count = 0
    probe_len = 14 + 20 + 20 + PROBE_MSS
    lens = set()
    while off + 16 <= len(data):
        _, _, caplen, _ = struct.unpack_from(endian + "IIII", data, off)
        off += 16
        pkt = data[off : off + caplen]
        off += caplen
        if len(pkt) < 34 or pkt[12:14] != b"\x08\x00":
            continue
        ihl = (pkt[14] & 0x0F) * 4
        if pkt[23] != 6:
            continue
        sport = struct.unpack_from(">H", pkt, 14 + ihl)[0]
        dport = struct.unpack_from(">H", pkt, 14 + ihl + 2)[0]
        if PROBE_PORT not in (sport, dport):
            continue
        src = ".".join(str(b) for b in pkt[26:30])
        if src != TARGET_PRIVATE_IP:
            continue
        total += 1
        lens.add(len(pkt))
        if len(pkt) == probe_len:
            probe_count += 1
        # Recompute the TCP checksum over pseudo-header and segment.
        # Slice to IPv4 total_length so Ethernet trailer padding is excluded.
        ip_total_len = struct.unpack_from(">H", pkt, 16)[0]
        ip_end = min(len(pkt), 14 + ip_total_len)
        tcp_all = pkt[14 + ihl : ip_end]
        if len(tcp_all) < 20:
            continue
        wire = struct.unpack_from(">H", tcp_all, 16)[0]
        tcp = tcp_all[:16] + b"\x00\x00" + tcp_all[18:]
        ph = pkt[26:34] + bytes([0, 6]) + struct.pack(">H", len(tcp_all))
        s = sum(ph[i] << 8 | ph[i + 1] for i in range(0, len(ph), 2))
        for i in range(0, len(tcp) - 1, 2):
            s += tcp[i] << 8 | tcp[i + 1]
        if len(tcp) % 2:
            s += tcp[-1] << 8
        while s >> 16:
            s = (s & 0xFFFF) + (s >> 16)
        if (~s & 0xFFFF) == wire:
            seg_ok += 1
        else:
            seg_bad += 1
            print(
                f"[FAIL] segment {total}: cksum {wire:#06x} "
                f"should be {(~s & 0xFFFF):#06x} len {len(pkt)}"
            )
    print(f"[INFO] port {PROBE_PORT} frames from target: {total}, sizes {sorted(lens)}")
    print(f"[INFO] checksums ok: {seg_ok}, bad: {seg_bad}")
    # Probe segments are the MSS-sized wire frames the device cut from
    # each GSO frame. HTTP replies are smaller and do not qualify.
    print(f"[INFO] probe segments (len {probe_len}): {probe_count}")
    return probe_count > 0 and seg_bad == 0


def main():
    kernel_path = SAMPLE_DIR / "build/httpreply-mc_qemu-x86_64"
    if not kernel_path.exists():
        print(f"[ERR] Kernel not found: {kernel_path}")
        sys.exit(1)
    print(f"[CONFIG] {aws_env.summary()} client={CLIENT_PRIVATE_IP}")

    target_id = client_id = ami_id = snapshot_id = None
    disk_raw = SAMPLE_DIR / "build/tso_probe_disk.raw"
    try:
        disk_raw = create_bootable_disk(kernel_path, SAMPLE_DIR)
        snapshot_id = upload_ebs_snapshot(disk_raw, SAMPLE_DIR)
        ami_id = register_ami(snapshot_id)
        # register-image answers before the AMI is queryable. Wait, or
        # run-instances fails with InvalidAMIID.NotFound. [Ticket
        # ac1f94c400]
        run_cmd(
            [
                "aws",
                "ec2",
                "wait",
                "image-exists",
                "--image-ids",
                ami_id,
                "--region",
                AWS_REGION,
            ]
        )
        run_cmd(
            [
                "aws",
                "ec2",
                "wait",
                "image-available",
                "--image-ids",
                ami_id,
                "--region",
                AWS_REGION,
            ]
        )
        target_id, _ = launch_target_instance(ami_id)

        print("[INFO] Waiting 45s for boot/probe console ring lag...")
        time.sleep(45)
        fetch_console(target_id, SAMPLE_DIR / f"tso_probe_console_boot_{DATE_STR}.txt")

        client_id = launch_capture_client()
        print(f"[SUCCESS] Launched capture client: {client_id}")
        client_ip = wait_running_public(client_id)
        if not client_ip:
            print("[ERR] Client has no public IP; cannot fetch capture")
            sys.exit(1)
        print(f"[INFO] Client public IP: {client_ip}")

        # The client serves /root over HTTP once ALL_DONE prints.
        done = False
        for _ in range(80):
            time.sleep(10)
            try:
                import urllib.request

                diag = (
                    urllib.request.urlopen(f"http://{client_ip}/diag.txt", timeout=10)
                    .read()
                    .decode("latin-1", "replace")
                )
                if "ALL_DONE" in diag:
                    (SAMPLE_DIR / f"tso_probe_client_diag_{DATE_STR}.txt").write_text(
                        diag
                    )
                    print("[SUCCESS] Client diag fetched:\n" + diag[-800:])
                    done = True
                    break
            except Exception:
                pass
        if not done:
            print("[ERR] Client did not finish in time")
            sys.exit(1)

        import urllib.request

        try:
            netlog = urllib.request.urlopen(
                f"http://{client_ip}/netlog.txt", timeout=15
            ).read()
            (SAMPLE_DIR / f"tso_probe_netlog_{DATE_STR}.txt").write_bytes(netlog)
            print(f"[SUCCESS] Guest netlog fetched ({len(netlog)} bytes)")
        except Exception as exc:
            print(f"[WARN] Guest netlog fetch failed: {exc}")

        # Console first: it is the evidence that survives a failed
        # capture download. The EC2 ring lags behind real time, so
        # poll until the probe completion or failure line shows up.
        # [Ticket 50409718fd]
        console = ""
        for attempt in range(6):
            console = fetch_console(
                target_id, SAMPLE_DIR / f"tso_probe_console_{DATE_STR}.txt"
            )
            if "device stats done" in console or "send failed" in console:
                break
            print(
                f"[INFO] Probe end not in console yet "
                f"(poll {attempt + 1}/6); waiting 20s"
            )
            time.sleep(20)
        for line in console.splitlines():
            if "tso-probe" in line:
                print(f"[CONSOLE] {line}")

        ok = False
        try:
            pcap = urllib.request.urlopen(
                f"http://{client_ip}/cap.pcap", timeout=30
            ).read()
            pcap_path = SAMPLE_DIR / f"tso_probe_capture_{DATE_STR}.pcap"
            pcap_path.write_bytes(pcap)
            print(f"[INFO] Capture saved: {pcap_path} ({len(pcap)} bytes)")
            ok = check_pcap(pcap_path)
        except Exception as exc:
            print(f"[ERR] Capture download failed: {exc}")
        print(f"[RESULT] TSO EC2 probe: {'PASS' if ok else 'FAIL'}")
        sys.exit(0 if ok else 1)
    finally:
        print("[INFO] Teardown...")
        ids = [i for i in (target_id, client_id) if i]
        if ids:
            run_cmd(
                [
                    "aws",
                    "ec2",
                    "terminate-instances",
                    "--instance-ids",
                    *ids,
                    "--region",
                    AWS_REGION,
                ],
                check=False,
            )
            waiter = ["aws", "ec2", "wait", "instances-terminated", "--instance-ids", *ids]
            run_cmd(waiter + ["--region", AWS_REGION], check=False)
        if ami_id:
            run_cmd(
                [
                    "aws",
                    "ec2",
                    "deregister-image",
                    "--image-id",
                    ami_id,
                    "--region",
                    AWS_REGION,
                ],
                check=False,
            )
        if snapshot_id:
            run_cmd(
                [
                    "aws",
                    "ec2",
                    "delete-snapshot",
                    "--snapshot-id",
                    snapshot_id,
                    "--region",
                    AWS_REGION,
                ],
                check=False,
            )
        print("[SUCCESS] Teardown complete")


if __name__ == "__main__":
    main()
