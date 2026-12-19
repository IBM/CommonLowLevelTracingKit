#!/usr/bin/env bash
# Copyright (c) 2026, International Business Machines
# SPDX-License-Identifier: BSD-2-Clause-Patent

# Prints the hash that tags the CI container images: the Dockerfile plus every
# file it copies into an image. A change to any of them must produce a new
# image, not reuse a cached one. Keep the list in sync with the COPY lines of
# scripts/container.Dockerfile.
set -euo pipefail
cd "$(git rev-parse --show-toplevel)"
cat scripts/container.Dockerfile \
    scripts/ci-cd/build_test_kernel.sh \
    kernel_tracing_library/tests/kernel_configs/*.config | md5sum | cut -d' ' -f1
