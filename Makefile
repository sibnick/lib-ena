# SPDX-License-Identifier: BSD-3-Clause
# Standalone build & test harness for Unikraft ENA driver

CC ?= gcc
CFLAGS ?= -std=c99 -O2 -Wall -Wextra -Werror -pedantic -Iinclude -Ireference -Itests -D_POSIX_C_SOURCE=200809L

BUILD = build
TEST1 = $(BUILD)/test_runner
TEST2 = $(BUILD)/test_admin
TEST3 = $(BUILD)/test_init
TEST4 = $(BUILD)/test_datapath
TEST5 = $(BUILD)/test_tx
TEST6 = $(BUILD)/test_rx
TEST7 = $(BUILD)/test_netdev
TEST8 = $(BUILD)/test_intr
TEST9 = $(BUILD)/test_llq
TEST10 = $(BUILD)/test_validation
TEST11 = $(BUILD)/test_spsc
TEST12 = $(BUILD)/test_idlebackoff
TEST13 = $(BUILD)/test_rss_skew
TEST14 = $(BUILD)/test_tx_guard
TEST15 = $(BUILD)/test_tfb_http
TEST16 = $(BUILD)/test_respq
TEST17 = $(BUILD)/test_ecam
TEST18 = $(BUILD)/test_bar_assign

ENA_SRCS = src/ena_pci.c src/ena_com.c src/ena_plat.c
ENA_SRCS_P2 = src/ena_pci.c src/ena_com.c src/ena_admin.c src/ena_plat.c src/ena_init.c src/ena_datapath.c src/ena_tx.c src/ena_rx.c src/ena_rss.c
# ena_admin.c re-creates IO queues after a device reset, so every link set
# that takes ena_admin.c also takes the ring create and RX refill code.
# ena_init.c re-applies the RSS settings after that reset, so these link
# sets also take src/ena_rss.c.
ENA_SRCS_P3 = src/ena_pci.c src/ena_com.c src/ena_admin.c src/ena_plat.c src/ena_init.c src/ena_datapath.c src/ena_tx.c src/ena_rx.c src/ena_rss.c
ENA_SRCS_P4 = src/ena_pci.c src/ena_com.c src/ena_admin.c src/ena_plat.c src/ena_init.c src/ena_datapath.c src/ena_rx.c src/ena_rss.c
ENA_SRCS_P5 = src/ena_pci.c src/ena_com.c src/ena_admin.c src/ena_plat.c src/ena_init.c src/ena_datapath.c src/ena_tx.c src/ena_rx.c src/ena_rss.c
ENA_SRCS_P6 = src/ena_pci.c src/ena_com.c src/ena_admin.c src/ena_plat.c src/ena_init.c src/ena_datapath.c src/ena_tx.c src/ena_rx.c src/ena_rss.c
ENA_SRCS_P7 = src/ena_pci.c src/ena_com.c src/ena_admin.c src/ena_plat.c src/ena_init.c src/ena_datapath.c src/ena_tx.c src/ena_rx.c src/ena_intr.c src/ena_netdev.c src/ena_llq.c src/ena_rss.c
ENA_SRCS_P8 = src/ena_pci.c src/ena_com.c src/ena_admin.c src/ena_plat.c src/ena_init.c src/ena_datapath.c src/ena_tx.c src/ena_rx.c src/ena_intr.c src/ena_rss.c
ENA_SRCS_P9 = src/ena_pci.c src/ena_com.c src/ena_admin.c src/ena_plat.c src/ena_init.c src/ena_datapath.c src/ena_tx.c src/ena_rx.c src/ena_intr.c src/ena_netdev.c src/ena_llq.c src/ena_rss.c
ENA_SRCS_ALL = src/ena_pci.c src/ena_com.c src/ena_admin.c src/ena_plat.c src/ena_init.c src/ena_datapath.c src/ena_tx.c src/ena_rx.c src/ena_netdev.c src/ena_intr.c src/ena_llq.c src/ena_rss.c
ENA_HDRS = include/ena.h include/ena_regs.h include/ena_plat.h include/ena_admin.h include/ena_init.h include/ena_datapath.h include/ena_netdev.h include/ena_intr.h include/ena_llq.h include/ena_rss.h include/ena_pci_ecam.h include/ena_pci_bar.h

