import logging
from collections.abc import AsyncGenerator
from contextlib import asynccontextmanager

from fastapi import FastAPI

from performance_hub.config import Settings

logger = logging.getLogger(__name__)


@asynccontextmanager
async def lifespan(app: FastAPI) -> AsyncGenerator[None]:
    settings: Settings = app.state.settings

    logger.info("Starting Performance Hub backend")

    if not settings.repository_root.is_dir():
        raise RuntimeError(f"Repository directory does not exist: {settings.repository_root}")

    settings.data_root.mkdir(
        parents=True,
        exist_ok=True,
    )

    logger.info("Data directory: %s", settings.data_root)

    try:
        yield
    finally:
        logger.info("Stopping Performance Hub backend")
