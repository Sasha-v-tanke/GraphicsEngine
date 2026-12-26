from fastapi import FastAPI
from fastapi.responses import FileResponse
from fastapi.staticfiles import StaticFiles

from performance_hub.api.contracts import ERROR_RESPONSES
from performance_hub.api.errors import install_error_handlers
from performance_hub.api.router import api_router, api_v2_router
from performance_hub.api.routes.health import router as health_router
from performance_hub.api.security import LocalSecurityMiddleware
from performance_hub.config import Settings
from performance_hub.lifespan import lifespan


def create_app(settings: Settings | None = None) -> FastAPI:
    if settings is None:
        settings = Settings()

    app = FastAPI(
        title="GraphicsEngine Performance Hub",
        version="0.1.0",
        lifespan=lifespan,
        responses=ERROR_RESPONSES,
    )
    app.state.settings = settings
    install_error_handlers(app)
    app.add_middleware(LocalSecurityMiddleware, settings=settings)
    app.include_router(health_router)
    app.include_router(api_router)
    app.include_router(api_v2_router)

    frontend = settings.repository_root / "tools" / "performance_hub" / "frontend" / "dist"
    if (frontend / "index.html").is_file():
        if (frontend / "assets").is_dir():
            app.mount("/assets", StaticFiles(directory=frontend / "assets"), name="frontend-assets")

        async def frontend_index() -> FileResponse:
            return FileResponse(frontend / "index.html")

        for path in (
            "/",
            "/status",
            "/benchmarks",
            "/run-presets",
            "/runs",
            "/compare",
            "/metrics",
            "/dashboards",
            "/profiler",
        ):
            app.add_api_route(path, frontend_index, methods=["GET"], include_in_schema=False)
    return app
