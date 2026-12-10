# nvecd Makefile
# Convenience wrapper for CMake build system
# Reference: ../mygram-db/Makefile

.PHONY: help build test test-full test-sequential test-verbose bench bench-full bench-build clean rebuild install uninstall format format-check lint lint-diff lint-diff-main configure run e2e-test e2e-test-smoke e2e-test-commands pkg-rpm-el9 pkg-rpm-el10 pkg-rpm-all pkg-deb-jammy pkg-deb-noble pkg-deb-all pkg-all pkg-verify-rpm-el9 pkg-verify-rpm-el10 pkg-verify-deb-jammy pkg-verify-deb-noble pkg-verify-all docker-build

# Build directory
BUILD_DIR := build

# Install prefix (can be overridden: make PREFIX=/opt/nvecd install). Only passed
# to CMake when set explicitly, so the prefix cached at configure time persists.
PREFIX ?= /usr/local

# Left unset so the cached BUILD_TESTS persists (make BUILD_TESTS=OFF configure)

# clang-format command (can be overridden: make CLANG_FORMAT=clang-format-18 format)
CLANG_FORMAT ?= clang-format

# Test options (can be overridden)
TEST_JOBS ?= 4          # Parallel jobs for tests (make test TEST_JOBS=2)
TEST_VERBOSE ?= 0       # Verbose output (make test TEST_VERBOSE=1)
TEST_DEBUG ?= 0         # Debug output (make test TEST_DEBUG=1)

# Benchmarks build and run in a Release tree of their own (make BENCH_JOBS=2 bench)
BENCH_BUILD_DIR := build-release
BENCH_JOBS ?= 4
BENCH_TARGETS := similarity_benchmark ann_recall_benchmark feed_benchmark stream_scale_benchmark

# Detect OS for CPU count
UNAME_S := $(shell uname -s)
ifeq ($(UNAME_S),Darwin)
	NPROC := $(shell sysctl -n hw.ncpu)
else
	NPROC := $(shell nproc)
endif

# Default target
.DEFAULT_GOAL := build

help:
	@echo "nvecd Build System"
	@echo ""
	@echo "Available targets:"
	@echo "  make build          - Build the project (default)"
	@echo "  make test           - Run all tests (configurable with TEST_JOBS, TEST_VERBOSE, TEST_DEBUG)"
	@echo "  make test-full      - Run tests with full parallelism (j=\$$(nproc))"
	@echo "  make test-sequential - Run tests sequentially (j=1)"
	@echo "  make test-verbose   - Run tests with verbose output"
	@echo "  make bench          - Build and run the benchmarks at the quick profile (a few minutes)"
	@echo "  make bench-full     - Run the benchmarks at the sizes the docs publish (most of an hour)"
	@echo "  make clean          - Clean build directory"
	@echo "  make rebuild        - Clean and rebuild"
	@echo "  make install        - Install binaries and files"
	@echo "  make uninstall      - Uninstall binaries and files"
	@echo "  make format         - Format code with clang-format"
	@echo "  make format-check   - Check code formatting (CI)"
	@echo "  make lint           - Check all files with clang-tidy"
	@echo "  make lint-diff      - Check only changed files with clang-tidy (fast)"
	@echo "  make lint-diff-main - Check files changed from main branch"
	@echo "  make configure      - Configure CMake (for changing options)"
	@echo "  make run            - Build and run nvecd"
	@echo "  make help           - Show this help message"
	@echo ""
	@echo "Packages and image (Docker; version from NVECD_VERSION, jobs from BUILD_JOBS):"
	@echo "  make pkg-rpm-el9          - Build the RPM for EL9 (current arch) into dist/rpm/"
	@echo "  make pkg-rpm-el10         - Build the RPM for EL10 (current arch) into dist/rpm/"
	@echo "  make pkg-rpm-all          - Build the RPMs for EL9 and EL10"
	@echo "  make pkg-deb-jammy        - Build the DEB for Ubuntu 22.04 (current arch) into dist/deb/"
	@echo "  make pkg-deb-noble        - Build the DEB for Ubuntu 24.04 (current arch) into dist/deb/"
	@echo "  make pkg-deb-all          - Build the DEBs for 22.04 and 24.04"
	@echo "  make pkg-all              - Build every RPM and DEB"
	@echo "  make pkg-verify-rpm-el9   - Install and check the EL9 RPM in a clean container"
	@echo "  make pkg-verify-rpm-el10  - Install and check the EL10 RPM in a clean container"
	@echo "  make pkg-verify-deb-jammy - Install and check the 22.04 DEB in a clean container"
	@echo "  make pkg-verify-deb-noble - Install and check the 24.04 DEB in a clean container"
	@echo "  make pkg-verify-all       - Check every package"
	@echo "  make docker-build         - Build the container image nvecd:latest"
	@echo ""
	@echo "Test options (override with environment variables):"
	@echo "  TEST_JOBS=N        - Number of parallel test jobs (default: 4, use 1 for sequential)"
	@echo "  TEST_VERBOSE=1     - Enable verbose test output"
	@echo "  TEST_DEBUG=1       - Enable debug test output"
	@echo ""
	@echo "Examples:"
	@echo "  make                                  # Build the project"
	@echo "  make test                             # Run tests (j=4, default)"
	@echo "  make test-full                        # Run tests with full parallelism"
	@echo "  make test-sequential                  # Run tests sequentially"
	@echo "  make test-verbose                     # Run tests with verbose output"
	@echo "  make test TEST_JOBS=2                 # Run tests with 2 parallel jobs (custom)"
	@echo "  make test TEST_JOBS=1 TEST_VERBOSE=1  # Sequential verbose tests (combined)"
	@echo "  make install                          # Install to $(PREFIX) (default: /usr/local)"
	@echo "  make PREFIX=/opt/nvecd install        # Install to custom location"
	@echo "  make CMAKE_OPTIONS=\"-DCMAKE_BUILD_TYPE=Debug -DENABLE_ASAN=ON\" configure  # Debug build with AddressSanitizer"
	@echo "  make CMAKE_OPTIONS=\"-DBUILD_TESTS=OFF\" configure # Disable tests"

