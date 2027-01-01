#include "tools/performance_hub/storage.h"
#include "tools/performance_hub/storage_internal.h"

#include <array>
#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sqlite3.h>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace ph = graphics_engine::performance_hub;

namespace {
int failures = 0;
#define CHECK(condition)                                                                                               \
    do {                                                                                                               \
        if (!(condition)) {                                                                                            \
            std::cerr << __FILE__ << ':' << __LINE__ << ": " #condition "\n";                                          \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (false)

std::vector<std::vector<std::string>> Rows(sqlite3* database, const char* query) {
    sqlite3_stmt* statement = nullptr;
    const auto prepared = sqlite3_prepare_v2(database, query, -1, &statement, nullptr);
    CHECK(prepared == SQLITE_OK);
    if (prepared != SQLITE_OK)
        return {};
    std::vector<std::vector<std::string>> rows;
    int step = SQLITE_DONE;
    while ((step = sqlite3_step(statement)) == SQLITE_ROW) {
        auto& row = rows.emplace_back();
        for (int column = 0; column < sqlite3_column_count(statement); ++column) {
            if (sqlite3_column_type(statement, column) == SQLITE_NULL) {
                row.emplace_back("<sql-null>");
            } else {
                const auto* value = sqlite3_column_text(statement, column);
                row.emplace_back(reinterpret_cast<const char*>(value),
                                 static_cast<std::size_t>(sqlite3_column_bytes(statement, column)));
            }
        }
    }
    CHECK(step == SQLITE_DONE);
    CHECK(sqlite3_finalize(statement) == SQLITE_OK);
    return rows;
}

std::filesystem::path TemporaryRoot() {
    const auto root = std::filesystem::temp_directory_path() / "graphics-engine-performance-hub-tests";
    std::error_code error;
    std::filesystem::remove_all(root, error);
    std::filesystem::create_directories(root, error);
    return root;
}

ph::RunDraft Draft() {
    return {.source = "local",
            .job_id = "job",
            .git_revision = "abc",
            .environment_fingerprint = "mac",
            .build_fingerprint = "debug",
            .run_config_json = "{\"repetitions\":3}"};
}

void CheckMetadata(const ph::Run& run) {
    const auto draft = Draft();
    CHECK(run.source == draft.source);
    CHECK(run.job_id == draft.job_id);
    CHECK(run.git_revision == draft.git_revision);
    CHECK(run.environment_fingerprint == draft.environment_fingerprint);
    CHECK(run.build_fingerprint == draft.build_fingerprint);
    CHECK(run.run_config_json == draft.run_config_json);
}

void PersistenceAndTerminalStates(const std::filesystem::path& root) {
    std::string first_id;
    {
        auto storage = ph::Storage::Open(root);
        CHECK(storage.has_value());
        auto first = storage->CreateStage(Draft());
        auto second = storage->CreateStage(Draft());
        CHECK(first.has_value());
        CHECK(second.has_value());
        CHECK(first->id != second->id);
        first_id = first->id;
        CheckMetadata(*first);
        const auto source = root / "report.json";
        {
            std::ofstream file(source);
            file << "{}";
        }
        const std::vector<ph::ArtifactInput> artifacts{
                {.source_file = source, .relative_path = "reports/report.json", .type = "benchmark-json"}};
        CHECK(storage->Complete(first->id, artifacts).has_value());
        auto completed = storage->Read(first->id);
        CHECK(completed.has_value());
        CHECK(completed->status == ph::RunStatus::completed);
        CheckMetadata(*completed);
        const auto downgrade =
                storage->FinalizeJobRun(first->id, ph::RunStatus::failed, "must not downgrade completed");
        CHECK(!downgrade.has_value());
        CHECK(std::filesystem::exists(root / "runs" / first->id / "reports/report.json"));
        CHECK(!storage->Complete(first->id, artifacts).has_value());
        CHECK(storage->Fail(second->id, "process crashed").has_value());
        auto failed = storage->Read(second->id);
        CHECK(failed.has_value());
        CHECK(failed->status == ph::RunStatus::failed);
        CHECK(failed->failure_reason == "process crashed");
    }
    auto reopened = ph::Storage::Open(root);
    CHECK(reopened.has_value());
    auto persisted = reopened->Read(first_id);
    CHECK(persisted.has_value());
    CHECK(persisted->status == ph::RunStatus::completed);
    CheckMetadata(*persisted);
    const auto page = reopened->List(10);
    CHECK(page.has_value());
    if (page)
        for (const auto& run: page->runs)
            CheckMetadata(run);
}

void PublishedArtifactIntegrity(const std::filesystem::path& root) {
    std::string run_id;
    const auto original = root / "original.json";
    {
        auto storage = ph::Storage::Open(root);
        CHECK(storage.has_value());
        if (!storage)
            return;
        auto staged = storage->CreateStage(Draft());
        CHECK(staged.has_value());
        if (!staged)
            return;
        run_id = staged->id;
        {
            std::ofstream file(original);
            file << "good";
        }
        CHECK(storage->Complete(run_id, {{.source_file = original, .relative_path = "report.json", .type = "json"}})
                      .has_value());
    }
    auto storage = ph::Storage::Open(root);
    CHECK(storage.has_value());
    if (!storage)
        return;
    CHECK(storage->Read(run_id).has_value());
    const auto published = root / "runs" / run_id / "report.json";
    // Same size but different bytes must fail the hash check after restart.
    {
        std::ofstream file(published);
        file << "evil";
    }
    auto changed = storage->Read(run_id);
    CHECK(!changed.has_value());
    if (!changed)
        CHECK(changed.error().code == ph::ErrorCode::artifact_corrupt);
    {
        std::ofstream file(published);
        file << "g";
    }
    auto truncated = storage->Read(run_id);
    CHECK(!truncated.has_value());
    if (!truncated)
        CHECK(truncated.error().code == ph::ErrorCode::artifact_corrupt);
    {
        std::ofstream file(published);
        file << "good";
    }
    CHECK(storage->Read(run_id).has_value());
    std::filesystem::remove(published);
    auto missing = storage->Read(run_id);
    CHECK(!missing.has_value());
    if (!missing)
        CHECK(missing.error().code == ph::ErrorCode::artifact_missing);
    // Integrity failures must neither alter the immutable record nor hide it from metadata history.
    const auto page = storage->List(10);
    CHECK(page.has_value());
    if (page) {
        CHECK(page->runs.size() == 1);
        if (!page->runs.empty())
            CHECK(page->runs.front().status == ph::RunStatus::completed);
    }
    {
        std::ofstream file(published);
        file << "good";
    }
    CHECK(storage->Read(run_id).has_value());
}

void RejectsUnsafeArtifacts(const std::filesystem::path& root) {
    auto storage = ph::Storage::Open(root);
    CHECK(storage.has_value());
    auto run = storage->CreateStage(Draft());
    CHECK(run.has_value());
    const auto source = root / "input.log";
    {
        std::ofstream file(source);
        file << "log";
    }
    CHECK(!storage->Complete(run->id, {{.source_file = source, .relative_path = "../escape.log", .type = "log"}})
                   .has_value());
    CHECK(!storage->Complete(run->id, {{.source_file = source, .relative_path = "a/../b", .type = "log"}}).has_value());
    CHECK(!storage->Complete(run->id, {{.source_file = root / "missing", .relative_path = "log.txt", .type = "log"}})
                   .has_value());
    CHECK(!storage->Complete(run->id,
                             {{.source_file = source, .relative_path = "report.json", .type = "log"},
                              {.source_file = source, .relative_path = "./report.json", .type = "log"}})
                   .has_value());
    auto unchanged = storage->Read(run->id);
    CHECK(unchanged.has_value());
    CHECK(unchanged->status == ph::RunStatus::staged);
}

void EnsuredJobRunIsIdempotentAndTerminal(const std::filesystem::path& root) {
    auto storage = ph::Storage::Open(root);
    CHECK(storage.has_value());
    if (!storage)
        return;
    auto draft = Draft();
    draft.source = "import";
    draft.job_id = "job-verified-001";
    draft.git_branch = "feature/provenance";
    draft.git_dirty = true;
    draft.tags_json = R"({"team":["graphics"]})";
    draft.build_profile = "benchmark";
    draft.preset_id = "11111111-1111-4111-8111-111111111111";
    draft.preset_revision = 7;
    draft.machine_name = "ci-host";
    draft.os = "Linux";
    draft.architecture = "x86_64";
    draft.compiler = "clang";
    draft.cpu = "test-cpu";
    draft.gpu = "test-gpu";
    draft.tags = {{" Team ", " graphics "}, {"team", "graphics"}};
    const std::string run_id = "run-stable-001";
    auto first = storage->EnsureJobRun(draft, draft.job_id, run_id);
    CHECK(first.has_value());
    if (!first)
        return;
    CHECK(first->id == run_id);
    CHECK(first->started_at_utc.empty());
    sqlite3* provenance_db = nullptr;
    CHECK(sqlite3_open((root / "performance-hub.sqlite3").c_str(), &provenance_db) == SQLITE_OK);
    sqlite3_stmt* provenance = nullptr;
    CHECK(sqlite3_prepare_v2(
                  provenance_db,
                  "SELECT git_branch,git_dirty,tags_json,build_profile,preset_id,preset_revision,machine_name,"
                  "os,architecture,compiler,cpu,gpu FROM runs WHERE run_id=?",
                  -1,
                  &provenance,
                  nullptr) == SQLITE_OK);
    CHECK(sqlite3_bind_text(provenance, 1, run_id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
    CHECK(sqlite3_step(provenance) == SQLITE_ROW);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(provenance, 0))) == "feature/provenance");
    CHECK(sqlite3_column_int(provenance, 1) == 1);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(provenance, 2))) == R"({"team":["graphics"]})");
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(provenance, 3))) == "benchmark");
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(provenance, 4))) == *draft.preset_id);
    CHECK(sqlite3_column_int(provenance, 5) == 7);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(provenance, 6))) == "ci-host");
    sqlite3_finalize(provenance);
    sqlite3_stmt* tag = nullptr;
    CHECK(sqlite3_prepare_v2(provenance_db, "SELECT key,value FROM run_tags WHERE run_id=?", -1, &tag, nullptr) ==
          SQLITE_OK);
    CHECK(sqlite3_bind_text(tag, 1, run_id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
    CHECK(sqlite3_step(tag) == SQLITE_ROW);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(tag, 0))) == "team");
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(tag, 1))) == "graphics");
    CHECK(sqlite3_step(tag) == SQLITE_DONE);
    sqlite3_finalize(tag);
    sqlite3_close(provenance_db);
    auto repeated = storage->EnsureJobRun(draft, draft.job_id, run_id);
    CHECK(repeated.has_value());
    if (repeated)
        CHECK(repeated->id == run_id);
    auto conflicting = draft;
    conflicting.run_config_json = "{\"repetitions\":9}";
    CHECK(!storage->EnsureJobRun(conflicting, draft.job_id, run_id).has_value());
    CHECK(storage->FinalizeJobRun(run_id, ph::RunStatus::interrupted, "backend stopped").has_value());
    auto terminal = storage->Read(run_id);
    CHECK(terminal.has_value());
    if (terminal) {
        CHECK(terminal->status == ph::RunStatus::interrupted);
        CHECK(terminal->ended_at_utc.has_value());
    }
    CHECK(storage->FinalizeJobRun(run_id, ph::RunStatus::interrupted, "backend stopped").has_value());
    CHECK(!storage->FinalizeJobRun(run_id, ph::RunStatus::interrupted, "different evidence").has_value());
    CHECK(!storage->FinalizeJobRun(run_id, ph::RunStatus::cancelled).has_value());
    CHECK(storage->EnsureJobRun(draft, draft.job_id, run_id).has_value());
    sqlite3* changed_tags_db = nullptr;
    CHECK(sqlite3_open((root / "performance-hub.sqlite3").c_str(), &changed_tags_db) == SQLITE_OK);
    CHECK(sqlite3_exec(changed_tags_db,
                       "DELETE FROM run_tags WHERE run_id='run-stable-001'",
                       nullptr,
                       nullptr,
                       nullptr) == SQLITE_OK);
    sqlite3_close(changed_tags_db);
    CHECK(!storage->EnsureJobRun(draft, draft.job_id, run_id).has_value());
    auto other_draft = draft;
    other_draft.job_id = "job-verified-002";
    other_draft.created_at_utc = "2026-12-27T10:00:00Z";
    other_draft.started_at_utc = "2026-12-27T10:01:00Z";
    auto other = storage->EnsureJobRun(other_draft, other_draft.job_id, "run-stable-002");
    CHECK(other.has_value());
    if (other) {
        auto observed = storage->Read(other->id);
        CHECK(observed.has_value());
        if (observed)
            CHECK(observed->started_at_utc == "2026-12-27T10:01:00Z");
        sqlite3* raw = nullptr;
        CHECK(sqlite3_open((root / "performance-hub.sqlite3").c_str(), &raw) == SQLITE_OK);
        sqlite3_stmt* statement = nullptr;
        CHECK(sqlite3_prepare_v2(raw, "SELECT created_at_utc FROM runs WHERE run_id=?", -1, &statement, nullptr) ==
              SQLITE_OK);
        CHECK(sqlite3_bind_text(statement, 1, "run-stable-002", -1, SQLITE_STATIC) == SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0))) == "2026-12-27T10:00:00Z");
        sqlite3_finalize(statement);
        sqlite3_close(raw);
        CHECK(storage->FinalizeJobRun(other->id, ph::RunStatus::cancelled).has_value());
    }
}

