from fastapi import FastAPI

from performance_hub.api.router import api_router
from performance_hub.api.routes.health import router as health_router
from performance_hub.config import Settings
from performance_hub.lifespan import lifespan


def create_app(settings: Settings | None = None) -> FastAPI:
    if settings is None:
        settings = Settings()

    app = FastAPI(
        title="GraphicsEngine Performance Hub",
        version="0.1.0",
        lifespan=lifespan,
    )

    app.state.settings = settings

    app.include_router(health_router)
    app.include_router(api_router)

    return app
