# V12 Legitimacy Report

## Scope

V12 validates slim64fs claims on real physical media classes relevant to
camera/photography workflows, using correctness-first gates.

## What Was Tested

- SD card (UHS-I, 119.1GB): Jay, Chris, drop simulation
- Portable SSD (USB-attached NVMe, 4TB): Jay, Chris, drop simulation
- CFexpress Type B: not tested (hardware unavailable), explicitly documented

## Correctness Result

- SD: PASS (`logs/v12/media_matrix/sd.md`, `logs/v12/v12.0-sd.ok`)
- SSD: PASS (`logs/v12/media_matrix/ssd.md`, `logs/v12/v12.2-ssd.ok`)
- CI regression after V12 harness work: PASS (`logs/v12/v12.6-ci-regression.ok`)
- CFexpress: SKIPPED with rationale (`logs/v12/media_matrix/cfexpress.md`)

Across tested media, no corruption-class outcomes (`fsck >= 2`) were accepted.
`ORPHAN_INODE` (`fsck` exit 1) remains a documented tolerated condition.

## Why Performance Is Not the Physical-Media Gate

V9 established tmpfs-calibrated performance gates for FUSE/checkpoint overhead.
On physical media, capacity-scaled checkpoint I/O dominates latency; therefore
V12 gates on correctness while still recording measured performance.

## Reader-Facing Legitimacy Statement

The project now has direct physical-media correctness evidence on:

- USB flash (V9.2)
- SD card (V12.0)
- Portable SSD (V12.2)

The only unresolved media class is CFexpress Type B, clearly marked as a known
hardware gap rather than treated as implicit coverage.

## Conclusion

V12 is closed as a correctness-legitimacy phase with one explicit skip
(CFexpress hardware availability). Claims are supported by linked artifacts and
PASS metadata; untested scope is declared, not hidden.
