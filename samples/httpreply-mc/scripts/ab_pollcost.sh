#!/usr/bin/env bash
# A/B build matrix for the poll-cost work [Ticket 42c8bd1c99].
# Builds the local 2q kernel in four variants and keeps each image:
#   A base:     measurement config, diagnostics off, no summary
#   B stats:    + CONSOLE_STATS (loopprof on), no summary
#   C stats+rs: + CONSOLE_STATS + summary scan
#   D rs:       + summary scan, diagnostics off
set -euo pipefail
cd "$(cd "$(dirname "$0")/.." && pwd)"

BASE=/tmp/opencode/pollcost_2q_base.config
cp .config "$BASE"

build() {
	local name=$1; shift
	echo "=== build $name ==="
	cp "$BASE" .config
	for kv in "$@"; do
		if grep -q "^#\?$(cut -d= -f1 <<<"$kv")=" .config; then
			sed -i "s|^#\?$(cut -d= -f1 <<<"$kv")=.*|$kv|" .config
		else
			echo "$kv" >> .config
		fi
	done
	make oldconfig </dev/null >/dev/null 2>&1 || true
	# oldconfig takes defaults for new symbols; after the first sync
	# the symbol is known, so re-apply the wanted value and re-sync.
	for kv in "$@"; do
		sed -i "s|^#\?$(cut -d= -f1 <<<"$kv")=.*|$kv|" .config
	done
	make oldconfig </dev/null >/dev/null 2>&1 || true
	grep -E "$(for kv in "$@"; do cut -d= -f1 <<<"$kv"; done | paste -sd'|')" .config || true
	make all >/dev/null
	cp build/httpreply-mc_qemu-x86_64 "build/kern_$name"
	./scripts/build_disk.sh >/dev/null
	cp build/disk.raw "build/disk_$name.raw"
	grep -E "CONSOLE_STATS=|RETRY_SUMMARY=" .config | grep -v "^#" || true
}

build A CONFIG_APPHTTPREPLYMC_RETRY_SUMMARY=n
build B CONFIG_APPHTTPREPLYMC_CONSOLE_STATS=y CONFIG_APPHTTPREPLYMC_RETRY_SUMMARY=n
build C CONFIG_APPHTTPREPLYMC_CONSOLE_STATS=y
build D CONFIG_APPHTTPREPLYMC_RETRY_SUMMARY=y
echo "=== matrix built ==="
ls -la build/kern_* build/disk_*.raw