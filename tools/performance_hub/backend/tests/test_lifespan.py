from pathlib import Path

import pytest
from fastapi.testclient import TestClient

from performance_hub.config import Settings
from performance_hub.main import create_app


def test_lifespan_creates_data_directory(settings: Settings) -> None:
    app = create_app(settings)
    assert not settings.data_root.exists()
    with TestClient(app, base_url="http://localhost"):
        assert settings.data_root.is_dir()
    assert not app.state.storage.healthy()
    assert not app.state.jobs.reserve()


def test_instances_are_isolated(settings: Settings, tmp_path: Path) -> None:
    other = settings.model_copy(update={"data_root": tmp_path / "other"})
    first, second = create_app(settings), create_app(other)
    with (
        TestClient(first, base_url="http://localhost"),
        TestClient(second, base_url="http://localhost"),
    ):
        assert first.state.settings is settings
        assert second.state.settings is other
        assert first.state.storage is not second.state.storage
        assert first.state.jobs is not second.state.jobs


def test_invalid_repository_rejects_startup(settings: Settings, tmp_path: Path) -> None:
    invalid = settings.model_copy(update={"repository_root": tmp_path / "missing"})
    with (
        pytest.raises(RuntimeError, match="Repository directory"),
        TestClient(create_app(invalid), base_url="http://localhost"),
    ):
        pytest.fail("Invalid configuration was accepted")
