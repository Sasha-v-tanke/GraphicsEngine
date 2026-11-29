from urllib.parse import urlsplit

from starlette.datastructures import Headers
from starlette.types import ASGIApp, Message, Receive, Scope, Send

from performance_hub.api.errors import error_response
from performance_hub.config import Settings


class LocalSecurityMiddleware:
    """Reject untrusted browser requests before routing; bound actual body bytes."""

    def __init__(self, app: ASGIApp, settings: Settings) -> None:
        self.app = app
        self.settings = settings

    async def __call__(self, scope: Scope, receive: Receive, send: Send) -> None:
        if scope["type"] != "http":
            await self.app(scope, receive, send)
            return
        headers = Headers(scope=scope)
        hosts = headers.getlist("host")
        if len(hosts) != 1:
            await error_response(400, "invalid_host", "Invalid Host")(scope, receive, send)
            return
        host = hosts[0]
        try:
            parsed = urlsplit("//" + host)
            valid_host = (
                parsed.hostname in self.settings.allowed_hosts
                and parsed.username is None
                and parsed.password is None
                and not parsed.path
                and not parsed.query
                and not parsed.fragment
                and (parsed.port is None or 1 <= parsed.port <= 65535)
                and host.lower() == (
                    parsed.hostname
                    + (f":{parsed.port}" if parsed.port is not None else "")
                )
            )
        except ValueError:
            valid_host = False
        if not valid_host:
            await error_response(400, "invalid_host", "Invalid Host")(scope, receive, send)
            return
        origins = headers.getlist("origin")
        same_origin = f'{scope["scheme"]}://{host}'
        if len(origins) > 1 or (
            origins and origins[0] != same_origin
            and origins[0] not in self.settings.allowed_origins
        ):
            await error_response(403, "invalid_origin", "Origin not allowed")(scope, receive, send)
            return

        lengths = headers.getlist("content-length")
        if lengths:
            try:
                if len(lengths) != 1 or not lengths[0].isascii() or not lengths[0].isdigit():
                    raise ValueError
                length = int(lengths[0])
            except ValueError:
                await error_response(400, "invalid_length", "Invalid Content-Length")(
                    scope, receive, send
                )
                return
            if length > self.settings.max_request_size:
                await error_response(413, "body_too_large", "Request body too large")(
                    scope, receive, send
                )
                return

        # Read before calling handlers so a chunked body cannot bypass the limit.
        body = bytearray()
        while True:
            message = await receive()
            if message["type"] == "http.disconnect":
                return
            chunk = message.get("body", b"")
            if len(body) + len(chunk) > self.settings.max_request_size:
                await error_response(413, "body_too_large", "Request body too large")(
                    scope, receive, send
                )
                return
            body.extend(chunk)
            if not message.get("more_body", False):
                break

        delivered = False

        async def bounded_receive() -> Message:
            nonlocal delivered
            if not delivered:
                delivered = True
                return {"type": "http.request", "body": bytes(body), "more_body": False}
            return await receive()

        await self.app(scope, bounded_receive, send)