void CreatesOfflineStageWithNativeProvenanceAndTags(const std::filesystem::path& root) {
    auto storage = ph::Storage::Open(root);
    CHECK(storage.has_value());
    if (!storage)
        return;
    auto draft = Draft();
    draft.source = "import";
    draft.git_branch = "release";
    draft.git_dirty = false;
    draft.tags_json = R"({"host":["lab"]})";
    draft.tags = {{"host", "lab"}};
    draft.machine_name = "worker";
    draft.os = "Linux";
    draft.architecture = "aarch64";
    draft.compiler = "gcc";
    draft.cpu = "arm64";
    auto staged = storage->CreateStage(draft);
    CHECK(staged.has_value());
    if (!staged)
        return;
    sqlite3* database = nullptr;
    CHECK(sqlite3_open((root / "performance-hub.sqlite3").c_str(), &database) == SQLITE_OK);
    sqlite3_stmt* statement = nullptr;
    CHECK(sqlite3_prepare_v2(database,
                             "SELECT git_branch,git_dirty,tags_json,machine_name,os,architecture,compiler,cpu "
                             "FROM runs WHERE run_id=?",
                             -1,
                             &statement,
                             nullptr) == SQLITE_OK);
    CHECK(sqlite3_bind_text(statement, 1, staged->id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
    CHECK(sqlite3_step(statement) == SQLITE_ROW);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0))) == "release");
    CHECK(sqlite3_column_int(statement, 1) == 0);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 2))) == *draft.tags_json);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 3))) == "worker");
    sqlite3_finalize(statement);
    sqlite3_close(database);

    auto known_empty_draft = Draft();
    known_empty_draft.tags_json = "[]";
    auto known_empty = storage->CreateStage(known_empty_draft);
    CHECK(known_empty.has_value());
    if (known_empty) {
        sqlite3* empty_database = nullptr;
        const auto empty_open = sqlite3_open((root / "performance-hub.sqlite3").c_str(), &empty_database);
        CHECK(empty_open == SQLITE_OK);
        sqlite3_stmt* empty_statement = nullptr;
        CHECK(sqlite3_prepare_v2(empty_database,
                                 "SELECT tags_json FROM runs WHERE run_id=?",
                                 -1,
                                 &empty_statement,
                                 nullptr) == SQLITE_OK);
        const auto empty_bind = sqlite3_bind_text(empty_statement, 1, known_empty->id.c_str(), -1, SQLITE_TRANSIENT);
        CHECK(empty_bind == SQLITE_OK);
        CHECK(sqlite3_step(empty_statement) == SQLITE_ROW);
        const std::string empty_tags(reinterpret_cast<const char*>(sqlite3_column_text(empty_statement, 0)));
        CHECK(empty_tags == "[]");
        sqlite3_finalize(empty_statement);
        sqlite3_close(empty_database);
    }

    auto unknown_draft = Draft();
    auto unknown = storage->CreateStage(unknown_draft);
    CHECK(unknown.has_value());
    if (unknown) {
        sqlite3* unknown_database = nullptr;
        const auto unknown_open = sqlite3_open((root / "performance-hub.sqlite3").c_str(), &unknown_database);
        CHECK(unknown_open == SQLITE_OK);
        sqlite3_stmt* unknown_statement = nullptr;
        CHECK(sqlite3_prepare_v2(unknown_database,
                                 "SELECT tags_json IS NULL FROM runs WHERE run_id=?",
                                 -1,
                                 &unknown_statement,
                                 nullptr) == SQLITE_OK);
        const auto unknown_bind = sqlite3_bind_text(unknown_statement, 1, unknown->id.c_str(), -1, SQLITE_TRANSIENT);
        CHECK(unknown_bind == SQLITE_OK);
        CHECK(sqlite3_step(unknown_statement) == SQLITE_ROW);
        CHECK(sqlite3_column_int(unknown_statement, 0) == 1);
        sqlite3_finalize(unknown_statement);
        sqlite3_close(unknown_database);
    }
}

void ReconcilesOnlyCompletedLegacyImportWithExactSnapshot(const std::filesystem::path& root) {
    auto storage = ph::Storage::Open(root);
    CHECK(storage.has_value());
    if (!storage)
        return;
    auto draft = Draft();
    draft.source = "import";
    draft.job_id = "legacy-job-verified";
    draft.run_config_json = R"({"runner_snapshot":{"preset":"immutable"}})";
    auto staged = storage->CreateStage(draft);
    CHECK(staged.has_value());
    if (!staged)
        return;
    const auto source = root / "legacy-report.json";
    {
        std::ofstream file(source);
        file << "{}";
    }
    const std::vector<ph::ArtifactInput> artifacts{
            {.source_file = source, .relative_path = "reports/google-benchmark.json", .type = "benchmark-json"}};
    CHECK(storage->Complete(staged->id, artifacts).has_value());
    CHECK(storage->ReconcileJobRunLink(draft.job_id, staged->id, draft.run_config_json).has_value());
    CHECK(storage->ReconcileJobRunLink(draft.job_id, staged->id, draft.run_config_json).has_value());
    CHECK(!storage->ReconcileJobRunLink(draft.job_id, staged->id, "{}").has_value());
    CHECK(!storage->ReconcileJobRunLink("other-job", staged->id, draft.run_config_json).has_value());
}

void SetMigrationFailpoint(const char* phase) {
#ifdef _WIN32
    _putenv_s("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_MIGRATION_FAIL_AFTER", phase);
#else
    setenv("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_MIGRATION_FAIL_AFTER", phase, 1);
#endif
}

void ClearMigrationFailpoint() {
#ifdef _WIN32
    _putenv_s("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_MIGRATION_FAIL_AFTER", "");
#else
    unsetenv("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_MIGRATION_FAIL_AFTER");
#endif
}

