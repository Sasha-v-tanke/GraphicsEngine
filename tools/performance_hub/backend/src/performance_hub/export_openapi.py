import json
from pathlib import Path
from tempfile import TemporaryDirectory

from performance_hub.config import Settings
from performance_hub.main import create_app


def main() -> None:
    with TemporaryDirectory() as directory:
        root = Path(directory)
        settings = Settings(
            _env_file=None,
            repository_root=root,
            data_root=root / "data",
            host="127.0.0.1",
            allowed_hosts=("127.0.0.1", "localhost"),
            allowed_origins=(),
            storage_probe=None,
        )
        print(json.dumps(create_app(settings).openapi(), indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
