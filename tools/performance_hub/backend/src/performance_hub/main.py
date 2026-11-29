from fastapi import FastAPI
from starlette.middleware.cors import CORSMiddleware

from performance_hub.api.contracts import ERROR_RESPONSES
from performance_hub.api.errors import install_error_handlers
from performance_hub.api.router import api_router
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
    app.add_middleware(
        CORSMiddleware,
        allow_origins=list(settings.allowed_origins),
        allow_methods=["GET", "POST"],
        allow_headers=["Content-Type", "Last-Event-ID"],
    )
    app.add_middleware(LocalSecurityMiddleware, settings=settings)
    app.include_router(health_router)
    app.include_router(api_router)
    return app
