SHELL := /bin/bash

CC ?= gcc
OUT := build
SRC := src
TOOLS := tools
TESTS := tests
ROOT := $(abspath .)

define banner
	@printf "\n==> %s\n" "$(1)"
endef

# Optional local targets, absent from the published tree (see Makefile.local).
-include Makefile.local

COMMON_BASE := \
	-D_DEFAULT_SOURCE \
	-D_POSIX_C_SOURCE=200809L \
	-D_XOPEN_SOURCE=700 \
	-std=c11 \
	-Wall -Wextra -Wpedantic -Wconversion -Wcast-align

ifeq ($(WERROR),1)
COMMON_BASE += -Werror
endif

COMMON_DEBUG := $(COMMON_BASE) -g -O0
COMMON_RELEASE := $(COMMON_BASE) -O2 -DNDEBUG
COMMON_AGGRESSIVE := $(COMMON_BASE) -O3
# Release by default, matching tools/build_phase9.sh: the shipped binary must
# not carry assertions or the O(n^2) debug verifiers. `make debug` for -O0 -g.
COMMON ?= $(COMMON_RELEASE)

INCLUDES := -I$(SRC)

CORE := \
	$(SRC)/s64_crc32c.c \
	$(SRC)/s64_meta.c \
	$(SRC)/s64_disk.c \
	$(SRC)/s64_extent_map.c \
	$(SRC)/s64_txn.c \
	$(SRC)/s64_dirlog.c \
	$(SRC)/s64_fs.c \
	$(SRC)/s64_vfs.c

CORE_NO_ALLOC_META_VFS := \
	$(SRC)/s64_crc32c.c \
	$(SRC)/s64_disk.c \
	$(SRC)/s64_extent_map.c \
	$(SRC)/s64_txn.c \
	$(SRC)/s64_fs.c

TOOLS_BINS := \
	$(OUT)/slim64fs-mkfs \
	$(OUT)/slim64fs-check \
	$(OUT)/slim64fs-fsck \
	$(OUT)/slim64fs-dump \
	$(OUT)/slim64fs-info \
	$(OUT)/slim64fs-salvage \
	$(OUT)/slim64fs-debug \
	$(OUT)/slim64fs-bench \
	$(OUT)/s64-migrate-v8-to-v9

TEST_BINS := \
	$(OUT)/test_crc32c \
	$(OUT)/slim64fs_integrity_test \
	$(OUT)/slim64fs_fsck_test \
	$(OUT)/slim64fs_fsck_v6_2_1_test \
	$(OUT)/slim64fs_salvage_test \
	$(OUT)/slim64fs_debug_test \
	$(OUT)/slim64fs_bench_test

.PHONY: all tools tests verify xfstests clean distclean check test release debug valgrind clang clang-check lint clang-tidy shim-check list help \
	test-unit test-crc test-mem test-verify test-xfstests test-static-quick test-static-full \
	test-compile-gcc-strict test-compile-clang-strict test-opt-debug test-opt-release test-opt-aggressive \
	test-jay-smoke test-jay-full test-chris-dev test-chris-full test-gates-smoke test-gates-full \
	test-quick test-ci test-full \
	slim64fs-mkfs slim64fs-check slim64fs-fsck slim64fs-dump slim64fs-info slim64fs-salvage slim64fs-debug slim64fs-bench slim64fs-fuse \
	slim64fs_fsck_test slim64fs_fsck_v6_2_1_test slim64fs_salvage_test slim64fs_debug_test slim64fs_bench_test test_crc32c

all: tools

tools: $(OUT) $(TOOLS_BINS) slim64fs-fuse
	$(call banner,tools built)

tests: $(OUT) $(TEST_BINS)
	$(call banner,tests built)

$(OUT):
	@mkdir -p $(OUT)

$(OUT)/slim64fs-mkfs: $(CORE) $(TOOLS)/slim64fs_mkfs.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(CORE) $(TOOLS)/slim64fs_mkfs.c -o $@

$(OUT)/slim64fs-check: $(CORE_NO_ALLOC_META_VFS) $(TOOLS)/slim64fs_check.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(CORE_NO_ALLOC_META_VFS) $(TOOLS)/slim64fs_check.c -o $@

