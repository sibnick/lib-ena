#!/usr/bin/env bash
# Extra reps for the A vs D (summary scan) comparison [Ticket 42c8bd1c99].
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"
OUT=/tmp/opencode/pollcost_ab2
mkdir -p "$OUT"
PORT=8183
for v in D A D A; do
	DISK="build/disk_$v.raw"
	LOG="$OUT/${v}_$RANDOM.log"
	rm -f "$LOG"
	timeout 240 qemu-system-x86_64 \
		-machine q35 -enable-kvm -cpu host -smp 2 -m 1G \
		-display none -no-reboot \
		-serial file:"$LOG" \
		-drive file="$DISK",format=raw,if=ide,index=0 \
		-netdev user,id=net0,hostfwd=tcp::${PORT}-:8080 \
		-device virtio-net-pci,netdev=net0 &
	QPID=$!
	for i in $(seq 1 90); do
		curl -fs -m 2 "http://127.0.0.1:$PORT/plaintext" >/dev/null 2>&1 && break
		sleep 1
	done
	for ep in plaintext json; do
		for rep in 1 2 3 4 5; do
			wrk -t2 -c16 -d15s --latency "http://127.0.0.1:$PORT/$ep" \
				> "$OUT/wrk_${v}_${ep}_$rep.txt" 2>&1
			sleep 1
		done
	done
	kill $QPID 2>/dev/null || true
	wait $QPID 2>/dev/null || true
done
echo DONE2