# Memory and concurrency regression checks

## Writable fsck cleanup

The orphan and bitmap fixture in `tests/slim64fs_fsck_test.c` reaches
`--repair` with a valid scan report but fails while loading the writable VFS.
The old error path left the inode table allocated. Memcheck reported 1,024
bytes definitely lost on the test system. This was a one-shot utility leak.
It does not establish that a mounted driver grows over time.

The repair path now destroys the zero-initialized or partially loaded VFS
before closing the filesystem, including when the image descriptor is zero.

Run `make test-mem` with Valgrind installed. The fsck parity test traces
the executed fsck binary and checks for the expected failure status (4).
Memcheck reports errors with status 99. File descriptor 3 keeps diagnostics
out of the parsed report. Inspect `build/slim64fs_fsck_test.valgrind.log`
for both the parent and the child summaries.

## Concurrent FUSE callbacks

The first unlink, rmdir or rename could race with another worker initializing
the shared debug flag after dropping the filesystem mutex. The mount now
reads `S64_DEBUG_OPS` before starting workers. The callbacks save their error
before logging so a failed diagnostic write cannot replace the original error.
The CRC32C dispatch and general debug caches also use C11 atomic integers
for concurrent first calls. Those two changes are preventive.

Run `make test-fuse-ops` with Valgrind, pkg-config and FUSE 3 headers.
The test formats a temporary image and runs the driver with a stub dispatcher.
Four threads each issue one missing-path operation. Helgrind checks both
debug settings. A separate run sends debug output to `/dev/full` and requires
each callback to preserve `ENOENT`.

## Verification

Against the original code at 2718003, the fsck regression detected status 99
and Helgrind reported three conflicting accesses in the debug flag helper.
After the fixes, all six non-mount Memcheck tests passed, both Helgrind runs
reported zero errors and the failed-output check passed. The FUSE driver
also compiled and linked. The callback test bypasses kernel request delivery.
Live mount and benchmark coverage still require a FUSE-capable host.
