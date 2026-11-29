import logging

import uvicorn

from performance_hub.config import Settings
from performance_hub.main import create_app


def main() -> None:
    settings = Settings()
    logging.basicConfig(
        level=settings.log_level.upper(),
        format="%(levelname)s:     %(message)s",
    )
    uvicorn.run(
        create_app(settings),
        host=settings.host,
        port=settings.port,
        log_level=settings.log_level,
        proxy_headers=False,
        timeout_graceful_shutdown=5,
        limit_concurrency=64,
    )


if __name__ == "__main__":
    main()
