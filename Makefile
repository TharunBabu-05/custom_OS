# Linux and macOS entry points. Every target calls the same scripts that the
# Windows build and CI use, so the build definitions stay in one place.
# Native Windows: scripts/build.ps1 -Target virt (see docs/windows.md).
SHELL := /bin/bash
.DEFAULT_GOAL := help
RUNS ?= 10000
ARM_ENV := source scripts/arm-toolchain.sh &&

.PHONY: help deps check-tools check-toolchain build test fuzz checks

help:
	@printf '%s\n' \
	  'make deps             Install Ubuntu packages, PowerShell 7 and the pinned Arm toolchain' \
	  'make check-tools      Verify the required development tools' \
	  'make check-toolchain  Compile and inspect freestanding probes for both boards' \
	  'make build            Build the AArch64, RV64 and x86-64 kernels, apps and QEMU images' \
	  'make test             Build, then boot and test all three architectures in QEMU' \
	  'make fuzz             Run the sanitized parser fuzz targets (RUNS=$(RUNS))' \
	  'make checks           Run the host-only repository checks that CI runs first'

deps:
	bash scripts/install-deps-ubuntu.sh

check-tools:
	bash scripts/check-tools.sh

check-toolchain:
	bash scripts/check-toolchain.sh

build:
	$(ARM_ENV) python3 scripts/build-portable.py --arm-bin "$$arm_dist/$$arm_toolchain/bin"

test:
	$(ARM_ENV) python3 scripts/build-portable.py --arm-bin "$$arm_dist/$$arm_toolchain/bin" --test

fuzz:
	python3 scripts/fuzz-parsers.py --clang clang --runs $(RUNS)

checks:
	python3 scripts/syscall-abi.py
	python3 scripts/check-repo-bloat.py
	python3 scripts/check-hardware-freeze.py --committed-only
	python3 scripts/check-sources.py
	python3 scripts/docs-index.py
	python3 scripts/proof-index.py
	python3 scripts/check-commit-scope.py HEAD