$(OUT)/slim64fs-fsck: $(CORE) $(TOOLS)/slim64fs_fsck.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(CORE) $(TOOLS)/slim64fs_fsck.c -o $@

$(OUT)/slim64fs-dump: $(CORE_NO_ALLOC_META_VFS) $(TOOLS)/slim64fs_dump.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(CORE_NO_ALLOC_META_VFS) $(TOOLS)/slim64fs_dump.c -o $@

$(OUT)/slim64fs-info: $(CORE_NO_ALLOC_META_VFS) $(TOOLS)/slim64fs_info.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(CORE_NO_ALLOC_META_VFS) $(TOOLS)/slim64fs_info.c -o $@

$(OUT)/slim64fs-salvage: $(CORE_NO_ALLOC_META_VFS) $(TOOLS)/slim64fs_salvage.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(CORE_NO_ALLOC_META_VFS) $(TOOLS)/slim64fs_salvage.c -o $@

$(OUT)/slim64fs-debug: $(CORE) $(TOOLS)/slim64fs_debug.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(CORE) $(TOOLS)/slim64fs_debug.c -o $@

$(OUT)/slim64fs-bench: $(TOOLS)/slim64fs_bench.c | $(OUT)
	$(CC) -g -O0 $(INCLUDES) $(TOOLS)/slim64fs_bench.c -o $@

$(OUT)/s64-migrate-v8-to-v9: $(SRC)/s64_crc32c.c $(SRC)/s64_disk.c $(TOOLS)/s64_migrate_v8_to_v9.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(SRC)/s64_crc32c.c $(SRC)/s64_disk.c $(TOOLS)/s64_migrate_v8_to_v9.c -o $@

slim64fs-fuse: | $(OUT)
	@if [ -r /usr/include/fuse3/fuse.h ]; then \
		$(CC) $(COMMON) $(INCLUDES) $(CORE) $(SRC)/slim64_fuse.c -o $(OUT)/slim64fs-fuse -I/usr/include/fuse3 -lfuse3 -lpthread; \
		echo "built: $(OUT)/slim64fs-fuse"; \
	else \
		echo "SKIP: slim64fs-fuse (missing /usr/include/fuse3/fuse.h)"; \
	fi

$(OUT)/slim64fs_salvage_test: $(CORE_NO_ALLOC_META_VFS) $(TESTS)/slim64fs_salvage_test.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(CORE_NO_ALLOC_META_VFS) $(TESTS)/slim64fs_salvage_test.c -o $@

$(OUT)/slim64fs_debug_test: $(CORE) $(TESTS)/slim64fs_debug_test.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(CORE) $(TESTS)/slim64fs_debug_test.c -o $@

$(OUT)/slim64fs_integrity_test: $(CORE) $(TESTS)/slim64fs_integrity_test.c | $(OUT)
	$(CC) $(COMMON) -DS64_TESTING $(INCLUDES) $(CORE) $(TESTS)/slim64fs_integrity_test.c -o $@

$(OUT)/slim64fs_bench_test: $(TESTS)/slim64fs_bench_test.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(TESTS)/slim64fs_bench_test.c -o $@

$(OUT)/slim64fs_fsck_test: $(CORE) $(TESTS)/slim64fs_fsck_test.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(CORE) $(TESTS)/slim64fs_fsck_test.c -o $@

$(OUT)/slim64fs_fsck_v6_2_1_test: $(CORE) $(TESTS)/slim64fs_fsck_v6_2_1_test.c | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) $(CORE) $(TESTS)/slim64fs_fsck_v6_2_1_test.c -o $@

$(OUT)/test_crc32c: $(SRC)/s64_crc32c.c $(TESTS)/test_crc32c.c | $(OUT)
	$(CC) $(COMMON) -msse4.2 $(INCLUDES) $(SRC)/s64_crc32c.c $(TESTS)/test_crc32c.c -o $@ -ldl

slim64fs-mkfs: $(OUT)/slim64fs-mkfs
slim64fs-check: $(OUT)/slim64fs-check
slim64fs-fsck: $(OUT)/slim64fs-fsck
slim64fs-dump: $(OUT)/slim64fs-dump
slim64fs-info: $(OUT)/slim64fs-info
slim64fs-salvage: $(OUT)/slim64fs-salvage
slim64fs-debug: $(OUT)/slim64fs-debug
slim64fs-bench: $(OUT)/slim64fs-bench

