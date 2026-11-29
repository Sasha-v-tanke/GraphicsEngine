from urllib.parse import urlsplit

from starlette.datastructures import Headers, MutableHeaders
from starlette.responses import Response
from starlette.types import ASGIApp, Message, Receive, Scope, Send

from performance_hub.api.errors import error_response
from performance_hub.config import Settings


class LocalSecurityMiddleware:
    """Validate local requests and bound actual body bytes before routing."""

    def __init__(self, app: ASGIApp, settings: Settings) -> None:
        self.app = app
        self.settings = settings

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        if scope["type"] != "http":
            await self.app(scope, receive, send)
            return
        headers = Headers(scope=scope)
        hosts = headers.getlist("host")
        if len(hosts) != 1 or not self._valid_host(hosts[0]):
            await error_response(400, "invalid_host", "Invalid Host")(scope, receive, send)
            return

        origins = headers.getlist("origin")
        same_origin = f"{scope['scheme']}://{hosts[0]}"
        if len(origins) > 1 or (
            origins
            and origins[0] != same_origin
            and origins[0] not in self.settings.allowed_origins
        ):
            await error_response(403, "invalid_origin", "Origin not allowed")(scope, receive, send)
            return

        async def cors_send(message: Message) -> None:
            if origins and message["type"] == "http.response.start":
                response_headers = MutableHeaders(scope=message)
                response_headers["Access-Control-Allow-Origin"] = origins[0]
                response_headers.add_vary_header("Origin")
            await send(message)

        length: int | None = None
        lengths = headers.getlist("content-length")
        if lengths:
            try:
                if len(lengths) != 1 or not lengths[0].isascii() or not lengths[0].isdigit():
                    raise ValueError
                length = int(lengths[0])
            except ValueError:
                await error_response(400, "invalid_length", "Invalid Content-Length")(
                    scope, receive, cors_send
                )
                return
            if length > self.settings.max_request_size:
                await error_response(413, "body_too_large", "Request body too large")(
                    scope, receive, cors_send
                )
                return

        body = bytearray()
        while True:
            message = await receive()
            if message["type"] == "http.disconnect":
                return
            chunk = message.get("body", b"")
            if len(body) + len(chunk) > self.settings.max_request_size:
                await error_response(413, "body_too_large", "Request body too large")(
                    scope, receive, cors_send
                )
                return
            body.extend(chunk)
            if not message.get("more_body", False):
                break

        if length is not None and len(body) != length:
            await error_response(400, "invalid_length", "Invalid Content-Length")(
                scope, receive, cors_send
            )
            return

        if scope["method"] == "OPTIONS" and "access-control-request-method" in headers:
            requested_headers = {
                name.strip().lower()
                for name in headers.get("access-control-request-headers", "").split(",")
                if name.strip()
            }
            if (
                not origins
                or headers["access-control-request-method"] not in ("GET", "POST")
                or not requested_headers <= {"content-type", "last-event-id", "accept"}
            ):
                await error_response(403, "invalid_preflight", "CORS preflight rejected")(
                    scope, receive, cors_send
                )
                return
            await Response(
                status_code=204,
                headers={
                    "Access-Control-Allow-Methods": "GET, POST",
                    "Access-Control-Allow-Headers": "Content-Type, Last-Event-ID, Accept",
                    "Access-Control-Max-Age": "600",
                },
            )(scope, receive, cors_send)
            return

        delivered = False

        async def bounded_receive() -> Message:
            nonlocal delivered
            if not delivered:
                delivered = True
                return {"type": "http.request", "body": bytes(body), "more_body": False}
            return await receive()

        await self.app(scope, bounded_receive, cors_send)

    def _valid_host(self, host: str) -> bool:
        try:
            parsed = urlsplit("//" + host)
            hostname = parsed.hostname
            port = parsed.port
            return (
                hostname is not None
                and hostname in self.settings.allowed_hosts
                and parsed.username is None
                and parsed.password is None
                and not parsed.path
                and not parsed.query
                and not parsed.fragment
                and (port is None or 1 <= port <= 65535)
                and host.lower() == hostname + (f":{port}" if port is not None else "")
            )
        except ValueError:
            return False
