# slim64fs Media Matrix (V9.2 + V12)

This document consolidates physical-media correctness evidence for slim64fs.
Performance numbers are recorded in per-media artifacts, but correctness is the
pass/fail gate for physical media.

## Summary Table

| Media | Device / Class | Date | Jay Gate | Chris Gate | Drop Sim (W3-W6 x3) | Verdict |
|---|---|---|---|---|---|---|
| USB flash | Samsung FIT, USB 3.x, 119.5GB | 2026-05-19 | PASS | PASS | loopback-on-device evidence in V9.2 | PASS |
| SD card | UHS-I SD, 119.1GB | 2026-05-22 | PASS | PASS | 12/12 PASS (fsck <= 1, namespace OK) | PASS |
| CFexpress Type B | Not available | 2026-05-22 | SKIPPED | SKIPPED | SKIPPED | KNOWN GAP |
| Portable SSD | WD Black SN850X, USB-attached NVMe, 4TB | 2026-05-22 | PASS | PASS | 12/12 PASS (fsck <= 1, namespace OK) | PASS |

## Gate Semantics

- Correctness is the hard gate: `fsck exit < 2`, namespace coherence, recovery invariants.
- `ORPHAN_INODE` (`fsck` exit 1) is tolerated by policy and documented.
- Throughput/latency on physical media are evidence, not pass/fail thresholds.

## Evidence Links

- V9.2 USB: `logs/v9/media_matrix/usb.md`
- V12 SD: `logs/v12/media_matrix/sd.md`
- V12 CFexpress (skip rationale): `logs/v12/media_matrix/cfexpress.md`
- V12 SSD: `logs/v12/media_matrix/ssd.md`
- PASS metadata: `logs/v12/v12.0-sd.ok`, `logs/v12/v12.2-ssd.ok`, `logs/v12/v12.6-ci-regression.ok`

## Disposition

The matrix is complete with one explicit, declared hardware gap (CFexpress Type B).
No tested physical media produced corruption-class findings (`fsck >= 2`).
