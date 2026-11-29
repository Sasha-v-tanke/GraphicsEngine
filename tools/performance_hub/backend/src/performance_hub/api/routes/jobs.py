from collections.abc import AsyncIterator
from typing import Annotated, Literal
from uuid import UUID

from fastapi import APIRouter, Query
from starlette.responses import StreamingResponse
from starlette.types import Receive, Scope, Send

from performance_hub.api.contracts import Job, JobEvent, JobRequest, JobsPage
from performance_hub.api.dependencies import JobsDep
from performance_hub.api.errors import ApiError
from performance_hub.application.jobs import JobsService

router = APIRouter(prefix="/jobs", tags=["Jobs"])


@router.get("", response_model=JobsPage)
async def list_jobs(
    jobs: JobsDep,
    offset: Annotated[int, Query(ge=0)] = 0,
    limit: Annotated[int, Query(ge=1, le=100)] = 50,
    sort: Literal["created_at", "-created_at"] = "-created_at",
) -> JobsPage:
    return JobsPage(items=[], total=0, offset=offset, limit=limit, available=jobs.available)


async def event_stream(jobs: JobsService) -> AsyncIterator[str]:
    async for event in jobs.events():
        if event is None:
            yield ": heartbeat\n\n"
        else:
            payload = JobEvent(type="refresh", timestamp=event.timestamp, available=event.available)
            yield f"event: refresh\ndata: {payload.model_dump_json()}\n\n"


class EventResponse(StreamingResponse):
    """Release the reserved slot even if the client disconnects before iteration."""

    def __init__(self, jobs: JobsService) -> None:
        self._jobs = jobs
        self._stream = event_stream(jobs)
        super().__init__(
            self._stream,
            media_type="text/event-stream",
            headers={"Cache-Control": "no-cache", "X-Accel-Buffering": "no"},
        )

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        try:
            await super().__call__(scope, receive, send)
        finally:
            self._jobs.release()
            await self._stream.aclose()


@router.get(
    "/events",
    responses={
        200: {
            "content": {
                "text/event-stream": {
                    "schema": {"type": "string"},
                    "x-refresh-event-schema": JobEvent.model_json_schema(),
                }
            },
            "description": "Refresh the jobs snapshot on connect; heartbeat comments follow.",
        }
    },
    response_class=StreamingResponse,
)
async def job_events(jobs: JobsDep) -> StreamingResponse:
    if not jobs.reserve():
        raise ApiError(503, "events_unavailable", "Event subscriber limit reached")
    return EventResponse(jobs)


@router.get("/{job_id}", response_model=Job)
async def get_job(job_id: UUID, jobs: JobsDep) -> Job:
    raise ApiError(503, "runner_unavailable", "Job runner is not installed")


@router.post("", response_model=Job, status_code=202)
async def create_job(request: JobRequest, jobs: JobsDep) -> Job:
    raise ApiError(503, "runner_unavailable", "Job runner is not installed")


@router.post("/{job_id}/cancel", response_model=Job)
async def cancel_job(job_id: UUID, jobs: JobsDep) -> Job:
    raise ApiError(503, "runner_unavailable", "Job runner is not installed")