slim64fs_fsck_test: $(OUT)/slim64fs_fsck_test
slim64fs_fsck_v6_2_1_test: $(OUT)/slim64fs_fsck_v6_2_1_test
slim64fs_salvage_test: $(OUT)/slim64fs_salvage_test
slim64fs_debug_test: $(OUT)/slim64fs_debug_test
slim64fs_bench_test: $(OUT)/slim64fs_bench_test
test_crc32c: $(OUT)/test_crc32c
	@$(OUT)/test_crc32c

# Tool-driving tests fall back to /tmp/slim64fs-phase9/ (build_phase9.sh output)
# when unset. Point them at $(OUT) so `make test` is self-contained and does not
# depend on a prior build_phase9.sh run or on whatever is left in /tmp.
TEST_BIN_ENV := \
	SLIM64_MKFS_BIN=$(abspath $(OUT))/slim64fs-mkfs \
	SLIM64_MKFS_COMPAT_BIN=$(abspath $(OUT))/mkfs.slim64fs \
	SLIM64_CHECK_BIN=$(abspath $(OUT))/slim64fs-check \
	SLIM64_FSCK_BIN=$(abspath $(OUT))/slim64fs-fsck \
	SLIM64_INFO_BIN=$(abspath $(OUT))/slim64fs-info \
	SLIM64_DUMP_BIN=$(abspath $(OUT))/slim64fs-dump \
	SLIM64_DEBUG_BIN=$(abspath $(OUT))/slim64fs-debug \
	SLIM64_SALVAGE_BIN=$(abspath $(OUT))/slim64fs-salvage \
	SLIM64_BENCH_BIN=$(abspath $(OUT))/slim64fs-bench

test check: tests
	$(call banner,running unit tests)
	@set -e; \
	for t in $(TEST_BINS); do \
		name=$$(basename $$t); \
		if env $(TEST_BIN_ENV) $$t >$(OUT)/$$name.log 2>&1; then \
			echo "PASS: $$name"; \
		else \
			echo "FAIL: $$name"; \
			tail -n 40 $(OUT)/$$name.log || true; \
			exit 1; \
			fi; \
		done

test-unit: test
test-crc: test_crc32c
test-mem: valgrind
test-verify: verify
test-xfstests: xfstests

verify: tools test
	$(call banner,running baby_xfstests verify)
	@set -e; \
	MNT="$${VERIFY_MNT:-/tmp/slim64fs-verify-mnt}"; \
	IMG="$${VERIFY_IMG:-/tmp/slim64fs-verify.img}"; \
	if [ ! -x "$(TOOLS)/baby_xfstests.sh" ]; then \
		echo "ERROR: missing executable $(TOOLS)/baby_xfstests.sh"; \
		exit 2; \
	fi; \
	if [ ! -x "$(OUT)/slim64fs-fuse" ]; then \
		echo "ERROR: missing $(OUT)/slim64fs-fuse (FUSE headers may be unavailable; install fuse3 dev headers)"; \
		exit 2; \
	fi; \
	echo "verify: running baby_xfstests (mount=$$MNT image=$$IMG)"; \
	SLIM64_FUSE="$(abspath $(OUT))/slim64fs-fuse" \
	SLIM64_MKFS="$(abspath $(OUT))/slim64fs-mkfs" \
	"$(TOOLS)/baby_xfstests.sh" "$$MNT" "$$IMG"

xfstests: tools
	$(call banner,running xfstests v11)
	@set -e; \
	if [ ! -x "$(TOOLS)/run_xfstests_v11.sh" ]; then \
		echo "ERROR: missing executable $(TOOLS)/run_xfstests_v11.sh"; \
		exit 2; \
	fi; \
	if [ ! -x "$(OUT)/slim64fs-fuse" ]; then \
		echo "ERROR: missing $(OUT)/slim64fs-fuse (FUSE headers may be unavailable; install fuse3 dev headers)"; \
		exit 2; \
	fi; \
	ln -sf "$(abspath $(OUT)/slim64fs-mkfs)" "$(OUT)/mkfs.slim64fs"; \
	echo "xfstests: running tools/run_xfstests_v11.sh"; \
		SLIM64_BUILD_DIR="$(abspath $(OUT))" \
		"$(TOOLS)/run_xfstests_v11.sh"

