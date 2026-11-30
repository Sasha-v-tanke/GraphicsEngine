import logging
import sqlite3
import subprocess
from contextlib import closing

from performance_hub.config import Settings

logger = logging.getLogger(__name__)

SchemaEntry = tuple[str, str, str, str | None]
MAX_SCHEMA_OBJECTS = 128
MAX_SCHEMA_SQL_LENGTH = 65536


class StorageAdapter:
    """The native storage owner performs migrations; Python never modifies its schema."""

    def __init__(self, settings: Settings) -> None:
        self._settings = settings
        self._database = settings.data_root / "performance-hub.sqlite3"
        self._schema_snapshot: tuple[int, tuple[SchemaEntry, ...]] | None = None

    def _read_schema(self) -> tuple[int, tuple[SchemaEntry, ...]]:
        for name in ("staging", "runs"):
            path = self._settings.data_root / name
            if path.is_symlink() or not path.is_dir():
                raise OSError("Storage directory unavailable")
        if self._database.is_symlink() or not self._database.is_file():
            raise OSError("Database is not a regular file")
        with closing(
            sqlite3.connect(self._database.as_uri() + "?mode=ro", uri=True, timeout=1)
        ) as db:
            # Keep version and schema observations in the same read transaction.
            db.execute("BEGIN")
            row = db.execute("SELECT COALESCE(MAX(version), 0) FROM schema_migrations").fetchone()
            entries = db.execute(
                "SELECT type, name, tbl_name, substr(sql, 1, ?) FROM sqlite_schema "
                "WHERE substr(name, 1, 7) != 'sqlite_' ORDER BY type, name LIMIT ?",
                (MAX_SCHEMA_SQL_LENGTH + 1, MAX_SCHEMA_OBJECTS + 1),
            ).fetchall()
            if len(entries) > MAX_SCHEMA_OBJECTS or any(
                entry[3] is not None and len(entry[3]) > MAX_SCHEMA_SQL_LENGTH for entry in entries
            ):
                raise ValueError("Storage schema exceeds health check limits")
            # Verify that required storage data is readable without scanning its history.
            db.execute("SELECT run_id FROM runs LIMIT 1").fetchone()
            return int(row[0]), tuple(entries)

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
            snapshot = self._read_schema()
            if snapshot[0] <= 0:
                raise ValueError("Storage did not initialize a versioned schema")
            self._schema_snapshot = snapshot
        except (OSError, sqlite3.Error, ValueError, subprocess.SubprocessError):
            logger.exception("Storage initialization failed")

    def healthy(self) -> bool:
        if self._schema_snapshot is None:
            return False
        try:
            return self._read_schema() == self._schema_snapshot
        except (OSError, sqlite3.Error, ValueError):
            return False

    def close(self) -> None:
        # Connections are scoped to each probe, and the native process has exited.
        self._schema_snapshot = None