# Configure CMake
configure:
	@mkdir -p $(BUILD_DIR)
	cd $(BUILD_DIR) && cmake $(if $(filter command line environment,$(origin PREFIX)),-DCMAKE_INSTALL_PREFIX=$(PREFIX)) $(if $(BUILD_TESTS),-DBUILD_TESTS=$(BUILD_TESTS)) $(CMAKE_OPTIONS) ..

# Build the project
build: configure
	@echo "Building nvecd..."
	$(MAKE) -C $(BUILD_DIR) -j$(NPROC)
	@echo "Build complete!"

# Run tests with configurable options
test: build
	@echo "Running tests (jobs=$(TEST_JOBS), verbose=$(TEST_VERBOSE), debug=$(TEST_DEBUG))..."
	@if [ "$(TEST_JOBS)" = "1" ]; then \
		echo "Running tests sequentially..."; \
	fi
	@cd $(BUILD_DIR) && \
		CTEST_FLAGS="--output-on-failure --parallel $(TEST_JOBS)"; \
		if [ "$(TEST_VERBOSE)" = "1" ]; then CTEST_FLAGS="$$CTEST_FLAGS --verbose"; fi; \
		if [ "$(TEST_DEBUG)" = "1" ]; then CTEST_FLAGS="$$CTEST_FLAGS --debug"; fi; \
		ctest $$CTEST_FLAGS
	@echo "Tests complete!"

# Convenience aliases for common test scenarios
test-full:
	@$(MAKE) test TEST_JOBS=$(NPROC)

test-sequential:
	@$(MAKE) test TEST_JOBS=1

test-verbose:
	@$(MAKE) test TEST_VERBOSE=1

# Build the benchmark binaries in the Release tree, configuring it on first use
bench-build:
	@test -f $(BENCH_BUILD_DIR)/CMakeCache.txt || cmake -S . -B $(BENCH_BUILD_DIR) -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=ON
	cmake --build $(BENCH_BUILD_DIR) --parallel $(BENCH_JOBS) --target $(BENCH_TARGETS)

# Run the benchmarks; results and a summary go to $(BENCH_BUILD_DIR)/benchmark-results/
bench: bench-build
	@python3 support/dev/run-benchmarks.py --profile quick --build-dir $(BENCH_BUILD_DIR)

bench-full: bench-build
	@python3 support/dev/run-benchmarks.py --profile full --build-dir $(BENCH_BUILD_DIR)

# Clean build directory
clean:
	@echo "Cleaning build directory..."
	rm -rf $(BUILD_DIR)
	@echo "Clean complete!"

# Rebuild from scratch
rebuild: clean build

# Install binaries and files
install: build
	@echo "Installing nvecd to $(PREFIX)..."
	$(MAKE) -C $(BUILD_DIR) install
	@echo ""
	@echo "Installation complete!"
	@echo "  Binary:        $(PREFIX)/bin/nvecd"
	@echo "  Config example: $(PREFIX)/etc/nvecd/config.yaml.example"
	@echo "  Documentation: $(PREFIX)/share/doc/nvecd/"
	@echo ""
	@echo "To run: $(PREFIX)/bin/nvecd -c config.yaml"

# Uninstall
uninstall:
	@echo "Uninstalling nvecd from $(PREFIX)..."
	cmake --build $(BUILD_DIR) --target nvecd-uninstall
	@echo "Uninstall complete!"