# Keep Memcheck output separate from the report parsed by the fsck test.
valgrind: tests $(TOOLS_BINS)
	$(call banner,running valgrind suite)
	@command -v valgrind >/dev/null 2>&1 || { echo "ERROR: valgrind not found"; exit 2; }
	@set -e; \
	for t in $(TEST_BINS); do \
		name=$$(basename $$t); \
		if [ "$$name" = "slim64fs_bench_test" ]; then \
			echo "SKIP: $$name requires FUSE mount"; \
			continue; \
		fi; \
		trace=no; \
		if [ "$$name" = "slim64fs_fsck_test" ]; then trace=yes; fi; \
		if env $(TEST_BIN_ENV) valgrind --trace-children=$$trace --log-fd=3 --leak-check=full --show-leak-kinds=all --track-origins=yes --error-exitcode=99 \
			$$t >$(OUT)/$$name.valgrind.log 2>&1 3>&1; then \
			echo "PASS: $$name (valgrind)"; \
		else \
			rc=$$?; \
			echo "FAIL: $$name (valgrind rc=$$rc)"; \
			tail -n 60 $(OUT)/$$name.valgrind.log || true; \
			exit $$rc; \
		fi; \
	done

# Run actual FUSE callbacks with a stub dispatcher and a disposable image.
.PHONY: test-fuse-ops
FUSE_CFLAGS ?= $(shell pkg-config --cflags fuse3)
test-fuse-ops: $(OUT)/slim64fs-mkfs
	$(CC) $(COMMON_DEBUG) $(INCLUDES) $(FUSE_CFLAGS) -pthread $(CORE) $(TESTS)/s64_fuse_ops_test.c -o $(OUT)/s64_fuse_ops_test
	@set -e; dir=$$(mktemp -d); trap 'rm -f "$$dir/image"; rmdir "$$dir"' EXIT; \
		$(OUT)/slim64fs-mkfs --size 16M "$$dir/image"; \
		env -u S64_DEBUG_OPS valgrind --tool=helgrind --error-exitcode=99 $(OUT)/s64_fuse_ops_test "$$dir/image"; \
		S64_DEBUG_OPS=1 valgrind --tool=helgrind --error-exitcode=99 $(OUT)/s64_fuse_ops_test "$$dir/image"; \
		S64_DEBUG_OPS=1 $(OUT)/s64_fuse_ops_test "$$dir/image" 2>/dev/full

# Reopen without destroy so an implicit checkpoint cannot hide a failed sync.
.PHONY: test-checkpoint
test-checkpoint: $(OUT)/slim64fs-mkfs $(OUT)/slim64fs-check
	$(CC) $(COMMON_DEBUG) $(INCLUDES) $(FUSE_CFLAGS) -pthread $(CORE) $(TESTS)/s64_checkpoint_test.c -o $(OUT)/s64_checkpoint_test
	@set -e; dir=$$(mktemp -d); trap 'rm -f "$$dir/image"; rmdir "$$dir"' EXIT; \
		for size in 16M 64M; do \
			$(OUT)/slim64fs-mkfs --size $$size "$$dir/image"; \
			$(OUT)/s64_checkpoint_test "$$dir/image"; \
			$(OUT)/slim64fs-check --verify "$$dir/image"; \
			rm -f "$$dir/image"; \
		done

.PHONY: test-timestamps
test-timestamps: $(OUT)/slim64fs-mkfs $(OUT)/slim64fs-check
	$(CC) $(COMMON_DEBUG) $(INCLUDES) $(FUSE_CFLAGS) -pthread $(CORE) $(TESTS)/s64_timestamp_test.c -o $(OUT)/s64_timestamp_test
	@set -e; dir=$$(mktemp -d); trap 'rm -f "$$dir/image"; rmdir "$$dir"' EXIT; \
		$(OUT)/slim64fs-mkfs --size 16M "$$dir/image"; \
		$(OUT)/s64_timestamp_test "$$dir/image"; \
		$(OUT)/slim64fs-check --verify "$$dir/image"

