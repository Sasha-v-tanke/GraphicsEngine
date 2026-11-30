import os
import sqlite3
from contextlib import closing
from pathlib import Path

import pytest
from fastapi.testclient import TestClient

from performance_hub.config import Settings
from performance_hub.main import create_app


def test_native_storage_lifecycle(settings: Settings) -> None:
    probe = os.environ.get("HUB_TEST_STORAGE_PROBE")
    if probe is None:
        pytest.skip("Set HUB_TEST_STORAGE_PROBE to the native probe executable")
    settings = settings.model_copy(update={"storage_probe": Path(probe).resolve()})
    app = create_app(settings)
    database = settings.data_root / "performance-hub.sqlite3"
    with TestClient(app, base_url="http://localhost") as client:
        assert database.is_file()
        assert client.get("/health").json()["status"] == "ok"
        with closing(sqlite3.connect(database)) as connection, connection:
            connection.execute(
                "INSERT INTO schema_migrations(version, applied_at_utc) VALUES(999, 'test')"
            )
        assert client.get("/health").json()["status"] == "degraded"
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        assert client.get("/health").json()["status"] == "degraded"


def test_missing_probe_degrades(settings: Settings, tmp_path: Path) -> None:
    settings = settings.model_copy(update={"storage_probe": tmp_path / "missing-probe"})
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        assert client.get("/health").json()["status"] == "degraded"
        assert not (settings.data_root / "performance-hub.sqlite3").exists()


def test_storage_symlink_rejected(settings: Settings, tmp_path: Path) -> None:
    probe = os.environ.get("HUB_TEST_STORAGE_PROBE")
    if probe is None:
        pytest.skip("Set HUB_TEST_STORAGE_PROBE to the native probe executable")
    settings = settings.model_copy(update={"storage_probe": Path(probe).resolve()})
    settings.data_root.mkdir()
    target = tmp_path / "outside.sqlite3"
    target.write_bytes(b"untouched")
    database = settings.data_root / "performance-hub.sqlite3"
    database.symlink_to(target)
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        assert client.get("/health").json()["status"] == "degraded"
    assert target.read_bytes() == b"untouched"


@pytest.mark.parametrize(
    "change",
    [
        "DROP TABLE runs",
        "DROP INDEX runs_started_at_idx",
        "ALTER TABLE runs ADD COLUMN unexpected TEXT",
    ],
)
def test_storage_schema_change_degrades(settings: Settings, change: str) -> None:
    probe = os.environ.get("HUB_TEST_STORAGE_PROBE")
    if probe is None:
        pytest.skip("Set HUB_TEST_STORAGE_PROBE to the native probe executable")
    settings = settings.model_copy(update={"storage_probe": Path(probe).resolve()})
    database = settings.data_root / "performance-hub.sqlite3"
    with TestClient(create_app(settings), base_url="http://localhost") as client:
        assert client.get("/health").json()["status"] == "ok"
        with closing(sqlite3.connect(database)) as connection, connection:
            version = connection.execute("SELECT MAX(version) FROM schema_migrations").fetchone()
            connection.execute(change)
            current = connection.execute("SELECT MAX(version) FROM schema_migrations").fetchone()
            assert current == version
        assert client.get("/health").json()["status"] == "degraded"
