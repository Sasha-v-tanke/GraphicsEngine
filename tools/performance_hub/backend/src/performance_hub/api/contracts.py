from datetime import datetime
from typing import Generic, Literal, TypeVar
from uuid import UUID

from pydantic import AwareDatetime, BaseModel, ConfigDict, Field

T = TypeVar("T")
JobStatus = Literal[
    "queued", "preparing", "building", "running", "importing", "completed",
    "failed", "cancelled", "interrupted", "unsupported",
]


class ErrorDetail(BaseModel):
    code: str
    message: str


class ErrorResponse(BaseModel):
    error: ErrorDetail


class Job(BaseModel):
    id: UUID
    status: JobStatus
    created_at: AwareDatetime


class Page(BaseModel, Generic[T]):
    items: list[T]
    offset: int = Field(ge=0)
    limit: int = Field(ge=1, le=100)
    total: int = Field(ge=0)


class JobsPage(Page[Job]):
    available: bool


class JobRequest(BaseModel):
    model_config = ConfigDict(extra="forbid")
    preset_id: UUID
    revision: int = Field(ge=1)


class JobEvent(BaseModel):
    type: Literal["refresh"]
    timestamp: datetime
    available: bool


ERROR_RESPONSES = {
    code: {"model": ErrorResponse}
    for code in (400, 403, 404, 405, 413, 422, 500, 503)
}
