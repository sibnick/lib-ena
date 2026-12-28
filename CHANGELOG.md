# Changelog

This file records what each release of `lib-ena` contains. Release names are
tags in this repository and follow semantic versioning. Each entry lists what
the release adds, the limits a user must know, and how to verify a checkout.

## 0.2.0 - 2026-12-28

### Added

- **PCI ECAM discovery and BAR assignment (experimental).** Added
  `CONFIG_LIBENA_PCI_ECAM` (`src/ena_pci_ecam.c`) for `ACPI MCFG` discovery and
  `CONFIG_LIBENA_PCI_BAR_ASSIGN` (`src/ena_pci_bar.c`) for unset BARs on Nitro
  v4 and newer UEFI boots. Hardware bring-up on `c7a` is still open.
- **Burst datapath and RX interrupt hooks.** Added `ena_netdev_rx_burst()` and
  `ena_netdev_tx_burst()`, plus NAPI-style RX interrupt enable and disable ops.
- **Configuration options.** Added `CONFIG_LIBENA_MSIX_LCPU_LIST` and
  `CONFIG_LIBENA_HOST_INFO_LINUX_IDENTITY`.
- **Samples and host tests.** Added TFB HTTP and response-queue support in
  `samples/httpreply-mc`. Added host binaries `test_tfb_http`, `test_respq`,
  `test_ecam`, and `test_bar_assign`, plus Python unit tests in
  `tests/test_probe_llq_support.py`.

### Changed

- `CONFIG_LIBENA_LLQ` now defaults to `n`.
- Removed unused `-Ireference` from `Makefile` and ran Python unit tests with
  `python3 -B`.
- Updated `.github/workflows/ci.yaml` multi-core job to fetch the pinned
  `feature/ena-gcp-common` fork commits.

### Fixed

- Reallocated ring pointer arrays when netdev queue counts change (`809f3f30c2`).
- Rejected inline admin requests larger than 60 bytes (`fb845b7639`).
- Cleared `req_in_flight` when dropping oversized RX completions (`42192dd31f`).
- Fixed burst RX/TX doorbell edge cases and added host burst tests (`682da5b6c6`).
- Copied AENQ entries before doorbell and stopped polling after teardown (`22ecf0e72e`).
- Bounded PCI capability walks and hardened MSI-X diagnostics (`28c118f957`).
- Freed partial RX fragment chains in `ena_netdev_stop()` (`77ba332003`).
- Compressed `tfb_validate.sh` inside `run_ec2_verification.py --smoke` user-data to fit under the 16 KB EC2 limit.

### Known limits

- **Architecture:** x86_64 only. ARM64 (Graviton) support remains deferred.
- **Nitro v4+ UEFI ECAM and BAR assignment (experimental):** `c7a.large` still
  hits an admin command timeout after BAR assignment (`43fddb4065`).
- **Low Latency Queue (LLQ):** off by default (`CONFIG_LIBENA_LLQ=n`) because
  probed EC2 instances declined LLQ negotiation.
- **Multi-core sample (`samples/httpreply-mc`):** builds against pinned
  `feature/ena-gcp-common` forks of Unikraft and `lib-lwip`.

### Verified with

- `make format-check`, `make license-check` (56 BSD-3-Clause files),
  `make clean && make test` (18 host C binaries plus 13 Python unit tests), and
  `make sanitize` (ASan and UBSan).
- GitHub Actions CI (`.github/workflows/ci.yaml`): `host unit tests (x86_64)`,
  `unikraft build (x86_64)`, and `unikraft multi-core build (x86_64)` all green
  on `ubuntu-24.04`.
- Real hardware on AWS `c6i.large` via
  `samples/httpreply-mc/scripts/run_ec2_verification.py --smoke` (2026-12-28):
  ENA probe, admin ready, AENQ groups `0x1f`, 6 MSI-X vectors armed, 2 TX and
  2 RX queues, 128-entry RSS readback, `tfb_validate.sh` all checks passed, and
  `wrk -t2 -c25 -d15s` sanity runs at 44,480 req/s (`/plaintext`) and
  47,997 req/s (`/json`) with zero errors. Raw console evidence is archived in
  `fossil uv` (`reports/v0.2.0_ec2_smoke_console_2026-12-28.txt` and
  `reports/v0.2.0_ec2_smoke_client_2026-12-28.txt`).

