# slim64fs_v11.md — Race to XFSTests

**Theme:** Claims become evidence.
**North star:** A cooldude-readable xfstests result document, no unanswered questions.
**Format version:** V9 (0x00090002) — no format changes in V11.

---

## What V11 Is

One deliverable: a documented, reproducible xfstests run. Every test in the
generic group is classified. Every classification has a rationale. The output
is committed, unredacted, to `docs/xfstests_results.md`.

V9.4 (README gate) stays closed until V11.9 commits.

---

## Implemented Surface Area (ground truth: `slim64_fuse.c`)

These are the handlers registered in `s64_ops`. This is what xfstests can
legitimately test. Nothing else.

| Handler     | Syscall(s)                        |
|-------------|-----------------------------------|
| `getattr`   | stat, lstat                       |
| `readdir`   | getdents                          |
| `open`      | open, openat                      |
| `read`      | read, pread                       |
| `write`     | write, pwrite                     |
| `create`    | open(O_CREAT)                     |
| `truncate`  | truncate, ftruncate               |
| `mkdir`     | mkdir                             |
| `unlink`    | unlink                            |
| `rmdir`     | rmdir                             |
| `rename`    | rename (+ RENAME_NOREPLACE)       |
| `link`      | link → **EOPNOTSUPP by design**   |
| `symlink`   | symlink                           |
| `readlink`  | readlink                          |
| `chmod`     | chmod                             |
| `chown`     | chown                             |
| `utimens`   | utimes, futimens                  |
| `statfs`    | statfs                            |
| `fsync`     | fsync → Option A checkpoint       |
| `flush`     | close → no-op by design           |

**Not implemented (no handler registered):** fallocate, ioctl, getxattr,
setxattr, listxattr, removexattr, flock, poll, mmap, copy_file_range,
lseek(SEEK_HOLE/SEEK_DATA), ACLs, hard links.

---

## Classification Buckets

Every generic/NNN test gets exactly one bucket:

| Bucket          | Meaning                                                              |
|-----------------|----------------------------------------------------------------------|
| `MUST_PASS`     | Tests implemented functionality. FAIL = bug.                         |
| `ENSHRINED_SKIP`| Feature deliberately not implemented. Rationale documented.          |
| `INFRA_SKIP`    | Requires kernel/device capability unavailable to FUSE.               |
| `UNKNOWN`       | Cannot classify without running. Must run, then reclassify.          |

No UNKNOWN survives past V11.2. Every UNKNOWN that runs becomes PASS, FAIL,
or a promoted SKIP with written rationale.

---

## Pre-Classification: Known Buckets Before Running

### MUST_PASS (cooldude will check every one)

Tests that exercise the implemented surface area. A FAIL here is a bug to be
fixed in V11.3 (semantic) or V11.4 (recovery).

| Test          | What it exercises                                      |
|---------------|--------------------------------------------------------|
| generic/001   | basic read/write, file creation                        |
| generic/002   | file I/O, stat                                         |
| generic/005   | unlink semantics                                       |
| generic/011   | directory operations                                   |
| generic/013   | rename correctness                                     |
| generic/062   | **fsync durability — Option A keystone**               |
| generic/075   | truncate correctness                                   |
| generic/091   | statfs sanity                                          |
| generic/100   | open/close/read/write round-trip                       |

`generic/062` is the keystone. If it fails, everything else is noise.

### ENSHRINED_SKIP (rationale required in `docs/xfstests_notrun.md`)

| Test group / pattern | Reason                                                  |
|---------------------|---------------------------------------------------------|
| Any hard-link test  | `link` returns EOPNOTSUPP by design (V10.3, closed)     |
| Any fallocate test  | Not implemented; not required for camera workload       |
| Any ACL/xattr test  | No xattr/ACL handlers registered                        |
| Any mmap test       | No mmap handler; FUSE mmap not implemented              |
| Any flock test      | No flock handler                                        |
| Any ioctl test      | No ioctl handler                                        |
| copy_file_range     | Not implemented                                         |
| SEEK_HOLE/DATA      | Not implemented                                         |

### INFRA_SKIP

| Pattern              | Reason                                                  |
|---------------------|---------------------------------------------------------|
| Tests requiring block device as TEST_DEV | slim64fs uses image files     |
| Tests requiring dm/loop with specific geometry | FUSE image model   |
| Tests requiring quota support | No quota implementation              |
| Tests requiring specific kernel version features | FUSE layer limit  |

### UNKNOWN → must run in V11.1

Everything in `generic/` not pre-classified above. Run it. Read the output.
Classify it. Do not guess.

---

## Milestone Sequence

| Milestone | Deliverable                                                               |
|-----------|---------------------------------------------------------------------------|
| V11.0     | Full xfstests inventory: every generic/NNN assigned a bucket              |
| V11.1     | PASS / SKIP / FAIL matrix published from actual run output                |
| V11.2     | Zero UNKNOWN entries — every test classified with rationale               |
| V11.3     | All easy semantic FAILs converted to PASS (bug-fix wave)                  |
| V11.4     | All recovery-related FAILs investigated; root cause documented            |
| V11.5     | All ENSHRINED_SKIP rationale formalized in `docs/xfstests_notrun.md`      |
| V11.6     | Reproduction command documented for every remaining FAIL                  |
| V11.7     | `baby_xfstests.sh` gets mirror tests for every regression found in V11.1  |
| V11.8     | `docs/xfstests_legitimacy_report.md` — cooldude audit artifact            |
| V11.9     | Freeze: `docs/xfstests_results.md` committed; V9.4 README gate closes     |

---

## V11.0 Opening Move

```bash
# From xfstests checkout root, with slim64fs env sourced:
source /path/to/slim64fs/xfstests_slim64fs.env

# Dry-run: list every generic test that would be attempted
./check -d -n generic/ 2>&1 | tee /tmp/xfstests_inventory_raw.txt

# Count:
wc -l /tmp/xfstests_inventory_raw.txt
```

Output is the raw inventory list. Classify every line into a bucket.
The classification table — not the run output — is the V11.0 deliverable.

---

## Acceptance Criteria

### V11.9 gate (all must be true):

1. `docs/xfstests_results.md` exists, contains actual run output, is not
   redacted, and is committed to git.
2. `docs/xfstests_notrun.md` has one rationale line per ENSHRINED_SKIP and
   INFRA_SKIP. Zero TBD entries.
3. Every MUST_PASS test is either PASS or has a filed bug with reproduction
   command.
4. `baby_xfstests.sh` covers every regression found during V11.1 run.
5. `docs/xfstests_legitimacy_report.md` exists and is readable by cooldude
   with no unanswered questions.

### The cooldude test (non-negotiable):

> A senior kernel.org maintainer reads `docs/xfstests_results.md` and
> `docs/xfstests_notrun.md` and has no questions about what was run, what was
> skipped, or why.

---

## What V11 Is Not

- Not a full xfstests suite run (that is V12 territory)
- Not fsstress (V12)
- Not crash matrix (V12)
- Not a format change
- Not a performance claim

V11 is the minimum honest xfstests record that justifies closing V9.4. 
