# AGENTS.md

Instructions for AI coding agents working on CommonLowLevelTracingKit (CLLTK).

## Build Commands

```bash
# Configure + build (with tests and examples)
cmake --preset unittests
cmake --build --preset unittests

# Run C++ unit tests (Google Test via CTest)
ctest --test-dir build/ --output-on-failure

# Run Python integration tests
python3 -m unittest discover -v -s ./tests -p 'test_*.py'
# ... or in parallel (as step_test.sh does when pytest-xdist is installed)
python3 -m pytest -n auto -o pythonpath=tests --ignore=tests/packaging tests/

# Full CI pipeline in container (same as GitHub Actions)
./scripts/container.sh ./scripts/ci-cd/run_all_userspace.sh   # user space
./scripts/container.sh ./scripts/ci-cd/run_all_kernel.sh      # kernel

# Individual CI steps in container
./scripts/container.sh ./scripts/ci-cd/step_format.sh           # clang-format check
./scripts/container.sh ./scripts/ci-cd/step_build.sh            # build
./scripts/container.sh ./scripts/ci-cd/step_test.sh             # all tests
./scripts/container.sh ./scripts/ci-cd/step_memcheck.sh         # Valgrind
./scripts/container.sh ./scripts/ci-cd/step_static_analysis.sh  # clang-tidy + cppcheck
./scripts/container.sh ./scripts/ci-cd/step_kernel_test.sh stock  # kernel KUnit + e2e in QEMU
./scripts/container.sh ./scripts/ci-cd/step_kernel_test.sh debug  # same on kernel-debug (KASAN, lockdep, ...)
./scripts/container.sh ./scripts/ci-cd/step_kernel_static.sh      # W=1, sparse, smatch, coccinelle on the modules
./scripts/container.sh ./scripts/ci-cd/step_kernel_test.sh kcsan  # data races (also in CI per PR)
./scripts/container.sh ./scripts/ci-cd/run_all_kernel.sh --deep    # local only: every kernel profile, LTS, other archs

# Auto-format all code
./scripts/container.sh ./scripts/development_helper/format_everything.sh
```

CMake presets: `default`, `unittests` (dev), `rpm` (packaging), `static-analysis` (clang-tidy).

## Project Architecture

```
tracing_library/    C library (C11). Core tracebuffer, tracepoint, ringbuffer.
                    Platform abstraction in source/abstraction/ (Linux-only).
decoder_tool/       C++ decoder library (C++20) + Python decoder script.
command_line_tool/  clltk CLI (C++20). Subcommands in commands/ as OBJECT libs.
snapshot_library/   Archive/snapshot library (C++20).
kernel_tracing_library/  Linux kernel module (Kbuild). Separate abstraction layer.
tests/              C++ Google Test (tracing.tests/, decoder.tests/, cmd.tests/)
                    + Python unittest (test_*.py) with helpers/ utilities.
examples/           C and C++ usage examples.
cmake/              CMake modules (toolchain, ASAN, coverage, packaging, static analysis).
scripts/            CI/CD scripts, container config, development helpers.
docs/               AsciiDoc documentation, file format spec, diagrams.
```

## Language Standards and Compiler Rules

- C11 (tracing library core), C17 (abstraction layer), C++20 (decoder, CLI, tests)
- ONLY GCC and Clang are supported. Other compilers trigger `FATAL_ERROR`.
- ONLY Linux is supported. CMake fatally errors on other platforms.
- `-Werror` is enabled everywhere. Any new warning is a build-breaking change.
- `-Werror=format`, `-Wformat=2`, `-Wformat-security` are PUBLIC flags that propagate to consumers.
- `-fvisibility=hidden` is default. Only explicitly marked symbols are exported.

## Code Style

- Enforced by `.clang-format`: LLVM-based, 100 column limit, tabs for indentation (width 4), Linux brace style.
- MUST run `format_everything.sh` before committing. CI will reject unformatted code.
- Naming: `clltk_` prefix for public C API, `_clltk_` for internal macros. PascalCase for C++ classes, snake_case for C++ low-level code.
- Include guards: `#ifndef _CLLTK_xxx_H_` for public headers. `#pragma once` for internal/abstraction headers. Never mix styles in one file.
- Documentation: Doxygen method 3 (`///` triple-slash comments).
- Copyright header required on every source file:
  ```
  Copyright (c) <YEAR> <COPYRIGHT HOLDERS>
  SPDX-License-Identifier: BSD-2-Clause-Patent
  ```
