from socket import socket

import uvicorn
from fastapi import FastAPI

from performance_hub.config import Settings
from performance_hub.main import create_app


class LocalServer(uvicorn.Server):
    """Stop live event streams before Uvicorn drains active requests."""

    def __init__(self, app: FastAPI, settings: Settings) -> None:
        self._app = app
        super().__init__(
            uvicorn.Config(
                app,
                host=settings.host,
                port=settings.port,
                log_level=settings.log_level,
                proxy_headers=False,
                timeout_graceful_shutdown=5,
            )
        )

    async def shutdown(self, sockets: list[socket] | None = None) -> None:
        jobs = getattr(self._app.state, "jobs", None)
        if jobs is not None:
            jobs.close()
        await super().shutdown(sockets=sockets)


def create_server(settings: Settings) -> LocalServer:
    return LocalServer(create_app(settings), settings)
