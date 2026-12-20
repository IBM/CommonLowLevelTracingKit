FROM quay.io/fedora/fedora-minimal:43 as ci

LABEL org.opencontainers.image.source="https://github.com/IBM/CommonLowLevelTracingKit"
LABEL org.opencontainers.image.description="CI container for CommonLowLevelTracingKit"
LABEL org.opencontainers.image.licenses="BSD-2-Clause-Patent"

RUN echo "build base-layers"

USER root

RUN dnf -y update && \
    dnf -y upgrade

RUN dnf -y install \
    git \
    git-lfs  \
    cmake \
    make \
    gcc \
    g++ \
    ccache \
    clang-tools-extra \
    valgrind \
    lcov \
    gcovr \
    libasan \
    libubsan \
    libtsan \
    clang \
    rpmdevtools \
    cppcheck \
    jq \
    file \
    rsync \
    gettext \
    wget \
    unzip \
    openssl \
    python3 \
    python3-pip \
    zlib-ng-compat-devel \
    cli11-devel \
    rapidjson-devel \
    libffi-devel \
    libarchive-devel \
    boost-devel \
    java-21-openjdk-devel

# clang-format specific version may need to be installed via LLVM repo or built from source.
# Assuming clang-tools-extra provides clang-format; adjust if specific version is needed.
RUN update-alternatives --install /usr/bin/clang-format clang-format /usr/bin/clang-format 100

RUN pip3 install \
    numpy \
    pandas \
    pytz \
    pytest \
    pytest-xdist

RUN \
    echo "[safe]" >> ~/.gitconfig &&\
    echo "    directory = *" >> ~/.gitconfig &&\
    echo ""

# Kernel tests (scripts/ci-cd/step_kernel_test.sh): prebuilt Fedora kernels,
# stock and debug, with build trees and KUnit, plus QEMU to boot them, and what
# building a test kernel needs (build_test_kernel.sh; clang for KMSAN). Scripts
# are skipped: no initramfs or bootloader is needed, QEMU boots the vmlinuz.
# QEMU matches the image architecture (x86_64 or aarch64): the guest kernel is
# the Fedora kernel of the same architecture.
FROM ci as kernel-test
RUN echo "now build kernel-test-layers"

RUN dnf -y --setopt=install_weak_deps=False --setopt=tsflags=noscripts install \
    kernel-core \
    kernel-devel \
    kernel-modules-core \
    kernel-modules-internal \
    kernel-debug-core \
    kernel-debug-devel \
    kernel-debug-modules-core \
    kernel-debug-modules-internal \
    qemu-system-$(uname -m | sed 's/x86_64/x86/')-core \
    busybox \
    cpio \
    tar \
    xz \
    zstd \
    python3-pytz \
    coccinelle \
    which \
    sqlite-devel \
    flex \
    bison \
    bc \
    perl \
    elfutils-libelf-devel \
    openssl-devel \
    lld \
    llvm \
    && dnf clean all

# Kernel static analysis (scripts/ci-cd/step_kernel_static.sh; the kernel's
# coccicheck finds spatch with "which", missing from the minimal image). The packaged
# sparse and smatch are too old for current kernel headers (kbuild silently
# skips them), so both are built from pinned commits. smatch first: its
# "make install" also installs the older sparse bundled with it, which must not
# replace the pinned sparse (that one misreads rcu_dereference_protected).
ARG SPARSE_COMMIT=56b9aef7e92602dceb11a8d9e4f17026405edb79
ARG SMATCH_COMMIT=5189e3fb018b783a26dcb45c02c114c1d1aad290
RUN git clone https://repo.or.cz/smatch.git /opt/src/smatch && \
    git -C /opt/src/smatch checkout -q "$SMATCH_COMMIT" && \
    make -C /opt/src/smatch -j"$(nproc)" PREFIX=/usr/local smatch && \
    make -C /opt/src/smatch PREFIX=/usr/local install && \
    git clone https://git.kernel.org/pub/scm/devel/sparse/sparse.git /opt/src/sparse && \
    git -C /opt/src/sparse checkout -q "$SPARSE_COMMIT" && \
    make -C /opt/src/sparse -j"$(nproc)" sparse && \
    install -m 0755 /opt/src/sparse/sparse /usr/local/bin/sparse && \
    sparse --version | grep -q "${SPARSE_COMMIT:0:7}" && \
    rm -rf /opt/src

