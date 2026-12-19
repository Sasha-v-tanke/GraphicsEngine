from uuid import UUID

from fastapi import APIRouter
from pydantic import BaseModel

from performance_hub.api.dependencies import JobsDep
from performance_hub.application.benchmark_report import MetricDescriptor, MetricValue
from performance_hub.application.presets import RunConfig

router = APIRouter(prefix="/runs", tags=["Runs"])


class RunMetrics(BaseModel):
    descriptors: tuple[MetricDescriptor, ...]
    samples: tuple[MetricValue, ...]
    aggregates: tuple[MetricValue, ...]


class Run(BaseModel):
    run_id: UUID
    config: RunConfig
    metrics: RunMetrics


@router.get("/{run_id}", response_model=Run)
async def get_run(run_id: UUID, jobs: JobsDep) -> Run:
    return Run.model_validate(await jobs.get_run(run_id))
