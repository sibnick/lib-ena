# AWS ENA Native Driver for Unikraft

This repository contains the native AWS Elastic Network Adapter (ENA) driver for the Unikraft unikernel.

## Overview

The ENA driver provides high-performance networking for Unikraft unikernels running on Amazon EC2 instances. It interacts directly with the ENA PCI hardware without Linux kernel dependencies.

## Feature Matrix

| Feature | Status | Description |
| :--- | :--- | :--- |
| **PCI Probe & Reset** | Supported | Device identification, ECAM (`ACPI MCFG`) discovery and BAR assignment with port-I/O fallback, MMIO BAR0 mapping, and controller lifecycle. |
| **Admin Queue (AQ/ACQ)** | Supported | Synchronous device configuration and capability discovery. |
| **AENQ Engine** | Supported | The driver polls the AENQ ring on every RX pass. A fatal error resets the device. A link change updates the link state. |
| **TX / RX Rings** | Supported | Multi-queue circular descriptor rings with hardware checksum offload. |
| **Low Latency Queue (LLQ)** | Supported | Direct push of packet headers and descriptors to BAR2 MMIO. |
| **RSS (Receive Side Scaling)** | Supported | Hardware Toeplitz hash on the TCP/IPv4 4-tuple steers incoming flows across per-core RX queues. The driver clamps the indirection table size to the range the device reports. |
| **LRO / TSO** | Advertised | The netdev info advertises the `UK_NETDEV_F_LRO` and `UK_NETDEV_F_TSO4` offloads to the stack. The RX path reassembles multi-descriptor (LRO/jumbo) frames. |
| **Interrupts / MSI-X** | Partial | The default mode is software polling. The driver allocates MSI-X vectors at probe time when the platform provides them. |
| **Jumbo Frames** | Partial | TX supports MTU up to 9000 bytes. RX allocates one 2048-byte buffer per descriptor and reassembles multi-descriptor frames. The driver drops a single descriptor longer than its buffer. |

## Supported EC2 Instance Types

The driver supports x86_64 AWS EC2 instance types equipped with ENA hardware:

- **General Purpose**: `t3`, `m5`, `m6i`, `m6a`, `m7i`, `m7a`
- **Compute Optimized**: `c5`, `c6i`, `c6a`, `c7i`
- **Memory Optimized**: `r5`, `r6i`, `r6a`, `r7i`

Experimental x86_64 ECAM (`ACPI MCFG`) discovery and BAR assignment exist for
Nitro v4 and newer UEFI boots, with legacy port I/O (`0xCF8`/`0xCFC`) as the
fallback path. Hardware bring-up on `c7a` is still open (admin timeout after
BAR assignment). ARM64 (Graviton) instances are not supported yet.

## Kconfig Configuration Options

The driver exposes the following Kconfig options in `Config.uk`:

- `CONFIG_LIBENA`: Enable the AWS ENA native network driver (default: `n`).
- `CONFIG_LIBENA_LLQ`: Enable Low Latency Queue (LLQ) direct MMIO push mode (default: `n`).
- `CONFIG_LIBENA_PCI_ECAM`: Access PCI config space via ECAM (`ACPI MCFG`) when present (default: `y`).
- `CONFIG_LIBENA_PCI_BAR_ASSIGN`: Assign unset device BARs over ECAM (default: `y`, depends on `CONFIG_LIBENA_PCI_ECAM`).
- `CONFIG_LIBENA_MAX_QUEUES`: Maximum number of IO queue pairs per device (default: `8`).
- `CONFIG_LIBENA_RSS`: Enable hardware RSS steering of incoming flows across RX queues (default: `y`).
- `CONFIG_LIBENA_MSIX`: Arm the MSI-X capability for hardware interrupts (default: `y`).
- `CONFIG_LIBENA_MSIX_LCPU_LIST`: Comma-separated lcpu list for IO queue MSI-X vectors (default: `""`, depends on `CONFIG_LIBENA_MSIX`).
- `CONFIG_LIBENA_VERBOSE_STATS`: Print periodic per-queue TX and RX stats to the console (default: `n`).
- `CONFIG_LIBENA_HOST_INFO_LINUX_IDENTITY`: Report a Linux-style identity in `SET_HOST_INFO` for probe runs (default: `n`).

## Build Instructions

### Unikraft Integration Build

Build your Unikraft image using KraftKit:

```bash
kraft build --target kvm --plat qemu --arch x86_64
```

### Standalone Test Suite

Build and run the standalone host unit tests and validation harness:

```bash
make clean
make test
```

