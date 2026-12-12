"""Bounded projection of runner-owned append-only logs for SSE subscribers."""

import os
import re
import stat
import unicodedata
from contextlib import ExitStack
from dataclasses import dataclass
from pathlib import Path
from uuid import UUID

from performance_hub.api.contracts import JobLog, JobLogReset, LogSource, LogStream

CHUNK_BYTES = 4 * 1024
TAIL_BYTES = 64 * 1024
FRAME_BYTES = 32 * 1024
POLL_SECONDS = 0.5
SEND_SECONDS = 30

_SOURCES: tuple[LogSource, ...] = ("configure", "build", "benchmark")
_STREAMS: tuple[LogStream, ...] = ("stdout", "stderr")
_DIR_FLAGS = os.O_RDONLY | getattr(os, "O_DIRECTORY", 0) | getattr(os, "O_NOFOLLOW", 0)
_FILE_FLAGS = os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_NOFOLLOW", 0)
_CREDENTIAL = re.compile(
    r"(?i)token|secret|password|passwd|credential|authorization"
    r"|(?:api|private|access|signing)[_-]?key"
)
_SECRET_TEXT = re.compile(
    r"(?i)(?:\b(?:[\w-]*[_-])?(?:token|secret|password|passwd|credential|authorization"
    r"|(?:api|private|access|signing)[_-]?key)[\w-]*\s*[:=]|\bbearer\s+\S"
    r"|://[^/\s]+@)"
)
_PATH = re.compile(r"""(?:file://|[A-Za-z]:[\\/]|\\\\|(?<![\w/])/(?![\s/]))""", re.IGNORECASE)
_OSC = re.compile(rb"\x1b\]|\xc2\x9d|\x1b\\|\xc2\x9c|\x07")
_OSC_STARTS = (b"\x1b]", b"\xc2\x9d")
_PRIVATE_KEY = re.compile(rb"-----(BEGIN|END) (?:[A-Z0-9]+ )*PRIVATE KEY-----")
_WITHHELD = "[redacted]\n"
_OMITTED = "[line omitted]\n"


@dataclass
class _Cursor:
    offset: int = 0
    size: int = 0
    identity: tuple[int, int] | None = None
    discard_line: bool = False
    unavailable: bool = False
    osc_open: bool = False
    control_prefix: bytes = b""
    private_key_open: bool = False

    def observe_sensitive_sequences(self, raw: bytes) -> bool:
        """Track OSC and private key blocks across lines and read boundaries."""
        with_prefix = self.control_prefix + raw
        sensitive = self.osc_open or self.private_key_open
        for match in _OSC.finditer(with_prefix):
            self.osc_open = match[0] in _OSC_STARTS
            sensitive = True
        for match in _PRIVATE_KEY.finditer(raw):
            self.private_key_open = match[1] == b"BEGIN"
            sensitive = True
        self.control_prefix = raw[-1:] if raw.endswith((b"\x1b", b"\xc2")) else b""
        return sensitive