# Format code with clang-format
format:
	@echo "Formatting code..."
	@find src tests -type f \( -name "*.cpp" -o -name "*.h" \) ! -path "*/build/*" | xargs $(CLANG_FORMAT) -i
	@echo "Format complete!"

# Check code formatting (CI mode - fails on formatting issues)
format-check:
	@echo "Checking code formatting..."
	@find src tests -type f \( -name "*.cpp" -o -name "*.h" \) ! -path "*/build/*" | xargs $(CLANG_FORMAT) --dry-run --Werror
	@echo "Format check passed!"

# Check code with clang-tidy
lint: format build
	@bash support/dev/run-clang-tidy.sh

# Check only changed files with clang-tidy (fast)
lint-diff: format build
	@bash support/dev/run-clang-tidy.sh --diff

# Check files changed from main branch with clang-tidy
lint-diff-main: format build
	@bash support/dev/run-clang-tidy.sh --diff main

# Build and run nvecd
run: build
	@echo "Running nvecd..."
	@if [ -f "examples/config.yaml" ]; then \
		$(BUILD_DIR)/bin/nvecd -c examples/config.yaml; \
	else \
		echo "Error: examples/config.yaml not found"; \
		exit 1; \
	fi

# Quick test (useful during development)
quick-test: build
	@echo "Running quick test..."
	cd $(BUILD_DIR) && ctest --output-on-failure --parallel $(NPROC) -R "EventStore|VectorStore"

# E2E Tests (Python)
e2e-test: build
	@echo "Running E2E tests..."
	cd e2e && python -m pytest tests/ -v --tb=short
	@echo "E2E tests complete!"

e2e-test-smoke: build
	@echo "Running E2E smoke tests..."
	cd e2e && python -m pytest tests/smoke/ -v
	@echo "Smoke tests complete!"

e2e-test-commands: build
	@echo "Running E2E command tests..."
	cd e2e && python -m pytest tests/commands/ -v
	@echo "Command tests complete!"

# Packages (RPM and DEB) and the container image, built in Docker.
# Packages are written to dist/rpm/ and dist/deb/.
PKG_VERSION ?= $(or $(NVECD_VERSION),$(shell git describe --tags --abbrev=0 2>/dev/null | sed 's/^v//'),0.0.0)
PKG_BUILD_JOBS ?= $(or $(BUILD_JOBS),4)

pkg-rpm-el9:
	@NVECD_VERSION=$(PKG_VERSION) BUILD_JOBS=$(PKG_BUILD_JOBS) bash support/rpm/test-rpm-build.sh --el-version 9

pkg-rpm-el10:
	@NVECD_VERSION=$(PKG_VERSION) BUILD_JOBS=$(PKG_BUILD_JOBS) bash support/rpm/test-rpm-build.sh --el-version 10

pkg-rpm-all: pkg-rpm-el9 pkg-rpm-el10

pkg-deb-jammy:
	@NVECD_VERSION=$(PKG_VERSION) BUILD_JOBS=$(PKG_BUILD_JOBS) bash support/deb/test-deb-build.sh --ubuntu-version 22.04

pkg-deb-noble:
	@NVECD_VERSION=$(PKG_VERSION) BUILD_JOBS=$(PKG_BUILD_JOBS) bash support/deb/test-deb-build.sh --ubuntu-version 24.04

pkg-deb-all: pkg-deb-jammy pkg-deb-noble

pkg-all: pkg-rpm-all pkg-deb-all

pkg-verify-rpm-el9:
	@NVECD_VERSION=$(PKG_VERSION) BUILD_JOBS=$(PKG_BUILD_JOBS) bash support/testing/test-pkg-verify.sh --type rpm --distro el9

pkg-verify-rpm-el10:
	@NVECD_VERSION=$(PKG_VERSION) BUILD_JOBS=$(PKG_BUILD_JOBS) bash support/testing/test-pkg-verify.sh --type rpm --distro el10

pkg-verify-deb-jammy:
	@NVECD_VERSION=$(PKG_VERSION) BUILD_JOBS=$(PKG_BUILD_JOBS) bash support/testing/test-pkg-verify.sh --type deb --distro jammy

pkg-verify-deb-noble:
	@NVECD_VERSION=$(PKG_VERSION) BUILD_JOBS=$(PKG_BUILD_JOBS) bash support/testing/test-pkg-verify.sh --type deb --distro noble

pkg-verify-all: pkg-verify-rpm-el9 pkg-verify-rpm-el10 pkg-verify-deb-jammy pkg-verify-deb-noble

docker-build:
	docker build --build-arg NVECD_VERSION=$(PKG_VERSION) --build-arg BUILD_JOBS=$(PKG_BUILD_JOBS) -t nvecd:latest .
