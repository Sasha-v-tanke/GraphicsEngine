import asyncio
from collections.abc import AsyncGenerator, Iterator
from contextlib import aclosing
from typing import Annotated, get_args
from uuid import UUID

from fastapi import APIRouter, Query
from starlette.requests import ClientDisconnect
from starlette.responses import StreamingResponse
from starlette.types import Message, Receive, Scope, Send

from performance_hub.api.contracts import (
    Job,
    JobEvent,
    JobLog,
    JobLogEnd,
    JobLogReset,
    JobRequest,
    JobsPage,
    TerminalJobStatus,
)
from performance_hub.api.dependencies import JobsDep
from performance_hub.api.errors import ApiError
from performance_hub.api.job_logs import FRAME_BYTES, POLL_SECONDS, SEND_SECONDS, JobLogTail
from performance_hub.application.jobs import JobKindFilter, JobSort, JobsService

router = APIRouter(prefix="/jobs", tags=["Jobs"])
_TERMINAL_STATUSES = get_args(TerminalJobStatus)


@router.get("", response_model=JobsPage)
async def list_jobs(
    jobs: JobsDep,
    offset: Annotated[int, Query(ge=0)] = 0,
    limit: Annotated[int, Query(ge=1, le=100)] = 50,
    sort: JobSort = "-created_at",
    kind: JobKindFilter = "measurement",
) -> JobsPage:
    snapshot = await jobs.list_jobs(offset, limit, sort, kind)
    return JobsPage(
        items=[Job.model_validate(record, from_attributes=True) for record in snapshot.items],
        total=snapshot.total,
        offset=offset,
        limit=limit,
        available=jobs.available,
    )


async def event_stream(jobs: JobsService) -> AsyncGenerator[str, None]:
    async for event in jobs.events():
        if event is None:
            yield ": heartbeat\n\n"
        else:
            payload = JobEvent(type="refresh", timestamp=event.timestamp, available=event.available)
            yield f"event: refresh\ndata: {payload.model_dump_json()}\n\n"


def log_frame(event: JobLog | JobLogReset | JobLogEnd) -> str:
    frame = f"event: {event.type}\ndata: {event.model_dump_json(exclude_none=True)}\n\n"
    # 4 KiB input plus the JSON envelope is bounded even after UTF-8 replacement
    # and escaping. Keep the frame limit enforced if that projection changes.
    if len(frame.encode("utf-8")) > FRAME_BYTES:
        assert isinstance(event, JobLog)
        return log_frame(event.model_copy(update={"text": "[frame omitted]"}))
    return frame


async def selected_events(
    jobs: JobsService, job_id: UUID, tail: JobLogTail
) -> AsyncGenerator[str, None]:
    async with aclosing(event_stream(jobs)) as refresh:
        yield await anext(refresh)
        yield log_frame(JobLogReset(job_id=job_id, reason="reconnect"))
        updates = asyncio.create_task(anext(refresh, None))
        frames: Iterator[JobLog | JobLogReset] = iter(())
        clock = asyncio.get_running_loop().time
        next_poll = clock()
        more = False
        terminal_status = None
        try:
            while True:
                if updates.done():
                    event = updates.result()
                    if event is None:
                        return
                    updates = asyncio.create_task(anext(refresh, None))
                    yield event

                frame = next(frames, None)
                if frame is not None:
                    yield log_frame(frame)
                    continue
                if terminal_status is not None and not more:
                    yield log_frame(
                        JobLogEnd(
                            job_id=job_id,
                            status=terminal_status,
                            skipped=tail.skipped,
                        )
                    )
                    return
                await asyncio.wait((updates,), timeout=max(0, next_poll - clock()))
                if updates.done() and updates.result() is None:
                    return
                if clock() < next_poll:
                    continue
                status = (await jobs.get_job(job_id)).status
                terminal_status = status if status in _TERMINAL_STATUSES else None
                events, more = await asyncio.to_thread(tail.read, terminal_status is not None)
                frames = iter(events)
                # Terminal files have no writers. Drain without a polling delay.
                next_poll = clock() + (0 if terminal_status is not None else POLL_SECONDS)
        finally:
            updates.cancel()
            await asyncio.gather(updates, return_exceptions=True)


class EventResponse(StreamingResponse):
    """Release the reserved slot even if the client disconnects before iteration."""

    def __init__(self, jobs: JobsService, stream: AsyncGenerator[str, None] | None = None) -> None:
        self._jobs = jobs
        self._stream = event_stream(jobs) if stream is None else stream
        super().__init__(
            self._stream,
            media_type="text/event-stream",
            headers={"Cache-Control": "no-cache", "X-Accel-Buffering": "no"},
        )

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        async def bounded_send(message: Message) -> None:
            try:
                async with asyncio.timeout(SEND_SECONDS):
                    await send(message)
            except TimeoutError as error:
                raise ClientDisconnect from error

        try:
            await super().__call__(scope, receive, bounded_send)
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
                    "x-log-event-schemas": {
                        "log_reset": JobLogReset.model_json_schema(),
                        "log": JobLog.model_json_schema(),
                        "log_end": JobLogEnd.model_json_schema(),
                    },
                }
            },
            "description": "Job refreshes and heartbeats. job_id adds bounded log resync and tail.",
        }
    },
    response_class=StreamingResponse,
)
async def job_events(
    jobs: JobsDep,
    job_id: Annotated[UUID | None, Query(description="Tail logs for this job.")] = None,
) -> StreamingResponse:
    tail = JobLogTail(await jobs.log_root(job_id), job_id) if job_id is not None else None
    if not jobs.reserve():
        raise ApiError(503, "events_unavailable", "Event subscriber limit reached")
    if tail is not None and job_id is not None:
        return EventResponse(jobs, selected_events(jobs, job_id, tail))
    return EventResponse(jobs)


@router.get("/{job_id}", response_model=Job)
async def get_job(job_id: UUID, jobs: JobsDep) -> Job:
    return Job.model_validate(await jobs.get_job(job_id), from_attributes=True)


@router.post("", response_model=Job, status_code=202)
async def create_job(request: JobRequest, jobs: JobsDep) -> Job:
    record = await jobs.create_job(request.preset_id, request.revision)
    return Job.model_validate(record, from_attributes=True)


@router.post("/{job_id}/cancel", response_model=Job)
async def cancel_job(job_id: UUID, jobs: JobsDep) -> Job:
    return Job.model_validate(await jobs.cancel_job(job_id), from_attributes=True)
