#!/usr/bin/env bash
# Low-concurrency A/B measurement for the poll-cost work [Ticket 42c8bd1c99].
# For each variant disk image: boot QEMU 2q, pass the TFB validator gate,
# run wrk 3 reps at c=16 against /plaintext and /json, save raw wrk files,
# and collect loopprof console lines (variants B and C).
#
# Usage: ./scripts/bench_pollcost.sh [variant ...]   (default: A D B C)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

OUT=/tmp/opencode/pollcost_ab
mkdir -p "$OUT"
PORT=8183
DUR=20
if [ "$#" -gt 0 ]; then VARIANTS=("$@"); else VARIANTS=(A D B C); fi

for v in "${VARIANTS[@]}"; do
	DISK="build/disk_$v.raw"
	LOG="$OUT/console_$v.log"
	[ -f "$DISK" ] || { echo "[ERR] missing $DISK"; exit 1; }
	echo "=== variant $v: boot ==="
	rm -f "$LOG"
	timeout 300 qemu-system-x86_64 \
		-machine q35 -enable-kvm -cpu host -smp 2 -m 1G \
		-display none -no-reboot \
		-serial file:"$LOG" \
		-drive file="$DISK",format=raw,if=ide,index=0 \
		-netdev user,id=net0,hostfwd=tcp::${PORT}-:8080 \
		-device virtio-net-pci,netdev=net0 &
	QPID=$!

	# Wait for the server: /plaintext must answer 200.
	for i in $(seq 1 90); do
		if curl -fs -m 2 "http://127.0.0.1:$PORT/plaintext" >/dev/null 2>&1; then
			break
		fi
		if ! kill -0 $QPID 2>/dev/null; then
			echo "[ERR] QEMU died during boot, see $LOG"; exit 1
		fi
		sleep 1
	done
	if ! curl -fs -m 2 "http://127.0.0.1:$PORT/plaintext" >/dev/null 2>&1; then
		echo "[ERR] server never answered on $PORT, see $LOG"; exit 1
	fi

	echo "--- variant $v: validator gate"
	(export CHECK_LEGACY=1
	 ./scripts/tfb_validate.sh 127.0.0.1 $PORT > "$OUT/validate_$v.txt" 2>&1) || true
	grep -c PASS "$OUT/validate_$v.txt" > "$OUT/validate_$v.count" || true

	for ep in plaintext json; do
		for rep in 1 2 3; do
			echo "--- variant $v: $ep rep $rep (c=16, ${DUR}s)"
			wrk -t2 -c16 -d${DUR}s --latency \
				"http://127.0.0.1:$PORT/$ep" \
				> "$OUT/wrk_${v}_${ep}_$rep.txt" 2>&1
			sleep 2
		done
	done

	kill $QPID 2>/dev/null || true
	wait $QPID 2>/dev/null || true
	echo "--- variant $v: loopprof lines"
	grep loopprof "$LOG" > "$OUT/loopprof_$v.txt" 2>/dev/null || true
	tail -3 "$OUT/loopprof_$v.txt" 2>/dev/null || echo "(none)"
done
echo "=== done: results in $OUT ==="