void LegacyV1MigrationPreservesImportKeyAndRollsBack(const std::filesystem::path& root) {
    for (const auto* run_id: {"legacy-run", "legacy-staged", "legacy-failed"})
        std::filesystem::create_directories(root / "runs" / run_id);
    const auto artifact = root / "runs" / "legacy-run" / "legacy.txt";
    const auto staged_artifact = root / "runs" / "legacy-staged" / "legacy.txt";
    const auto failed_artifact = root / "runs" / "legacy-failed" / "legacy.txt";
    {
        std::ofstream file(artifact, std::ios::binary);
        file << "legacy-bytes";
    }
    {
        std::ofstream file(staged_artifact, std::ios::binary);
        file << "staged-bytes";
    }
    {
        std::ofstream file(failed_artifact, std::ios::binary);
        file << "failed-bytes";
    }
    sqlite3* raw = nullptr;
    const auto database = root / "performance-hub.sqlite3";
    CHECK(sqlite3_open(database.c_str(), &raw) == SQLITE_OK);
    const char* schema =
            "CREATE TABLE IF NOT EXISTS runs(run_id TEXT PRIMARY KEY, "
            "status TEXT NOT NULL CHECK(status IN ('staged','completed','failed')), source TEXT NOT NULL, "
            "started_at_utc TEXT NOT NULL, ended_at_utc TEXT, job_id TEXT NOT NULL, git_revision TEXT NOT NULL, "
            "environment_fingerprint TEXT NOT NULL, build_fingerprint TEXT NOT NULL, run_config_json TEXT NOT NULL, "
            "failure_reason TEXT); CREATE TABLE IF NOT EXISTS run_cases(run_id TEXT NOT NULL REFERENCES runs(run_id), "
            "case_key TEXT NOT NULL, outcome TEXT NOT NULL, PRIMARY KEY(run_id, case_key)); CREATE TABLE IF NOT EXISTS "
            "metric_descriptors(metric_id TEXT PRIMARY KEY, group_path TEXT NOT NULL, unit TEXT NOT NULL, optimization "
            "TEXT NOT NULL CHECK(optimization IN ('minimize','maximize','neutral')), allowed_aggregates TEXT NOT "
            "NULL); CREATE TABLE IF NOT EXISTS metric_samples(run_id TEXT NOT NULL, case_key TEXT NOT NULL, metric_id "
            "TEXT NOT NULL REFERENCES metric_descriptors(metric_id), repetition INTEGER NOT NULL CHECK(repetition >= "
            "0), value REAL NOT NULL, PRIMARY KEY(run_id, case_key, metric_id, repetition), FOREIGN KEY(run_id, "
            "case_key) REFERENCES run_cases(run_id, case_key)); CREATE TABLE IF NOT EXISTS metric_aggregates(run_id "
            "TEXT NOT NULL, case_key TEXT NOT NULL, metric_id TEXT NOT NULL REFERENCES metric_descriptors(metric_id), "
            "aggregate_name TEXT NOT NULL, value REAL NOT NULL, PRIMARY KEY(run_id, case_key, metric_id, "
            "aggregate_name), FOREIGN KEY(run_id, case_key) REFERENCES run_cases(run_id, case_key)); CREATE TABLE IF "
            "NOT EXISTS artifacts(run_id TEXT NOT NULL REFERENCES runs(run_id), relative_path TEXT NOT NULL, "
            "content_hash TEXT NOT NULL, byte_size INTEGER NOT NULL CHECK(byte_size >= 0), type TEXT NOT NULL, PRIMARY "
            "KEY(run_id, relative_path)); CREATE TABLE IF NOT EXISTS job_metadata(job_id TEXT PRIMARY KEY, "
            "metadata_json TEXT NOT NULL); CREATE INDEX IF NOT EXISTS runs_started_at_idx ON runs(started_at_utc DESC, "
            "run_id DESC); CREATE INDEX IF NOT EXISTS run_cases_lookup_idx ON run_cases(run_id, case_key); CREATE "
            "INDEX IF NOT EXISTS metric_samples_lookup_idx ON metric_samples(run_id, case_key, metric_id);";
    CHECK(sqlite3_exec(raw,
                       "CREATE TABLE schema_migrations(version INTEGER PRIMARY KEY, applied_at_utc TEXT NOT NULL);"
                       "INSERT INTO schema_migrations VALUES(1,'legacy');",
                       nullptr,
                       nullptr,
                       nullptr) == SQLITE_OK);
    CHECK(sqlite3_exec(raw, schema, nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_exec(
                  raw,
                  "INSERT INTO runs(run_id,status,source,started_at_utc,job_id,git_revision,environment_fingerprint,"
                  "build_fingerprint,run_config_json,failure_reason) VALUES("
                  "'legacy-run','completed','import','2026-01-02T03:04:05Z','sha256:legacy-digest','rev','env','build',"
                  "'{}',NULL);"
                  "INSERT INTO runs(run_id,status,source,started_at_utc,ended_at_utc,job_id,git_revision,"
                  "environment_fingerprint,build_fingerprint,run_config_json,failure_reason) VALUES("
                  "'legacy-staged','staged','runner','2026-01-03T03:04:05Z',NULL,'legacy-staged-job',"
                  "'staged-revision','staged-env','staged-build','{\"snapshot\":\"staged\"}',NULL);"
                  "INSERT INTO runs(run_id,status,source,started_at_utc,ended_at_utc,job_id,git_revision,"
                  "environment_fingerprint,build_fingerprint,run_config_json,failure_reason) VALUES("
                  "'legacy-failed','failed','runner','2026-01-04T03:04:05Z','2026-01-04T03:05:05Z',"
                  "'legacy-failed-job','failed-revision','failed-env','failed-build',"
                  "'{\"snapshot\":\"failed\"}','legacy failure reason');"
                  "INSERT INTO run_cases VALUES('legacy-run','[\"Scene\",\"cpu\"]','measured');"
                  "INSERT INTO run_cases VALUES('legacy-staged','[\"Stage\",\"cpu\"]','measured');"
                  "INSERT INTO run_cases VALUES('legacy-failed','[\"Failed\",\"cpu\"]','measured');"
                  "INSERT INTO metric_descriptors VALUES('frame_time','render','ns','minimize','mean');"
                  "INSERT INTO metric_samples VALUES('legacy-run','[\"Scene\",\"cpu\"]','frame_time',0,42);"
                  "INSERT INTO metric_samples VALUES('legacy-staged','[\"Stage\",\"cpu\"]','frame_time',1,17);"
                  "INSERT INTO metric_samples VALUES('legacy-failed','[\"Failed\",\"cpu\"]','frame_time',2,23);"
                  "INSERT INTO metric_aggregates VALUES('legacy-run','[\"Scene\",\"cpu\"]','frame_time','mean',42);"
                  "INSERT INTO metric_aggregates VALUES('legacy-staged','[\"Stage\",\"cpu\"]','frame_time','mean',17);"
                  "INSERT INTO metric_aggregates VALUES('legacy-failed','[\"Failed\",\"cpu\"]','frame_time','max',23);"
                  "INSERT INTO artifacts(run_id,relative_path,content_hash,byte_size,type) "
                  "VALUES('legacy-run','legacy.txt','fnv1a64:a0f6535582e853a0',12,'text');"
                  "INSERT INTO artifacts(run_id,relative_path,content_hash,byte_size,type) "
                  "VALUES('legacy-staged','legacy.txt','fnv1a64:staged',12,'text');"
                  "INSERT INTO artifacts(run_id,relative_path,content_hash,byte_size,type) "
                  "VALUES('legacy-failed','legacy.txt','fnv1a64:failed',12,'text');"
                  "INSERT INTO job_metadata VALUES('legacy-job','{\"state\":\"preserve\"}');"
                  "INSERT INTO job_metadata VALUES('legacy-staged-job','{\"state\":\"staged\"}');"
                  "INSERT INTO job_metadata VALUES('legacy-failed-job','{\"state\":\"failed\"}');",
                  nullptr,
                  nullptr,
                  nullptr) == SQLITE_OK);
    sqlite3_stmt* statement = nullptr;
    CHECK(sqlite3_prepare_v2(raw,
                             "SELECT sql FROM sqlite_master WHERE type='table' AND name='runs'",
                             -1,
                             &statement,
                             nullptr) == SQLITE_OK);
    CHECK(sqlite3_step(statement) == SQLITE_ROW);
    const std::string original_runs_schema(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0)));
    sqlite3_finalize(statement);
    CHECK(sqlite3_close(raw) == SQLITE_OK);

    const auto verify_legacy_data = [&] {
        sqlite3* verify_db = nullptr;
        CHECK(sqlite3_open(database.c_str(), &verify_db) == SQLITE_OK);
        const auto expect_rows = [&](const char* sql, const std::vector<std::string>& expected) {
            sqlite3_stmt* verify = nullptr;
            CHECK(sqlite3_prepare_v2(verify_db, sql, -1, &verify, nullptr) == SQLITE_OK);
            std::size_t index = 0;
            while (sqlite3_step(verify) == SQLITE_ROW) {
                CHECK(index < expected.size());
                const auto* value = sqlite3_column_text(verify, 0);
                CHECK(value != nullptr);
                if (value != nullptr && index < expected.size())
                    CHECK(std::string(reinterpret_cast<const char*>(value)) == expected[index]);
                ++index;
            }
            CHECK(index == expected.size());
            sqlite3_finalize(verify);
        };
        expect_rows("SELECT run_id||'|'||status||'|'||source||'|'||started_at_utc||'|'||"
                    "COALESCE(ended_at_utc,'NULL')||'|'||job_id||'|'||git_revision||'|'||"
                    "environment_fingerprint||'|'||build_fingerprint||'|'||run_config_json||'|'||"
                    "COALESCE(failure_reason,'NULL') FROM runs ORDER BY run_id",
                    {
                            "legacy-failed|failed|runner|2026-01-04T03:04:05Z|2026-01-04T03:05:05Z|"
                            "legacy-failed-job|failed-revision|failed-env|failed-build|"
                            R"({"snapshot":"failed"})"
                            "|legacy failure reason",
                            "legacy-run|completed|import|2026-01-02T03:04:05Z|NULL|sha256:legacy-digest|"
                            "rev|env|build|{}|NULL",
                            "legacy-staged|staged|runner|2026-01-03T03:04:05Z|NULL|legacy-staged-job|"
                            "staged-revision|staged-env|staged-build|"
                            R"({"snapshot":"staged"})"
                            "|NULL",
                    });
        expect_rows("SELECT run_id||'|'||case_key||'|'||outcome FROM run_cases ORDER BY run_id",
                    {
                            R"(legacy-failed|["Failed","cpu"]|measured)",
                            R"(legacy-run|["Scene","cpu"]|measured)",
                            R"(legacy-staged|["Stage","cpu"]|measured)",
                    });
        expect_rows("SELECT run_id||'|'||metric_id||'|'||repetition||'|'||value "
                    "FROM metric_samples ORDER BY run_id",
                    {
                            "legacy-failed|frame_time|2|23.0",
                            "legacy-run|frame_time|0|42.0",
                            "legacy-staged|frame_time|1|17.0",
                    });
        expect_rows("SELECT run_id||'|'||aggregate_name||'|'||value "
                    "FROM metric_aggregates ORDER BY run_id",
                    {
                            "legacy-failed|max|23.0",
                            "legacy-run|mean|42.0",
                            "legacy-staged|mean|17.0",
                    });
        expect_rows("SELECT run_id||'|'||relative_path||'|'||content_hash||'|'||byte_size||'|'||type "
                    "FROM artifacts ORDER BY run_id",
                    {
                            "legacy-failed|legacy.txt|fnv1a64:failed|12|text",
                            "legacy-run|legacy.txt|fnv1a64:a0f6535582e853a0|12|text",
                            "legacy-staged|legacy.txt|fnv1a64:staged|12|text",
                    });
        expect_rows("SELECT job_id||'|'||metadata_json FROM job_metadata ORDER BY job_id",
                    {
                            R"(legacy-failed-job|{"state":"failed"})",
                            R"(legacy-job|{"state":"preserve"})",
                            R"(legacy-staged-job|{"state":"staged"})",
                    });
        CHECK(sqlite3_close(verify_db) == SQLITE_OK);
    };
    verify_legacy_data();

    constexpr std::array phases{
            "replacement-table",
            "copy-legacy-rows",
            "replace-runs-table",
            "create-run-indexes",
            "create-tag-projection",
            "record-schema-version",
            "validate-schema",
            "v3-create-replacements",
            "v3-copy-rows",
            "v3-drop-old-tables",
            "v3-install-tables",
            "v3-restore-indexes",
            "v3-init-sequences",
            "v3-record-version",
            "v3-check-integrity",
            "v3-validate-schema",
    };
    for (const char* phase: phases) {
        SetMigrationFailpoint(phase);
        auto rejected = ph::Storage::Open(root);
        ClearMigrationFailpoint();
        CHECK(!rejected.has_value());
        for (const auto& [path, expected]: std::array{std::pair{artifact, std::string_view("legacy-bytes")},
                                                      std::pair{staged_artifact, std::string_view("staged-bytes")},
                                                      std::pair{failed_artifact, std::string_view("failed-bytes")}}) {
            CHECK(std::filesystem::exists(path));
            CHECK(std::filesystem::file_size(path) == expected.size());
            std::ifstream file(path, std::ios::binary);
            const std::string bytes((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            CHECK(bytes == expected);
        }
        CHECK(sqlite3_open(database.c_str(), &raw) == SQLITE_OK);
        CHECK(sqlite3_prepare_v2(raw,
                                 "SELECT version,applied_at_utc FROM schema_migrations ORDER BY version",
                                 -1,
                                 &statement,
                                 nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(sqlite3_column_int(statement, 0) == 1);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 1))) == "legacy");
        CHECK(sqlite3_step(statement) == SQLITE_DONE);
        sqlite3_finalize(statement);
        CHECK(sqlite3_prepare_v2(raw,
                                 "SELECT sql FROM sqlite_master WHERE type='table' AND name='runs'",
                                 -1,
                                 &statement,
                                 nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(original_runs_schema == reinterpret_cast<const char*>(sqlite3_column_text(statement, 0)));
        sqlite3_finalize(statement);
        CHECK(sqlite3_prepare_v2(raw,
                                 "SELECT "
                                 "(SELECT COUNT(*) FROM runs),"
                                 "(SELECT COUNT(*) FROM run_cases),"
                                 "(SELECT COUNT(*) FROM metric_samples),"
                                 "(SELECT COUNT(*) FROM metric_aggregates),"
                                 "(SELECT COUNT(*) FROM artifacts),"
                                 "(SELECT COUNT(*) FROM job_metadata),"
                                 "(SELECT COUNT(*) FROM sqlite_master WHERE name='runs_v2'),"
                                 "(SELECT COUNT(*) FROM sqlite_master WHERE name='run_tags'),"
                                 "(SELECT COUNT(*) FROM sqlite_master WHERE name IN ("
                                 "'runs_canonical_job_id_idx','runs_history_seq_idx','runs_status_source_idx',"
                                 "'runs_branch_revision_dirty_idx','runs_build_profile_idx','runs_preset_idx',"
                                 "'runs_machine_idx','run_tags_lookup_idx','run_tags_run_idx','run_cases_history_idx',"
                                 "'runs_started_at_asc_sort_idx','runs_started_at_desc_sort_idx',"
                                 "'runs_started_at_range_asc_idx','runs_started_at_range_desc_idx',"
                                 "'runs_ended_at_asc_sort_idx','runs_ended_at_desc_sort_idx',"
                                 "'runs_status_asc_sort_idx','runs_status_desc_sort_idx',"
                                 "'runs_source_asc_sort_idx','runs_source_desc_sort_idx',"
                                 "'runs_status_history_idx','runs_source_history_idx',"
                                 "'runs_git_branch_history_idx','runs_git_revision_history_idx',"
                                 "'runs_git_dirty_history_idx'))",
                                 -1,
                                 &statement,
                                 nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(sqlite3_column_int(statement, 0) == 3);
        CHECK(sqlite3_column_int(statement, 1) == 3);
        CHECK(sqlite3_column_int(statement, 2) == 3);
        CHECK(sqlite3_column_int(statement, 3) == 3);
        CHECK(sqlite3_column_int(statement, 4) == 3);
        CHECK(sqlite3_column_int(statement, 5) == 3);
        CHECK(sqlite3_column_int(statement, 6) == 0);
        CHECK(sqlite3_column_int(statement, 7) == 0);
        CHECK(sqlite3_column_int(statement, 8) == 0);
        sqlite3_finalize(statement);
        CHECK(sqlite3_prepare_v2(raw,
                                 "SELECT case_key,outcome FROM run_cases WHERE run_id='legacy-run'",
                                 -1,
                                 &statement,
                                 nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0))) == R"(["Scene","cpu"])");
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 1))) == "measured");
        sqlite3_finalize(statement);
        CHECK(sqlite3_prepare_v2(raw,
                                 "SELECT metric_id,repetition,value FROM metric_samples WHERE run_id='legacy-run'",
                                 -1,
                                 &statement,
                                 nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0))) == "frame_time");
        CHECK(sqlite3_column_int(statement, 1) == 0);
        CHECK(sqlite3_column_double(statement, 2) == 42);
        sqlite3_finalize(statement);
        CHECK(sqlite3_prepare_v2(raw,
                                 "SELECT aggregate_name,value FROM metric_aggregates WHERE run_id='legacy-run'",
                                 -1,
                                 &statement,
                                 nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0))) == "mean");
        CHECK(sqlite3_column_double(statement, 1) == 42);
        sqlite3_finalize(statement);
        CHECK(sqlite3_prepare_v2(raw,
                                 "SELECT metadata_json FROM job_metadata WHERE job_id='legacy-job'",
                                 -1,
                                 &statement,
                                 nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0))) ==
              R"({"state":"preserve"})");
        sqlite3_finalize(statement);
        CHECK(sqlite3_prepare_v2(raw,
                                 "SELECT job_id,status,started_at_utc FROM runs WHERE run_id='legacy-run'",
                                 -1,
                                 &statement,
                                 nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0))) == "sha256:legacy-digest");
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 1))) == "completed");
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 2))) == "2026-01-02T03:04:05Z");
        sqlite3_finalize(statement);
        CHECK(sqlite3_prepare_v2(raw,
                                 "SELECT content_hash,byte_size,type FROM artifacts WHERE run_id='legacy-run'",
                                 -1,
                                 &statement,
                                 nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0))) ==
              "fnv1a64:a0f6535582e853a0");
        CHECK(sqlite3_column_int(statement, 1) == 12);
        CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 2))) == "text");
        sqlite3_finalize(statement);
        CHECK(sqlite3_close(raw) == SQLITE_OK);
    }

    auto migrated = ph::Storage::Open(root);
    CHECK(migrated.has_value());
    CHECK(std::filesystem::exists(artifact));
    CHECK(std::filesystem::file_size(artifact) == 12);
    {
        std::ifstream file(artifact, std::ios::binary);
        CHECK(std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>()) == "legacy-bytes");
    }
    CHECK(sqlite3_open(database.c_str(), &raw) == SQLITE_OK);
    CHECK(Rows(raw,
               "SELECT run_id,relative_path,content_hash,byte_size,type FROM artifacts WHERE run_id='legacy-run'") ==
          (std::vector<std::vector<std::string>>{
                  {"legacy-run", "legacy.txt", "fnv1a64:a0f6535582e853a0", "12", "text"}}));
    CHECK(sqlite3_prepare_v2(
                  raw,
                  "SELECT "
                  "job_id,import_key,legacy_import_key,canonical_job_id,history_seq,started_at_utc,created_at_utc "
                  "FROM runs WHERE run_id='legacy-run'",
                  -1,
                  &statement,
                  nullptr) == SQLITE_OK);
    CHECK(sqlite3_step(statement) == SQLITE_ROW);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0))) == "sha256:legacy-digest");
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 1))) == "sha256:legacy-digest");
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 2))) == "sha256:legacy-digest");
    CHECK(sqlite3_column_type(statement, 3) == SQLITE_NULL);
    CHECK(sqlite3_column_int64(statement, 4) == 1);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 5))) == "2026-01-02T03:04:05Z");
    CHECK(sqlite3_column_type(statement, 6) == SQLITE_NULL);
    sqlite3_finalize(statement);
    CHECK(sqlite3_close(raw) == SQLITE_OK);

    CHECK(sqlite3_open(database.c_str(), &raw) == SQLITE_OK);
    const auto expected_runs = std::vector{
            std::vector<std::string>{"legacy-failed",
                                     "failed",
                                     "runner",
                                     "2026-01-04T03:04:05Z",
                                     "2026-01-04T03:05:05Z",
                                     "legacy-failed-job",
                                     "<sql-null>",
                                     "failed-revision",
                                     "<sql-null>",
                                     "<sql-null>",
                                     "<sql-null>",
                                     "failed-env",
                                     "failed-build",
                                     R"({"snapshot":"failed"})",
                                     "legacy failure reason",
                                     "<sql-null>",
                                     "3",
                                     "legacy-failed-job",
                                     "legacy-failed-job"},
            std::vector<std::string>{"legacy-staged",
                                     "staged",
                                     "runner",
                                     "2026-01-03T03:04:05Z",
                                     "<sql-null>",
                                     "legacy-staged-job",
                                     "<sql-null>",
                                     "staged-revision",
                                     "<sql-null>",
                                     "<sql-null>",
                                     "<sql-null>",
                                     "staged-env",
                                     "staged-build",
                                     R"({"snapshot":"staged"})",
                                     "<sql-null>",
                                     "<sql-null>",
                                     "2",
                                     "legacy-staged-job",
                                     "legacy-staged-job"},
    };
    CHECK(Rows(raw,
               "SELECT run_id,status,source,started_at_utc,ended_at_utc,job_id,canonical_job_id,git_revision,"
               "git_branch,git_dirty,tags_json,environment_fingerprint,build_fingerprint,run_config_json,"
               "failure_reason,created_at_utc,history_seq,import_key,legacy_import_key FROM runs "
               "WHERE run_id IN('legacy-staged','legacy-failed') ORDER BY run_id") == expected_runs);
    const auto expected_cases = std::vector{
            std::vector<std::string>{"legacy-failed", R"(["Failed","cpu"])", "measured"},
            std::vector<std::string>{"legacy-staged", R"(["Stage","cpu"])", "measured"},
    };
    CHECK(Rows(raw,
               "SELECT run_id,case_key,outcome FROM run_cases "
               "WHERE run_id IN('legacy-staged','legacy-failed') ORDER BY run_id") == expected_cases);
    const auto expected_descriptors =
            std::vector<std::vector<std::string>>{{"frame_time", "render", "ns", "minimize", "mean"}};
    CHECK(Rows(raw, "SELECT metric_id,group_path,unit,optimization,allowed_aggregates FROM metric_descriptors") ==
          expected_descriptors);
    const auto expected_samples = std::vector{
            std::vector<std::string>{"legacy-failed", R"(["Failed","cpu"])", "frame_time", "2", "23", "real"},
            std::vector<std::string>{"legacy-staged", R"(["Stage","cpu"])", "frame_time", "1", "17", "real"},
    };
    CHECK(Rows(raw,
               "SELECT run_id,case_key,metric_id,repetition,CAST(value AS INTEGER),typeof(value) "
               "FROM metric_samples WHERE run_id IN('legacy-staged','legacy-failed') ORDER BY run_id") ==
          expected_samples);
    const auto expected_aggregates = std::vector{
            std::vector<std::string>{"legacy-failed", R"(["Failed","cpu"])", "frame_time", "max", "23", "real"},
            std::vector<std::string>{"legacy-staged", R"(["Stage","cpu"])", "frame_time", "mean", "17", "real"},
    };
    CHECK(Rows(raw,
               "SELECT run_id,case_key,metric_id,aggregate_name,CAST(value AS INTEGER),typeof(value) "
               "FROM metric_aggregates WHERE run_id IN('legacy-staged','legacy-failed') ORDER BY run_id") ==
          expected_aggregates);
    const auto expected_artifacts = std::vector{
            std::vector<std::string>{"legacy-failed", "legacy.txt", "fnv1a64:failed", "12", "text"},
            std::vector<std::string>{"legacy-staged", "legacy.txt", "fnv1a64:staged", "12", "text"},
    };
    CHECK(Rows(raw,
               "SELECT run_id,relative_path,content_hash,byte_size,type FROM artifacts "
               "WHERE run_id IN('legacy-staged','legacy-failed') ORDER BY run_id") == expected_artifacts);
    const auto expected_metadata = std::vector{
            std::vector<std::string>{"legacy-failed-job", R"({"state":"failed"})"},
            std::vector<std::string>{"legacy-staged-job", R"({"state":"staged"})"},
    };
    CHECK(Rows(raw,
               "SELECT job_id,metadata_json FROM job_metadata "
               "WHERE job_id IN('legacy-staged-job','legacy-failed-job') ORDER BY job_id") == expected_metadata);
    // Open also recovers unpublished directories for noncompleted runs. Their
    // legacy rows survive migration, while the stale files are removed.
    CHECK(!std::filesystem::exists(staged_artifact));
    CHECK(!std::filesystem::exists(failed_artifact));
    constexpr std::array<std::pair<std::string_view, std::string_view>, 5> identity_columns{{
            {"run_cases", "case_row_id"},
            {"metric_descriptors", "descriptor_row_id"},
            {"metric_samples", "sample_row_id"},
            {"metric_aggregates", "aggregate_row_id"},
            {"artifacts", "artifact_row_id"},
    }};
    for (const auto& [table, column]: identity_columns) {
        const auto query = "SELECT COUNT(*),COUNT(DISTINCT " + std::string(column) + "),MIN(" + std::string(column) +
                           "),MAX(" + std::string(column) + ") FROM " + std::string(table);
        CHECK(sqlite3_prepare_v2(raw, query.c_str(), -1, &statement, nullptr) == SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(sqlite3_column_int(statement, 0) == sqlite3_column_int(statement, 1));
        CHECK(sqlite3_column_int(statement, 2) == 1);
        CHECK(sqlite3_column_int(statement, 3) == sqlite3_column_int(statement, 0));
        sqlite3_finalize(statement);
        CHECK(sqlite3_prepare_v2(raw, "SELECT seq FROM sqlite_sequence WHERE name=?", -1, &statement, nullptr) ==
              SQLITE_OK);
        CHECK(sqlite3_bind_text(statement, 1, table.data(), static_cast<int>(table.size()), SQLITE_TRANSIENT) ==
              SQLITE_OK);
        CHECK(sqlite3_step(statement) == SQLITE_ROW);
        CHECK(sqlite3_column_int(statement, 0) >= 1);
        sqlite3_finalize(statement);
    }
    CHECK(sqlite3_exec(raw, "VACUUM", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_exec(raw, "DELETE FROM artifacts WHERE artifact_row_id=3", nullptr, nullptr, nullptr) == SQLITE_OK);
    constexpr std::array identity_queries{
            "SELECT * FROM run_cases ORDER BY case_row_id",
            "SELECT * FROM metric_descriptors ORDER BY descriptor_row_id",
            "SELECT * FROM metric_samples ORDER BY sample_row_id",
            "SELECT * FROM metric_aggregates ORDER BY aggregate_row_id",
            "SELECT * FROM artifacts ORDER BY artifact_row_id",
    };
    std::array<std::vector<std::vector<std::string>>, identity_queries.size()> retained_rows;
    for (std::size_t index = 0; index < identity_queries.size(); ++index)
        retained_rows[index] = Rows(raw, identity_queries[index]);
    constexpr auto sequences = "SELECT name,seq FROM sqlite_sequence WHERE name IN "
                               "('run_cases','metric_descriptors','metric_samples','metric_aggregates','artifacts') "
                               "ORDER BY name";
    const auto retained_sequences = Rows(raw, sequences);
    CHECK(retained_sequences.size() == identity_queries.size());
    CHECK(Rows(raw, "SELECT artifact_row_id FROM artifacts WHERE artifact_row_id=3").empty());
    sqlite3* restored = nullptr;
    const auto restored_root = root / "backup-restore";
    std::filesystem::create_directories(restored_root);
    const auto restored_path = restored_root / "performance-hub.sqlite3";
    CHECK(sqlite3_open(restored_path.c_str(), &restored) == SQLITE_OK);
    sqlite3_backup* backup = sqlite3_backup_init(restored, "main", raw, "main");
    CHECK(backup != nullptr);
    CHECK(sqlite3_backup_step(backup, -1) == SQLITE_DONE);
    CHECK(sqlite3_backup_finish(backup) == SQLITE_OK);
    std::filesystem::copy(root / "runs", restored_root / "runs", std::filesystem::copy_options::recursive);
    CHECK(ph::Storage::Open(restored_root).has_value());
    CHECK(Rows(restored, sequences) == retained_sequences);
    for (std::size_t index = 0; index < identity_queries.size(); ++index)
        CHECK(Rows(restored, identity_queries[index]) == retained_rows[index]);
    constexpr std::array inserts{
            "INSERT INTO run_cases(run_id,case_key,outcome) VALUES('legacy-run','[\"Restored\",\"cpu\"]','measured')",
            "INSERT INTO metric_descriptors(metric_id,group_path,unit,optimization,allowed_aggregates) "
            "VALUES('restored-metric','render','ns','neutral','mean')",
            "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) "
            "VALUES('legacy-run','[\"Scene\",\"cpu\"]','frame_time',99,1)",
            "INSERT INTO metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) "
            "VALUES('legacy-run','[\"Scene\",\"cpu\"]','frame_time','restored',1)",
            "INSERT INTO artifacts(run_id,relative_path,content_hash,byte_size,type) "
            "VALUES('legacy-run','new.txt','fnv1a64:cbf29ce484222325',0,'text')",
    };
    constexpr std::array new_id_queries{
            "SELECT MAX(case_row_id) FROM run_cases",
            "SELECT MAX(descriptor_row_id) FROM metric_descriptors",
            "SELECT MAX(sample_row_id) FROM metric_samples",
            "SELECT MAX(aggregate_row_id) FROM metric_aggregates",
            "SELECT MAX(artifact_row_id) FROM artifacts",
    };
    constexpr std::array sequence_names{"run_cases",
                                        "metric_descriptors",
                                        "metric_samples",
                                        "metric_aggregates",
                                        "artifacts"};
    for (std::size_t index = 0; index < inserts.size(); ++index) {
        CHECK(sqlite3_exec(restored, inserts[index], nullptr, nullptr, nullptr) == SQLITE_OK);
        const auto new_id = std::stoll(Rows(restored, new_id_queries[index]).at(0).at(0));
        for (const auto& sequence: retained_sequences) {
            if (sequence.at(0) == sequence_names[index])
                CHECK(new_id > std::stoll(sequence.at(1)));
        }
    }
    CHECK(sqlite3_close(restored) == SQLITE_OK);
    CHECK(sqlite3_close(raw) == SQLITE_OK);
}

void ConcurrentJobRunOperationsAreIdempotentAndBounded(const std::filesystem::path& root) {
    auto initial = ph::Storage::Open(root);
    CHECK(initial.has_value());
    if (!initial)
        return;

    constexpr std::size_t worker_count = 8;
    std::barrier start(static_cast<std::ptrdiff_t>(worker_count));
    std::atomic<int> errors = 0;
    std::vector<std::thread> workers;
    workers.reserve(worker_count);
    const auto started = std::chrono::steady_clock::now();
    for (std::size_t index = 0; index < worker_count; ++index) {
        workers.emplace_back([&, index] {
            auto storage = ph::Storage::Open(root);
            if (!storage) {
                ++errors;
                start.arrive_and_wait();
                return;
            }
            start.arrive_and_wait();
            auto draft = Draft();
            draft.job_id = "job-shared";
            draft.run_config_json = R"({"immutable":"shared"})";
            auto ensured = storage->EnsureJobRun(draft, "job-shared", "run-shared");
            if (!ensured || ensured->id != "run-shared")
                ++errors;
            auto finalized = storage->FinalizeJobRun("run-shared", ph::RunStatus::failed, "same terminal outcome");
            if (!finalized)
                ++errors;

            auto distinct = Draft();
            distinct.job_id = "job-" + std::to_string(index);
            distinct.run_config_json = "{\"immutable\":\"" + distinct.job_id + "\"}";
            const std::string run_id = "run-" + std::to_string(index);
            auto distinct_run = storage->EnsureJobRun(distinct, distinct.job_id, run_id);
            if (!distinct_run || distinct_run->id != run_id) {
                ++errors;
                return;
            }
            const auto terminal = index % 3 == 0 ? ph::RunStatus::failed
                                : index % 3 == 1 ? ph::RunStatus::interrupted
                                                 : ph::RunStatus::cancelled;
            const auto reason = terminal == ph::RunStatus::failed ? "concurrent failure" : "";
            if (!storage->FinalizeJobRun(run_id, terminal, reason))
                ++errors;
        });
    }
    for (auto& worker: workers)
        worker.join();
    CHECK(errors.load() == 0);
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));

    auto conflict = Draft();
    conflict.job_id = "job-shared";
    conflict.run_config_json = R"({"immutable":"different"})";
    auto conflicting = initial->EnsureJobRun(conflict, "job-shared", "run-conflict");
    CHECK(!conflicting);
    CHECK(!initial->FinalizeJobRun("run-shared", ph::RunStatus::interrupted));

    auto legacy = Draft();
    legacy.source = "import";
    legacy.job_id = "legacy-shared";
    legacy.run_config_json = R"({"runner_snapshot":{"immutable":"legacy"}})";
    auto staged = initial->CreateStage(legacy);
    CHECK(staged.has_value());
    if (!staged)
        return;
    const auto source = root / "legacy-concurrent.txt";
    {
        std::ofstream file(source, std::ios::binary);
        file << "legacy";
    }
    const std::vector<ph::ArtifactInput> artifacts{
            {.source_file = source, .relative_path = "reports/legacy.txt", .type = "text"}};
    CHECK(initial->Complete(staged->id, artifacts).has_value());

    std::vector<std::string> distinct_legacy_runs;
    for (std::size_t index = 0; index < worker_count; ++index) {
        auto draft = Draft();
        draft.source = "import";
        draft.job_id = "legacy-job-" + std::to_string(index);
        draft.run_config_json = "{\"runner_snapshot\":{\"immutable\":\"" + draft.job_id + "\"}}";
        auto legacy_stage = initial->CreateStage(draft);
        CHECK(legacy_stage.has_value());
        if (!legacy_stage)
            return;
        CHECK(initial->Complete(legacy_stage->id, artifacts).has_value());
        distinct_legacy_runs.push_back(legacy_stage->id);
    }

    std::barrier reconcile_start(static_cast<std::ptrdiff_t>(worker_count));
    std::atomic<int> reconcile_errors = 0;
    workers.clear();
    const auto reconcile_started = std::chrono::steady_clock::now();
    for (std::size_t index = 0; index < worker_count; ++index) {
        workers.emplace_back([&, index] {
            auto storage = ph::Storage::Open(root);
            if (!storage) {
                ++reconcile_errors;
                reconcile_start.arrive_and_wait();
                return;
            }
            reconcile_start.arrive_and_wait();
            if (!storage->ReconcileJobRunLink(legacy.job_id, staged->id, legacy.run_config_json))
                ++reconcile_errors;
            const auto job_id = "legacy-job-" + std::to_string(index);
            const auto snapshot = "{\"runner_snapshot\":{\"immutable\":\"" + job_id + "\"}}";
            if (!storage->ReconcileJobRunLink(job_id, distinct_legacy_runs[index], snapshot))
                ++reconcile_errors;
        });
    }
    for (auto& worker: workers)
        worker.join();
    CHECK(reconcile_errors.load() == 0);
    CHECK(std::chrono::steady_clock::now() - reconcile_started < std::chrono::seconds(5));
    CHECK(!initial->ReconcileJobRunLink("legacy-other", staged->id, legacy.run_config_json));
    CHECK(!initial->ReconcileJobRunLink(legacy.job_id, staged->id, R"({"runner_snapshot":{"immutable":"different"}})"));

    sqlite3* database = nullptr;
    CHECK(sqlite3_open((root / "performance-hub.sqlite3").c_str(), &database) == SQLITE_OK);
    sqlite3_stmt* statement = nullptr;
    CHECK(sqlite3_prepare_v2(database,
                             "SELECT COUNT(*),MIN(status),MAX(status) FROM runs WHERE canonical_job_id='job-shared'",
                             -1,
                             &statement,
                             nullptr) == SQLITE_OK);
    CHECK(sqlite3_step(statement) == SQLITE_ROW);
    CHECK(sqlite3_column_int(statement, 0) == 1);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 1))) == "failed");
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 2))) == "failed");
    sqlite3_finalize(statement);
    CHECK(sqlite3_prepare_v2(database,
                             "SELECT COUNT(*) FROM runs WHERE canonical_job_id LIKE 'job-%'",
                             -1,
                             &statement,
                             nullptr) == SQLITE_OK);
    CHECK(sqlite3_step(statement) == SQLITE_ROW);
    CHECK(sqlite3_column_int(statement, 0) == static_cast<int>(worker_count + 1));
    sqlite3_finalize(statement);
    CHECK(sqlite3_prepare_v2(database,
                             "SELECT COUNT(*) FROM runs WHERE canonical_job_id LIKE 'legacy-job-%'",
                             -1,
                             &statement,
                             nullptr) == SQLITE_OK);
    CHECK(sqlite3_step(statement) == SQLITE_ROW);
    CHECK(sqlite3_column_int(statement, 0) == static_cast<int>(worker_count));
    sqlite3_finalize(statement);
    CHECK(sqlite3_prepare_v2(database, "SELECT canonical_job_id FROM runs WHERE run_id=?", -1, &statement, nullptr) ==
          SQLITE_OK);
    CHECK(sqlite3_bind_text(statement, 1, staged->id.c_str(), -1, SQLITE_TRANSIENT) == SQLITE_OK);
    CHECK(sqlite3_step(statement) == SQLITE_ROW);
    CHECK(std::string(reinterpret_cast<const char*>(sqlite3_column_text(statement, 0))) == legacy.job_id);
    sqlite3_finalize(statement);
    CHECK(sqlite3_close(database) == SQLITE_OK);
}

