from typing import Annotated, cast

from fastapi import Depends, Request

from performance_hub.adapters.storage import StorageAdapter
from performance_hub.application.jobs import JobsService
from performance_hub.config import Settings


def get_settings(request: Request) -> Settings:
    return cast(Settings, request.app.state.settings)


def get_storage(request: Request) -> StorageAdapter:
    return cast(StorageAdapter, request.app.state.storage)


def get_jobs(request: Request) -> JobsService:
    return cast(JobsService, request.app.state.jobs)


SettingsDep = Annotated[Settings, Depends(get_settings)]
StorageDep = Annotated[StorageAdapter, Depends(get_storage)]
JobsDep = Annotated[JobsService, Depends(get_jobs)]
