# Architecture principles: rpi5_machine

Maintained by architecture-review. Edit freely; later reviews read this first.

## Context
A QEMU overlay and patch series that adds a Raspberry Pi 5 machine. One main
author. Not intended to go upstream.

## Drivers (most important first)
1. The model behaves as the hardware does with real firmware and kernels. (assumed)
2. Rebasing onto a new QEMU release stays cheap. (inferred: README.md:12, docs/PLAN.md:11-19)
3. On an Apple silicon Mac it also runs virtualized, with exactly the board's
   peripherals, close to a Pi 5's speed or, on request, as fast as it can.
   (stated by the owner, 2026-12-30)
4. Tests prove behaviour. (inferred: tests/, overlay/tests/qtest/, .github/workflows/ci.yml)

## Principles
- QEMU is a pinned submodule; changes to it are an overlay plus a patch series. Source: inferred, scripts/qemu-tree.

## Accepted trade-offs

## Not worth reviewing
- `vendor/`, `.claude/` (assistant tooling).

## Open questions
- Is fidelity to real hardware the top driver? (assumed yes)
- Is a Raspberry Pi 5 board available to compare against? (assumed no)
- Must VM snapshots made by this fork keep loading? (assumed no)