void OldSchemaMigrationAndForeignKeys(const std::filesystem::path& root) {
    std::error_code filesystem_error;
    std::filesystem::create_directories(root, filesystem_error);
    CHECK(!filesystem_error);
    const auto database = root / "performance-hub.sqlite3";
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(database.c_str(), &raw) == SQLITE_OK);
    CHECK(sqlite3_exec(raw,
                       "CREATE TABLE schema_migrations(version INTEGER PRIMARY KEY, applied_at_utc TEXT NOT NULL)",
                       nullptr,
                       nullptr,
                       nullptr) == SQLITE_OK);
    CHECK(sqlite3_exec(raw, "INSERT INTO schema_migrations VALUES(0, 'old')", nullptr, nullptr, nullptr) == SQLITE_OK);
    sqlite3_close(raw);
    auto storage = ph::Storage::Open(root);
    CHECK(storage.has_value());
    auto page = storage->List(10);
    CHECK(page.has_value());
    CHECK(page->runs.empty());
    CHECK(!storage->List(0).has_value());
    sqlite3* newer = nullptr;
    CHECK(sqlite3_open(database.c_str(), &newer) == SQLITE_OK);
    CHECK(sqlite3_exec(newer, "INSERT INTO schema_migrations VALUES(4, 'future')", nullptr, nullptr, nullptr) ==
          SQLITE_OK);
    sqlite3_close(newer);
    CHECK(!ph::Storage::Open(root).has_value());
}