CLANG_FORMAT ?= clang-format
# Project-owned C sources. The prune list skips vendored and generated trees:
# Unikraft build output, fetched libraries, and the reference/ headers.
FORMAT_DIRS = src include tests samples examples
FORMAT_PRUNE = -name build -o -name .libs -o -name .unikraft -o -name .git
FORMAT_SRCS = $(shell find $(FORMAT_DIRS) \
	\( $(FORMAT_PRUNE) \) -prune -o \
	-type f \( -name '*.c' -o -name '*.h' \) -print | sort)

.PHONY: all test sanitize test-sanitize format format-check license-check clean

all: test

sanitize: test-sanitize

# Keep the sanitizer build at -O0. Optimized code hides UB and shifts ASAN
# reports away from the faulting line. -O0 is last, so it wins over -O2.
test-sanitize: CFLAGS += -O0 -fsanitize=address,undefined -g
test-sanitize: clean test

test: $(TEST1) $(TEST2) $(TEST3) $(TEST4) $(TEST5) $(TEST6) $(TEST7) $(TEST8) $(TEST9) $(TEST10) $(TEST11) $(TEST12) $(TEST13) $(TEST14) $(TEST15) $(TEST16) $(TEST17) $(TEST18)
	./$(TEST1)
	./$(TEST2)
	./$(TEST3)
	./$(TEST4)
	./$(TEST5)
	./$(TEST6)
	./$(TEST7)
	./$(TEST8)
	./$(TEST9)
	./$(TEST10)
	./$(TEST11)
	./$(TEST12)
	./$(TEST13)
	./$(TEST14)
	./$(TEST15)
	./$(TEST16)
	./$(TEST17)
	./$(TEST18)
	python3 -m unittest discover -s tests -p test_probe_llq_support.py

$(TEST1): tests/test_pci_scaffold.c tests/mock_pci.c tests/mock_pci.h $(ENA_SRCS) $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_pci_scaffold.c tests/mock_pci.c $(ENA_SRCS)

$(TEST2): tests/test_admin_queue.c tests/mock_pci.c tests/mock_pci.h $(ENA_SRCS_P2) $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_admin_queue.c tests/mock_pci.c $(ENA_SRCS_P2) -pthread

$(TEST3): tests/test_init.c tests/mock_pci.c tests/mock_pci.h $(ENA_SRCS_P3) $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_init.c tests/mock_pci.c $(ENA_SRCS_P3)

$(TEST4): tests/test_datapath_rings.c tests/mock_pci.c tests/mock_pci.h $(ENA_SRCS_P4) $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_datapath_rings.c tests/mock_pci.c $(ENA_SRCS_P4)

$(TEST5): tests/test_tx_datapath.c tests/mock_pci.c tests/mock_pci.h $(ENA_SRCS_P5) $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_tx_datapath.c tests/mock_pci.c $(ENA_SRCS_P5)

$(TEST6): tests/test_rx_datapath.c tests/mock_pci.c tests/mock_pci.h $(ENA_SRCS_P6) $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_rx_datapath.c tests/mock_pci.c $(ENA_SRCS_P6)

$(TEST7): tests/test_netdev.c tests/mock_pci.c tests/mock_pci.h $(ENA_SRCS_P7) $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_netdev.c tests/mock_pci.c $(ENA_SRCS_P7)

$(TEST8): tests/test_intr.c tests/mock_pci.c tests/mock_pci.h $(ENA_SRCS_P8) $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_intr.c tests/mock_pci.c $(ENA_SRCS_P8)

$(TEST9): tests/test_llq.c tests/mock_pci.c tests/mock_pci.h $(ENA_SRCS_P9) $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_llq.c tests/mock_pci.c $(ENA_SRCS_P9)

$(TEST10): tests/test_validation.c tests/mock_pci.c tests/mock_pci.h $(ENA_SRCS_ALL) $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_validation.c tests/mock_pci.c $(ENA_SRCS_ALL)

