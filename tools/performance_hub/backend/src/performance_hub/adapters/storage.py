import logging
import sqlite3
import subprocess
from contextlib import closing

from performance_hub.config import Settings

logger = logging.getLogger(__name__)


class StorageAdapter:
    """The native storage owner performs migrations; Python never modifies its schema."""

    def __init__(self, settings: Settings) -> None:
        self._settings = settings
        self._database = settings.data_root / "performance-hub.sqlite3"
        self._schema_version: int | None = None

    def _read_version(self) -> int:
        if self._database.is_symlink() or not self._database.is_file():
            raise OSError("Database is not a regular file")
        with closing(
            sqlite3.connect(self._database.as_uri() + "?mode=ro", uri=True, timeout=1)
        ) as db:
            row = db.execute("SELECT COALESCE(MAX(version), 0) FROM schema_migrations").fetchone()
            return int(row[0])

    def start(self) -> None:
        probe = self._settings.storage_probe
        if probe is None:
            logger.warning("Native storage probe not configured")
            return
        try:
            if not probe.is_file():
                raise OSError("Native storage probe unavailable")
            for name in ("performance-hub.sqlite3", "staging", "runs"):
                if (self._settings.data_root / name).is_symlink():
                    raise OSError("Storage path must not be a symlink")
            subprocess.run(
                [str(probe), str(self._settings.data_root)],
                check=True,
                timeout=15,
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            version = self._read_version()
            if version <= 0:
                raise ValueError("Storage did not initialize a versioned schema")
            self._schema_version = version
        except (OSError, sqlite3.Error, ValueError, subprocess.SubprocessError):
            logger.exception("Storage initialization failed")

    def healthy(self) -> bool:
        if self._schema_version is None:
            return False
        try:
            return self._read_version() == self._schema_version
        except (OSError, sqlite3.Error, ValueError):
            return False

    def close(self) -> None:
        # Connections are scoped to each probe, and the native process has exited.
        self._schema_version = None
