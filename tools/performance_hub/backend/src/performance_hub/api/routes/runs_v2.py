"""Versioned v2 Run history API. The v1 router remains independent."""

import asyncio
import json
import sqlite3
from typing import Any, Literal
from uuid import UUID

from fastapi import APIRouter, Query, Response
from pydantic import AwareDatetime, BaseModel, ConfigDict, Field

from performance_hub.api.dependencies import SettingsDep
from performance_hub.api.errors import ApiError
from performance_hub.application.run_history import (
    download_artifact_v2,
    list_runs_v2,
    read_artifacts_v2,
    read_case_samples_v2,
    read_run_v2,
)

router = APIRouter(prefix="/runs", tags=["Run history v2"])

RunStatusV2 = Literal["completed", "failed", "interrupted", "cancelled"]
RunSortV2 = Literal[
    "started_at",
    "-started_at",
    "ended_at",
    "-ended_at",
    "status",
    "-status",
    "source",
    "-source",
]


class RunSummaryV2(BaseModel):
    model_config = ConfigDict(frozen=True)
    run_id: UUID
    job_id: UUID | None
    source: str
    status: RunStatusV2
    created_at: AwareDatetime | None
    started_at: AwareDatetime | None
    ended_at: AwareDatetime | None
    preset_id: UUID | None
    revision: int | None = Field(default=None, ge=1)
    git_branch: str | None
    git_revision: str | None
    git_dirty: bool | None
    build_profile: str | None
    machine_name: str | None
    os: str | None
    architecture: str | None
    compiler: str | None
    cpu: str | None
    gpu: str | None
    tags: Any | None
    case_count: int = Field(ge=0)


class RunPageV2(BaseModel):
    model_config = ConfigDict(frozen=True)
    items: tuple[RunSummaryV2, ...]
    next_cursor: str | None


@router.get("", response_model=RunPageV2)
async def list_runs(
    settings: SettingsDep,
    limit: int = Query(default=50, ge=1, le=100),
    sort: RunSortV2 = "-started_at",
    filters: str | None = Query(default=None, max_length=8192),
    cursor: str | None = Query(default=None, max_length=2048),
) -> RunPageV2:
    parsed_filters: object = None
    if filters is not None:

        def unique_object(pairs: list[tuple[str, Any]]) -> dict[str, Any]:
            result: dict[str, Any] = {}
            for key, value in pairs:
                if key in result:
                    raise ValueError("duplicate filter key")
                result[key] = value
            return result

        try:
            parsed_filters = json.loads(filters, object_pairs_hook=unique_object)
        except (json.JSONDecodeError, TypeError, ValueError):
            raise ApiError(
                422, "invalid_filter", "filters must be valid JSON without duplicate keys"
            ) from None
    try:
        page = await asyncio.to_thread(
            list_runs_v2, settings.data_root, limit, sort, parsed_filters, cursor
        )
        return RunPageV2.model_validate(page)
    except ApiError:
        raise
    except (OSError, sqlite3.Error, KeyError, TypeError, ValueError) as error:
        raise ApiError(503, "storage_unavailable", "Run history storage is unavailable") from error


@router.get("/{run_id}")
async def get_run(
    settings: SettingsDep,
    run_id: UUID,
    case_limit: int = Query(default=50, ge=1, le=100),
    case_cursor: str | None = Query(default=None, max_length=2048),
    metric_limit: int = Query(default=100, ge=1, le=100),
    metric_cursor: str | None = Query(default=None, max_length=2048),
    aggregate_limit: int = Query(default=100, ge=1, le=100),
    aggregate_cursor: str | None = Query(default=None, max_length=2048),
    artifact_limit: int = Query(default=10, ge=1, le=25),
    artifact_cursor: str | None = Query(default=None, max_length=2048),
) -> dict[str, Any]:
    try:
        return await asyncio.to_thread(
            read_run_v2,
            settings.data_root,
            run_id,
            case_limit,
            case_cursor,
            metric_limit,
            metric_cursor,
            aggregate_limit,
            aggregate_cursor,
            artifact_limit,
            artifact_cursor,
        )
    except ApiError:
        raise
    except (OSError, sqlite3.Error, KeyError, TypeError, ValueError) as error:
        raise ApiError(503, "storage_unavailable", "Run detail storage is unavailable") from error


@router.get("/{run_id}/cases/{case_id:path}/samples")
async def get_case_samples(
    settings: SettingsDep,
    run_id: UUID,
    case_id: str,
    limit: int = Query(default=200, ge=1, le=1000),
    cursor: str | None = Query(default=None, max_length=2048),
    aggregate_limit: int = Query(default=100, ge=1, le=100),
    aggregate_cursor: str | None = Query(default=None, max_length=2048),
) -> dict[str, Any]:
    try:
        return await asyncio.to_thread(
            read_case_samples_v2,
            settings.data_root,
            run_id,
            case_id,
            limit,
            cursor,
            aggregate_limit,
            aggregate_cursor,
        )
    except ApiError:
        raise
    except (OSError, sqlite3.Error, KeyError, TypeError, ValueError) as error:
        raise ApiError(503, "sample_storage_unavailable", "Run samples are unavailable") from error


@router.get("/{run_id}/artifacts")
async def get_artifacts(
    settings: SettingsDep,
    run_id: UUID,
    limit: int = Query(default=10, ge=1, le=25),
    cursor: str | None = Query(default=None, max_length=2048),
) -> dict[str, Any]:
    try:
        return await asyncio.to_thread(read_artifacts_v2, settings.data_root, run_id, limit, cursor)
    except ApiError:
        raise
    except (OSError, sqlite3.Error, KeyError, TypeError, ValueError) as error:
        raise ApiError(
            503, "artifact_storage_unavailable", "Run artifacts are unavailable"
        ) from error


@router.get("/{run_id}/artifacts/{artifact_id}")
async def get_artifact(settings: SettingsDep, run_id: UUID, artifact_id: str) -> Response:
    try:
        payload, artifact_type, _ = await asyncio.to_thread(
            download_artifact_v2, settings.data_root, run_id, artifact_id
        )
    except ApiError:
        raise
    except (OSError, sqlite3.Error, KeyError, TypeError, ValueError) as error:
        raise ApiError(
            503, "artifact_storage_unavailable", "Run artifact is unavailable"
        ) from error
    return Response(
        content=payload,
        media_type="application/octet-stream",
        headers={
            "Content-Disposition": 'attachment; filename="run-artifact"',
            "X-Artifact-Type": artifact_type,
            "X-Artifact-Hash-Algorithm": "FNV-1a-64",
        },
    )
