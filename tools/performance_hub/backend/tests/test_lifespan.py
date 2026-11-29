from pathlib import Path

from fastapi.testclient import TestClient

from performance_hub.config import Settings
from performance_hub.main import create_app


def test_lifespan_creates_data_directory(
    tmp_path: Path,
) -> None:
    data_root = tmp_path / "data"

    settings = Settings(
        _env_file=None,
        repository_root=tmp_path,
        data_root=data_root,
    )

    app = create_app(settings)

    assert not data_root.exists()

    with TestClient(app):
        assert data_root.is_dir()
