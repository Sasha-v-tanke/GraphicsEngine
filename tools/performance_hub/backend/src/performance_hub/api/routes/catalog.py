from typing import Annotated, Literal

from fastapi import APIRouter, Query
from pydantic import AwareDatetime, BaseModel

from performance_hub.api.contracts import BuildRequest, Job
from performance_hub.api.dependencies import JobsDep
from performance_hub.api.errors import ApiError
from performance_hub.application.jobs import RunnerUnavailable

router = APIRouter(tags=["Catalog"])


class CatalogCase(BaseModel):
    id: str
    name: str
    group: str
    subsystem: str | None = None
    parameters: str | None
    availability: Literal["ready"]


class Catalog(BaseModel):
    schema_version: int
    catalog_version: str
    generated_at: AwareDatetime
    build_profile: str
    status: Literal["ready", "not_built", "stale", "unsupported", "error"]
    binary_fingerprint: str | None
    cases: list[CatalogCase]
    diagnostic: str | None


class BuildProfile(BaseModel):
    id: str
    supported: bool
    build_available: bool
    diagnostic: str | None


class BuildProfiles(BaseModel):
    items: list[BuildProfile]


@router.get("/build-profiles", response_model=BuildProfiles)
async def get_build_profiles(jobs: JobsDep) -> BuildProfiles:
    try:
        items = await jobs.build_profiles()
        return BuildProfiles(items=[BuildProfile.model_validate(item) for item in items])
    except RunnerUnavailable as error:
        raise ApiError(503, "catalog_unavailable", "Benchmark catalog is unavailable") from error


@router.get("/catalog", response_model=Catalog)
async def get_catalog(
    jobs: JobsDep, build_profile: Annotated[str, Query(min_length=1, max_length=120)]
) -> Catalog:
    try:
        raw = await jobs.catalog(build_profile)
    except RunnerUnavailable as error:
        raise ApiError(503, "catalog_unavailable", "Benchmark catalog is unavailable") from error
    try:
        status = raw["status"]["state"]
        return Catalog(
            schema_version=raw["schemaVersion"],
            catalog_version=raw["catalogVersion"],
            generated_at=raw["generatedAt"],
            build_profile=build_profile,
            status=status,
            binary_fingerprint=(raw["binary"] or {}).get("fingerprint"),
            cases=[CatalogCase.model_validate(case) for case in raw["cases"]],
            diagnostic=None if status == "ready" else "Benchmark catalog is not ready",
        )
    except (KeyError, TypeError, ValueError) as error:
        raise ApiError(503, "catalog_unavailable", "Benchmark catalog is invalid") from error


@router.post("/builds", response_model=Job, status_code=202)
async def create_build(request: BuildRequest, jobs: JobsDep) -> Job:
    return Job.model_validate(await jobs.create_build(request.build_profile), from_attributes=True)