$(TEST11): tests/test_spsc.c samples/httpreply-mc/spsc.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -Isamples/httpreply-mc -o $@ tests/test_spsc.c -pthread

$(TEST12): tests/test_idlebackoff.c samples/httpreply-mc/idlebackoff.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -Isamples/httpreply-mc -o $@ tests/test_idlebackoff.c

# Host analysis for ticket ca72834ec7. The RSS simulation models the
# Toeplitz hash and the round-robin indirection table from src/ena_rss.c.
# It asserts only its own hash self-checks, so it exits 0 on a normal run.
$(TEST13): tests/test_rss_skew.c
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_rss_skew.c

# Host micro-benchmark for the TX cross-CPU guard in src/ena_tx.c. It
# links the real host platform stub so ena_plat_cpu_id() is the driver's
# own function.
$(TEST14): tests/test_tx_guard.c src/ena_plat.c $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_tx_guard.c src/ena_plat.c

# Host test and local server for the TFB-style endpoints in
# samples/httpreply-mc/tfb_http.h. Unit mode checks exact response
# bytes and split/pipelined parsing. Serve mode (--serve PORT) answers
# the same code on 127.0.0.1 for samples/httpreply-mc/scripts/
# tfb_validate.sh, because QEMU has no ENA device for the unikernel.
$(TEST15): tests/test_tfb_http.c samples/httpreply-mc/tfb_http.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -Isamples/httpreply-mc -o $@ tests/test_tfb_http.c

# Host test for the bounded response queue and fixed node pool in
# samples/httpreply-mc/tfb_respq.h. The suite runs the same queue the
# app uses, including a threaded deep-pipeline test that checks flow
# control, response order, and resume after drain. [Ticket 0f377016a9]
$(TEST16): tests/test_respq.c samples/httpreply-mc/tfb_respq.h samples/httpreply-mc/tfb_http.h
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -Isamples/httpreply-mc -o $@ tests/test_respq.c -pthread

# Host tests for the ECAM config path: mocked RSDP, XSDT, MCFG, EFI
# configuration table, and ECAM window. [Ticket f0ce614b47]
$(TEST17): tests/test_ecam.c src/ena_pci_ecam.c src/ena_pci.c $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_ecam.c src/ena_pci_ecam.c src/ena_pci.c

# Host tests for driver-side BAR assignment: mocked fabric with a
# zero-BAR ENA and root-port bridges, sizing math, aperture
# placement, bridge window programming, readback verify, and the
# assigned-BAR pass-through. [Ticket e6cded59ef]
$(TEST18): tests/test_bar_assign.c src/ena_pci_bar.c src/ena_pci.c $(ENA_HDRS)
	@mkdir -p $(BUILD)
	$(CC) $(CFLAGS) -o $@ tests/test_bar_assign.c src/ena_pci_bar.c src/ena_pci.c

# Rewrite the C sources in place with the style in .clang-format at the repo
# root. Aligned #define tables sit inside "clang-format off" guards, so the
# formatter keeps their column layout.
format:
	$(CLANG_FORMAT) -i $(FORMAT_SRCS)

# Fail when a source file does not match the style. Use this in CI.
format-check:
	$(CLANG_FORMAT) --dry-run --Werror $(FORMAT_SRCS)

# Project-owned C sources that do not carry the BSD-3-Clause SPDX header.
# docs/conventions.md section 3 requires that header, and COPYING.md plus the
# Kraftfile declare one license for the whole tree. A second license in the
# library tree blocks review in the Unikraft catalog. [Ticket 4051dc9c78]
LICENSE_BAD = $(shell grep -L "SPDX-License-Identifier: BSD-3-Clause" \
	$(FORMAT_SRCS) 2>/dev/null)

# Fail when a source file has no license header, or has another one. Use this
# in CI next to format-check.
license-check:
	@if [ -n "$(LICENSE_BAD)" ]; then \
		echo "license-check: missing or wrong SPDX header:"; \
		for f in $(LICENSE_BAD); do echo "  $$f"; done; \
		exit 1; \
	fi
	@echo "license-check: $(words $(FORMAT_SRCS)) files carry BSD-3-Clause"

clean:
	rm -rf $(BUILD)