clang-check:
	$(call banner,clang strict rebuild)
	@command -v clang >/dev/null 2>&1 || { echo "ERROR: clang not found"; exit 2; }
	@$(MAKE) clean
	@$(MAKE) all tests CC=clang WERROR=$(WERROR)

clang: clang-check

lint:
	$(call banner,scan-build static analysis)
	@command -v scan-build >/dev/null 2>&1 || { echo "ERROR: scan-build not found"; exit 2; }
	@scan-build --status-bugs $(MAKE) clean all CC=clang

clang-tidy:
	$(call banner,clang-tidy checks)
	@command -v clang-tidy >/dev/null 2>&1 || { echo "ERROR: clang-tidy not found"; exit 2; }
	@count=$$(rg --files src tools tests -g '*.c' | wc -l); \
	if [ "$$count" -eq 0 ]; then \
		echo "ERROR: no C source files found for clang-tidy"; \
		exit 2; \
	fi; \
	extra_inc=""; \
	if [ -r /usr/include/fuse3/fuse.h ]; then \
		extra_inc="-I/usr/include/fuse3"; \
	fi; \
	rg --files src tools tests -g '*.c' | while IFS= read -r f; do \
		extra_defs=""; \
		if [ "$$f" = "tests/slim64fs_integrity_test.c" ]; then extra_defs="-DS64_TESTING"; fi; \
		clang-tidy "$$f" -- -std=c11 -D_DEFAULT_SOURCE -D_POSIX_C_SOURCE=200809L -D_XOPEN_SOURCE=700 -I$(SRC) $$extra_defs $$extra_inc || exit $$?; \
	done

test-static-quick: clang-tidy
test-static-full: lint clang-tidy

test-compile-gcc-strict:
	$(call banner,compile matrix: gcc strict)
	@$(MAKE) clean
	@$(MAKE) all tests CC=gcc WERROR=1

test-compile-clang-strict:
	$(call banner,compile matrix: clang strict)
	@$(MAKE) clean
	@$(MAKE) all tests CC=clang WERROR=1

test-opt-debug:
	$(call banner,optimization matrix: -O0 debug)
	@$(MAKE) clean
	@$(MAKE) all tests COMMON="$(COMMON_DEBUG)" WERROR=1
	@$(MAKE) test

test-opt-release:
	$(call banner,optimization matrix: -O2 release)
	@$(MAKE) clean
	@$(MAKE) all tests COMMON="$(COMMON_RELEASE)" WERROR=1
	@$(MAKE) test

test-opt-aggressive:
	$(call banner,optimization matrix: -O3 aggressive)
	@$(MAKE) clean
	@$(MAKE) all tests COMMON="$(COMMON_AGGRESSIVE)" WERROR=1
	@$(MAKE) test

test-jay-smoke:
	$(call banner,gate: jay smoke)
	@./tools/run_jay_gate.sh smoke

test-jay-full:
	$(call banner,gate: jay full)
	@./tools/run_jay_gate.sh full

test-chris-dev:
	$(call banner,gate: chris dev)
	@./tools/run_chris_gate.sh dev

test-chris-full:
	$(call banner,gate: chris full)
	@./tools/run_chris_gate.sh full

test-gates-smoke: test-jay-smoke test-chris-dev
test-gates-full: test-jay-full test-chris-full

test-quick: test-compile-clang-strict test-unit test-crc
test-quick:
	$(call banner,pipeline complete: test-quick)

test-ci: test-compile-clang-strict test-opt-release test-unit test-mem test-verify test-static-quick
	$(call banner,pipeline complete: test-ci)

test-full: test-compile-gcc-strict test-compile-clang-strict test-opt-debug test-opt-release test-opt-aggressive test-static-full test-verify test-xfstests test-gates-full
	$(call banner,pipeline complete: test-full)

shim-check: | $(OUT)
	$(CC) $(COMMON) $(INCLUDES) -c $(TOOLS)/slim64_fsck.c -o $(OUT)/slim64_fsck.o

release:
	@$(MAKE) clean all tests COMMON="$(COMMON_RELEASE)"

debug:
	@$(MAKE) clean all tests COMMON="$(COMMON_DEBUG)"

