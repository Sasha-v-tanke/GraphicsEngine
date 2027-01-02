"""Versioned numeric Run comparison endpoint."""

import asyncio
import sqlite3
from typing import Annotated
from uuid import UUID

from fastapi import APIRouter, Field
from pydantic import BaseModel, ConfigDict

from performance_hub.api.dependencies import SettingsDep
from performance_hub.api.errors import ApiError
from performance_hub.application.comparisons import query_comparisons

router = APIRouter(prefix="/comparisons", tags=["Run comparisons"])


class ComparisonQuery(BaseModel):
    model_config = ConfigDict(frozen=True, extra="forbid")
    selected_run_ids: Annotated[tuple[UUID, ...], Field(min_length=2, max_length=10)]
    case_keys: Annotated[tuple[str, ...], Field(max_length=100)] = ()
    metric_ids: Annotated[tuple[str, ...], Field(max_length=100)] = ()


class ComparisonColumn(BaseModel):
    model_config = ConfigDict(frozen=True)
    run_id: UUID
    value: float | None
    status: str
    sample_count: int
    is_winner: bool
    delta_absolute: float | None
    delta_percent: float | None


class ComparisonRow(BaseModel):
    model_config = ConfigDict(frozen=True)
    case_key: str
    metric_id: str
    group_path: tuple[str, ...]
    unit: str
    source: str
    dimension: str
    direction: str
    aggregation: str
    best_value: float | None
    columns: tuple[ComparisonColumn, ...]


class ComparisonResult(BaseModel):
    model_config = ConfigDict(frozen=True)
    schema_version: int
    aggregation: str
    run_ids: tuple[UUID, ...]
    rows: tuple[ComparisonRow, ...]


@router.post("/query", response_model=ComparisonResult)
async def compare_runs(settings: SettingsDep, request: ComparisonQuery) -> ComparisonResult:
    if len(set(request.selected_run_ids)) != len(request.selected_run_ids):
        raise ApiError(422, "duplicate_run_id", "RunIds must be unique and retain input order")
    try:
        result = await asyncio.to_thread(
            query_comparisons,
            settings.data_root,
            request.selected_run_ids,
            request.case_keys,
            request.metric_ids,
        )
        return ComparisonResult.model_validate(result)
    except ApiError:
        raise
    except (OSError, sqlite3.Error, KeyError, TypeError, ValueError) as error:
        raise ApiError(
            503, "comparison_storage_unavailable", "Comparison storage is unavailable"
        ) from error
