# Copyright (c) 2024, International Business Machines
# SPDX-License-Identifier: BSD-2-Clause-Patent

"""Core utilities for test infrastructure."""

import contextlib
import fcntl
import functools
import subprocess
import pathlib
import os
from dataclasses import dataclass
from typing import Optional, Union, List


@dataclass
class CommandResult:
    """Result of a command execution."""

    returncode: int
    stdout: str
    stderr: str


# Cache the repo root at module load time (before tests may change directories)
_cached_repo_root: Optional[pathlib.Path] = None


def get_repo_root() -> pathlib.Path:
    """Get the repository root path."""
    global _cached_repo_root
    if _cached_repo_root is None:
        result = subprocess.run(
            ["git", "rev-parse", "--show-toplevel"],
            capture_output=True,
            text=True,
            check=True,
        )
        _cached_repo_root = pathlib.Path(result.stdout.strip())
    return _cached_repo_root


def get_build_dir() -> pathlib.Path:
    """Get the build directory path."""
    build_dir = os.environ.get("BUILD_DIR")
    if build_dir:
        return pathlib.Path(build_dir).resolve()
    # Default to <repo_root>/build if BUILD_DIR not set
    try:
        return get_repo_root() / "build"
    except subprocess.CalledProcessError:
        # Fallback if not in a git repo
        return pathlib.Path("./build/").resolve()


@contextlib.contextmanager
def build_dir_lock():
    """Hold an exclusive lock on the shared build directory.

    Test modules configure and build targets in the shared build directory
    (cmake --preset default, cmake --build ...). Tests may run in parallel
    processes (pytest-xdist), and two CMake runs in one build directory corrupt
    each other: the lock makes them take turns. Within one process it is taken
    once per command, so it never nests.
    """
    build_dir = get_build_dir()
    build_dir.mkdir(parents=True, exist_ok=True)
    with open(build_dir / ".tests.lock", "w") as lock_file:
        fcntl.flock(lock_file, fcntl.LOCK_EX)
        try:
            yield
        finally:
            fcntl.flock(lock_file, fcntl.LOCK_UN)


def _uses_build_dir(command: Union[str, List[str]]) -> bool:
    """True for CMake commands, which configure or build the shared build directory."""
    first = command.split()[0] if isinstance(command, str) else command[0]
    return os.path.basename(str(first)) == "cmake"


def run_command(
    command: Union[str, List[str]],
    cwd: Optional[pathlib.Path] = None,
    env: Optional[dict] = None,
    check: bool = True,
) -> CommandResult:
    """
    Execute a shell command and return results.

    Args:
        command: Command string or list of arguments
        cwd: Working directory for the command
        env: Environment variables
        check: If True, raise exception on non-zero return code

    Returns:
        CommandResult with returncode, stdout, and stderr
    """
    if cwd is None:
        cwd = get_repo_root()

    use_shell = isinstance(command, str)

    if use_shell:
        # Escape parentheses for shell
        command = command.replace("(", "\\(")
        command = command.replace(")", "\\)")

    with build_dir_lock() if _uses_build_dir(command) else contextlib.nullcontext():
        out = subprocess.run(
            command,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=cwd,
            env=env,
            shell=use_shell,
        )

    stdout = out.stdout.decode() if out.stdout else ""
    stderr = out.stderr.decode() if out.stderr else ""

    if check and out.returncode != 0:
        raise RuntimeError(
            f"Command failed with rc {out.returncode}\n"
            f"Command: {command}\n"
            f"stderr: {stderr}"
        )

    return CommandResult(out.returncode, stdout, stderr)


def decoder_file() -> pathlib.Path:
    """Get path to the decoder Python script."""
    return get_repo_root() / "decoder_tool" / "python" / "clltk_decoder.py"


def clltk_cmd_file() -> pathlib.Path:
    """Get path to the clltk command-line tool."""
    return get_build_dir() / "command_line_tool" / "clltk"


@functools.lru_cache(maxsize=1)
def is_asan_build() -> bool:
    """Detect if clltk is linked against AddressSanitizer."""
    try:
        result = subprocess.run(
            ["ldd", str(clltk_cmd_file())], capture_output=True, text=True
        )
        return "libasan" in result.stdout
    except Exception:
        return False
