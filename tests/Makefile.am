# Test suite for patchnar
# Uses autotools parallel-tests feature

# Path to built patchnar binary
# Tests change into temporary directories before invoking these binaries.
PATCHNAR = $(abs_top_builddir)/src/patchnar
PATCHELF = $(abs_top_builddir)/src/patchelf
BUN_GRAPH = $(abs_top_builddir)/src/bun_graph

# Export for test scripts
export PATCHNAR PATCHELF BUN_GRAPH CC

# Shell-based integration tests
TESTS = \
	test-elf-load-mapping.sh \
	test-transform-store-path.sh \
	test-shebang-patching.sh \
	test-comment-patching.sh \
	test-string-patching.sh \
	test-glibc-substitution.sh \
	test-hash-mappings.sh \
	test-symlink-patching.sh \
	test-store-hashes.sh \
	test-static-syscalls.sh \
	test-language-detection.sh \
	test-bun-natives.sh \
	test-bun-clean.sh

# Test scripts need to be executable
TEST_EXTENSIONS = .sh
SH_LOG_COMPILER = $(SHELL)

# Distribute test files
EXTRA_DIST = $(TESTS) test-helper.sh bun-clean-fixture.c static-syscalls-fixture.c

# Clean up test artifacts
clean-local:
	rm -rf test-workdir-*
