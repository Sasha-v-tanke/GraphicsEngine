import logging
import socket
import threading
import time
from http.client import HTTPConnection

import pytest

from performance_hub.config import Settings
from performance_hub.server import LocalServer, create_server


def wait_for_start(server: LocalServer, thread: threading.Thread) -> None:
    deadline = time.monotonic() + 5
    while not server.started and thread.is_alive() and time.monotonic() < deadline:
        time.sleep(0.01)
    assert server.started


def test_real_server_shutdown_closes_active_sse(
    settings: Settings, caplog: pytest.LogCaptureFixture
) -> None:
    settings = settings.model_copy(update={"heartbeat_seconds": 60})
    server = create_server(settings)
    server.config.log_config = None
    caplog.set_level(logging.INFO)
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as listener:
        listener.bind(("127.0.0.1", 0))
        port = listener.getsockname()[1]
        thread = threading.Thread(target=server.run, kwargs={"sockets": [listener]}, daemon=True)
        thread.start()
        connection = HTTPConnection("127.0.0.1", port, timeout=3)
        try:
            wait_for_start(server, thread)
            connection.request("GET", "/api/v1/jobs/events")
            with connection.getresponse() as response:
                assert response.status == 200
                assert response.readline() == b"event: refresh\n"
                server.should_exit = True
                # A normal SSE close sends the terminating HTTP chunk, not a TCP abort.
                response.read()
            thread.join(timeout=3)
            assert not thread.is_alive()
            assert "Stopping Performance Hub backend" in caplog.text
            assert "timeout graceful shutdown exceeded" not in caplog.text.lower()
        finally:
            connection.close()
            server.should_exit = True
            thread.join(timeout=6)