## 0.1.0 - 2026-10-11

First public release of `lib-ena`, a native AWS Elastic Network Adapter (ENA)
driver for Unikraft.

### Added

- **PCI bring-up.** Probe for vendor `0x1D0F` and devices `0x0EC2`, `0x1EC2`,
  `0xEC20`, and `0xEC21`. Maps the BAR0 register bank and the BAR2 Low Latency
  Queue region. Handles device reset with a bounded wait and a fatal-error read.
- **Admin queue.** Synchronous AQ and ACQ with command-id wrap handling, command
  timeout handling, and a shared path that resets the device and rebuilds the IO
  queues after a failure.
- **Asynchronous events (AENQ).** The driver drains the AENQ ring on every RX
  pass. A fatal error triggers a device reset and recovery. A link change updates
  the link state.
- **TX and RX rings.** Circular descriptor rings with phase-bit synchronisation,
  multiple queue pairs up to `CONFIG_LIBENA_MAX_QUEUES`, a request-id pool, and a
  TX bounce pool that applies backpressure instead of releasing live buffers.
- **Low Latency Queue (LLQ).** Direct MMIO push of descriptors and packet headers
  into BAR2, behind `CONFIG_LIBENA_LLQ`.
- **Hardware RSS.** Toeplitz hash over the TCP/IPv4 4-tuple. The driver reads the
  indirection table limits from the device, clamps its own table into that range,
  and checks the result with a readback.
- **libuknetdev adapter.** Implements `info_get`, `configure`, `rxq_configure`,
  `txq_configure`, `start`, `stop`, `rxq_recv`, and `txq_xmit`. Advertises
  `UK_NETDEV_F_LRO` and `UK_NETDEV_F_TSO4`.
- **Host test suite.** 14 programs that run the driver against a mock ENA device
  with fault injection. See [docs/testing.md](docs/testing.md).
- **Samples and tooling.** `samples/httpreply` (single core), `samples/httpreply-mc`
  (one worker per core with RSS steering), `samples/low-latency-hft`, and
  `samples/nginx`. Deploy, benchmark, and verification scripts for EC2.

### Known limits

- **Architecture:** x86_64 only. The driver reads PCI config space with port I/O
  (`0xCF8` and `0xCFC`). ARM64 and AWS Graviton need the ECAM path. That work is
  open, and [docs/roadmap.md](docs/roadmap.md) Phase 15 lists the order.
- **Interrupts:** partial. The default mode is software polling. The driver
  allocates and arms MSI-X vectors at probe when the platform provides them, but
  the pinned Unikraft platform exposes no interrupt delivery API for the runtime
  path.
- **Jumbo frames:** TX supports MTU up to 9000 bytes. RX offers one 2048-byte
  buffer per descriptor, so the driver drops received frames above 2048 bytes.
- **Multi-core samples** build against a pinned Unikraft revision with local
  patches. See `samples/*/patches/README.md`.

### Verified with

- `make test` (14 host programs), `make sanitize` (the same programs under
  AddressSanitizer and UndefinedBehaviourSanitizer), `make format-check`, and
  `make license-check`.
- Continuous integration: host tests, the sanitizer build, and two x86_64
  Unikraft builds in `.github/workflows/ci.yaml`.
- Real hardware on AWS `c6i.large`: probe of a Nitro ENA device, admin queue
  bring-up, AENQ groups enabled with keep-alive, six MSI-X vectors armed, two TX
  and two RX queue pairs created, RSS table readback, and HTTP responses with no
  errors. The short path for this check is
  `samples/httpreply-mc/scripts/run_ec2_verification.py --smoke`.

### Measured performance

Both datasets, the instance setup, and the reproduction steps are in the sample
README files.

- `httpreply` on one core, `c6i.large`: 53,404 requests per second at concurrency
  200, which is 12.4 percent above an Ubuntu 24.04 baseline in the same subnet.
- `httpreply-mc` with two cores and one queue pair each: 115,844 requests per
  second at concurrency 100 and 123,620 at concurrency 200, with no socket errors
  over 12.5 million requests. Nginx on the same instance type plateaus near
  72,000.
