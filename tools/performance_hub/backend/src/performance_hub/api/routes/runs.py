from typing import Literal
from uuid import UUID

from fastapi import APIRouter, Query
from pydantic import AwareDatetime, BaseModel, ConfigDict, Field

from performance_hub.api.dependencies import JobsDep

router = APIRouter(prefix="/runs", tags=["Runs"])


class RunMetric(BaseModel):
    model_config = ConfigDict(frozen=True)
    metric_id: str
    value: float
    unit: str
    original_unit: str | None = None
    kind: Literal["sample", "aggregate"]
    repetition: int | None = None
    aggregate_name: str | None = None


class RunCase(BaseModel):
    model_config = ConfigDict(frozen=True)
    case_key: str
    name: str
    time_source: Literal["cpu", "real", "manual"]
    outcome: Literal["measured", "skipped", "error"]
    metrics: tuple[RunMetric, ...]
    metrics_truncated: bool


class RunSummary(BaseModel):
    model_config = ConfigDict(frozen=True)
    run_id: UUID
    job_id: UUID | None
    source: str
    status: Literal["completed"]
    started_at: AwareDatetime
    ended_at: AwareDatetime | None
    preset_id: UUID | None
    revision: int | None = Field(default=None, ge=1)
    git_commit: str | None
    build_profile: str | None
    case_count: int = Field(ge=0)


class RunPage(BaseModel):
    items: tuple[RunSummary, ...]
    next_cursor: str | None


class RunMeasurementProfile(BaseModel):
    model_config = ConfigDict(frozen=True)
    warmup_seconds: float
    repetitions: int
    min_time_seconds: float
    flags: tuple[str, ...]


class RunConfigProjection(BaseModel):
    model_config = ConfigDict(frozen=True)
    schema_version: int
    preset_id: UUID
    revision: int
    build_profile: str
    cases: tuple[str, ...]
    exact_filter: str
    catalog_version: str
    binary_fingerprint: str
    measurement: RunMeasurementProfile
    build_if_needed: bool
    workload: str | None


class Run(BaseModel):
    model_config = ConfigDict(frozen=True)
    summary: RunSummary
    config: RunConfigProjection | None
    cases: tuple[RunCase, ...]
    next_case_cursor: str | None


@router.get("", response_model=RunPage)
async def list_runs(
    jobs: JobsDep,
    limit: int = Query(default=50, ge=1, le=100),
    cursor: str | None = Query(default=None, max_length=2048),
) -> RunPage:
    return RunPage.model_validate(await jobs.list_runs(limit, cursor))


@router.get("/{run_id}", response_model=Run)
async def get_run(
    run_id: UUID,
    jobs: JobsDep,
    case_limit: int = Query(default=50, ge=1, le=100),
    case_cursor: str | None = Query(default=None, max_length=2048),
) -> Run:
    return Run.model_validate(await jobs.get_run(run_id, case_limit, case_cursor))
