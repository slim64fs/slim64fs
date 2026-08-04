# slim64fs Truth Ledger (V3-V12)

Canonical status/proof table for version claims across `spec/`, `logs/`, and `docs/`.

> **Archive note:** This public repository ships V9+ specs and a curated evidence
> subset (gate summaries, `.ok` markers, media-matrix reports). Pre-V9 specs and
> raw run logs referenced below (`spec/slim64fs_v3.md`–`v8.md`, `logs/v4/`–`logs/v8/`
> raw dumps, etc.) are retained in the full project archive and are intentionally
> not included in this tree. The ledger names them for provenance; their absence
> here is by design, not a gap in evidence.

| Version | Status | Proof files |
|---|---|---|
| V3 | PARTIAL (spec-level contract preserved; limited direct log evidence) | `spec/slim64fs_v3.md`, `logs/prototype_v3_log.md`, `docs/version_timeline.md` |
| V4 | CLOSED (historical robustness phase; summary evidence style) | `spec/slim64fs_v4.md`, `logs/v4/killshot1_summary_2026-05-06.md`, `logs/v4/killshot2_summary_2026-05-06.md`, `logs/v4/killshot3_summary_2026-05-06.md`, `logs/v4/killshot4_summary_2026-05-06.md` |
| V5 | CLOSED (historical resilience phase; implementation + validation logs) | `spec/slim64fs_v5.md`, `logs/v5/killshot1_implementation_summary.md`, `logs/v5/killshot2_full_verbose_log.md`, `logs/v5/killshot3_implementation_summary_2026-05-08.md`, `logs/v5/killshot4_summary_2026-05-08.md`, `logs/v5/v5_closure_super_verbose_2026-05-08.md` |
| V6 | CLOSED (utility surface completion) | `spec/slim64fs_v6.md`, `logs/v6/v6_full_verbose_2026-05-10.md`, `logs/v6/utility8_slim64fs_fsck_v6_2_implementation_2026-05-10_verbose.md` |
| V7 | CLOSED (testability/bootstrap honesty phase) | `spec/slim64fs_v7.md`, `logs/v7/v7.0-baseline.ok`, `logs/v7/v71_bootstrap_gate.md`, `logs/v7/v7_closeout_verbose_2026-05-14.md` |
| V8 | CLOSED 2026-05-20 (durability truth) | `spec/slim64fs_v8.md`, `docs/durability_contract.md`, `docs/crash_matrix_results.md`, `logs/v8/v8.3-fsx.ok`, `logs/v8/fsstress_v8.log`, `docs/known_limitations.md` |
| V9 | CLOSED 2026-05-25 (Jay/Chris + USB physical media) | `spec/slim64fs_v9.md`, `docs/v9_jay_gate.md`, `docs/v9_chris_gate.md`, `logs/v9/v9.1.1-jay-full.ok`, `logs/v9/v9.3-ci.ok`, `logs/v9/media_matrix/usb.md`, `README.md` |
| V10 | CLOSED 2026-05-21 (semantic debt reduction) | `spec/slim64fs_v10.md`, `logs/v10/v10-wave1.ok`, `logs/v10/v10-wave2.ok`, `logs/v10/v10-wave3.ok`, `logs/v10/v10-wave4.ok`, `logs/v10/v10.1-txn-pending-recovery.ok`, `logs/v10/v10.9-publish.ok` |
| V11 | CLOSED 2026-05-21 (xfstests legitimacy) | `spec/slim64fs_v11.md`, `docs/xfstests_results.md`, `docs/xfstests_notrun.md`, `docs/xfstests_legitimacy_report.md`, `logs/v11/v11.0-inventory.ok`, `logs/v11/v11.9-freeze.ok`, `logs/v11/raw/v11.1-full-run.txt` |
| V12 | CLOSED 2026-05-25 (real workload legitimacy; CFexpress explicitly skipped) | `spec/slim64fs_v12.md`, `docs/media_matrix.md`, `docs/v12_legitimacy_report.md`, `logs/v12/media_matrix/sd.md`, `logs/v12/media_matrix/ssd.md`, `logs/v12/media_matrix/cfexpress.md`, `logs/v12/v12.0-sd.ok`, `logs/v12/v12.2-ssd.ok`, `logs/v12/v12.6-ci-regression.ok` |

## Notes

- `PARTIAL` means the version is historically documented but lacks the same modern gate/evidence rigor used in V8+.
- `SKIPPED` scope is only used where explicitly declared (V12.1 CFexpress Type B).
- This ledger is authoritative for public-trust status rollups; when status changes, update this file first.
