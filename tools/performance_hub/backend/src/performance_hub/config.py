from ipaddress import ip_address
from pathlib import Path
from typing import Literal
from urllib.parse import urlsplit

from pydantic import Field, field_validator, model_validator
from pydantic_settings import BaseSettings, SettingsConfigDict


class Settings(BaseSettings):
    model_config = SettingsConfigDict(
        env_prefix="PERFORMANCE_HUB_",
        env_file=".env",
        env_file_encoding="utf-8",
        frozen=True,
    )

    host: str = "127.0.0.1"
    port: int = Field(default=8000, ge=1, le=65535)
    repository_root: Path
    data_root: Path
    storage_probe: Path | None = None
    native_import: Path | None = None
    job_timeout_seconds: float = Field(default=900, gt=0, le=86400)

    allowed_hosts: tuple[str, ...] = ("localhost", "127.0.0.1")
    allowed_origins: tuple[str, ...] = ()
    max_request_size: int = Field(default=1024 * 1024, gt=0, le=16 * 1024 * 1024)
    request_body_timeout_seconds: float = Field(default=5, gt=0, le=60)
    max_active_requests: int = Field(default=64, ge=1, le=256)
    heartbeat_seconds: float = Field(default=15, gt=0, le=60)
    max_event_clients: int = Field(default=16, ge=1, le=128)
    log_level: Literal["debug", "info", "warning", "error", "critical"] = "info"

    @field_validator("host")
    @classmethod
    def validate_host(cls, value: str) -> str:
        # Remote operation is not part of the local host-tool contract.
        if not ip_address(value).is_loopback or ":" in value:
            raise ValueError("host must be an IPv4 loopback address")
        return value

    @field_validator("repository_root", "data_root", "storage_probe", "native_import")
    @classmethod
    def normalize_path(cls, value: Path | None) -> Path | None:
        return value.expanduser().resolve() if value is not None else None

    @field_validator("allowed_hosts")
    @classmethod
    def validate_allowed_hosts(cls, values: tuple[str, ...]) -> tuple[str, ...]:
        if not values or any(
            not value or any(char in value for char in "*/: @?#\\") for value in values
        ):
            raise ValueError("allowed_hosts must contain exact hostnames")
        return tuple(value.lower() for value in values)

    @field_validator("allowed_origins")
    @classmethod
    def validate_origins(cls, values: tuple[str, ...]) -> tuple[str, ...]:
        for value in values:
            parts = urlsplit(value)
            if (
                parts.scheme not in ("http", "https")
                or not parts.hostname
                or parts.username is not None
                or parts.password is not None
                or parts.path
                or parts.query
                or parts.fragment
                or "*" in value
                or value != f"{parts.scheme}://{parts.netloc}"
            ):
                raise ValueError("allowed_origins must contain exact HTTP origins")
            _ = parts.port
        return values

    @model_validator(mode="after")
    def validate_roots(self) -> "Settings":
        if self.repository_root.is_relative_to(self.data_root):
            raise ValueError("data_root must not contain repository_root")
        if self.host not in self.allowed_hosts:
            raise ValueError("allowed_hosts must include the bind address")
        return self
