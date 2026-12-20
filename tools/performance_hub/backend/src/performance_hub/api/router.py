from fastapi import APIRouter

from performance_hub.api.routes.catalog import router as catalog_router
from performance_hub.api.routes.jobs import router as jobs_router
from performance_hub.api.routes.presets import router as presets_router
from performance_hub.api.routes.runs import router as runs_router

api_router = APIRouter(prefix="/api/v1")
api_router.include_router(catalog_router)
api_router.include_router(jobs_router)
api_router.include_router(presets_router)
api_router.include_router(runs_router)
