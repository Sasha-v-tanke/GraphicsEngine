import asyncio
from collections.abc import AsyncIterator, Callable
from dataclasses import dataclass
from datetime import UTC, datetime
from pathlib import Path
from typing import Literal, TypeVar
from uuid import UUID

JobStatus = Literal[
    "queued",
    "preparing",
    "building",
    "running",
    "importing",
    "completed",
    "failed",
    "cancelled",
    "interrupted",
    "unsupported",
]
JobKind = Literal["measurement", "build"]
JobKindFilter = Literal["measurement", "build", "all"]
JobSort = Literal["created_at", "-created_at"]
JobFailureStep = Literal["configure", "build", "execution", "import"]

T = TypeVar("T")


@dataclass(frozen=True)
class JobFailureRecord:
    step: JobFailureStep
    message: str


@dataclass(frozen=True)
class JobRecord:
    id: UUID
    status: JobStatus
    created_at: datetime
    run_id: UUID | None = None
    kind: JobKind = "measurement"
    build_profile: str | None = None
    preset_id: UUID | None = None
    revision: int | None = None
    failure: JobFailureRecord | None = None


@dataclass(frozen=True)
class JobsSnapshot:
    items: tuple[JobRecord, ...]
    total: int


class RunnerUnavailable(Exception):
    """The runner has not been installed."""


@dataclass(frozen=True)
class RefreshEvent:
    timestamp: datetime
    available: bool


class JobsService:
    """Unavailable runner boundary until FEATURE-0667 provides a real implementation."""

    available = False

    def __init__(self, heartbeat_seconds: float, max_clients: int) -> None:
        self._heartbeat = heartbeat_seconds
        self._max_clients = max_clients
        self._active = 0
        self._closed = asyncio.Event()
        self._changed = asyncio.Event()

    async def run_catalog_operation(self, operation: Callable[[], T]) -> T:
        """Run catalog-dependent work off the event loop."""
        return await asyncio.to_thread(operation)

    async def list_runs(self, limit: int, cursor: str | None) -> dict:
        raise RunnerUnavailable

    async def get_run(self, run_id: UUID, case_limit: int, case_cursor: str | None) -> dict:
        raise RunnerUnavailable

    async def create_build(self, build_profile: str) -> JobRecord:
        raise RunnerUnavailable

    async def build_profiles(self) -> list[dict]:
        raise RunnerUnavailable

    async def catalog(self, build_profile: str) -> dict:
        raise RunnerUnavailable

    async def list_jobs(
        self, offset: int, limit: int, sort: JobSort, kind: JobKindFilter = "measurement"
    ) -> JobsSnapshot:
        return JobsSnapshot(items=(), total=0)

    async def get_job(self, job_id: UUID) -> JobRecord:
        raise RunnerUnavailable

    async def log_root(self, job_id: UUID) -> Path:
        raise RunnerUnavailable

    async def create_job(self, preset_id: UUID, revision: int) -> JobRecord:
        raise RunnerUnavailable

    async def cancel_job(self, job_id: UUID) -> JobRecord:
        raise RunnerUnavailable

    @property
    def active_clients(self) -> int:
        return self._active

    def reserve(self) -> bool:
        if self._closed.is_set() or self._active >= self._max_clients:
            return False
        self._active += 1
        return True

    def release(self) -> None:
        self._active -= 1

    async def events(self) -> AsyncIterator[RefreshEvent | None]:
        changed = self._changed
        yield RefreshEvent(timestamp=datetime.now(UTC), available=self.available)
        while not self._closed.is_set():
            try:
                await asyncio.wait_for(changed.wait(), timeout=self._heartbeat)
            except TimeoutError:
                yield None
            else:
                changed = self._changed
                if not self._closed.is_set():
                    yield RefreshEvent(timestamp=datetime.now(UTC), available=self.available)

    def _refresh(self) -> None:
        changed = self._changed
        self._changed = asyncio.Event()
        changed.set()

    def close(self) -> None:
        self._closed.set()
        self._refresh()
