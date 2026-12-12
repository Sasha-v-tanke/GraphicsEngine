import logging
from collections.abc import AsyncIterator
from contextlib import asynccontextmanager

from fastapi import FastAPI
from starlette.concurrency import run_in_threadpool

from performance_hub.adapters.storage import StorageAdapter
from performance_hub.application.job_process import supported
from performance_hub.application.jobs import JobsService
from performance_hub.application.presets import PresetsService
from performance_hub.config import Settings

logger = logging.getLogger(__name__)


@asynccontextmanager
async def lifespan(app: FastAPI) -> AsyncIterator[None]:
    settings: Settings = app.state.settings
    logger.info("Starting Performance Hub backend")
    if not settings.repository_root.is_dir():
        raise RuntimeError("Repository directory does not exist")
    settings.data_root.mkdir(parents=True, exist_ok=True)

    storage = StorageAdapter(settings)
    jobs = JobsService(settings.heartbeat_seconds, settings.max_event_clients)
    presets = PresetsService(settings.data_root, settings.repository_root)
    runner = None
    if settings.native_import is not None and supported():
        from performance_hub.application.job_runner import JobRunner

        if settings.native_import.is_file():
            runner = JobRunner(settings, presets, settings.native_import)
            jobs = runner
        else:
            logger.warning("Native benchmark importer is unavailable")
    app.state.storage = storage
    app.state.jobs = jobs
    app.state.presets = presets
    try:
        await run_in_threadpool(presets.start)
        await run_in_threadpool(storage.start)
        if runner is not None:
            await runner.start()
        yield
    finally:
        try:
            if runner is not None:
                await runner.shutdown()
            else:
                jobs.close()
        finally:
            storage.close()
        logger.info("Stopping Performance Hub backend")