# Self-built test kernels (scripts/ci-cd/build_test_kernel.sh), one image
# each, so CI never waits for a kernel build: an image is only rebuilt when its
# inputs change (COPY inputs are part of the image hash,
# scripts/container_hash.sh), and the images build in parallel. Every kernel
# lands where step_kernel_test.sh looks for it:
# /opt/clltk-kernels/<arch>/<profile>-<version>.
FROM kernel-test as kernel-build
RUN echo "now build kernel-build-layers"
COPY scripts/ci-cd/build_test_kernel.sh /opt/clltk/scripts/ci-cd/build_test_kernel.sh
COPY kernel_tracing_library/tests/kernel_configs /opt/clltk/kernel_tracing_library/tests/kernel_configs
ENV CLLTK_KERNELS_ROOT=/opt/clltk-kernels

# pull requests: data races, uninitialized memory (x86_64 only), the longterm
# kernels, coverage
FROM kernel-build as kernel-kcsan
RUN /opt/clltk/scripts/ci-cd/build_test_kernel.sh kcsan

FROM kernel-build as kernel-kmsan
RUN /opt/clltk/scripts/ci-cd/build_test_kernel.sh kmsan

FROM kernel-build as kernel-lts-6.12
RUN CLLTK_KERNEL_VERSION=6.12.122 /opt/clltk/scripts/ci-cd/build_test_kernel.sh full

FROM kernel-build as kernel-lts-6.6
RUN CLLTK_KERNEL_VERSION=6.6.165 /opt/clltk/scripts/ci-cd/build_test_kernel.sh full

FROM kernel-build as kernel-gcov
RUN /opt/clltk/scripts/ci-cd/build_test_kernel.sh gcov

# nightly: fault injection, repeats and soak on all checkers, PREEMPT_RT, and
# big-endian s390x emulated (cross compiler and QEMU for the guest)
FROM kernel-build as kernel-full
RUN /opt/clltk/scripts/ci-cd/build_test_kernel.sh full

FROM kernel-build as kernel-rt
RUN /opt/clltk/scripts/ci-cd/build_test_kernel.sh rt

FROM kernel-build as kernel-nopreempt
RUN CLLTK_KERNEL_VERSION=6.12.122 /opt/clltk/scripts/ci-cd/build_test_kernel.sh nopreempt

FROM kernel-build as kernel-s390x
RUN dnf -y --setopt=install_weak_deps=False install gcc-s390x-linux-gnu qemu-system-s390x-core \
    && dnf clean all
RUN CLLTK_KERNEL_ARCH=s390x /opt/clltk/scripts/ci-cd/build_test_kernel.sh plain

# Development image: everything CI uses (user space and kernel), plus tools.
FROM kernel-test as dev
RUN echo "now build dev-layers"

RUN dnf -y install \
    ninja-build \
    gdb \
    lldb \
    perf \
    npm \
    strace \
    kmod \
    bash-completion

# local deep kernel tests on other architectures (step_kernel_test.sh with
# CLLTK_KTEST_ARCH): cross compilers for the test kernels and modules, and QEMU
# for each guest architecture
RUN dnf -y --setopt=install_weak_deps=False install \
    gcc-x86_64-linux-gnu \
    gcc-aarch64-linux-gnu \
    gcc-s390x-linux-gnu \
    qemu-system-x86-core \
    qemu-system-aarch64-core \
    qemu-system-s390x-core \
    && dnf clean all

RUN pip3 install \
    scipy \
    matplotlib