The suite runs on a normal machine against a mock ENA device. See
[docs/testing.md](docs/testing.md) for what each binary covers, the mock device
controls, and how to add a test.

## Samples and Examples

This repository includes working samples and test applications:

- **[samples/httpreply](samples/httpreply/)**: High-performance Unikraft HTTP reply benchmark server (`app-httpreply`). Uses single-threaded lwIP sockets (`NO_SYS` mode, `epoll`) and native ENA networking on AWS EC2. Includes automated `wrk` benchmark scripts and AWS deployment tools.
- **[samples/httpreply-mc](samples/httpreply-mc/)**: Multi-core HTTP reply benchmark server. Pins one run-to-completion worker per CPU core. Each core owns a dedicated ENA queue pair, hardware RSS (Toeplitz 4-tuple hash) steers flows between the queues, and sockets bind with `SO_REUSEPORT`. On a 2-vCPU `c6i.large` it sustains 123,620 requests per second at 200 concurrent connections with zero socket errors.
- **[samples/low-latency-hft](samples/low-latency-hft/)**: Low-latency UDP echo server and latency benchmarking client in C. Demonstrates zero-copy datagram echo loops, socket buffer tuning, and CPU core pinning. Runs on Linux and as a Unikraft unikernel with the native ENA driver.
- **[examples/ci-app](examples/ci-app/)**: A minimal Unikraft application stub for CI build verification.

## AWS EC2 Deployment

Deploy Unikraft images with ENA support to Amazon EC2:

1. Build the KVM image with KraftKit:
   ```bash
   kraft build --target kvm --plat qemu --arch x86_64
   ```
2. Convert the image to a raw disk and upload it to Amazon S3.
3. Import the snapshot and register an AMI with the `--ena-support` flag.
4. Launch an ENA-enabled instance (such as `t3.nano` or `c6i.large`).

See [docs/ec2_deployment.md](docs/ec2_deployment.md) for complete deployment guidelines.

## Security Considerations and Audit

The driver operates under a strict threat model where hardware device input is untrusted:

- **MMIO Boundary Checks**: Validates doorbell offsets against BAR0 boundaries and 4-byte alignment before MMIO access.
- **Buffer Safety**: Checks RX completion lengths against allocated buffer capacity to prevent heap overflow.
- **In-Flight Request Tracking**: Tracks active request IDs to stop use-after-free and duplicate descriptor recycling.
- **DMA Isolation**: Uses per-queue bounce buffers for non-DMA-safe memory addresses.
- **Bounded Iteration**: Clamps queue counts and depths to device and specification limits.

All 18 security audit findings are resolved. See [docs/security_audit.md](docs/security_audit.md) for full audit records.

## Performance Benchmarking

Benchmark measurements for the HTTP reply server on AWS EC2 `c6i.large` instances are documented in [samples/httpreply/README.md](samples/httpreply/README.md).

The TFB Phase 1 methodology report, with Linux baselines for the TFB
plaintext and JSON test types, is [docs/tfb_phase1.md](docs/tfb_phase1.md).
Its raw data lives in the Fossil unversioned store under
`benchmarks/2026-11-18/`.

Store raw benchmark reports outside version control, for example in the Fossil unversioned store (`fossil uv`). Do not store unmeasured numbers in this repository.

## Submodule Patches

The sample applications build against local patches for the lwIP port and the
Unikraft core. Each patch has a problem statement and an approach description:

- [samples/httpreply/patches/README.md](samples/httpreply/patches/README.md)
- [samples/httpreply-mc/patches/README.md](samples/httpreply-mc/patches/README.md)

## Releases and Issue Reporting

The current release is `v0.2.0`: <https://github.com/sibnick/lib-ena/releases/tag/v0.2.0>.
See [CHANGELOG.md](CHANGELOG.md) for what each release adds, the limits of this
version, and how to verify a checkout.

Report defects and feature requests in the issue tracker of the public Git
mirror: <https://github.com/sibnick/lib-ena/issues>. The `[Ticket ...]` ids that
appear in commit messages name entries in the project's internal Fossil ticket
database, which is not served over HTTP.

## License

This project is licensed under the BSD-3-Clause License. See [COPYING.md](COPYING.md) for details.

Every `.c` and `.h` file that this project builds and ships carries the
BSD-3-Clause header. `make license-check` fails when a new source file has no
SPDX header, or names another license.

The `reference/` directory holds unmodified copies of the upstream ENA headers,
kept as a specification reference. They keep their upstream identifier,
`GPL-2.0 OR Linux-OpenIB`. The build does not pass `-Ireference` and does not
include `reference/` headers.

