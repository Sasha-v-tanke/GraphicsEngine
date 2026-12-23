"""Versioned presets and immutable resolved benchmark configurations."""

import asyncio
import json
import shutil
import sqlite3
import subprocess
import sys
from contextlib import closing
from pathlib import Path
from uuid import UUID, uuid4

from pydantic import BaseModel, ConfigDict, Field, TypeAdapter

from performance_hub.api.errors import ApiError
from performance_hub.application.jobs import JobsService

MAX_REVISION = (1 << 63) - 1


def validate_revision(revision: int) -> None:
    if (
        not isinstance(revision, int)
        or isinstance(revision, bool)
        or not 1 <= revision <= MAX_REVISION
    ):
        raise ApiError(422, "invalid_revision", "Revision must be a positive SQLite integer")


class MeasurementProfile(BaseModel):
    model_config = ConfigDict(extra="forbid")
    warmup_seconds: float = Field(default=0, ge=0, le=3600)
    repetitions: int = Field(default=1, ge=1, le=100)
    min_time_seconds: float = Field(default=0.1, gt=0, le=3600)
    flags: list[str] = Field(default_factory=list, max_length=4)


class PresetInput(BaseModel):
    model_config = ConfigDict(extra="forbid")
    name: str = Field(min_length=1, max_length=120)
    description: str = Field(default="", max_length=1000)
    tags: list[str] = Field(default_factory=list, max_length=20)
    cases: list[str] = Field(min_length=1, max_length=200)
    build_profile: str = Field(min_length=1, max_length=120)
    measurement: MeasurementProfile = Field(default_factory=MeasurementProfile)
    build_if_needed: bool = False
    workload: str | None = Field(default=None, max_length=120)


class Preset(PresetInput):
    preset_id: UUID
    revision: int


class PresetPage(BaseModel):
    items: list[Preset]
    offset: int
    limit: int
    total: int


class RunConfig(BaseModel):
    schema_version: int = 1
    preset_id: UUID
    revision: int
    build_profile: str
    cases: list[str]
    exact_filter: str
    catalog_version: str
    binary_fingerprint: str
    measurement: MeasurementProfile
    build_if_needed: bool
    workload: str | None


