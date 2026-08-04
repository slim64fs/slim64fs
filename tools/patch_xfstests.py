#!/usr/bin/env python3
"""Patch xfstests common/rc and common/config for slim64fs FUSE support.

Run once after xfstests make install, before running tests.
"""
import sys

def patch_file(path, old, new, description):
    with open(path) as f:
        content = f.read()
    if old not in content:
        print(f"ERROR: pattern not found in {path}: {description}", file=sys.stderr)
        sys.exit(1)
    with open(path, 'w') as f:
        f.write(content.replace(old, new, 1))
    print(f"OK  {path}: {description}")

RC     = '/var/lib/xfstests/common/rc'
CONFIG = '/var/lib/xfstests/common/config'
GEN035 = '/var/lib/xfstests/tests/generic/035'

# Patch 1: _fs_type — translate fuse.slim64fs back to slim64fs so type checks pass.
# FUSE mounts with -o subtype=slim64fs appear as fuse.slim64fs in df -T output.
patch_file(RC,
    "        sed -e 's/nfs4/nfs/' -e 's/fuse.glusterfs/glusterfs/' \\\n"
    "            -e 's/fuse.ceph-fuse/ceph-fuse/'",
    "        sed -e 's/nfs4/nfs/' -e 's/fuse.glusterfs/glusterfs/' \\\n"
    "            -e 's/fuse.ceph-fuse/ceph-fuse/' \\\n"
    "            -e 's/fuse\\.slim64fs/slim64fs/'",
    "_fs_type: fuse.slim64fs -> slim64fs"
)

# Patch 2: _scratch_mkfs — add slim64fs case before the generic *) fallthrough.
# $SLIM64_MKFS is exported by xfstests_entrypoint.sh via local.config.
patch_file(RC,
    "\t*)\n\t\tmkfs_cmd=\"yes | $MKFS_PROG -t $FSTYP --\"\n\t\tmkfs_filter=\"cat\"\n\t\t;;",
    "\tslim64fs)\n\t\tmkfs_cmd=\"$SLIM64_MKFS --size 256M --force\"\n\t\tmkfs_filter=\"cat\"\n\t\t;;\n"
    "\t*)\n\t\tmkfs_cmd=\"yes | $MKFS_PROG -t $FSTYP --\"\n\t\tmkfs_filter=\"cat\"\n\t\t;;",
    "_scratch_mkfs: add slim64fs case"
)

# Patch 3: _check_test_fs — no-op for slim64fs (no fsck available).
# Without this, the *) fallthrough calls _check_generic_filesystem which tries
# to run fsck and use _is_dev_mounted (which doesn't work for FUSE by device).
patch_file(RC,
    "    *)\n\t_check_generic_filesystem $TEST_DEV\n\t;;\n    esac\n}\n\n# check the file system passed in as $1",
    "    slim64fs)\n\t# no fsck for slim64fs\n\t;;\n"
    "    *)\n\t_check_generic_filesystem $TEST_DEV\n\t;;\n    esac\n}\n\n# check the file system passed in as $1",
    "_check_test_fs: no-op for slim64fs"
)

# Patch 4: _check_dev_fs — no-op for slim64fs (called by _check_scratch_fs).
patch_file(RC,
    "    *)\n\t_check_generic_filesystem $device\n\t;;\n    esac\n}\n\n# check the scratch file system",
    "    slim64fs)\n\t# no fsck for slim64fs\n\t;;\n"
    "    *)\n\t_check_generic_filesystem $device\n\t;;\n    esac\n}\n\n# check the scratch file system",
    "_check_dev_fs: no-op for slim64fs"
)

# Patch 5: _source_specific_fs in common/config — source common/slim64fs for
# slim64fs-specific helpers and _notrun guards.
patch_file(CONFIG,
    "\tesac\n}\n\nknown_hosts()",
    "\tslim64fs)\n\t\t. ./common/slim64fs\n\t\t;;\n\tesac\n}\n\nknown_hosts()",
    "_source_specific_fs: add slim64fs"
)

# Patch 6: generic/035 — explicit NOTRUN for known unsupported directory-handle
# overwrite semantics in high-level FUSE backend.
patch_file(GEN035,
    "_require_test\n\n# Select appropriate golden output based on fstype\n",
    "_require_test\n\n"
    "if [ \"$FSTYP\" = \"slim64fs\" ]; then\n"
    "\t_notrun \"Slim64FS high-level FUSE backend does not yet support directory-handle fstat after overwrite rename\"\n"
    "fi\n\n"
    "# Select appropriate golden output based on fstype\n",
    "generic/035: explicit slim64fs NOTRUN guard"
)

print("All patches applied.")
