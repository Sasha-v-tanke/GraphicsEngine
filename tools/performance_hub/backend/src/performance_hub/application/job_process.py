"""Supervise a POSIX command even when the backend exits without shutdown."""

import asyncio
import os
import selectors
import signal
import subprocess
import sys
from pathlib import Path
from time import monotonic, sleep

_TIMED_OUT = 124
_STOPPED = 125
_COMMAND_ENV = (
    "PATH",
    "LANG",
    "LC_ALL",
    "LC_CTYPE",
    "TMPDIR",
    "CC",
    "CXX",
    "CFLAGS",
    "CXXFLAGS",
    "LDFLAGS",
    "CMAKE_PREFIX_PATH",
    "CMAKE_BUILD_PARALLEL_LEVEL",
    "SDKROOT",
    "MACOSX_DEPLOYMENT_TARGET",
)


def supported() -> bool:
    return os.name == "posix" and hasattr(os, "waitid")


def _signal_group(pid: int, sig: signal.Signals) -> None:
    try:
        os.killpg(pid, sig)
    except ProcessLookupError:
        pass
    except PermissionError:
        # Darwin reports EPERM when the process group contains only the
        # unreaped leader. A still-running leader remains an error.
        if sys.platform != "darwin" or not os.waitid(
            os.P_PID, pid, os.WEXITED | os.WNOHANG | os.WNOWAIT
        ):
            raise


def _supervise(command: list[str], timeout: float, import_lock_fd: int | None = None) -> int:
    with selectors.DefaultSelector() as selector:
        if import_lock_fd is None:
            selector.register(sys.stdin, selectors.EVENT_READ)
            if selector.select(0):
                return _STOPPED
        # Import keeps reading its payload and retains the lock across exec. Its
        # deadline stays with this supervisor if the backend exits mid-import.
        child = subprocess.Popen(
            command,
            stdin=subprocess.DEVNULL if import_lock_fd is None else None,
            pass_fds=() if import_lock_fd is None else (import_lock_fd,),
            start_new_session=True,
        )
        deadline = monotonic() + timeout
        try:
            while True:
                remaining = deadline - monotonic()
                interval = max(0, min(remaining, 0.05))
                if import_lock_fd is not None:
                    sleep(interval)
                elif selector.select(interval):
                    outcome = _STOPPED
                    break
                # Keep the leader's PID reserved until group cleanup is complete.
                if os.waitid(os.P_PID, child.pid, os.WEXITED | os.WNOHANG | os.WNOWAIT):
                    _signal_group(child.pid, signal.SIGKILL)
                    code = child.wait()
                    return code if import_lock_fd is not None else int(code != 0)
                if remaining <= 0:
                    outcome = _TIMED_OUT
                    break
            _signal_group(child.pid, signal.SIGTERM)
            # Descendants may still be alive even if the group leader exits.
            sleep(0.5)
            return outcome
        finally:
            if child.returncode is None:
                _signal_group(child.pid, signal.SIGKILL)
                child.wait()


async def run_command(
    command: list[str],
    directory: Path,
    logs: Path,
    label: str,
    timeout: float,
    stop: asyncio.Event,
    lock_fd: int,
) -> Path:
    """Run argv directly with separate on-disk stdout and stderr."""
    output = logs / f"{label}.stdout.log"
    with output.open("xb") as stdout, (logs / f"{label}.stderr.log").open("xb") as stderr:
        process = await asyncio.create_subprocess_exec(
            sys.executable,
            str(Path(__file__).resolve()),
            str(timeout),
            *command,
            cwd=directory,
            stdin=asyncio.subprocess.PIPE,
            stdout=stdout,
            stderr=stderr,
            env={key: os.environ[key] for key in _COMMAND_ENV if key in os.environ},
            start_new_session=True,
            # The supervisor keeps the machine lock until the group is cleaned up.
            pass_fds=(lock_fd,),
        )
    assert process.stdin is not None
    finished = asyncio.create_task(process.wait())
    stopping = asyncio.create_task(stop.wait())
    try:
        await asyncio.wait((finished, stopping), return_when=asyncio.FIRST_COMPLETED)
    finally:
        process.stdin.close()
        stopping.cancel()
        await finished
    if stop.is_set():
        raise JobStopped
    if process.returncode == _TIMED_OUT:
        raise TimeoutError(f"{label} timed out")
    if process.returncode != 0:
        raise RuntimeError(f"{label} failed; see {label}.stderr.log")
    return output


class JobStopped(Exception):
    pass


if __name__ == "__main__":
    if sys.argv[1] == "--import":
        raise SystemExit(_supervise(sys.argv[4:], float(sys.argv[2]), int(sys.argv[3])))
    raise SystemExit(_supervise(sys.argv[2:], float(sys.argv[1])))
