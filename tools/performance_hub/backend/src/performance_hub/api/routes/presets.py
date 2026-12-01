from typing import Annotated
from uuid import UUID

from fastapi import APIRouter, Header, Query, Response
from starlette.concurrency import run_in_threadpool

from performance_hub.api.dependencies import PresetsDep
from performance_hub.api.errors import ApiError
from performance_hub.application.presets import Preset, PresetInput, PresetPage, RunConfig

router = APIRouter(prefix="/presets", tags=["Presets"])


def revision_header(value: str) -> int:
    if not (value.startswith('"') and value.endswith('"') and value[1:-1].isdigit()):
        raise ApiError(428, "revision_required", "If-Match must contain a quoted revision")
    revision = int(value[1:-1])
    if revision < 1:
        raise ApiError(428, "revision_required", "If-Match must contain a positive revision")
    return revision


@router.get("", response_model=PresetPage)
async def list_presets(
    presets: PresetsDep,
    offset: Annotated[int, Query(ge=0)] = 0,
    limit: Annotated[int, Query(ge=1, le=100)] = 50,
) -> PresetPage:
    return await run_in_threadpool(presets.list, offset, limit)


@router.post("/validate", response_model=RunConfig)
async def validate_preset(value: PresetInput, presets: PresetsDep) -> RunConfig:
    return await run_in_threadpool(presets.validate, value)


@router.post("", response_model=Preset, status_code=201)
async def create_preset(value: PresetInput, response: Response, presets: PresetsDep) -> Preset:
    preset = await run_in_threadpool(presets.create, value)
    response.headers["ETag"] = f'"{preset.revision}"'
    return preset


@router.get("/{preset_id}", response_model=Preset)
async def get_preset(preset_id: UUID, response: Response, presets: PresetsDep) -> Preset:
    preset = await run_in_threadpool(presets.get, preset_id)
    response.headers["ETag"] = f'"{preset.revision}"'
    return preset


@router.put("/{preset_id}", response_model=Preset)
async def update_preset(
    preset_id: UUID,
    value: PresetInput,
    response: Response,
    presets: PresetsDep,
    if_match: Annotated[str | None, Header()] = None,
) -> Preset:
    if if_match is None:
        raise ApiError(428, "revision_required", "If-Match is required")
    preset = await run_in_threadpool(presets.update, preset_id, revision_header(if_match), value)
    response.headers["ETag"] = f'"{preset.revision}"'
    return preset


@router.delete("/{preset_id}", status_code=204)
async def delete_preset(
    preset_id: UUID,
    presets: PresetsDep,
    if_match: Annotated[str | None, Header()] = None,
) -> None:
    if if_match is None:
        raise ApiError(428, "revision_required", "If-Match is required")
    await run_in_threadpool(presets.delete, preset_id, revision_header(if_match))


@router.post("/{preset_id}/clone", response_model=Preset, status_code=201)
async def clone_preset(preset_id: UUID, response: Response, presets: PresetsDep) -> Preset:
    original = await run_in_threadpool(presets.get, preset_id)
    value = PresetInput.model_validate(original.model_dump(exclude={"preset_id", "revision"}))
    clone = await run_in_threadpool(presets.create, value)
    response.headers["ETag"] = f'"{clone.revision}"'
    return clone


@router.get("/{preset_id}/revisions/{revision}/resolve", response_model=RunConfig)
async def resolve_preset(preset_id: UUID, revision: int, presets: PresetsDep) -> RunConfig:
    if revision < 1:
        raise ApiError(422, "invalid_revision", "Revision must be positive")
    return await run_in_threadpool(presets.resolve, preset_id, revision)
