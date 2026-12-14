# Slim64FS reliability review · 13 December 2026

**Auditor credit** — GPT-6.3-Astra

A nearly full card could accept a deletion and then fail to save it.
The file reappeared after reopening the image. The driver now reserves
space for directory changes and reports less space as available to file
writers. The on-disk format is unchanged.

## What happened near capacity

The review started from commit `bfb3f79`. On disposable 16 MiB and 64 MiB
images, the results were identical. Each test first synced a movie file,
then attempted to delete it and synced a separate marker file.

| Free blocks before deletion | Delete | Next sync | Movie after reopen |
| --- | --- | --- | --- |
| 0 | Out of space | Succeeded | Present |
| 1 | Succeeded | Out of space | Present |
| 2 | Succeeded | Succeeded | Absent |

The directory log consumed the last block in the middle case. The parent
directory needed a new copy before the next checkpoint could release the
movie's blocks. The previous checkpoint still referenced them. The image
checker correctly reported a consistent image in all three cases, even when
the requested deletion had failed to persist.

The driver now budgets space for dirty directories, another parent rewrite,
a log block and allocation overhead. It checks space before changing the
namespace. Applications should use the available-block count and check
the result of file or directory sync. A successful delete alone does not
guarantee persistence.

The reserve counts blocks. Fragmentation can still prevent a contiguous
directory allocation. Previously filled images do not gain space from this
update. An operation can return an out-of-space error earlier than before.

## Other changes and evidence

| Finding | Change and verification |
| --- | --- |
| A directory-log cleanup error could be lost during sync. Directory sync had no handler. | File and directory sync now share one checkpoint path. Injecting a cleanup I/O error returned that error. A subsequent successful sync persisted the marker. |
| The FUSE help and version paths retained 5,616 bytes and the image descriptor on a fresh 16 MiB image. | The driver now releases its context on return from FUSE. Memcheck reported zero bytes remaining and only inherited descriptors in both cases. |
| Two filesystem instances in one process wrote to a shared directory counter. | Removed the unused counter. The same two-image Helgrind check went from two reported conflicts to zero. |
| Removing an earlier name between directory pages could skip a surviving entry. | The driver now requests a complete listing for libfuse to buffer. This trades additional memory during enumeration for stable pagination. The callback test checks the listing mode. |
| Directory timestamps, file change times, same-name rename errors and allocated block counts were inconsistent. | Callback checks verified updated timestamps, missing-source and no-replace errors, and two physical blocks for a 4,096-byte file with 4,088 payload bytes per block. |
| A clean unmount could hide a missing sync in a persistence test. A failed burn-in operation could still signal completion. | The new test reopens without the unmount checkpoint. An injected sync failure made the burn-in worker exit with failure and send no completion byte. |

## Regression checks

Run `make test-checkpoint` with FUSE 3 headers and pkg-config. The test uses
the driver callbacks with a test dispatcher and fresh images. It commits a
marker through directory sync, fills the advertised space, checks that an
extra byte fails, syncs and reopens the movie, checks its size, deletes it,
syncs the marker and reopens again. Both image sizes passed. The checker
reported no corruption, unreachable blocks or warnings.

Six non-mount tests passed under Memcheck. Both logging settings passed
the threaded callback test under Helgrind. The Phase 7 smoke test also
passed with its resident memory checks enabled.

The environment lacked a FUSE device. Live kernel mounts, mounted benchmarks,
the complete crash matrix and physical power interruption remain untested
in this review. These results describe the source changes, not a release
certification or a guarantee against data loss.
