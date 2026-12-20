from datetime import UTC, datetime
from typing import Generic, Literal, TypeVar
from uuid import UUID

from pydantic import AwareDatetime, BaseModel, ConfigDict, Field, field_validator

from performance_hub.application.jobs import JobKind, JobStatus

T = TypeVar("T")


class ErrorDetail(BaseModel):
    code: str
    message: str


class ErrorResponse(BaseModel):
    error: ErrorDetail


class JobFailure(BaseModel):
    step: Literal["configure", "build", "execution", "import"]
    message: str


class Job(BaseModel):
    id: UUID
    status: JobStatus
    created_at: AwareDatetime
    run_id: UUID | None = None
    kind: JobKind = "measurement"
    build_profile: str | None = None
    preset_id: UUID | None = None
    revision: int | None = Field(default=None, ge=1)
    failure: JobFailure | None = None

    @field_validator("created_at")
    @classmethod
    def normalize_timestamp(cls, value: datetime) -> datetime:
        return value.astimezone(UTC)


class Page(BaseModel, Generic[T]):
    items: list[T]
    offset: int = Field(ge=0)
    limit: int = Field(ge=1, le=100)
    total: int = Field(ge=0)


class JobsPage(Page[Job]):
    available: bool


class BuildRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")
    build_profile: str = Field(min_length=1, max_length=120)


class JobRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")
    preset_id: UUID
    revision: int = Field(ge=1)


class JobEvent(BaseModel):
    type: Literal["refresh"]
    timestamp: AwareDatetime
    available: bool


LogSource = Literal["configure", "build", "benchmark"]
LogStream = Literal["stdout", "stderr"]
TerminalJobStatus = Literal["completed", "failed", "cancelled", "interrupted", "unsupported"]


class JobLogReset(BaseModel):
    type: Literal["log_reset"] = "log_reset"
    job_id: UUID
    reason: Literal["reconnect", "window_exceeded", "source_reset"]
    source: LogSource | None = None
    stream: LogStream | None = None
    offset: int | None = Field(default=None, ge=0)


class JobLog(BaseModel):
    type: Literal["log"] = "log"
    job_id: UUID
    source: LogSource
    stream: LogStream
    offset: int = Field(ge=0)
    next_offset: int = Field(ge=1)
    text: str


class JobLogEnd(BaseModel):
    type: Literal["log_end"] = "log_end"
    job_id: UUID
    status: TerminalJobStatus
    skipped: bool


ERROR_RESPONSES = {
    code: {"model": ErrorResponse}
    for code in (400, 403, 404, 405, 408, 409, 413, 422, 428, 500, 503)
}
