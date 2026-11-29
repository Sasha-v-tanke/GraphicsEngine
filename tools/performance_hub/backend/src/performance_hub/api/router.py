from fastapi import APIRouter

from performance_hub.api.routes.jobs import router as jobs_router

api_router = APIRouter(prefix="/api/v1")
api_router.include_router(jobs_router)