class PresetsService:
    def __init__(self, data_root: Path, repository_root: Path) -> None:
        self._database = data_root / "presets.sqlite3"
        self._repository_root = repository_root
        self._catalog = repository_root / "tools/performance_hub/benchmark_catalog.py"
        self._starter_presets = self._catalog.with_name("starter_presets.json")

    def start(self) -> None:
        if self._database.is_symlink():
            raise RuntimeError("Preset database must not be a symlink")
        with closing(self._connect()) as db:
            with db:
                db.execute("BEGIN IMMEDIATE")
                db.execute("CREATE TABLE IF NOT EXISTS preset_schema (version INTEGER NOT NULL)")
                row = db.execute("SELECT version FROM preset_schema").fetchone()
                if row is None:
                    db.execute("INSERT INTO preset_schema VALUES (1)")
                elif row[0] != 1:
                    raise RuntimeError("Unsupported preset database schema")
                db.execute(
                    "CREATE TABLE IF NOT EXISTS presets ("
                    "preset_id TEXT NOT NULL, revision INTEGER NOT NULL, payload TEXT NOT NULL, "
                    "snapshot TEXT, "
                    "deleted INTEGER NOT NULL DEFAULT 0, PRIMARY KEY (preset_id, revision))"
                )

                self._seed_starter_presets(db)

    def _seed_starter_presets(self, db: sqlite3.Connection) -> None:
        if (
            db.execute("SELECT 1 FROM presets LIMIT 1").fetchone()
            or not self._starter_presets.is_file()
        ):
            return
        values = TypeAdapter(list[PresetInput]).validate_json(self._starter_presets.read_bytes())
        presets = [Preset(**value.model_dump(), preset_id=uuid4(), revision=1) for value in values]
        db.executemany(
            "INSERT INTO presets VALUES (?, 1, ?, NULL, 0)",
            [(str(preset.preset_id), preset.model_dump_json()) for preset in presets],
        )

    def _connect(self) -> sqlite3.Connection:
        db = sqlite3.connect(self._database, timeout=5)
        db.row_factory = sqlite3.Row
        return db

    def _catalog_call(self, build_profile: str | None, cases: list[str]) -> dict:
        if not self._catalog.is_file():
            raise ApiError(503, "catalog_unavailable", "Benchmark catalog is unavailable")
        command = [
            sys.executable,
            str(self._catalog),
            "--repo",
            str(self._repository_root),
        ]
        if build_profile is None:
            command.append("--list-profiles")
        else:
            command.append("--build-preset=" + build_profile)
        for case in cases:
            command.extend(("--select", case))
        try:
            result = subprocess.run(command, capture_output=True, timeout=25, check=False)
        except (OSError, subprocess.TimeoutExpired) as error:
            raise ApiError(
                503, "catalog_unavailable", "Benchmark catalog is unavailable"
            ) from error
        if result.returncode != 0:
            raise ApiError(422, "invalid_selection", "Build profile or benchmark cases are invalid")
        if len(result.stdout) > 1024 * 1024:
            raise ApiError(503, "catalog_unavailable", "Benchmark catalog exceeds size limit")
        try:
            return json.loads(result.stdout)
        except (ValueError, UnicodeDecodeError) as error:
            raise ApiError(503, "catalog_unavailable", "Benchmark catalog is invalid") from error

    def build_profiles(self) -> list[dict]:
        profiles = self._catalog_call(None, [])["profiles"]
        items = []
        for profile in profiles:
            name = profile["buildPreset"]
            catalog = self.catalog(name)
            state = catalog["status"]["state"]
            supported = state in ("ready", "not_built", "stale")
            available = supported and shutil.which("cmake") is not None
            items.append(
                {
                    "id": name,
                    "supported": supported,
                    "build_available": available,
                    "diagnostic": None if available else "Build profile is unavailable",
                }
            )
        return items

    def catalog(self, build_profile: str) -> dict:
        return self._catalog_call(build_profile, [])

    def validate(self, value: PresetInput) -> RunConfig:
        if len(value.cases) != len(set(value.cases)) or any(
            not name.strip() for name in value.cases
        ):
            raise ApiError(
                422, "invalid_selection", "Benchmark cases must be distinct and nonempty"
            )
        if len(value.tags) != len(set(value.tags)) or any(not tag.strip() for tag in value.tags):
            raise ApiError(422, "invalid_tags", "Tags must be distinct and nonempty")
        if value.measurement.flags:
            raise ApiError(422, "unsupported_flags", "No additional benchmark flags are supported")
        if value.workload is not None:
            raise ApiError(422, "unsupported_workload", "Versioned workloads are not available")
        catalog = self._catalog_call(value.build_profile, value.cases)
        if catalog.get("status", {}).get("state") != "ready":
            raise ApiError(422, "catalog_not_ready", "Selected benchmark build is not ready")
        if not catalog.get("exactFilter") or not catalog.get("binary", {}).get("fingerprint"):
            raise ApiError(503, "catalog_unavailable", "Catalog selection is incomplete")
        return RunConfig(
            preset_id=UUID(int=0),
            revision=0,
            build_profile=value.build_profile,
            cases=value.cases,
            exact_filter=catalog["exactFilter"],
            catalog_version=catalog["catalogVersion"],
            binary_fingerprint=catalog["binary"]["fingerprint"],
            measurement=value.measurement,
            build_if_needed=value.build_if_needed,
            workload=value.workload,
        )

    @staticmethod
    def _decode(row: sqlite3.Row) -> Preset:
        return Preset.model_validate_json(row["payload"])

    @staticmethod
    def _latest(db: sqlite3.Connection, preset_id: UUID) -> sqlite3.Row:
        row = db.execute(
            "SELECT payload, revision, deleted FROM presets WHERE preset_id = ? "
            "ORDER BY revision DESC LIMIT 1",
            (str(preset_id),),
        ).fetchone()
        if row is None or row["deleted"]:
            raise ApiError(404, "preset_not_found", "Preset does not exist")
        return row

    def create(self, value: PresetInput) -> Preset:
        snapshot = self.validate(value)
        preset = Preset(**value.model_dump(), preset_id=uuid4(), revision=1)
        snapshot = snapshot.model_copy(update={"preset_id": preset.preset_id, "revision": 1})
        with closing(self._connect()) as db:
            with db:
                db.execute(
                    "INSERT INTO presets VALUES (?, ?, ?, ?, 0)",
                    (
                        str(preset.preset_id),
                        preset.revision,
                        preset.model_dump_json(),
                        snapshot.model_dump_json(),
                    ),
                )
        return preset

    def get(self, preset_id: UUID) -> Preset:
        with closing(self._connect()) as db:
            return self._decode(self._latest(db, preset_id))

    def list(self, offset: int, limit: int) -> PresetPage:
        with closing(self._connect()) as db:
            latest = (
                "FROM presets p JOIN (SELECT preset_id, MAX(revision) AS revision "
                "FROM presets GROUP BY preset_id) x ON p.preset_id=x.preset_id "
                "AND p.revision=x.revision WHERE p.deleted=0"
            )
            total = db.execute("SELECT COUNT(*) " + latest).fetchone()[0]
            rows = db.execute(
                "SELECT p.payload " + latest + " ORDER BY p.preset_id LIMIT ? OFFSET ?",
                (limit, offset),
            ).fetchall()
            return PresetPage(
                items=[self._decode(row) for row in rows], offset=offset, limit=limit, total=total
            )

    def update(self, preset_id: UUID, revision: int, value: PresetInput) -> Preset:
        validate_revision(revision)
        snapshot = self.validate(value)
        with closing(self._connect()) as db:
            with db:
                db.execute("BEGIN IMMEDIATE")
                current = self._latest(db, preset_id)
                if current["revision"] != revision:
                    raise ApiError(409, "revision_conflict", "Preset revision has changed")
                if revision == MAX_REVISION:
                    raise ApiError(422, "invalid_revision", "Preset revision cannot be incremented")
                updated = Preset(**value.model_dump(), preset_id=preset_id, revision=revision + 1)
                snapshot = snapshot.model_copy(
                    update={"preset_id": preset_id, "revision": revision + 1}
                )
                db.execute(
                    "INSERT INTO presets VALUES (?, ?, ?, ?, 0)",
                    (
                        str(preset_id),
                        updated.revision,
                        updated.model_dump_json(),
                        snapshot.model_dump_json(),
                    ),
                )
                return updated

    def delete(self, preset_id: UUID, revision: int) -> None:
        validate_revision(revision)
        with closing(self._connect()) as db:
            with db:
                db.execute("BEGIN IMMEDIATE")
                current = self._latest(db, preset_id)
                if current["revision"] != revision:
                    raise ApiError(409, "revision_conflict", "Preset revision has changed")
                if revision == MAX_REVISION:
                    raise ApiError(422, "invalid_revision", "Preset revision cannot be incremented")
                db.execute(
                    "INSERT INTO presets VALUES (?, ?, ?, NULL, 1)",
                    (str(preset_id), revision + 1, current["payload"]),
                )

    @staticmethod
    def _revision(db: sqlite3.Connection, preset_id: UUID, revision: int) -> sqlite3.Row:
        row = db.execute(
            "SELECT payload, snapshot, deleted FROM presets WHERE preset_id=? AND revision=?",
            (str(preset_id), revision),
        ).fetchone()
        if row is None or row["deleted"]:
            raise ApiError(404, "preset_revision_not_found", "Preset revision does not exist")
        return row

    def resolve(self, preset_id: UUID, revision: int) -> RunConfig:
        validate_revision(revision)
        with closing(self._connect()) as db:
            row = self._revision(db, preset_id, revision)
        if row["snapshot"] is None:
            raise ApiError(
                409, "starter_preset_unbound", "Starter preset requires a benchmark build"
            )
        return RunConfig.model_validate_json(row["snapshot"])

    def _bind_starter_preset(self, preset_id: UUID, revision: int) -> RunConfig:
        with closing(self._connect()) as db:
            row = self._revision(db, preset_id, revision)
            if row["snapshot"] is not None:
                return RunConfig.model_validate_json(row["snapshot"])

            value = self._decode(row)
            catalog = self.catalog(value.build_profile)
            if catalog["status"]["state"] != "ready":
                raise ApiError(422, "catalog_not_ready", "Build the benchmark profile first")
            snapshot = self.validate(value).model_copy(
                update={"preset_id": preset_id, "revision": revision}
            )
            # Commit the first resolved snapshot only; later readers reuse it.
            with db:
                db.execute(
                    "UPDATE presets SET snapshot=? "
                    "WHERE preset_id=? AND revision=? AND deleted=0 AND snapshot IS NULL",
                    (snapshot.model_dump_json(), str(preset_id), revision),
                )
            return self.resolve(preset_id, revision)

    async def resolve_for_run(self, preset_id: UUID, revision: int, jobs: JobsService) -> RunConfig:
        try:
            return await asyncio.to_thread(self.resolve, preset_id, revision)
        except ApiError as error:
            if error.code != "starter_preset_unbound":
                raise
        return await jobs.run_catalog_operation(
            lambda: self._bind_starter_preset(preset_id, revision)
        )