class JobLogTail:
    def __init__(self, root: Path, job_id: UUID) -> None:
        self._root = root
        self._job_id = job_id
        self._cursors = {(source, stream): _Cursor() for source in _SOURCES for stream in _STREAMS}
        self._secrets = tuple(
            {
                line
                for key, value in os.environ.items()
                if _CREDENTIAL.search(key)
                for line in value.splitlines()
                if line
            }
        )
        self.skipped = False

    def _text(self, raw: bytes, cursor: _Cursor) -> str:
        lines = []
        parts = raw.split(b"\n")
        for i, part in enumerate(parts):
            if not part and i == len(parts) - 1:
                lines.append("")
                break
            segment = part + b"\n" if i < len(parts) - 1 else part
            line = part.decode("utf-8", errors="replace").removesuffix("\r")
            if (
                cursor.observe_sensitive_sequences(segment)
                or _SECRET_TEXT.search(line)
                or _PATH.search(line)
                or any(secret in line for secret in self._secrets)
                or any(unicodedata.category(char) in ("Cc", "Cf") for char in line if char != "\t")
            ):
                line = _WITHHELD.rstrip("\n")
            lines.append(line)
        return "\n".join(lines)

    def read(self, terminal: bool) -> tuple[list[JobLogReset | JobLog], bool]:
        events: list[JobLogReset | JobLog] = []
        more = False
        with ExitStack() as directories:
            try:
                data = os.open(self._root, _DIR_FLAGS)
                directories.callback(os.close, data)
                jobs = os.open("jobs", _DIR_FLAGS, dir_fd=data)
                directories.callback(os.close, jobs)
                job = os.open(str(self._job_id), _DIR_FLAGS, dir_fd=jobs)
                directories.callback(os.close, job)
            except OSError as error:
                for (source, stream), cursor in self._cursors.items():
                    self._unavailable(events, source, stream, cursor, error)
                return events, False

            for (source, stream), cursor in self._cursors.items():
                try:
                    with ExitStack() as file:
                        fd = os.open(f"{source}.{stream}.log", _FILE_FLAGS, dir_fd=job)
                        file.callback(os.close, fd)
                        more |= self._read_file(fd, source, stream, cursor, terminal, events)
                except OSError as error:
                    self._unavailable(events, source, stream, cursor, error)
        return events, more

    def _unavailable(
        self,
        events: list[JobLogReset | JobLog],
        source: LogSource,
        stream: LogStream,
        cursor: _Cursor,
        error: OSError,
    ) -> None:
        if cursor.unavailable or (isinstance(error, FileNotFoundError) and cursor.identity is None):
            return
        cursor.unavailable = True
        self.skipped = True
        events.append(
            JobLogReset(
                job_id=self._job_id, reason="source_reset", source=source, stream=stream, offset=0
            )
        )

    def _read_file(
        self,
        fd: int,
        source: LogSource,
        stream: LogStream,
        cursor: _Cursor,
        terminal: bool,
        events: list[JobLogReset | JobLog],
    ) -> bool:
        metadata = os.fstat(fd)
        if not stat.S_ISREG(metadata.st_mode) or metadata.st_nlink != 1:
            raise OSError("Invalid log file")
        size = metadata.st_size
        identity = (metadata.st_dev, metadata.st_ino)
        replaced = cursor.unavailable or (
            cursor.identity is not None and (identity != cursor.identity or size < cursor.size)
        )
        if replaced or size - cursor.offset > TAIL_BYTES:
            cursor.offset = max(0, size - TAIL_BYTES)
            cursor.discard_line = cursor.offset > 0 and os.pread(fd, 1, cursor.offset - 1) != b"\n"
            cursor.control_prefix = b""
            cursor.osc_open = cursor.osc_open and not replaced
            cursor.private_key_open = cursor.private_key_open and not replaced
            events.append(
                JobLogReset(
                    job_id=self._job_id,
                    reason="source_reset" if replaced else "window_exceeded",
                    source=source,
                    stream=stream,
                    offset=cursor.offset,
                )
            )
            self.skipped = True
        cursor.identity = identity
        cursor.size = size
        cursor.unavailable = False
        if size <= cursor.offset:
            return False

        raw = os.pread(fd, min(CHUNK_BYTES, size - cursor.offset), cursor.offset)
        if not raw:
            raise OSError("Log changed while reading")
        count, text = self._fragment(raw, cursor, terminal and len(raw) == size - cursor.offset)
        if not count:
            return False
        offset = cursor.offset
        cursor.offset += count
        events.append(
            JobLog(
                job_id=self._job_id,
                source=source,
                stream=stream,
                offset=offset,
                next_offset=cursor.offset,
                text=text,
            )
        )
        return cursor.offset < size

    def _fragment(self, raw: bytes, cursor: _Cursor, final_chunk: bool) -> tuple[int, str]:
        if cursor.discard_line:
            self.skipped = True
            end = raw.find(b"\n") + 1
            cursor.discard_line = not end
            cursor.observe_sensitive_sequences(raw[:end] if end else raw)
            return end or len(raw), _OMITTED
        if final_chunk:
            return len(raw), self._text(raw, cursor)
        end = raw.rfind(b"\n") + 1
        if end:
            return end, self._text(raw[:end], cursor)
        if len(raw) == CHUNK_BYTES:
            self.skipped = True
            cursor.discard_line = True
            cursor.observe_sensitive_sequences(raw)
            return len(raw), _OMITTED
        return 0, ""