clean:
	rm -rf $(OUT)

distclean: clean

list:
	@echo "all tools tests verify xfstests clean distclean check test release debug valgrind clang clang-check lint clang-tidy shim-check list help"
	@echo "test-unit test-crc test-mem test-verify test-xfstests test-static-quick test-static-full"
	@echo "test-compile-gcc-strict test-compile-clang-strict test-opt-debug test-opt-release test-opt-aggressive"
	@echo "test-jay-smoke test-jay-full test-chris-dev test-chris-full test-gates-smoke test-gates-full"
	@echo "test-quick test-ci test-full"
	@echo "slim64fs-mkfs slim64fs-check slim64fs-fsck slim64fs-dump slim64fs-info slim64fs-salvage slim64fs-debug slim64fs-bench slim64fs-fuse"
	@echo "slim64fs_fsck_test slim64fs_fsck_v6_2_1_test slim64fs_salvage_test slim64fs_debug_test slim64fs_bench_test test_crc32c"

help:
	@echo "Usage: make <target> [CC=gcc|clang] [WERROR=1]"
	@echo "Defaults: CC=$(CC), OUT=$(OUT), release flags (-O2 -DNDEBUG)."
	@echo "Build:"; \
	echo "  all/tools              Build production binaries into $(OUT)/"; \
	echo "  tests                  Build test binaries into $(OUT)/"; \
	echo "  release                Rebuild with -O2 -DNDEBUG (the default)"; \
	echo "  debug                  Rebuild with -g -O0 (assertions + debug verifiers)"; \
	echo ""; \
	echo "Runtime Tests:"; \
	echo "  test/check             Run tests with PASS/FAIL per binary"; \
	echo "  test-unit              Alias of test/check"; \
	echo "  test_crc32c/test-crc   Build and run CRC32C known-vector/unit checks"; \
	echo "  test-timestamps        Verify nanosecond inode and FUSE round trips"; \
	echo "  valgrind/test-mem      Run tests under valgrind (bench test skipped)"; \
	echo "  verify/test-verify     Tools + tests + baby_xfstests"; \
	echo "                         Optional env: VERIFY_MNT=/tmp/mnt VERIFY_IMG=/tmp/img"; \
	echo "  xfstests/test-xfstests Run tools/run_xfstests_v11.sh (requires xfstests env)"; \
	echo ""; \
	echo "Compiler & Optimization:"; \
	echo "  clang                  Alias for clang-check"; \
	echo "  clang-check            Clean rebuild all tools/tests with clang"; \
	echo "  test-compile-gcc-strict   GCC + WERROR strict rebuild"; \
	echo "  test-compile-clang-strict Clang + WERROR strict rebuild"; \
	echo "  test-opt-debug         Build+test with -O0"; \
	echo "  test-opt-release       Build+test with -O2 -DNDEBUG"; \
	echo "  test-opt-aggressive    Build+test with -O3"; \
	echo ""; \
	echo "Static Analysis:"; \
	echo "  lint                   scan-build static analysis over make all"; \
	echo "  clang-tidy             clang-tidy over src/tools/tests"; \
	echo "  test-static-quick      clang-tidy"; \
	echo "  test-static-full       lint + clang-tidy"; \
	echo ""; \
	echo "Gate Benchmarks:"; \
	echo "  test-jay-smoke | test-jay-full"; \
	echo "  test-chris-dev | test-chris-full"; \
	echo "  test-gates-smoke       Jay smoke + Chris dev"; \
	echo "  test-gates-full        Jay full + Chris full"; \
	echo ""; \
	echo "Meta Pipelines:"; \
	echo "  test-quick             clang strict + unit + crc"; \
	echo "  test-ci                clang strict + -O2 + unit + mem + verify + static quick"; \
	echo "  test-full              exhaustive matrix (compilers, O-levels, static, verify, xfstests, gates)"; \
	echo ""; \
	echo "Maintenance:"; \
	echo "  shim-check             Compile deprecated slim64_fsck.c only"; \
	echo "  clean                  Remove $(OUT)/"; \
	echo "  distclean              Alias for clean (removes $(OUT)/)"; \
	echo "  list/help              Print target list/help"
