# Code Style and Project Conventions

## 1. Language and Compiler Standard
- **Standard**: C99 (`-std=c99` or `-std=gnu99`).
- **Target Compilers**: GCC 10+ and Clang 12+.
- **Warnings**: `-Wall -Wextra -Werror -Wno-unused-parameter -pedantic`.

---

## 2. File Organization and Directory Layout

```
Unikraft-ENA/
├── Config.uk             # Unikraft KConfig menu and options
├── Makefile.uk           # Unikraft build system rules
├── Makefile              # Standalone host test and build runner
├── AGENTS.md             # OpenCode agent instructions
├── docs/                 # Architecture and specifications
├── reference/            # Authoritative Linux kernel ENA headers
├── include/              # Public driver headers
│   ├── ena.h             # Master driver declarations
│   ├── ena_regs.h        # MMIO register definitions and accessors
│   ├── ena_admin.h       # Admin Queue structures and commands
│   ├── ena_datapath.h    # TX/RX ring structures and descriptor types
│   ├── ena_init.h        # Device initialization sequence declarations
│   ├── ena_intr.h        # MSI-X vector allocation declarations
│   ├── ena_llq.h         # Low Latency Queue (BAR2) declarations
│   ├── ena_netdev.h      # libuknetdev adapter and operations table
│   ├── ena_pci_bar.h     # Driver-side BAR assignment over ECAM
│   ├── ena_pci_ecam.h    # ECAM (ACPI MCFG) config space discovery
│   ├── ena_rss.h         # RSS configuration declarations
│   └── ena_plat.h        # Platform abstraction layer (Unikraft vs Mock)
├── src/                  # Implementation source files
│   ├── ena_admin.c       # Admin Queue command submission and responses
│   ├── ena_com.c         # MMIO register layout and common hardware access
│   ├── ena_datapath.c    # Ring descriptor and packet buffer handling
│   ├── ena_init.c        # Device initialization and reset sequence
│   ├── ena_intr.c        # MSI-X vector allocation and mapping
│   ├── ena_llq.c         # Low Latency Queue direct MMIO push path
│   ├── ena_netdev.c      # libuknetdev adapter operations
│   ├── ena_pci.c         # PCI driver probe, BAR mapping, and cleanup
│   ├── ena_pci_bar.c     # Driver-side BAR assignment over ECAM
│   ├── ena_pci_ecam.c    # ECAM (ACPI MCFG) config space discovery
│   ├── ena_plat.c        # Platform abstraction (Unikraft vs Mock)
│   ├── ena_rss.c         # RSS indirection table and hash configuration
│   ├── ena_tx.c          # Transmit ring processing and doorbell push
│   └── ena_rx.c          # Receive ring replenishment and packet intake
└── tests/                # Standalone unit test suite
    ├── mock_pci.h        # Mock PCI device and BAR MMIO simulation
    ├── mock_pci.c        # Simulated ENA hardware register bank
    └── test_pci_scaffold.c # Phase 1 verification tests
```

The `tests/` tree holds 18 host test programs, a Python unit test suite, a
mock ENA device, and a small test framework. [docs/testing.md](testing.md)
explains how to run them, what each binary covers, the controls the mock device
offers, and how to add a test to the build.

---

## 3. Coding Style Rules

1. **License Header**: Every `.c` and `.h` file must start with the standard BSD-3-Clause license header:
```c
/* SPDX-License-Identifier: BSD-3-Clause */
/*
 * Authors: Unikraft ENA Driver Maintainers
 * Copyright (c) 2026, Unikraft ENA Contributors. All rights reserved.
 */
```
`make license-check` fails when a source file under `src/`, `include/`,
`tests/`, `samples/`, or `examples/` has no SPDX header, or names another
license. The vendored upstream headers in `reference/` keep their own
identifier (`GPL-2.0 OR Linux-OpenIB`) and are outside that check. The build
does not include them.

2. **Types**: Use standard fixed-width integer types from `<stdint.h>` (`uint8_t`, `uint16_t`, `uint32_t`, `uint64_t`).
3. **Hardware Endianness & Memory Access**:
   - MMIO reads/writes must use platform barrier accessors (`ena_reg_read32`, `ena_reg_write32`).
   - Hardware descriptors must use little-endian byte ordering.
4. **Error Handling**: Return standard negative errno values (`-ENODEV`, `-ENOMEM`, `-EINVAL`, `-ETIMEDOUT`, `-EIO`).
5. **Naming Conventions**:
   - Functions: `ena_<subsystem>_<action>()` (e.g., `ena_pci_probe()`, `ena_aq_submit_cmd()`).
   - Structures: `struct ena_<name>` (e.g., `struct ena_adapter`, `struct ena_ring`).
   - Macros & Enums: `ENA_<NAME>` (e.g., `ENA_REG_DEV_STS`, `ENA_STATE_READY`).
6. **No Dynamic Memory in Fast-Path**: Ring descriptors and buffer pointer tables must be pre-allocated during queue setup.