- Directory structure follows Canonical Project Structure (P1204R0).

## Critical Gotchas

### Tracing Macros
- `CLLTK_TRACEPOINT` supports max 10 arguments. More triggers a `static_assert`.
- Format string MUST be a string literal (enforced by `__attribute__((format(printf,...)))`).
- The buffer argument must be defined via `CLLTK_TRACEBUFFER_MACRO_VALUE()`. It is an identity macro, but `_CLLTK_STATIC_TRACEPOINT` internally references `&_clltk_##_BUFFER_`, so the name must match an existing `CLLTK_TRACEBUFFER` declaration or you get linker errors.
- Each `CLLTK_TRACEPOINT` call site creates static variables. A call site is permanently bound to one tracebuffer offset. You cannot dynamically reassign it.
- Macros use `__VA_OPT__` (C++20/C23/GCC extension). NEVER replace with `##__VA_ARGS__` -- they are not equivalent.
- `CLLTK_TRACEPOINT_DUMP` takes `(buffer, message, address, size)` -- NOT a printf format. Do not confuse with `CLLTK_TRACEPOINT`.
- `CLLTK_DYN_TRACEPOINT` takes a string buffer name (not an identifier) and binds at runtime. Slower than static tracepoints.
- `CLLTK_TRACEPOINT_FMT` (meta type 5) is C++20-only; a `char*` argument is always recorded as a string ({} has no %p/%s ambiguity) - cast to `void*` for the pointer value. Format validation happens at compile time via a never-executed `_clltk_fmt_check` call.
- `CLLTK_SPAN_BEGIN` is a GNU statement expression that evaluates to the new span id (`clltk_span_id_t`, a plain uint64; 0 = no parent). Span begin/end are meta entry types 3/4 and carry their ids as ordinary uint64 arguments; decoders correlate begin/end by id, not by nesting.