void RecoversPublishedDirectoryAfterInterruptedCompletion(const std::filesystem::path& root) {
    std::string run_id;
    {
        auto storage = ph::Storage::Open(root);
        CHECK(storage.has_value());
        auto run = storage->CreateStage(Draft());
        CHECK(run.has_value());
        run_id = run->id;
        std::error_code error;
        std::filesystem::create_directories(root / "runs" / run_id, error);
        CHECK(!error);
    }
    auto recovered = ph::Storage::Open(root);
    CHECK(recovered.has_value());
    CHECK(!std::filesystem::exists(root / "runs" / run_id));
    const auto source = root / "result.log";
    {
        std::ofstream file(source);
        file << "result";
    }
    CHECK(recovered->Complete(run_id, {{.source_file = source, .relative_path = "result.log", .type = "log"}})
                  .has_value());
}

void RejectsIncompatibleLegacySchema(const std::filesystem::path& root) {
    std::filesystem::create_directories(root);
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open((root / "performance-hub.sqlite3").c_str(), &raw) == SQLITE_OK);
    CHECK(sqlite3_exec(raw,
                       "CREATE TABLE schema_migrations(version INTEGER PRIMARY KEY, applied_at_utc TEXT NOT NULL); "
                       "INSERT INTO schema_migrations VALUES(0, 'old'); CREATE TABLE runs(unrelated TEXT)",
                       nullptr,
                       nullptr,
                       nullptr) == SQLITE_OK);
    sqlite3_close(raw);
    CHECK(!ph::Storage::Open(root).has_value());
}

