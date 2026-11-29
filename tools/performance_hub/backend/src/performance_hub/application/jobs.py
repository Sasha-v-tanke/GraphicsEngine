import asyncio
from collections.abc import AsyncIterator
from dataclasses import dataclass
from datetime import UTC, datetime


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
        # Every connection requests a fresh authoritative snapshot, not historical
        # replay. No unbounded queue or invented job progress is necessary.
        yield RefreshEvent(timestamp=datetime.now(UTC), available=self.available)
        while not self._closed.is_set():
            try:
                await asyncio.wait_for(self._closed.wait(), timeout=self._heartbeat)
            except TimeoutError:
                yield None

    def close(self) -> None:
        self._closed.set()