### ELF Sections
- The unique stack (in the trace file) contains tagged entries since 1.7.0: zero tag = meta blob, `CLLTKIDX` = persisted lookup index slab (nibble-encoded, skippable by old decoders, rebuildable by scan). Meta lookups go through the in-memory index; never reintroduce linear stack scans on hot paths.
- Meta entries are ordinary `static const` objects; each call site emits a pointer pair `{meta, file-offset cache}` into the custom ELF section `_clltk_<BUFFER_NAME>_metaptr` via an inline-asm `.pushsection` data directive. The constructor registers every meta at startup and writes the resolved file offset into the cache, so the first tracepoint execution needs no lookup (NOT via `__attribute__((section(...)))` -- the attribute would join the enclosing function's COMDAT group inside inline functions and templates, and GCC >= 15.2 rejects mixing grouped and ungrouped sections of the same name). Buffer names MUST be valid C identifiers.
- Constructor/destructor priority is 101 (very early). User code with priority < 101 cannot use tracing; at priority exactly 101 the order against clltk's own constructor/destructor is emission-order dependent (LTO flips it), so tracing there is undefined -- it may or may not be recorded.
- `_CLLTK_INTERNAL` define gates macro expansion. The library itself compiles with `-D_CLLTK_INTERNAL`; consumer code must NOT define it.
- Kernel modules register at load through TWO paths, both idempotent: the per-module constructor (needs `CONFIG_CONSTRUCTORS`, off in most production kernels) AND a module notifier registered by the clltk kernel module (`register_module_notifier`, works on any kernel). Do not remove the notifier assuming the constructor suffices -- without `CONFIG_CONSTRUCTORS` the constructor never runs and tracing would silently do nothing.

### API Typo -- Do NOT Fix
- `clltk_unrecoverbale_error_callback` has a typo ("unrecoverbale"). This IS the public API. Fixing the spelling would be a breaking change.

### Error Handling
- C library: `ERROR_AND_EXIT()` is always fatal (calls `_exit()`, not `exit()`, to avoid deadlock). `ERROR_LOG()` is non-fatal.
- Memory allocation and mutex lock failures are always fatal.
- The unrecoverable error callback is a weak symbol that consumers can override (user space).
  In the kernel a weak symbol cannot be overridden across modules: `ERROR_AND_EXIT()` panics by
  default, and modules replace that with `clltk_set_unrecoverable_error_handler()` (reset to NULL
  before unloading).
- Kernel: an error a KUnit test provokes on purpose carries `[expected in test]` in its message;
  only then does `kernel_test_report.py` not count it as a finding.
- Error messages contain ANSI color escape codes.

### Files and Paths
- Trace files use `.clltk_trace` extension. Path resolution: `clltk_set_tracing_path()` > `CLLTK_TRACING_PATH` env var > current directory.
- File creation uses `linkat()` for atomic idempotent creation, NOT `rename()`.
- Memory mutex uses `PTHREAD_PROCESS_SHARED` + `PTHREAD_MUTEX_ROBUST` on mmapped regions. Handles `EOWNERDEAD` after process death.
- ARM (`__aarch64__`) uses explicit cache flushing (`dc cvac` + `dsb ish` + `isb`) in `memcpy_and_flush`.

### Platform Abstraction
- Six interface files in `tracing_library/source/abstraction/include/abstraction/` (file, sync, memory, error, info, optimization).
- Lock kinds are part of the contract (see `sync.h`): sleepable (`SYNC_GLOBAL_LOCK`,
  `SYNC_MEMORY_LOCK_SLEEPABLE`; task context only, kernel mutex) and atomic (`SYNC_MEMORY_LOCK`,
  `SYNC_GLOBAL_ATOMIC_LOCK`; any context, never sleep, kernel raw spinlock). Code reachable from a
  tracepoint may only take atomic locks and must not allocate: use `memory_entry_buffer_get()`.
- Kernel: trace files are opened relative to `tracing_path` resolved at module load
  (`file_root_init`); never resolve paths later, kernel threads do not see the user space root.
- `sync_mutex_t` MUST be exactly 64 bytes (static assert enforced).
- Adding a new platform requires a new subdirectory under `abstraction/` and updating `abstraction/CMakeLists.txt`.

## Testing

- C++ tests: Google Test 1.12.1 (fetched via CMake FetchContent). Tests compile with `-O0` and `-DUNITTEST`.
- Python tests: `unittest.TestCase`. Always set `CLLTK_TRACING_PATH` to temp dirs in `setUp()`.
  They run in parallel processes in CI (pytest-xdist): never share files between tests. CMake
  calls through `helpers.run_command` take turns on the shared build directory (`build_dir_lock`);
  `process()` builds in a directory per test worker.
  `tests/packaging` never runs in parallel with other tests: building the RPMs reconfigures and
  rebuilds the shared build directory (`step_package_validate.sh` runs them).
- Kernel tests: KUnit, run by `scripts/ci-cd/step_kernel_test.sh` in QEMU on Fedora kernels.
  `kernel_tracing_library/tests/internal/` is built INTO the module with `make CLLTK_KUNIT=1`
  (reaches internals); `kernel_tracing_library/tests/kunit/` is a separate module using only the
  public API. KUnit cases run in kernel threads: they do not see the user space filesystem root.
  Single suite or case: `CLLTK_KTEST_FILTER=clltk_context.ctx_dynamic`. The `debug` profile fails
  on any report of the kernel's checkers - do not add allow-lists for clltk findings, fix them.
- Self-built kernel profiles: one config fragment each in
  `kernel_tracing_library/tests/kernel_configs/` (`base` and `arch-*` are merged into every one);
  `step_kernel_test.sh <profile>` builds the kernel on first use (`build_test_kernel.sh`, cached in
  `build/kernels/<arch>/<profile>-<version>`). `CLLTK_KERNEL_VERSION` selects a known longterm
  kernel, `CLLTK_KTEST_ARCH` another architecture (cross-built, emulated). Kernel options a fragment
  asks for are verified after `olddefconfig`: a dropped option fails the build instead of testing a
  kernel without the checker.
- The KUnit suites must build on 6.6+: `kunit_irq_compat.h` stands in for
  `<kunit/run-in-irq-context.h>` (6.18+); avoid names that exist in older kernel headers.
- `kernel_test_report.py` counts a report only if clltk is involved: KCSAN with a racing access in
  clltk, kmemleak objects with a clltk frame or an unresolved one (unloaded module), lockdep
  context reports with clltk above the interrupt boundary; reports before clltk was loaded are
  listed, not counted. In fault injection boots clltk's own panic is the accepted end.
- Kernel static analysis (`step_kernel_static.sh`) needs sparse and smatch newer than the distro
  packages; kbuild silently skips too-old checkers, the step fails instead. The kernel-test image
  builds both from pinned commits. Code meant only for compilers goes under `#ifndef __CHECKER__`.
- Container images are tagged by `scripts/container_hash.sh` (Dockerfile + every file it COPYs).
- Kernel CI: per pull request `kernel (stock|debug)` on the Fedora kernels and `kernel-selfbuilt`
  (kcsan, kmsan, lts-6.12, lts-6.6, coverage with a 70 % line coverage gate) on self-built
  kernels prebuilt into one image each (`kernel-<name>` stages, `/opt/clltk-kernels/<arch>/<profile>-<version>`);
  nightly (`kernel-nightly.yml`) full with fault injection, repeats and soak, rt, and s390x. A new
  self-built kernel for CI is a new `kernel-<name>` stage plus a matrix entry; locally the same
  kernel is built on first use.
- Test directory name IS the test executable name (e.g., `api.tests/` produces `api.tests` binary).
- All `.c`/`.cpp` files in a test directory are globbed automatically.
- `UNITTEST` define unlocks test-only APIs (e.g., `file_reset()`).

### Generated Test Files -- Do NOT Edit
- `tests/decoder.tests/args_cpp.py` generates `args_cpp.tests.cpp` at build time.
- `tests/decoder.tests/format_cpp.py` generates `format_cpp.tests.cpp` at build time.
- Edit the `.py` generators, not the generated `.cpp` files.

## Headers -- Public API

- Users MUST only include `CommonLowLevelTracingKit/tracing/tracing.h`. Never include `_`-prefixed headers directly; they enforce this with `#error`.
- C++ decoder headers: `CommonLowLevelTracingKit/decoder/Tracebuffer.hpp`, `Tracepoint.hpp`, `Meta.hpp`, `Pool.hpp`, `ToString.hpp`, `Common.hpp`.
- Snapshot: `CommonLowLevelTracingKit/snapshot/snapshot.hpp`.
- All public headers use `_CLLTK_EXTERN_C_BEGIN`/`END` for C++ compatibility.

## CMake Conventions

- Target naming: `clltk_<component>_static`, `clltk_<component>_shared`, `clltk_<component>` (alias).
- Shared library output name omits `_shared` suffix (e.g., `libclltk_tracing.so`).
- Tests/examples only build in standalone mode (`STANDALONE_PROJECT=ON`). Disabled when imported via `add_subdirectory`.
- Key options: `CLLTK_TRACING`, `CLLTK_SNAPSHOT`, `CLLTK_COMMAND_LINE_TOOL`, `CLLTK_CPP_DECODER`, `CLLTK_PYTHON_DECODER`, `CLLTK_KERNEL_TRACING`, `CLLTK_EXAMPLES`, `CLLTK_TESTS`, `ENABLE_ASAN`, `ENABLE_CLANG_TIDY`.

## Version Management

- Version is the first line of `VERSION.md` (format: `MAJOR.MINOR.PATCH`).
- Semantics: every merged change set bumps at least PATCH. Any change to the
  trace file layout (new sections, new entry or meta types, changed field
  meaning) bumps MINOR. Changes that older decoders cannot safely skip bump
  MAJOR.
- `cmake/gen_version_header.sh` generates `version.gen.h` at build time. Do NOT edit the `.gen.h` file.
- Version bump: edit first line of `VERSION.md`, add changelog entry below.

## Git Conventions

- Commits MUST include `Signed-off-by:` (DCO). Use `git commit -s`.
- Branch model: `main` (protected) receives merges from development branches.
- Merge approval: LGTM from one maintainer per affected component.

## References

- @CONTRIBUTING.md for contribution process
- @README.md for usage overview
- @docs/readme.asciidoc for detailed API documentation
- @docs/file_specification.asciidoc for binary file format spec
- @docs/technical_documentation.asciidoc for implementation details
