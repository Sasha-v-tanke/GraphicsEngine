from pathlib import Path

import pytest
from pydantic import ValidationError

from performance_hub.config import Settings


@pytest.mark.parametrize(
    "overrides",
    [
        {"host": "0.0.0.0"},
        {"port": 70000},
        {"allowed_hosts": ("*",)},
        {"allowed_origins": ("*",)},
        {"allowed_origins": ("http://localhost/path",)},
        {"max_request_size": 0},
        {"request_body_timeout_seconds": 0},
        {"max_active_requests": 0},
        {"max_event_clients": 0},
    ],
)
def test_invalid_settings(tmp_path: Path, overrides: dict) -> None:
    with pytest.raises(ValidationError):
        Settings(
            _env_file=None,
            repository_root=tmp_path,
            data_root=tmp_path / "data",
            **overrides,
        )


def test_data_root_cannot_contain_repository(tmp_path: Path) -> None:
    with pytest.raises(ValidationError):
        Settings(
            _env_file=None,
            repository_root=tmp_path / "repository",
            data_root=tmp_path,
        )


def test_settings_environment(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("PERFORMANCE_HUB_REPOSITORY_ROOT", str(tmp_path))
    monkeypatch.setenv("PERFORMANCE_HUB_DATA_ROOT", str(tmp_path / "data"))
    monkeypatch.setenv("PERFORMANCE_HUB_PORT", "9000")
    assert Settings(_env_file=None).port == 9000
