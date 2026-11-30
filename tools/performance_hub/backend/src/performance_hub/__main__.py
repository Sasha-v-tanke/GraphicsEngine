import logging

from performance_hub.config import Settings
from performance_hub.server import create_server


def main() -> None:
    settings = Settings()
    logging.basicConfig(
        level=settings.log_level.upper(),
        format="%(levelname)s:     %(message)s",
    )
    create_server(settings).run()


if __name__ == "__main__":
    main()