void RejectsCorruptedCurrentSchema(const std::filesystem::path& root) {
    std::filesystem::create_directories(root);
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open((root / "performance-hub.sqlite3").c_str(), &raw) == SQLITE_OK);
    CHECK(sqlite3_exec(raw,
                       "CREATE TABLE schema_migrations(version INTEGER PRIMARY KEY, applied_at_utc TEXT NOT NULL); "
                       "INSERT INTO schema_migrations VALUES(1, 'current')",
                       nullptr,
                       nullptr,
                       nullptr) == SQLITE_OK);
    sqlite3_close(raw);
    CHECK(!ph::Storage::Open(root).has_value());
}
void IntegrityAndErrors(const std::filesystem::path& root) {
    auto storage = ph::Storage::Open(root);
    CHECK(storage.has_value());
    if (!storage)
        return;
    auto run = storage->CreateStage(Draft());
    CHECK(run.has_value());
    if (!run)
        return;
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open((root / "performance-hub.sqlite3").c_str(), &raw) == SQLITE_OK);
    CHECK(sqlite3_exec(raw, "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr) == SQLITE_OK);
    auto page = storage->List(10);
    CHECK(!page.has_value());
    if (!page)
        CHECK(page.error().code == ph::ErrorCode::database);
    CHECK(sqlite3_exec(raw, "ROLLBACK", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(storage->List(10).has_value());
    CHECK(sqlite3_exec(
                  raw,
                  "CREATE TRIGGER fail_completion BEFORE UPDATE ON runs BEGIN SELECT RAISE(ABORT, 'injected'); END",
                  nullptr,
                  nullptr,
                  nullptr) == SQLITE_OK);
    CHECK(!storage->Complete(run->id, {}).has_value());
    CHECK(!std::filesystem::exists(root / "runs" / run->id));
    CHECK(storage->Read(run->id)->status == ph::RunStatus::staged);
    CHECK(sqlite3_exec(raw, "DROP TRIGGER fail_completion", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(storage->Complete(run->id, {}).has_value());
    CHECK(sqlite3_exec(raw, "DROP INDEX runs_started_at_idx", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(!ph::Storage::Open(root).has_value());
    CHECK(sqlite3_exec(raw,
                       "CREATE INDEX runs_started_at_idx ON runs(started_at_utc DESC,run_id DESC); DROP TABLE "
                       "artifacts; CREATE TABLE artifacts(run_id TEXT,relative_path TEXT,content_hash TEXT,byte_size "
                       "INTEGER,type TEXT)",
                       nullptr,
                       nullptr,
                       nullptr) == SQLITE_OK);
    CHECK(!ph::Storage::Open(root).has_value());
    sqlite3_close(raw);
}

void ConcurrentCompletion(const std::filesystem::path& root) {
    auto first = ph::Storage::Open(root);
    auto second = ph::Storage::Open(root);
    CHECK(first && second);
    if (!first || !second)
        return;
    auto run = first->CreateStage(Draft());
    CHECK(run.has_value());
    if (!run)
        return;
    std::barrier start(2);
    bool first_ok = false;
    bool second_ok = false;
    std::thread writer([&] {
        start.arrive_and_wait();
        first_ok = first->Complete(run->id, {}).has_value();
    });
    start.arrive_and_wait();
    second_ok = second->Complete(run->id, {}).has_value();
    writer.join();
    CHECK(first_ok != second_ok);
    CHECK(first->Read(run->id)->status == ph::RunStatus::completed);
    CHECK(std::filesystem::is_directory(root / "runs" / run->id));
}

void StreamingBoundsAndErrors() {
    std::istringstream growing(std::string(16385, 'x'));
    std::ostringstream output;
    CHECK(!ph::detail::CopyArtifactBytes(growing, output, 16384).has_value());
    CHECK(output.str().size() <= 16384);
    std::istringstream exact(std::string(16384, 'x'));
    std::ostringstream exact_output;
    auto copied = ph::detail::CopyArtifactBytes(exact, exact_output, 16384);
    CHECK(copied.has_value());
    if (copied)
        CHECK(copied->bytes == exact_output.str().size());
    std::istringstream broken("data");
    broken.setstate(std::ios::badbit);
    CHECK(!ph::detail::CopyArtifactBytes(broken, output, 16384).has_value());
    std::istringstream valid("data");
    std::ostringstream broken_output;
    broken_output.setstate(std::ios::badbit);
    CHECK(!ph::detail::CopyArtifactBytes(valid, broken_output, 16384).has_value());
}
void ExistingV2IdentityMigrationRollsBack(const std::filesystem::path& root) {
    {
        auto initial = ph::Storage::Open(root);
        CHECK(initial.has_value());
    }
    const auto database = root / "performance-hub.sqlite3";
    sqlite3* raw = nullptr;
    CHECK(sqlite3_open(database.c_str(), &raw) == SQLITE_OK);
    CHECK(sqlite3_exec(raw, "PRAGMA foreign_keys=OFF", nullptr, nullptr, nullptr) == SQLITE_OK);
    constexpr const char* downgrade = R"sql(
        BEGIN IMMEDIATE;
        DROP TABLE metric_samples; DROP TABLE metric_aggregates; DROP TABLE artifacts;
        DROP TABLE run_cases; DROP TABLE metric_descriptors;
        CREATE TABLE run_cases(run_id TEXT NOT NULL REFERENCES runs(run_id),case_key TEXT NOT NULL,
            outcome TEXT NOT NULL,PRIMARY KEY(run_id,case_key));
        CREATE TABLE metric_descriptors(metric_id TEXT PRIMARY KEY,group_path TEXT NOT NULL,unit TEXT NOT NULL,
            optimization TEXT NOT NULL CHECK(optimization IN ('minimize','maximize','neutral')),
            allowed_aggregates TEXT NOT NULL);
        CREATE TABLE metric_samples(run_id TEXT NOT NULL,case_key TEXT NOT NULL,
            metric_id TEXT NOT NULL REFERENCES metric_descriptors(metric_id),
            repetition INTEGER NOT NULL CHECK(repetition >= 0),value REAL NOT NULL,
            PRIMARY KEY(run_id,case_key,metric_id,repetition),
            FOREIGN KEY(run_id,case_key) REFERENCES run_cases(run_id,case_key));
        CREATE TABLE metric_aggregates(run_id TEXT NOT NULL,case_key TEXT NOT NULL,
            metric_id TEXT NOT NULL REFERENCES metric_descriptors(metric_id),
            aggregate_name TEXT NOT NULL,value REAL NOT NULL,
            PRIMARY KEY(run_id,case_key,metric_id,aggregate_name),
            FOREIGN KEY(run_id,case_key) REFERENCES run_cases(run_id,case_key));
        CREATE TABLE artifacts(run_id TEXT NOT NULL REFERENCES runs(run_id), relative_path TEXT NOT NULL,
            content_hash TEXT NOT NULL, byte_size INTEGER NOT NULL CHECK(byte_size >= 0), type TEXT NOT NULL,
            PRIMARY KEY(run_id, relative_path));
        CREATE INDEX run_cases_lookup_idx ON run_cases(run_id,case_key);
        CREATE INDEX run_cases_history_idx ON run_cases(run_id,case_key);
        CREATE INDEX metric_samples_lookup_idx ON metric_samples(run_id,case_key,metric_id);
        DELETE FROM schema_migrations WHERE version=3;
        INSERT INTO runs(run_id,status,source,started_at_utc,ended_at_utc,job_id,git_revision,
            environment_fingerprint,build_fingerprint,run_config_json,failure_reason,history_seq,
            git_branch,git_dirty,tags_json,build_profile,machine_name,created_at_utc)
            VALUES('aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa','failed','runner',
                '2026-02-04T03:04:05Z','2026-02-04T03:05:05Z','job-a','rev-a',
                'env-a','build-a','{"snapshot":"failed-v2"}','v2 failure',1,
                'main',1,'[]','benchmark','worker-a','2026-02-04T03:00:00Z');
        INSERT INTO runs(run_id,status,source,started_at_utc,job_id,git_revision,
            environment_fingerprint,build_fingerprint,run_config_json,history_seq,created_at_utc)
            VALUES('bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb','staged','runner',NULL,'job-b','rev-b',
                'env-b','build-b','{"snapshot":"staged-v2"}',2,'2026-02-05T03:00:00Z');
        INSERT INTO runs(run_id,status,source,started_at_utc,ended_at_utc,job_id,git_revision,
            environment_fingerprint,build_fingerprint,run_config_json,history_seq,created_at_utc)
            VALUES('cccccccc-cccc-4ccc-8ccc-cccccccccccc','completed','import',
                '2026-02-06T03:04:05Z','2026-02-06T03:05:05Z','job-c','rev-c',
                'env-c','build-c','{"snapshot":"completed-v2"}',3,'2026-02-06T03:00:00Z');
        INSERT INTO run_cases VALUES('aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa','["Scene","cpu"]','measured');
        INSERT INTO run_cases VALUES('bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb','["Scene","cpu"]','measured');
        INSERT INTO metric_descriptors VALUES('frame_time','render','ns','minimize','mean');
        INSERT INTO metric_samples VALUES('aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa','["Scene","cpu"]',
            'frame_time',0,42);
        INSERT INTO metric_samples VALUES('bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb','["Scene","cpu"]',
            'frame_time',1,17);
        INSERT INTO metric_aggregates VALUES('aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa','["Scene","cpu"]',
            'frame_time','mean',42);
        INSERT INTO metric_aggregates VALUES('bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb','["Scene","cpu"]',
            'frame_time','mean',17);
        INSERT INTO artifacts VALUES('aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa','report.txt',
            'fnv1a64:a41dbb7831756ebd',15,'text');
        INSERT INTO artifacts VALUES('bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb','report.txt',
            'fnv1a64:a48a7451fdfd09b4',15,'text');
        INSERT INTO artifacts VALUES('cccccccc-cccc-4ccc-8ccc-cccccccccccc','report.txt',
            'fnv1a64:53104e0c08f3992f',18,'text');
        COMMIT;
    )sql";
    CHECK(sqlite3_exec(raw, downgrade, nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_exec(raw, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr) == SQLITE_OK);
    CHECK(sqlite3_close(raw) == SQLITE_OK);
    const auto artifact = root / "runs" / "aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa" / "report.txt";
    const auto staged_artifact = root / "runs" / "bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb" / "report.txt";
    const auto completed_artifact = root / "runs" / "cccccccc-cccc-4ccc-8ccc-cccccccccccc" / "report.txt";
    std::filesystem::create_directories(artifact.parent_path());
    std::filesystem::create_directories(staged_artifact.parent_path());
    std::filesystem::create_directories(completed_artifact.parent_path());
    {
        std::ofstream file(artifact, std::ios::binary);
        file << "failed-v2-bytes";
    }
    {
        std::ofstream file(staged_artifact, std::ios::binary);
        file << "staged-v2-bytes";
    }
    {
        std::ofstream file(completed_artifact, std::ios::binary);
        file << "completed-v2-bytes";
    }
    const auto read_bytes = [&] {
        std::ifstream file(database, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
    };
    const auto before = read_bytes();
    constexpr std::array phases{"v3-create-replacements",
                                "v3-copy-rows",
                                "v3-drop-old-tables",
                                "v3-install-tables",
                                "v3-restore-indexes",
                                "v3-init-sequences",
                                "v3-record-version",
                                "v3-check-integrity",
                                "v3-validate-schema"};
    for (const char* phase: phases) {
        SetMigrationFailpoint(phase);
        CHECK(!ph::Storage::Open(root).has_value());
        ClearMigrationFailpoint();
        CHECK(read_bytes() == before);
        CHECK(std::filesystem::file_size(artifact) == 15);
        CHECK(std::filesystem::file_size(staged_artifact) == 15);
        CHECK(std::filesystem::file_size(completed_artifact) == 18);
        {
            std::ifstream file(artifact, std::ios::binary);
            CHECK(std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>()) ==
                  "failed-v2-bytes");
        }
        {
            std::ifstream file(staged_artifact, std::ios::binary);
            CHECK(std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>()) ==
                  "staged-v2-bytes");
        }
        {
            std::ifstream file(completed_artifact, std::ios::binary);
            CHECK(std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>()) ==
                  "completed-v2-bytes");
        }
    }
    auto migrated = ph::Storage::Open(root);
    CHECK(migrated.has_value());
    CHECK(sqlite3_open(database.c_str(), &raw) == SQLITE_OK);
    sqlite3_stmt* check = nullptr;
    CHECK(sqlite3_prepare_v2(raw,
                             "SELECT (SELECT MAX(version) FROM schema_migrations),"
                             "(SELECT COUNT(*) FROM run_cases),"
                             "(SELECT COUNT(*) FROM metric_samples),"
                             "(SELECT COUNT(*) FROM metric_aggregates),"
                             "(SELECT COUNT(*) FROM artifacts)",
                             -1,
                             &check,
                             nullptr) == SQLITE_OK);
    CHECK(sqlite3_step(check) == SQLITE_ROW);
    CHECK(sqlite3_column_int(check, 0) == 3);
    CHECK(sqlite3_column_int(check, 1) == 2);
    CHECK(sqlite3_column_int(check, 2) == 2);
    CHECK(sqlite3_column_int(check, 3) == 2);
    CHECK(sqlite3_column_int(check, 4) == 3);
    sqlite3_finalize(check);
    const auto expected_runs = std::vector{
            std::vector<std::string>{"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
                                     "failed",
                                     "runner",
                                     "2026-02-04T03:04:05Z",
                                     "2026-02-04T03:05:05Z",
                                     "job-a",
                                     "<sql-null>",
                                     "rev-a",
                                     "main",
                                     "1",
                                     "[]",
                                     "benchmark",
                                     "worker-a",
                                     "2026-02-04T03:00:00Z",
                                     "env-a",
                                     "build-a",
                                     R"({"snapshot":"failed-v2"})",
                                     "v2 failure",
                                     "1",
                                     "<sql-null>",
                                     "<sql-null>"},
            std::vector<std::string>{"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
                                     "staged",
                                     "runner",
                                     "<sql-null>",
                                     "<sql-null>",
                                     "job-b",
                                     "<sql-null>",
                                     "rev-b",
                                     "<sql-null>",
                                     "<sql-null>",
                                     "<sql-null>",
                                     "<sql-null>",
                                     "<sql-null>",
                                     "2026-02-05T03:00:00Z",
                                     "env-b",
                                     "build-b",
                                     R"({"snapshot":"staged-v2"})",
                                     "<sql-null>",
                                     "2",
                                     "<sql-null>",
                                     "<sql-null>"},
    };
    CHECK(Rows(raw,
               "SELECT run_id,status,source,started_at_utc,ended_at_utc,job_id,canonical_job_id,git_revision,"
               "git_branch,git_dirty,tags_json,build_profile,machine_name,created_at_utc,"
               "environment_fingerprint,build_fingerprint,run_config_json,failure_reason,history_seq,"
               "import_key,legacy_import_key FROM runs WHERE run_id IN("
               "'aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa','bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb') ORDER BY run_id") ==
          expected_runs);
    const auto expected_cases = std::vector{
            std::vector<std::string>{"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa", R"(["Scene","cpu"])", "measured"},
            std::vector<std::string>{"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb", R"(["Scene","cpu"])", "measured"},
    };
    CHECK(Rows(raw, "SELECT run_id,case_key,outcome FROM run_cases ORDER BY run_id") == expected_cases);
    const auto expected_descriptor =
            std::vector<std::vector<std::string>>{{"frame_time", "render", "ns", "minimize", "mean"}};
    CHECK(Rows(raw, "SELECT metric_id,group_path,unit,optimization,allowed_aggregates FROM metric_descriptors") ==
          expected_descriptor);
    const auto expected_samples = std::vector{
            std::vector<std::string>{"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
                                     R"(["Scene","cpu"])",
                                     "frame_time",
                                     "0",
                                     "42",
                                     "real"},
            std::vector<std::string>{"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
                                     R"(["Scene","cpu"])",
                                     "frame_time",
                                     "1",
                                     "17",
                                     "real"},
    };
    CHECK(Rows(raw,
               "SELECT run_id,case_key,metric_id,repetition,CAST(value AS INTEGER),typeof(value) "
               "FROM metric_samples ORDER BY run_id") == expected_samples);
    const auto expected_aggregates = std::vector{
            std::vector<std::string>{"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
                                     R"(["Scene","cpu"])",
                                     "frame_time",
                                     "mean",
                                     "42",
                                     "real"},
            std::vector<std::string>{"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
                                     R"(["Scene","cpu"])",
                                     "frame_time",
                                     "mean",
                                     "17",
                                     "real"},
    };
    CHECK(Rows(raw,
               "SELECT run_id,case_key,metric_id,aggregate_name,CAST(value AS INTEGER),typeof(value) "
               "FROM metric_aggregates ORDER BY run_id") == expected_aggregates);
    const auto expected_artifacts = std::vector{
            std::vector<std::string>{"aaaaaaaa-aaaa-4aaa-8aaa-aaaaaaaaaaaa",
                                     "report.txt",
                                     "fnv1a64:a41dbb7831756ebd",
                                     "15",
                                     "text"},
            std::vector<std::string>{"bbbbbbbb-bbbb-4bbb-8bbb-bbbbbbbbbbbb",
                                     "report.txt",
                                     "fnv1a64:a48a7451fdfd09b4",
                                     "15",
                                     "text"},
            std::vector<std::string>{"cccccccc-cccc-4ccc-8ccc-cccccccccccc",
                                     "report.txt",
                                     "fnv1a64:53104e0c08f3992f",
                                     "18",
                                     "text"},
    };
    CHECK(Rows(raw, "SELECT run_id,relative_path,content_hash,byte_size,type FROM artifacts ORDER BY run_id") ==
          expected_artifacts);
    CHECK(Rows(raw, "SELECT status,source FROM runs WHERE run_id='cccccccc-cccc-4ccc-8ccc-cccccccccccc'") ==
          (std::vector<std::vector<std::string>>{{"completed", "import"}}));
    CHECK(!std::filesystem::exists(artifact));
    CHECK(!std::filesystem::exists(staged_artifact));
    CHECK(std::filesystem::exists(completed_artifact));
    CHECK(std::filesystem::file_size(completed_artifact) == 18);
    {
        std::ifstream file(completed_artifact, std::ios::binary);
        CHECK(std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>()) ==
              "completed-v2-bytes");
    }
    CHECK(sqlite3_exec(raw, "UPDATE sqlite_sequence SET seq=0 WHERE name='artifacts'", nullptr, nullptr, nullptr) ==
          SQLITE_OK);
    CHECK(sqlite3_close(raw) == SQLITE_OK);
    CHECK(!ph::Storage::Open(root).has_value());
    CHECK(sqlite3_open(database.c_str(), &raw) == SQLITE_OK);
    CHECK(sqlite3_exec(raw, "UPDATE sqlite_sequence SET seq=3 WHERE name='artifacts'", nullptr, nullptr, nullptr) ==
          SQLITE_OK);
    CHECK(sqlite3_close(raw) == SQLITE_OK);
    CHECK(ph::Storage::Open(root).has_value());
}
} // namespace

int main() {
    const auto root = TemporaryRoot();
    PersistenceAndTerminalStates(root / "persistence");
    PublishedArtifactIntegrity(root / "artifact-integrity");
    RejectsUnsafeArtifacts(root / "unsafe");
    OldSchemaMigrationAndForeignKeys(root / "migration");
    LegacyV1MigrationPreservesImportKeyAndRollsBack(root / "legacy-v1");
    ExistingV2IdentityMigrationRollsBack(root / "legacy-v2");
    EnsuredJobRunIsIdempotentAndTerminal(root / "ensured-job-run");
    CreatesOfflineStageWithNativeProvenanceAndTags(root / "offline-provenance");
    ReconcilesOnlyCompletedLegacyImportWithExactSnapshot(root / "legacy-job-reconcile");
    RecoversPublishedDirectoryAfterInterruptedCompletion(root / "recovery");
    RejectsIncompatibleLegacySchema(root / "incompatible");
    RejectsCorruptedCurrentSchema(root / "corrupted-current");
    IntegrityAndErrors(root / "integrity");
    ConcurrentCompletion(root / "concurrent");
    ConcurrentJobRunOperationsAreIdempotentAndBounded(root / "concurrent-job-runs");
    StreamingBoundsAndErrors();
    std::error_code error;
    std::filesystem::remove_all(root, error);
    return failures == 0 ? 0 : 1;
}
