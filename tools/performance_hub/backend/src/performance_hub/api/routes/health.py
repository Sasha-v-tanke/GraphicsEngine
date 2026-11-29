from typing import Literal

from fastapi import APIRouter
from pydantic import BaseModel

from performance_hub.api.dependencies import StorageDep

router = APIRouter(tags=["Health"])


class HealthResponse(BaseModel):
    status: Literal["ok", "degraded"]
    version: str = "0.1.0"
    detail: str


@router.get("/health", response_model=HealthResponse)
def get_health(storage: StorageDep) -> HealthResponse:
    if storage.healthy():
        return HealthResponse(status="ok", detail="Storage available")
    return HealthResponse(status="degraded", detail="Storage unavailable")
