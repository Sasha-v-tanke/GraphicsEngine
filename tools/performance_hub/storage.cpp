#include "tools/performance_hub/storage.h"
#include "tools/performance_hub/storage_internal.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iomanip>
#include <map>
#include <mutex>
#include <random>
#include <sqlite3.h>
#include <sstream>
#include <system_error>
#include <unordered_set>
#include <utility>

namespace graphics_engine::performance_hub {
namespace {

constexpr std::uintmax_t kMaxArtifactBytes = 64U * 1024U * 1024U;
constexpr int kSchemaVersion = 3;

void CrashAfterTestPoint(const std::string_view point) {
#if defined(GRAPHICS_ENGINE_PERFORMANCE_HUB_TESTING)
    const char* configured = std::getenv("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_CRASH_AFTER");
    if (configured != nullptr && point == configured)
        std::_Exit(86);
#else
    static_cast<void>(point);
#endif
}

Error MakeError(const ErrorCode code, std::string message) {
    return {code, std::move(message)};
}

std::string NowUtc() {
    const auto now = std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now());
    const std::time_t time = std::chrono::system_clock::to_time_t(now);
    static std::mutex utc_mutex;
    std::lock_guard lock(utc_mutex);
    const std::tm* utc_source = std::gmtime(&time);
    if (utc_source == nullptr) {
        return {};
    }
    const std::tm utc = *utc_source;
    std::ostringstream output;
    output << std::put_time(&utc, "%Y-%m-%dT%H:%M:%SZ");
    return output.str();
}

std::string NewId() {
    std::array<unsigned char, 16> bytes{};
    std::random_device random;
    for (auto& byte: bytes) {
        byte = static_cast<unsigned char>(random());
    }
    bytes[6] = static_cast<unsigned char>((bytes[6] & 0x0FU) | 0x40U);
    bytes[8] = static_cast<unsigned char>((bytes[8] & 0x3FU) | 0x80U);
    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (std::size_t index = 0; index < bytes.size(); ++index) {
        output << std::setw(2) << static_cast<unsigned int>(bytes[index]);
        if (index == 3U || index == 5U || index == 7U || index == 9U) {
            output << '-';
        }
    }
    return output.str();
}

bool IsSafeRelative(const std::filesystem::path& value) {
    if (value.empty() || value.is_absolute()) {
        return false;
    }
    for (const auto& component: value) {
        if (component == ".." || component == ".") {
            return false;
        }
    }
    return true;
}

std::filesystem::path CanonicalRelative(const std::filesystem::path& value) {
    return value.lexically_normal();
}

Result<void> Sql(sqlite3* database, const int result, std::string_view operation) {
    if (result == SQLITE_OK || result == SQLITE_DONE || result == SQLITE_ROW) {
        return {};
    }
    return std::unexpected(MakeError(ErrorCode::database, std::string(operation) + ": " + sqlite3_errmsg(database)));
}

class Statement final {
public:
    Statement(sqlite3* database, const char* sql)
        : database_(database) {
        result_ = sqlite3_prepare_v2(database, sql, -1, &statement_, nullptr);
    }
    ~Statement() {
        sqlite3_finalize(statement_);
    }
    [[nodiscard]] Result<void> ready() const {
        return Sql(database_, result_, "prepare statement");
    }
    [[nodiscard]] sqlite3_stmt* get() const noexcept {
        return statement_;
    }

private:
    sqlite3* database_;
    sqlite3_stmt* statement_ = nullptr;
    int result_ = SQLITE_ERROR;
};

Result<void> Bind(sqlite3* database, sqlite3_stmt* statement, const int index, std::string_view value) {
    return Sql(database,
               sqlite3_bind_text(statement, index, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT),
               "bind text");
}

Result<void>
BindOptionalText(sqlite3* database, sqlite3_stmt* statement, const int index, const std::optional<std::string>& value) {
    if (!value)
        return Sql(database, sqlite3_bind_null(statement, index), "bind null text");
    return Bind(database, statement, index, *value);
}

Result<void>
BindOptionalBool(sqlite3* database, sqlite3_stmt* statement, const int index, const std::optional<bool>& value) {
    if (!value)
        return Sql(database, sqlite3_bind_null(statement, index), "bind null boolean");
    return Sql(database, sqlite3_bind_int(statement, index, *value ? 1 : 0), "bind boolean");
}

Result<void>
BindOptionalInt(sqlite3* database, sqlite3_stmt* statement, const int index, const std::optional<int>& value) {
    if (!value)
        return Sql(database, sqlite3_bind_null(statement, index), "bind null integer");
    return Sql(database, sqlite3_bind_int(statement, index, *value), "bind integer");
}

std::string TrimAscii(std::string value) {
    constexpr std::string_view whitespace = " \t\n\r\f\v";
    const auto first = value.find_first_not_of(whitespace);
    if (first == std::string::npos)
        return {};
    const auto last = value.find_last_not_of(whitespace);
    return value.substr(first, last - first + 1);
}

bool IsValidUtf8(std::string_view value) {
    for (std::size_t index = 0; index < value.size();) {
        const auto first = static_cast<unsigned char>(value[index]);
        if (first <= 0x7f) {
            ++index;
            continue;
        }
        std::size_t length = 0;
        unsigned char second_min = 0x80;
        unsigned char second_max = 0xbf;
        if (first >= 0xc2 && first <= 0xdf)
            length = 2;
        else if (first == 0xe0) {
            length = 3;
            second_min = 0xa0;
        } else if (first >= 0xe1 && first <= 0xec)
            length = 3;
        else if (first == 0xed) {
            length = 3;
            second_max = 0x9f;
        } else if (first >= 0xee && first <= 0xef)
            length = 3;
        else if (first == 0xf0) {
            length = 4;
            second_min = 0x90;
        } else if (first >= 0xf1 && first <= 0xf3)
            length = 4;
        else if (first == 0xf4) {
            length = 4;
            second_max = 0x8f;
        } else
            return false;
        if (index + length > value.size())
            return false;
        const auto second = static_cast<unsigned char>(value[index + 1]);
        if (second < second_min || second > second_max)
            return false;
        for (std::size_t offset = 2; offset < length; ++offset) {
            const auto next = static_cast<unsigned char>(value[index + offset]);
            if (next < 0x80 || next > 0xbf)
                return false;
        }
        index += length;
    }
    return true;
}

std::string JsonString(std::string_view value) {
    constexpr char hex[] = "0123456789abcdef";
    std::string escaped{"\""};
    for (const unsigned char character: value) {
        switch (character) {
        case '"':
            escaped += "\\\"";
            break;
        case '\\':
            escaped += "\\\\";
            break;
        case '\b':
            escaped += "\\b";
            break;
        case '\f':
            escaped += "\\f";
            break;
        case '\n':
            escaped += "\\n";
            break;
        case '\r':
            escaped += "\\r";
            break;
        case '\t':
            escaped += "\\t";
            break;
        default:
            if (character < 0x20) {
                escaped += "\\u00";
                escaped += hex[(character >> 4) & 0x0f];
                escaped += hex[character & 0x0f];
            } else {
                escaped += static_cast<char>(character);
            }
        }
    }
    escaped += '"';
    return escaped;
}

std::string CanonicalTagsJson(const std::vector<RunTag>& tags) {
    std::map<std::string, std::vector<std::string>> grouped;
    for (const auto& tag: tags)
        grouped[tag.key].push_back(tag.value);
    std::ostringstream json;
    json << '{';
    bool first_key = true;
    for (auto& [key, values]: grouped) {
        if (!first_key)
            json << ',';
        first_key = false;
        std::sort(values.begin(), values.end());
        values.erase(std::unique(values.begin(), values.end()), values.end());
        json << JsonString(key) << ":[";
        for (std::size_t index = 0; index < values.size(); ++index) {
            if (index != 0)
                json << ',';
            json << JsonString(values[index]);
        }
        json << ']';
    }
    json << '}';
    return json.str();
}

Result<void> NormalizeRunDraftProvenance(RunDraft& draft) {
    const auto valid_text = [](const std::optional<std::string>& value, const std::size_t maximum) {
        return !value || (!value->empty() && value->size() <= maximum && value->find('\0') == std::string::npos);
    };
    if (!valid_text(draft.git_branch, 256) || !valid_text(draft.build_profile, 128) ||
        !valid_text(draft.preset_id, 64) || !valid_text(draft.machine_name, 256) || !valid_text(draft.os, 128) ||
        !valid_text(draft.architecture, 128) || !valid_text(draft.compiler, 256) || !valid_text(draft.cpu, 256) ||
        !valid_text(draft.gpu, 256) || (draft.preset_id.has_value() != draft.preset_revision.has_value()) ||
        (draft.preset_revision && *draft.preset_revision <= 0) || draft.tags.size() > 256) {
        return std::unexpected(MakeError(ErrorCode::invalid_argument, "invalid Run provenance or tag metadata"));
    }
    for (auto& tag: draft.tags) {
        tag.key = TrimAscii(std::move(tag.key));
        tag.value = TrimAscii(std::move(tag.value));
        for (char& character: tag.key) {
            if (character >= 'A' && character <= 'Z')
                character = static_cast<char>(character - 'A' + 'a');
        }
        if (tag.key.empty() || tag.key.size() > 64 || tag.value.empty() || tag.value.size() > 256 ||
            !((tag.key.front() >= 'a' && tag.key.front() <= 'z') ||
              (tag.key.front() >= '0' && tag.key.front() <= '9')) ||
            !std::all_of(tag.key.begin(),
                         tag.key.end(),
                         [](const char character) {
                             return (character >= 'a' && character <= 'z') || (character >= '0' && character <= '9') ||
                                    character == '.' || character == '_' || character == '-';
                         }) ||
            !IsValidUtf8(tag.value) || tag.value.find('\0') != std::string::npos) {
            return std::unexpected(MakeError(ErrorCode::invalid_argument, "invalid Run tag key or value"));
        }
    }
    const auto less = [](const RunTag& left, const RunTag& right) {
        return left.key < right.key || (left.key == right.key && left.value < right.value);
    };
    std::sort(draft.tags.begin(), draft.tags.end(), less);
    draft.tags.erase(std::unique(draft.tags.begin(),
                                 draft.tags.end(),
                                 [](const RunTag& left, const RunTag& right) {
                                     return left.key == right.key && left.value == right.value;
                                 }),
                     draft.tags.end());
    if (draft.tags.empty()) {
        if (draft.tags_json && *draft.tags_json != "{}" && *draft.tags_json != "[]")
            return std::unexpected(MakeError(ErrorCode::invalid_argument, "empty Run tags must have empty metadata"));
        if (draft.tags_json)
            draft.tags_json = "[]";
    } else {
        const auto canonical = CanonicalTagsJson(draft.tags);
        if (canonical.size() > 65536)
            return std::unexpected(MakeError(ErrorCode::invalid_argument, "Run tag metadata exceeds its size limit"));
        if (draft.tags_json && *draft.tags_json != canonical)
            return std::unexpected(MakeError(ErrorCode::invalid_argument, "Run tag JSON is not canonical"));
        draft.tags_json = canonical;
    }
    return {};
}

Result<void> InsertRunTags(sqlite3* database, const std::string_view run_id, const std::vector<RunTag>& tags) {
    Statement statement(database, "INSERT INTO run_tags(key,value,run_id) VALUES(?,?,?)");
    if (auto result = statement.ready(); !result)
        return result;
    for (const auto& tag: tags) {
        sqlite3_reset(statement.get());
        sqlite3_clear_bindings(statement.get());
        if (auto result = Bind(database, statement.get(), 1, tag.key); !result)
            return result;
        if (auto result = Bind(database, statement.get(), 2, tag.value); !result)
            return result;
        if (auto result = Bind(database, statement.get(), 3, run_id); !result)
            return result;
        if (auto result = Sql(database, sqlite3_step(statement.get()), "insert Run tag"); !result)
            return result;
    }
    return {};
}

bool RunTagsMatch(sqlite3* database, const std::string_view run_id, const std::vector<RunTag>& expected) {
    Statement statement(database, "SELECT key,value FROM run_tags WHERE run_id=? ORDER BY key,value");
    if (!statement.ready() || !Bind(database, statement.get(), 1, run_id))
        return false;
    std::vector<RunTag> actual;
    int result = SQLITE_ROW;
    while ((result = sqlite3_step(statement.get())) == SQLITE_ROW) {
        actual.push_back({
                reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), 0)),
                reinterpret_cast<const char*>(sqlite3_column_text(statement.get(), 1)),
        });
    }
    if (result != SQLITE_DONE)
        return false;
    auto sorted = expected;
    const auto less = [](const RunTag& left, const RunTag& right) {
        return left.key < right.key || (left.key == right.key && left.value < right.value);
    };
    std::sort(actual.begin(), actual.end(), less);
    std::sort(sorted.begin(), sorted.end(), less);
    if (actual.size() != sorted.size())
        return false;
    for (std::size_t index = 0; index < actual.size(); ++index)
        if (actual[index].key != sorted[index].key || actual[index].value != sorted[index].value)
            return false;
    return true;
}

RunStatus ToStatus(const unsigned char* value) {
    const std::string_view text(reinterpret_cast<const char*>(value));
    if (text == "completed") {
        return RunStatus::completed;
    }
    if (text == "failed")
        return RunStatus::failed;
    if (text == "interrupted")
        return RunStatus::interrupted;
    if (text == "cancelled")
        return RunStatus::cancelled;
    return RunStatus::staged;
}

Run ReadRow(sqlite3_stmt* statement) {
    Run run{.id = reinterpret_cast<const char*>(sqlite3_column_text(statement, 0)),
            .status = ToStatus(sqlite3_column_text(statement, 1)),
            .source = reinterpret_cast<const char*>(sqlite3_column_text(statement, 2)),
            .started_at_utc = sqlite3_column_type(statement, 3) == SQLITE_NULL
                                    ? std::string{}
                                    : reinterpret_cast<const char*>(sqlite3_column_text(statement, 3)),
            .ended_at_utc = std::nullopt,
            .run_config_json = reinterpret_cast<const char*>(sqlite3_column_text(statement, 5)),
            .job_id = reinterpret_cast<const char*>(sqlite3_column_text(statement, 6)),
            .git_revision = reinterpret_cast<const char*>(sqlite3_column_text(statement, 7)),
            .environment_fingerprint = reinterpret_cast<const char*>(sqlite3_column_text(statement, 8)),
            .build_fingerprint = reinterpret_cast<const char*>(sqlite3_column_text(statement, 9)),
            .failure_reason = std::nullopt};
    if (sqlite3_column_type(statement, 4) != SQLITE_NULL) {
        run.ended_at_utc = reinterpret_cast<const char*>(sqlite3_column_text(statement, 4));
    }
    if (sqlite3_column_type(statement, 10) != SQLITE_NULL) {
        run.failure_reason = reinterpret_cast<const char*>(sqlite3_column_text(statement, 10));
    }
    return run;
}

class DiscardBuffer final: public std::streambuf {
    std::streamsize xsputn(const char*, std::streamsize count) override {
        return count;
    }
    int_type overflow(int_type value) override {
        return traits_type::not_eof(value);
    }
};

Result<void> VerifyArtifacts(sqlite3* database, const std::filesystem::path& root, const Run& run) {
    // Completed metadata is immutable. Validate paths before opening files and stream hashes without buffering
    // artifacts.
    if (!IsSafeRelative(run.id) || std::filesystem::path(run.id).has_parent_path())
        return std::unexpected(MakeError(ErrorCode::artifact_corrupt, "invalid stored run directory"));
    const auto directory = root / "runs" / run.id;
    std::error_code error;
    const auto directory_status = std::filesystem::symlink_status(directory, error);
    if (error || !std::filesystem::exists(directory_status))
        return std::unexpected(MakeError(ErrorCode::artifact_missing, "published run directory unavailable"));
    if (!std::filesystem::is_directory(directory_status))
        return std::unexpected(
                MakeError(ErrorCode::artifact_corrupt, "published run directory is not a regular directory"));
    Statement artifacts(database, "SELECT relative_path,content_hash,byte_size FROM artifacts WHERE run_id=?");
    if (auto result = artifacts.ready(); !result)
        return std::unexpected(result.error());
    if (auto result = Bind(database, artifacts.get(), 1, run.id); !result)
        return std::unexpected(result.error());
    int step = SQLITE_DONE;
    while ((step = sqlite3_step(artifacts.get())) == SQLITE_ROW) {
        const std::filesystem::path relative(reinterpret_cast<const char*>(sqlite3_column_text(artifacts.get(), 0)));
        if (!IsSafeRelative(relative) || relative != CanonicalRelative(relative))
            return std::unexpected(MakeError(ErrorCode::artifact_corrupt, "invalid stored artifact path"));
        auto file_path = directory;
        for (const auto& component: relative) {
            file_path /= component;
            const auto status = std::filesystem::symlink_status(file_path, error);
            if (error || !std::filesystem::exists(status))
                return std::unexpected(
                        MakeError(ErrorCode::artifact_missing, "artifact unavailable: " + relative.generic_string()));
            if (std::filesystem::is_symlink(status))
                return std::unexpected(MakeError(ErrorCode::artifact_corrupt, "artifact symlink rejected"));
        }
        if (!std::filesystem::is_regular_file(file_path, error) || error)
            return std::unexpected(MakeError(ErrorCode::artifact_corrupt, "artifact is not a regular file"));
        std::ifstream input(file_path, std::ios::binary);
        if (!input)
            return std::unexpected(MakeError(ErrorCode::io, "cannot read published artifact"));
        DiscardBuffer discard;
        std::ostream output(&discard);
        auto copied = detail::CopyArtifactBytes(input, output, kMaxArtifactBytes);
        if (!copied)
            return std::unexpected(MakeError(ErrorCode::artifact_corrupt, copied.error().message));
        std::ostringstream hash;
        hash << "fnv1a64:" << std::hex << copied->hash;
        const auto expected_size = sqlite3_column_int64(artifacts.get(), 2);
        if (expected_size < 0 || copied->bytes != static_cast<std::uintmax_t>(expected_size) ||
            hash.str() != reinterpret_cast<const char*>(sqlite3_column_text(artifacts.get(), 1)))
            return std::unexpected(MakeError(ErrorCode::artifact_corrupt,
                                             "artifact size/hash mismatch: " + relative.generic_string()));
    }
    if (auto result = Sql(database, step, "verify artifact records"); !result)
        return std::unexpected(result.error());
    return {};
}

Result<void> ValidateV1Schema(sqlite3* database, const char* schema) {
    sqlite3* reference = nullptr;
    if (sqlite3_open(":memory:", &reference) != SQLITE_OK) {
        sqlite3_close(reference);
        return std::unexpected(MakeError(ErrorCode::migration, "cannot create schema reference"));
    }
    const auto reference_result = sqlite3_exec(reference, schema, nullptr, nullptr, nullptr);
    bool matches = reference_result == SQLITE_OK;
    {
        Statement expected(reference,
                           "SELECT type,name,sql FROM sqlite_master WHERE name NOT LIKE 'sqlite_%' ORDER BY type,name");
        if (!expected.ready())
            matches = false;
        int step = SQLITE_DONE;
        while (matches && (step = sqlite3_step(expected.get())) == SQLITE_ROW) {
            Statement actual(database, "SELECT sql FROM sqlite_master WHERE type=? AND name=?");
            if (!actual.ready() ||
                !Bind(database,
                      actual.get(),
                      1,
                      reinterpret_cast<const char*>(sqlite3_column_text(expected.get(), 0))) ||
                !Bind(database,
                      actual.get(),
                      2,
                      reinterpret_cast<const char*>(sqlite3_column_text(expected.get(), 1))) ||
                sqlite3_step(actual.get()) != SQLITE_ROW) {
                matches = false;
                break;
            }
            const auto* sql = sqlite3_column_text(actual.get(), 0);
            matches = sql != nullptr && std::string_view(reinterpret_cast<const char*>(sql)) ==
                                                reinterpret_cast<const char*>(sqlite3_column_text(expected.get(), 2));
        }
        if (step != SQLITE_DONE)
            matches = false;
    }
    sqlite3_close(reference);
    if (!matches)
        return std::unexpected(
                MakeError(ErrorCode::migration, "schema constraints or indexes differ from v1 contract"));
    constexpr std::array queries{
            "SELECT "
            "run_id,status,source,started_at_utc,ended_at_utc,job_id,git_revision,environment_fingerprint,build_"
            "fingerprint,run_config_json,failure_reason FROM runs LIMIT 0",
            "SELECT run_id,case_key,outcome FROM run_cases LIMIT 0",
            "SELECT metric_id,group_path,unit,optimization,allowed_aggregates FROM metric_descriptors LIMIT 0",
            "SELECT run_id,case_key,metric_id,repetition,value FROM metric_samples LIMIT 0",
            "SELECT run_id,case_key,metric_id,aggregate_name,value FROM metric_aggregates LIMIT 0",
            "SELECT run_id,relative_path,content_hash,byte_size,type FROM artifacts LIMIT 0",
            "SELECT job_id,metadata_json FROM job_metadata LIMIT 0"};
    for (const char* query: queries) {
        Statement statement(database, query);
        if (auto result = statement.ready(); !result) {
            return std::unexpected(
                    MakeError(ErrorCode::migration, "incompatible v1 schema: " + result.error().message));
        }
    }
    return {};
}

std::string NormalizeSql(std::string_view sql) {
    std::string normalized;
    normalized.reserve(sql.size());
    for (const char character: sql)
        if (!std::isspace(static_cast<unsigned char>(character)) && character != '"')
            normalized.push_back(character);
    return normalized;
}

Result<void> ValidateV2Schema(sqlite3* database, bool version_three = false) {
    constexpr std::array<std::string_view, 20> columns{"canonical_job_id",
                                                       "import_key",
                                                       "legacy_import_key",
                                                       "git_branch",
                                                       "git_dirty",
                                                       "tags_json",
                                                       "build_profile",
                                                       "preset_id",
                                                       "preset_revision",
                                                       "machine_name",
                                                       "os",
                                                       "architecture",
                                                       "compiler",
                                                       "cpu",
                                                       "gpu",
                                                       "history_seq",
                                                       "created_at_utc",
                                                       "started_at_utc",
                                                       "ended_at_utc",
                                                       "failure_reason"};
    Statement table(database, "PRAGMA table_info(runs)");
    if (auto result = table.ready(); !result)
        return std::unexpected(MakeError(ErrorCode::migration, "cannot inspect v2 runs schema"));
    std::unordered_set<std::string> present;
    int step = SQLITE_DONE;
    while ((step = sqlite3_step(table.get())) == SQLITE_ROW) {
        const auto* name = sqlite3_column_text(table.get(), 1);
        if (name != nullptr)
            present.emplace(reinterpret_cast<const char*>(name));
    }
    if (step != SQLITE_DONE)
        return std::unexpected(MakeError(ErrorCode::migration, "cannot read v2 runs schema"));
    for (const auto column: columns)
        if (!present.contains(std::string(column)))
            return std::unexpected(MakeError(ErrorCode::migration, "missing v2 runs column: " + std::string(column)));
    constexpr std::array<std::string_view, 26> indexes{"runs_canonical_job_id_idx",
                                                       "runs_history_seq_idx",
                                                       "runs_started_at_idx",
                                                       "runs_status_source_idx",
                                                       "runs_branch_revision_dirty_idx",
                                                       "runs_build_profile_idx",
                                                       "runs_preset_idx",
                                                       "runs_machine_idx",
                                                       "run_tags_lookup_idx",
                                                       "run_tags_run_idx",
                                                       "runs_started_at_asc_sort_idx",
                                                       "runs_started_at_desc_sort_idx",
                                                       "runs_started_at_range_asc_idx",
                                                       "runs_started_at_range_desc_idx",
                                                       "runs_ended_at_asc_sort_idx",
                                                       "runs_ended_at_desc_sort_idx",
                                                       "runs_status_asc_sort_idx",
                                                       "runs_status_desc_sort_idx",
                                                       "runs_source_asc_sort_idx",
                                                       "runs_source_desc_sort_idx",
                                                       "runs_status_history_idx",
                                                       "runs_source_history_idx",
                                                       "runs_git_branch_history_idx",
                                                       "runs_git_revision_history_idx",
                                                       "runs_git_dirty_history_idx",
                                                       "run_cases_history_idx"};
    for (const auto index: indexes) {
        Statement statement(database, "SELECT 1 FROM sqlite_master WHERE type='index' AND name=?");
        if (!statement.ready() || !Bind(database, statement.get(), 1, index) ||
            sqlite3_step(statement.get()) != SQLITE_ROW)
            return std::unexpected(MakeError(ErrorCode::migration, "missing v2 index: " + std::string(index)));
    }
    Statement tags(database, "SELECT 1 FROM sqlite_master WHERE type='table' AND name='run_tags'");
    if (!tags.ready() || sqlite3_step(tags.get()) != SQLITE_ROW)
        return std::unexpected(MakeError(ErrorCode::migration, "missing v2 run_tags projection"));
    if (!version_three) {
        constexpr std::array<std::pair<std::string_view, std::string_view>, 4> expected_tables{{
                {"run_cases",
                 "CREATE TABLE run_cases(run_id TEXT NOT NULL REFERENCES runs(run_id),"
                 "case_key TEXT NOT NULL,outcome TEXT NOT NULL,PRIMARY KEY(run_id,case_key))"},
                {"metric_descriptors",
                 "CREATE TABLE metric_descriptors(metric_id TEXT PRIMARY KEY,group_path TEXT NOT NULL,"
                 "unit TEXT NOT NULL,optimization TEXT NOT NULL "
                 "CHECK(optimization IN ('minimize','maximize','neutral')),allowed_aggregates TEXT NOT NULL)"},
                {"metric_samples",
                 "CREATE TABLE metric_samples(run_id TEXT NOT NULL,case_key TEXT NOT NULL,"
                 "metric_id TEXT NOT NULL REFERENCES metric_descriptors(metric_id),"
                 "repetition INTEGER NOT NULL CHECK(repetition >= 0),value REAL NOT NULL,"
                 "PRIMARY KEY(run_id,case_key,metric_id,repetition),"
                 "FOREIGN KEY(run_id,case_key) REFERENCES run_cases(run_id,case_key))"},
                {"metric_aggregates",
                 "CREATE TABLE metric_aggregates(run_id TEXT NOT NULL,case_key TEXT NOT NULL,"
                 "metric_id TEXT NOT NULL REFERENCES metric_descriptors(metric_id),"
                 "aggregate_name TEXT NOT NULL,value REAL NOT NULL,"
                 "PRIMARY KEY(run_id,case_key,metric_id,aggregate_name),"
                 "FOREIGN KEY(run_id,case_key) REFERENCES run_cases(run_id,case_key))"},
        }};
        for (const auto& [name, expected]: expected_tables) {
            Statement actual(database, "SELECT sql FROM sqlite_master WHERE type='table' AND name=?");
            if (!actual.ready() || !Bind(database, actual.get(), 1, name) || sqlite3_step(actual.get()) != SQLITE_ROW)
                return std::unexpected(MakeError(ErrorCode::migration, "missing v2 table: " + std::string(name)));
            const auto* sql = sqlite3_column_text(actual.get(), 0);
            if (sql == nullptr || NormalizeSql(reinterpret_cast<const char*>(sql)) != NormalizeSql(expected))
                return std::unexpected(MakeError(ErrorCode::migration, "incompatible v2 table: " + std::string(name)));
        }
    }
    Statement artifact_schema(database, "SELECT sql FROM sqlite_master WHERE type='table' AND name='artifacts'");
    if (!artifact_schema.ready() || sqlite3_step(artifact_schema.get()) != SQLITE_ROW) {
        return std::unexpected(MakeError(ErrorCode::migration, "missing v2 artifacts table"));
    }
    const auto* artifact_sql = sqlite3_column_text(artifact_schema.get(), 0);
    constexpr std::string_view expected_artifacts =
            "CREATE TABLE artifacts(run_id TEXT NOT NULL REFERENCES runs(run_id), "
            "relative_path TEXT NOT NULL, content_hash TEXT NOT NULL, "
            "byte_size INTEGER NOT NULL CHECK(byte_size >= 0), type TEXT NOT NULL, "
            "PRIMARY KEY(run_id, relative_path))";
    constexpr std::string_view expected_artifacts_v3 =
            "CREATE TABLE artifacts(artifact_row_id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "run_id TEXT NOT NULL REFERENCES runs(run_id),relative_path TEXT NOT NULL,"
            "content_hash TEXT NOT NULL,byte_size INTEGER NOT NULL CHECK(byte_size >= 0),"
            "type TEXT NOT NULL,UNIQUE(run_id,relative_path))";
    if (artifact_sql == nullptr || NormalizeSql(reinterpret_cast<const char*>(artifact_sql)) !=
                                           NormalizeSql(version_three ? expected_artifacts_v3 : expected_artifacts)) {
        return std::unexpected(
                MakeError(ErrorCode::migration, "v2 artifacts constraints or foreign key differ from contract"));
    }
    Statement tag_schema(database, "SELECT sql FROM sqlite_master WHERE type='table' AND name='run_tags'");
    if (!tag_schema.ready() || sqlite3_step(tag_schema.get()) != SQLITE_ROW) {
        return std::unexpected(MakeError(ErrorCode::migration, "missing v2 run_tags table"));
    }
    const auto* tag_sql = sqlite3_column_text(tag_schema.get(), 0);
    constexpr std::string_view expected_tags =
            "CREATE TABLE run_tags(key TEXT NOT NULL,value TEXT NOT NULL,"
            "run_id TEXT NOT NULL REFERENCES runs(run_id),PRIMARY KEY(key,value,run_id))";
    if (tag_sql == nullptr || NormalizeSql(reinterpret_cast<const char*>(tag_sql)) != NormalizeSql(expected_tags)) {
        return std::unexpected(
                MakeError(ErrorCode::migration, "v2 run_tags constraints or foreign key differ from contract"));
    }
    Statement foreign_keys(database, "PRAGMA foreign_key_check");
    if (!foreign_keys.ready() || sqlite3_step(foreign_keys.get()) != SQLITE_DONE)
        return std::unexpected(MakeError(ErrorCode::migration, "v2 foreign-key integrity check failed"));
    return {};
}

bool ShouldFailMigrationAfter(const std::string_view phase) {
    const char* configured = std::getenv("GRAPHICS_ENGINE_PERFORMANCE_HUB_TEST_MIGRATION_FAIL_AFTER");
    return configured != nullptr && phase == configured;
}

Result<void> MigrateV2ToV3(sqlite3* database, bool in_migration = false);
Result<void> ValidateV3Schema(sqlite3* database);

Result<void> MigrateV1ToV2(sqlite3* database) {
    // The compatibility columns remain byte-for-byte intact. New semantic identity starts unknown.
    if (auto result = Sql(database,
                          sqlite3_exec(database, "PRAGMA foreign_keys=OFF", nullptr, nullptr, nullptr),
                          "disable foreign keys for table rebuild");
        !result)
        return std::unexpected(result.error());
    auto fail = [&](const Error& error) -> Result<void> {
        sqlite3_exec(database, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_exec(database, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr);
        return std::unexpected(error);
    };
    if (auto result = Sql(database,
                          sqlite3_exec(database, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                          "begin v2 migration");
        !result)
        return fail(result.error());

    // Named DDL/data phases let tests inject failures inside the transaction and verify full rollback.
    const std::array<std::pair<std::string_view, std::string_view>, 6> phases{{
            {"replacement-table",
             "CREATE TABLE runs_v2("
             "run_id TEXT PRIMARY KEY,"
             "status TEXT NOT NULL CHECK(status IN ('staged','completed','failed','interrupted','cancelled')),"
             "source TEXT NOT NULL,"
             "started_at_utc TEXT,"
             "ended_at_utc TEXT,"
             "job_id TEXT NOT NULL,"
             "git_revision TEXT NOT NULL,"
             "environment_fingerprint TEXT NOT NULL,"
             "build_fingerprint TEXT NOT NULL,"
             "run_config_json TEXT NOT NULL,"
             "failure_reason TEXT,"
             "canonical_job_id TEXT,"
             "import_key TEXT,"
             "legacy_import_key TEXT,"
             "git_branch TEXT,"
             "git_dirty INTEGER CHECK(git_dirty IN (0,1)),"
             "tags_json TEXT,"
             "build_profile TEXT,"
             "preset_id TEXT,"
             "preset_revision INTEGER,"
             "machine_name TEXT,"
             "os TEXT,"
             "architecture TEXT,"
             "compiler TEXT,"
             "cpu TEXT,"
             "gpu TEXT,"
             "history_seq INTEGER NOT NULL UNIQUE,"
             "created_at_utc TEXT"
             ");"},
            {"copy-legacy-rows",
             "INSERT INTO runs_v2("
             "run_id,status,source,started_at_utc,ended_at_utc,job_id,git_revision,environment_fingerprint,"
             "build_fingerprint,run_config_json,failure_reason,import_key,legacy_import_key,history_seq"
             ") SELECT run_id,status,source,started_at_utc,ended_at_utc,job_id,git_revision,environment_fingerprint,"
             "build_fingerprint,run_config_json,failure_reason,job_id,job_id,"
             "ROW_NUMBER() OVER(ORDER BY started_at_utc,run_id) FROM runs;"},
            {"replace-runs-table", "DROP TABLE runs; ALTER TABLE runs_v2 RENAME TO runs;"},
            {"create-run-indexes",
             "CREATE UNIQUE INDEX runs_canonical_job_id_idx ON runs(canonical_job_id) "
             "WHERE canonical_job_id IS NOT NULL;"
             "CREATE INDEX runs_history_seq_idx ON runs(history_seq DESC);"
             "CREATE INDEX runs_started_at_idx ON runs(started_at_utc DESC,run_id DESC);"
             "CREATE INDEX runs_status_source_idx ON runs(status,source,history_seq DESC);"
             "CREATE INDEX runs_branch_revision_dirty_idx ON runs(git_branch,git_revision,git_dirty,history_seq DESC);"
             "CREATE INDEX runs_build_profile_idx ON runs(build_profile,history_seq DESC);"
             "CREATE INDEX runs_preset_idx ON runs(preset_id,preset_revision,history_seq DESC);"
             "CREATE INDEX runs_machine_idx ON runs(machine_name,history_seq DESC);"
             "CREATE INDEX runs_started_at_asc_sort_idx ON runs((started_at_utc IS NULL) ASC,"
             "started_at_utc ASC,history_seq DESC,run_id DESC);"
             "CREATE INDEX runs_started_at_desc_sort_idx ON runs((started_at_utc IS NULL) ASC,"
             "started_at_utc DESC,history_seq DESC,run_id DESC);"
             "CREATE INDEX runs_started_at_range_asc_idx ON runs(started_at_utc ASC,history_seq DESC,run_id DESC);"
             "CREATE INDEX runs_started_at_range_desc_idx ON runs(started_at_utc DESC,history_seq DESC,run_id DESC);"
             "CREATE INDEX runs_ended_at_asc_sort_idx ON runs((ended_at_utc IS NULL) ASC,"
             "ended_at_utc ASC,history_seq DESC,run_id DESC);"
             "CREATE INDEX runs_ended_at_desc_sort_idx ON runs((ended_at_utc IS NULL) ASC,"
             "ended_at_utc DESC,history_seq DESC,run_id DESC);"
             "CREATE INDEX runs_status_asc_sort_idx ON runs(status ASC,history_seq DESC,run_id DESC);"
             "CREATE INDEX runs_status_desc_sort_idx ON runs(status DESC,history_seq DESC,run_id DESC);"
             "CREATE INDEX runs_source_asc_sort_idx ON runs(source ASC,history_seq DESC,run_id DESC);"
             "CREATE INDEX runs_source_desc_sort_idx ON runs(source DESC,history_seq DESC,run_id DESC);"
             "CREATE INDEX runs_status_history_idx ON runs(status,history_seq DESC);"
             "CREATE INDEX runs_source_history_idx ON runs(source,history_seq DESC);"
             "CREATE INDEX runs_git_branch_history_idx ON runs(git_branch,history_seq DESC);"
             "CREATE INDEX runs_git_revision_history_idx ON runs(git_revision,history_seq DESC);"
             "CREATE INDEX runs_git_dirty_history_idx ON runs(git_dirty,history_seq DESC);"},
            {"create-tag-projection",
             "CREATE TABLE run_tags("
             "key TEXT NOT NULL,value TEXT NOT NULL,run_id TEXT NOT NULL REFERENCES runs(run_id),"
             "PRIMARY KEY(key,value,run_id));"
             "CREATE INDEX run_tags_lookup_idx ON run_tags(key,value,run_id);"
             "CREATE INDEX run_tags_run_idx ON run_tags(run_id);"
             "CREATE INDEX run_cases_history_idx ON run_cases(run_id,case_key);"},
            {"record-schema-version",
             "INSERT INTO schema_migrations(version,applied_at_utc) "
             "VALUES(2,strftime('%Y-%m-%dT%H:%M:%SZ','now'));"},
    }};
    for (const auto& [phase, sql]: phases) {
        if (auto result = Sql(database, sqlite3_exec(database, sql.data(), nullptr, nullptr, nullptr), phase); !result)
            return fail(result.error());
        if (ShouldFailMigrationAfter(phase))
            return fail(
                    MakeError(ErrorCode::migration, "test fault injected after migration phase " + std::string(phase)));
    }
    if (auto result = ValidateV2Schema(database); !result)
        return fail(result.error());
    if (ShouldFailMigrationAfter("validate-schema"))
        return fail(MakeError(ErrorCode::migration, "test fault injected after migration schema validation"));
    if (auto result = MigrateV2ToV3(database, true); !result)
        return fail(result.error());
    if (auto result = Sql(database, sqlite3_exec(database, "COMMIT", nullptr, nullptr, nullptr), "commit v2 migration");
        !result)
        return fail(result.error());
    if (auto result = Sql(database,
                          sqlite3_exec(database, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr),
                          "restore foreign keys");
        !result)
        return std::unexpected(result.error());
    return ValidateV3Schema(database);
}

Result<void> ValidateV3Schema(sqlite3* database) {
    if (auto result = ValidateV2Schema(database, true); !result)
        return result;
    constexpr std::array<std::pair<std::string_view, std::string_view>, 5> identities{{
            {"run_cases", "case_row_id"},
            {"metric_descriptors", "descriptor_row_id"},
            {"metric_samples", "sample_row_id"},
            {"metric_aggregates", "aggregate_row_id"},
            {"artifacts", "artifact_row_id"},
    }};
    constexpr std::array<std::string_view, 5> schemas{{
            "CREATE TABLE run_cases(case_row_id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "run_id TEXT NOT NULL REFERENCES runs(run_id),case_key TEXT NOT NULL,"
            "outcome TEXT NOT NULL,UNIQUE(run_id,case_key))",
            "CREATE TABLE metric_descriptors(descriptor_row_id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "metric_id TEXT UNIQUE,group_path TEXT NOT NULL,unit TEXT NOT NULL,"
            "optimization TEXT NOT NULL CHECK(optimization IN ('minimize','maximize','neutral')),"
            "allowed_aggregates TEXT NOT NULL)",
            "CREATE TABLE metric_samples(sample_row_id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "run_id TEXT NOT NULL,case_key TEXT NOT NULL,"
            "metric_id TEXT NOT NULL REFERENCES metric_descriptors(metric_id),"
            "repetition INTEGER NOT NULL CHECK(repetition >= 0),value REAL NOT NULL,"
            "UNIQUE(run_id,case_key,metric_id,repetition),"
            "FOREIGN KEY(run_id,case_key) REFERENCES run_cases(run_id,case_key))",
            "CREATE TABLE metric_aggregates(aggregate_row_id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "run_id TEXT NOT NULL,case_key TEXT NOT NULL,"
            "metric_id TEXT NOT NULL REFERENCES metric_descriptors(metric_id),"
            "aggregate_name TEXT NOT NULL,value REAL NOT NULL,"
            "UNIQUE(run_id,case_key,metric_id,aggregate_name),"
            "FOREIGN KEY(run_id,case_key) REFERENCES run_cases(run_id,case_key))",
            "CREATE TABLE artifacts(artifact_row_id INTEGER PRIMARY KEY AUTOINCREMENT,"
            "run_id TEXT NOT NULL REFERENCES runs(run_id),relative_path TEXT NOT NULL,"
            "content_hash TEXT NOT NULL,byte_size INTEGER NOT NULL CHECK(byte_size >= 0),"
            "type TEXT NOT NULL,UNIQUE(run_id,relative_path))",
    }};
    for (std::size_t index = 0; index < identities.size(); ++index) {
        const auto [table, column] = identities[index];
        Statement definition(database, "SELECT sql FROM sqlite_master WHERE type='table' AND name=?");
        if (!definition.ready() || !Bind(database, definition.get(), 1, table) ||
            sqlite3_step(definition.get()) != SQLITE_ROW)
            return std::unexpected(MakeError(ErrorCode::migration, "missing v3 identity table"));
        const auto* sql = sqlite3_column_text(definition.get(), 0);
        if (sql == nullptr || NormalizeSql(reinterpret_cast<const char*>(sql)) != NormalizeSql(schemas[index]))
            return std::unexpected(MakeError(ErrorCode::migration, "invalid v3 identity definition"));
        Statement sequence(database, "SELECT seq FROM sqlite_sequence WHERE name=?");
        if (!sequence.ready() || !Bind(database, sequence.get(), 1, table) ||
            sqlite3_step(sequence.get()) != SQLITE_ROW)
            return std::unexpected(MakeError(ErrorCode::migration, "missing v3 identity sequence"));
        const auto high_water = sqlite3_column_int64(sequence.get(), 0);
        Statement maximum(database,
                          ("SELECT COALESCE(MAX(" + std::string(column) + "),0) FROM " + std::string(table)).c_str());
        if (!maximum.ready() || sqlite3_step(maximum.get()) != SQLITE_ROW ||
            high_water < sqlite3_column_int64(maximum.get(), 0))
            return std::unexpected(MakeError(ErrorCode::migration, "invalid v3 identity high-water mark"));
    }
    for (const auto index: {"run_cases_lookup_idx", "metric_samples_lookup_idx"}) {
        Statement present(database, "SELECT 1 FROM sqlite_master WHERE type='index' AND name=?");
        if (!present.ready() || !Bind(database, present.get(), 1, index) || sqlite3_step(present.get()) != SQLITE_ROW)
            return std::unexpected(MakeError(ErrorCode::migration, "missing v3 lookup index"));
    }
    Statement foreign_keys(database, "PRAGMA foreign_key_check");
    if (!foreign_keys.ready() || sqlite3_step(foreign_keys.get()) != SQLITE_DONE)
        return std::unexpected(MakeError(ErrorCode::migration, "v3 foreign-key integrity check failed"));
    return {};
}

Result<void> MigrateV2ToV3(sqlite3* database, bool in_migration) {
    if (auto result = ValidateV2Schema(database); !result)
        return result;
    if (!in_migration)
        if (auto result = Sql(database,
                              sqlite3_exec(database, "PRAGMA foreign_keys=OFF", nullptr, nullptr, nullptr),
                              "disable foreign keys for v3 rebuild");
            !result)
            return result;
    auto fail = [&](const Error& error) -> Result<void> {
        sqlite3_exec(database, "ROLLBACK", nullptr, nullptr, nullptr);
        sqlite3_exec(database, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr);
        return std::unexpected(error);
    };
    if (!in_migration)
        if (auto result = Sql(database,
                              sqlite3_exec(database, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                              "begin v3 migration");
            !result)
            return fail(result.error());
    constexpr std::array<std::pair<std::string_view, std::string_view>, 8> phases{{
            {"v3-create-replacements", R"sql(
                CREATE TABLE run_cases_v3(case_row_id INTEGER PRIMARY KEY AUTOINCREMENT,
                    run_id TEXT NOT NULL REFERENCES runs(run_id),case_key TEXT NOT NULL,
                    outcome TEXT NOT NULL,UNIQUE(run_id,case_key));
                CREATE TABLE metric_descriptors_v3(descriptor_row_id INTEGER PRIMARY KEY AUTOINCREMENT,
                    metric_id TEXT UNIQUE,group_path TEXT NOT NULL,unit TEXT NOT NULL,
                    optimization TEXT NOT NULL CHECK(optimization IN ('minimize','maximize','neutral')),
                    allowed_aggregates TEXT NOT NULL);
                CREATE TABLE metric_samples_v3(sample_row_id INTEGER PRIMARY KEY AUTOINCREMENT,
                    run_id TEXT NOT NULL,case_key TEXT NOT NULL,
                    metric_id TEXT NOT NULL REFERENCES metric_descriptors(metric_id),
                    repetition INTEGER NOT NULL CHECK(repetition >= 0),value REAL NOT NULL,
                    UNIQUE(run_id,case_key,metric_id,repetition),
                    FOREIGN KEY(run_id,case_key) REFERENCES run_cases(run_id,case_key));
                CREATE TABLE metric_aggregates_v3(aggregate_row_id INTEGER PRIMARY KEY AUTOINCREMENT,
                    run_id TEXT NOT NULL,case_key TEXT NOT NULL,
                    metric_id TEXT NOT NULL REFERENCES metric_descriptors(metric_id),
                    aggregate_name TEXT NOT NULL,value REAL NOT NULL,
                    UNIQUE(run_id,case_key,metric_id,aggregate_name),
                    FOREIGN KEY(run_id,case_key) REFERENCES run_cases(run_id,case_key));
                CREATE TABLE artifacts_v3(artifact_row_id INTEGER PRIMARY KEY AUTOINCREMENT,
                    run_id TEXT NOT NULL REFERENCES runs(run_id),relative_path TEXT NOT NULL,
                    content_hash TEXT NOT NULL,byte_size INTEGER NOT NULL CHECK(byte_size >= 0),
                    type TEXT NOT NULL,UNIQUE(run_id,relative_path));
            )sql"},
            {"v3-copy-rows", R"sql(
                INSERT INTO run_cases_v3(run_id,case_key,outcome)
                    SELECT run_id,case_key,outcome FROM run_cases ORDER BY run_id,case_key;
                INSERT INTO metric_descriptors_v3(metric_id,group_path,unit,optimization,allowed_aggregates)
                    SELECT metric_id,group_path,unit,optimization,allowed_aggregates
                    FROM metric_descriptors ORDER BY metric_id;
                INSERT INTO metric_samples_v3(run_id,case_key,metric_id,repetition,value)
                    SELECT run_id,case_key,metric_id,repetition,value FROM metric_samples
                    ORDER BY run_id,case_key,metric_id,repetition;
                INSERT INTO metric_aggregates_v3(run_id,case_key,metric_id,aggregate_name,value)
                    SELECT run_id,case_key,metric_id,aggregate_name,value FROM metric_aggregates
                    ORDER BY run_id,case_key,metric_id,aggregate_name;
                INSERT INTO artifacts_v3(run_id,relative_path,content_hash,byte_size,type)
                    SELECT run_id,relative_path,content_hash,byte_size,type FROM artifacts
                    ORDER BY run_id,relative_path;
            )sql"},
            {"v3-drop-old-tables", R"sql(
                DROP TABLE metric_samples; DROP TABLE metric_aggregates; DROP TABLE artifacts;
                DROP TABLE run_cases; DROP TABLE metric_descriptors;
            )sql"},
            {"v3-install-tables", R"sql(
                ALTER TABLE run_cases_v3 RENAME TO run_cases;
                ALTER TABLE metric_descriptors_v3 RENAME TO metric_descriptors;
                ALTER TABLE metric_samples_v3 RENAME TO metric_samples;
                ALTER TABLE metric_aggregates_v3 RENAME TO metric_aggregates;
                ALTER TABLE artifacts_v3 RENAME TO artifacts;
            )sql"},
            {"v3-restore-indexes", R"sql(
                CREATE INDEX run_cases_lookup_idx ON run_cases(run_id,case_key);
                CREATE INDEX run_cases_history_idx ON run_cases(run_id,case_key);
                CREATE INDEX metric_samples_lookup_idx ON metric_samples(run_id,case_key,metric_id);
            )sql"},
            {"v3-init-sequences", R"sql(
                INSERT INTO sqlite_sequence(name,seq)
                    SELECT name,0 FROM (SELECT 'run_cases' AS name UNION ALL
                        SELECT 'metric_descriptors' UNION ALL SELECT 'metric_samples' UNION ALL
                        SELECT 'metric_aggregates' UNION ALL SELECT 'artifacts') candidates
                    WHERE NOT EXISTS(SELECT 1 FROM sqlite_sequence existing WHERE existing.name=candidates.name);
            )sql"},
            {"v3-record-version",
             "INSERT INTO schema_migrations(version,applied_at_utc) "
             "VALUES(3,strftime('%Y-%m-%dT%H:%M:%SZ','now'));"},
            {"v3-check-integrity", "PRAGMA integrity_check;"},
    }};
    for (const auto& [phase, sql]: phases) {
        if (auto result = Sql(database, sqlite3_exec(database, sql.data(), nullptr, nullptr, nullptr), phase); !result)
            return fail(result.error());
        if (phase == "v3-check-integrity") {
            Statement integrity(database, "PRAGMA integrity_check");
            if (!integrity.ready() || sqlite3_step(integrity.get()) != SQLITE_ROW ||
                sqlite3_column_type(integrity.get(), 0) != SQLITE_TEXT ||
                std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(integrity.get(), 0))) != "ok" ||
                sqlite3_step(integrity.get()) != SQLITE_DONE)
                return fail(MakeError(ErrorCode::migration, "v3 integrity check failed"));
        }
        if (ShouldFailMigrationAfter(phase))
            return fail(
                    MakeError(ErrorCode::migration, "test fault injected after migration phase " + std::string(phase)));
    }
    if (auto result = ValidateV3Schema(database); !result)
        return fail(result.error());
    if (ShouldFailMigrationAfter("v3-validate-schema"))
        return fail(MakeError(ErrorCode::migration, "test fault injected after v3 schema validation"));
    if (in_migration)
        return {};
    if (auto result = Sql(database, sqlite3_exec(database, "COMMIT", nullptr, nullptr, nullptr), "commit v3 migration");
        !result)
        return fail(result.error());
    if (auto result = Sql(database,
                          sqlite3_exec(database, "PRAGMA foreign_keys=ON", nullptr, nullptr, nullptr),
                          "restore foreign keys");
        !result)
        return std::unexpected(result.error());
    return ValidateV3Schema(database);
}

Result<void> RecoverPublishedDirectories(sqlite3* database, const std::filesystem::path& runs_directory) {
    if (auto result =
                Sql(database, sqlite3_exec(database, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), "lock recovery");
        !result)
        return std::unexpected(result.error());
    const auto rollback = [&] { sqlite3_exec(database, "ROLLBACK", nullptr, nullptr, nullptr); };
    std::error_code error;
    for (const auto& entry: std::filesystem::directory_iterator(runs_directory, error)) {
        if (error)
            break;
        if (!entry.is_directory(error) || error)
            continue;
        Statement status(database, "SELECT status FROM runs WHERE run_id=?");
        if (auto result = status.ready(); !result) {
            rollback();
            return std::unexpected(result.error());
        }
        const auto run_id = entry.path().filename().string();
        if (auto result = Bind(database, status.get(), 1, run_id); !result) {
            rollback();
            return std::unexpected(result.error());
        }
        const int step = sqlite3_step(status.get());
        if (step != SQLITE_ROW && step != SQLITE_DONE) {
            rollback();
            return std::unexpected(
                    MakeError(ErrorCode::database, "read recovery status: " + std::string(sqlite3_errmsg(database))));
        }
        const bool keep =
                step == SQLITE_ROW &&
                std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(status.get(), 0))) == "completed";
        if (!keep) {
            std::filesystem::remove_all(entry.path(), error);
            if (error) {
                rollback();
                return std::unexpected(MakeError(ErrorCode::io, "cannot recover unpublished artifact directory"));
            }
        }
    }
    if (error) {
        rollback();
        return std::unexpected(MakeError(ErrorCode::io, "cannot enumerate published artifact directories"));
    }
    return Sql(database, sqlite3_exec(database, "COMMIT", nullptr, nullptr, nullptr), "commit recovery");
}

Result<void> CopyArtifact(const ArtifactInput& artifact, const std::filesystem::path& staging, Artifact& result) {
    if (!IsSafeRelative(artifact.relative_path) || artifact.type.empty()) {
        return std::unexpected(MakeError(ErrorCode::invalid_argument, "artifact path or type is invalid"));
    }
    std::error_code error;
    if (!std::filesystem::is_regular_file(artifact.source_file, error) || error) {
        return std::unexpected(MakeError(ErrorCode::io, "artifact source is not a regular file"));
    }
    const std::uintmax_t size = std::filesystem::file_size(artifact.source_file, error);
    if (error || size > kMaxArtifactBytes) {
        return std::unexpected(MakeError(ErrorCode::io, "artifact is missing or exceeds the storage limit"));
    }
    const auto canonical_path = CanonicalRelative(artifact.relative_path);
    const auto target = staging / canonical_path;
    std::filesystem::create_directories(target.parent_path(), error);
    if (error) {
        return std::unexpected(MakeError(ErrorCode::io, "cannot create artifact directory"));
    }
    std::ifstream input(artifact.source_file, std::ios::binary);
    std::ofstream output(target, std::ios::binary | std::ios::trunc);
    if (!input || !output) {
        return std::unexpected(MakeError(ErrorCode::io, "cannot open artifact file"));
    }
    const auto copied = detail::CopyArtifactBytes(input, output, kMaxArtifactBytes);
    if (!copied)
        return std::unexpected(copied.error());
    output.close();
    if (input.bad() || !input.eof() || !output) {
        return std::unexpected(MakeError(ErrorCode::io, "artifact copy failed"));
    }
    std::ostringstream encoded;
    encoded << "fnv1a64:" << std::hex << copied->hash;
    result = Artifact{.content_hash = encoded.str(),
                      .size = copied->bytes,
                      .type = artifact.type,
                      .relative_path = canonical_path.generic_string()};
    return {};
}

} // namespace

Result<detail::CopiedArtifact>
detail::CopyArtifactBytes(std::istream& input, std::ostream& output, const std::uintmax_t limit) {
    CopiedArtifact copied{0, 14695981039346656037ULL};
    std::array<char, 8192> buffer{};
    for (;;) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (input.bad() || (input.fail() && !input.eof()))
            return std::unexpected(MakeError(ErrorCode::io, "artifact read failed"));
        if (static_cast<std::uintmax_t>(count) > limit - copied.bytes)
            return std::unexpected(MakeError(ErrorCode::io, "artifact exceeded storage limit"));
        output.write(buffer.data(), count);
        if (!output)
            return std::unexpected(MakeError(ErrorCode::io, "artifact write failed"));
        copied.bytes += static_cast<std::uintmax_t>(count);
        for (std::streamsize index = 0; index < count; ++index)
            copied.hash = (copied.hash ^ static_cast<unsigned char>(buffer[static_cast<std::size_t>(index)])) *
                          1099511628211ULL;
        if (input.eof())
            return copied;
    }
}

struct Storage::Impl {
    sqlite3* database = nullptr;
    std::filesystem::path root;
};
Storage::Storage(Impl* impl) noexcept
    : impl_(impl) {
}
Storage::Storage(Storage&& other) noexcept
    : impl_(std::exchange(other.impl_, nullptr)) {
}
Storage& Storage::operator=(Storage&& other) noexcept {
    if (this != &other) {
        if (impl_ != nullptr) {
            sqlite3_close(impl_->database);
            delete impl_;
        }
        impl_ = std::exchange(other.impl_, nullptr);
    }
    return *this;
}
Storage::~Storage() {
    if (impl_ != nullptr) {
        sqlite3_close(impl_->database);
        delete impl_;
    }
}
const std::filesystem::path& Storage::root() const noexcept {
    return impl_->root;
}

Result<Storage> Storage::Open(const std::filesystem::path& root) {
    // Establish the owned layout and connection before inspecting the version ledger.
    std::error_code error;
    std::filesystem::create_directories(root / "staging", error);
    std::filesystem::create_directories(root / "runs", error);
    if (error) {
        return std::unexpected(MakeError(ErrorCode::io, "cannot create storage directories"));
    }
    auto* impl = new Impl{};
    impl->root = std::filesystem::absolute(root);
    if (sqlite3_open_v2((impl->root / "performance-hub.sqlite3").c_str(),
                        &impl->database,
                        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE,
                        nullptr) != SQLITE_OK) {
        const std::string message = impl->database == nullptr ? "cannot open database" : sqlite3_errmsg(impl->database);
        sqlite3_close(impl->database);
        delete impl;
        return std::unexpected(MakeError(ErrorCode::database, message));
    }
    if (sqlite3_busy_timeout(impl->database, 5000) != SQLITE_OK) {
        sqlite3_close(impl->database);
        delete impl;
        return std::unexpected(MakeError(ErrorCode::database, "cannot configure bounded SQLite busy timeout"));
    }
    if (auto result = Sql(impl->database,
                          sqlite3_exec(impl->database,
                                       "PRAGMA foreign_keys = ON; CREATE TABLE IF NOT EXISTS schema_migrations(version "
                                       "INTEGER PRIMARY KEY, applied_at_utc TEXT NOT NULL)",
                                       nullptr,
                                       nullptr,
                                       nullptr),
                          "initialize migration ledger");
        !result) {
        sqlite3_close(impl->database);
        delete impl;
        return std::unexpected(result.error());
    }
    int version = 0;
    {
        Statement version_query(impl->database, "SELECT COALESCE(MAX(version), 0) FROM schema_migrations");
        if (auto result = version_query.ready(); !result || sqlite3_step(version_query.get()) != SQLITE_ROW) {
            version = -1;
        } else
            version = sqlite3_column_int(version_query.get(), 0);
    }
    if (version < 0) {
        sqlite3_close(impl->database);
        delete impl;
        return std::unexpected(MakeError(ErrorCode::migration, "cannot read schema version"));
    }
    if (version > kSchemaVersion) {
        sqlite3_close(impl->database);
        delete impl;
        return std::unexpected(MakeError(ErrorCode::migration, "database schema is newer than this binary"));
    }
    const char* migration_v1 =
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
    if (version < 1) {
        // Schema creation, validation and the version record commit together; failure preserves the old version.
        auto fail = [&](const Error& migration_error) {
            sqlite3_exec(impl->database, "ROLLBACK", nullptr, nullptr, nullptr);
            sqlite3_close(impl->database);
            delete impl;
            return std::unexpected(migration_error);
        };
        if (auto result = Sql(impl->database,
                              sqlite3_exec(impl->database, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                              "begin migration");
            !result)
            return fail(result.error());
        if (auto result = Sql(impl->database,
                              sqlite3_exec(impl->database, migration_v1, nullptr, nullptr, nullptr),
                              "apply migration v1");
            !result)
            return fail(result.error());
        if (auto result = ValidateV1Schema(impl->database, migration_v1); !result)
            return fail(result.error());
        if (auto result = Sql(impl->database,
                              sqlite3_exec(impl->database,
                                           "INSERT INTO schema_migrations(version, applied_at_utc) VALUES(1, "
                                           "strftime('%Y-%m-%dT%H:%M:%SZ','now'))",
                                           nullptr,
                                           nullptr,
                                           nullptr),
                              "record migration v1");
            !result)
            return fail(result.error());
        if (auto result = Sql(impl->database,
                              sqlite3_exec(impl->database, "COMMIT", nullptr, nullptr, nullptr),
                              "commit migration v1");
            !result)
            return fail(result.error());
        version = 1;
    }
    if (version == 1) {
        if (auto result = ValidateV1Schema(impl->database, migration_v1); !result) {
            sqlite3_close(impl->database);
            delete impl;
            return std::unexpected(result.error());
        }
        if (auto result = MigrateV1ToV2(impl->database); !result) {
            sqlite3_close(impl->database);
            delete impl;
            return std::unexpected(result.error());
        }
        version = 3;
    }
    if (version == 2) {
        if (auto result = MigrateV2ToV3(impl->database); !result) {
            sqlite3_close(impl->database);
            delete impl;
            return std::unexpected(result.error());
        }
        version = 3;
    }
    // Validate the complete v3 schema before recovery or serving any API.
    if (version != 3) {
        sqlite3_close(impl->database);
        delete impl;
        return std::unexpected(MakeError(ErrorCode::migration, "unsupported native storage schema"));
    }
    if (auto result = ValidateV3Schema(impl->database); !result) {
        sqlite3_close(impl->database);
        delete impl;
        return std::unexpected(result.error());
    }
    if (auto result = RecoverPublishedDirectories(impl->database, impl->root / "runs"); !result) {
        sqlite3_close(impl->database);
        delete impl;
        return std::unexpected(result.error());
    }
    return Storage(impl);
}

Result<Run> Storage::CreateStage(const RunDraft& draft) {
    if (draft.source.empty() || draft.run_config_json.empty())
        return std::unexpected(MakeError(ErrorCode::invalid_argument, "source and run config are required"));
    RunDraft normalized = draft;
    if (auto result = NormalizeRunDraftProvenance(normalized); !result)
        return std::unexpected(result.error());
    if (auto result = Sql(impl_->database,
                          sqlite3_exec(impl_->database, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                          "begin staged Run creation");
        !result)
        return std::unexpected(result.error());
    const auto rollback = [&] { sqlite3_exec(impl_->database, "ROLLBACK", nullptr, nullptr, nullptr); };
    const Run run{.id = NewId(),
                  .status = RunStatus::staged,
                  .source = draft.source,
                  .started_at_utc = NowUtc(),
                  .ended_at_utc = std::nullopt,
                  .run_config_json = draft.run_config_json,
                  .job_id = draft.job_id,
                  .git_revision = draft.git_revision,
                  .environment_fingerprint = draft.environment_fingerprint,
                  .build_fingerprint = draft.build_fingerprint,
                  .failure_reason = std::nullopt};
    Statement statement(
            impl_->database,
            "INSERT INTO runs(run_id,status,source,started_at_utc,job_id,git_revision,environment_fingerprint,"
            "build_fingerprint,run_config_json,git_branch,git_dirty,tags_json,build_profile,preset_id,preset_revision,"
            "machine_name,os,architecture,compiler,cpu,gpu,import_key,history_seq) "
            "VALUES(?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,(SELECT COALESCE(MAX(history_seq),0)+1 FROM runs))");
    if (auto result = statement.ready(); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    const std::optional<std::string> import_key =
            draft.source == "import" ? std::optional<std::string>(draft.job_id) : std::nullopt;
    const auto bind_text = [&](const int index, const std::string_view value) {
        return Bind(impl_->database, statement.get(), index, value);
    };
    const auto bind_optional_text = [&](const int index, const std::optional<std::string>& value) {
        return BindOptionalText(impl_->database, statement.get(), index, value);
    };
    const std::array<Result<void>, 22> bindings{
            bind_text(1, run.id),
            bind_text(2, "staged"),
            bind_text(3, draft.source),
            bind_text(4, run.started_at_utc),
            bind_text(5, draft.job_id),
            bind_text(6, draft.git_revision),
            bind_text(7, draft.environment_fingerprint),
            bind_text(8, draft.build_fingerprint),
            bind_text(9, draft.run_config_json),
            bind_optional_text(10, normalized.git_branch),
            BindOptionalBool(impl_->database, statement.get(), 11, normalized.git_dirty),
            bind_optional_text(12, normalized.tags_json),
            bind_optional_text(13, normalized.build_profile),
            bind_optional_text(14, normalized.preset_id),
            BindOptionalInt(impl_->database, statement.get(), 15, normalized.preset_revision),
            bind_optional_text(16, normalized.machine_name),
            bind_optional_text(17, normalized.os),
            bind_optional_text(18, normalized.architecture),
            bind_optional_text(19, normalized.compiler),
            bind_optional_text(20, normalized.cpu),
            bind_optional_text(21, normalized.gpu),
            bind_optional_text(22, import_key),
    };
    for (const auto& result: bindings)
        if (!result) {
            rollback();
            return std::unexpected(result.error());
        }
    if (auto result = Sql(impl_->database, sqlite3_step(statement.get()), "insert staged Run"); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (auto result = InsertRunTags(impl_->database, run.id, normalized.tags); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (auto result = Sql(impl_->database,
                          sqlite3_exec(impl_->database, "COMMIT", nullptr, nullptr, nullptr),
                          "commit staged Run creation");
        !result) {
        rollback();
        return std::unexpected(result.error());
    }
    return run;
}

Result<void> Storage::Complete(const std::string& run_id, const std::vector<ArtifactInput>& inputs) {
    return CompleteImport(run_id, inputs, {});
}

Result<void> Storage::CompleteImport(const std::string& runId,
                                     const std::vector<ArtifactInput>& inputs,
                                     const MeasurementsInput& measurements) {
    for (const auto& descriptor: measurements.Descriptors)
        if (descriptor.Id.empty() || descriptor.GroupPath.empty() || descriptor.Unit.empty() ||
            (descriptor.Optimization != "minimize" && descriptor.Optimization != "maximize" &&
             descriptor.Optimization != "neutral"))
            return std::unexpected(MakeError(ErrorCode::invalid_argument, "invalid metric descriptor"));
    for (const auto& item: measurements.Cases)
        if (item.Key.empty() || (item.Outcome != "measured" && item.Outcome != "skipped" && item.Outcome != "error"))
            return std::unexpected(MakeError(ErrorCode::invalid_argument, "invalid run case"));
    for (const auto& item: measurements.Samples)
        if (item.Repetition < 0 || !std::isfinite(item.Value))
            return std::unexpected(MakeError(ErrorCode::invalid_argument, "invalid metric sample"));
    for (const auto& item: measurements.Aggregates)
        if (item.Name.empty() || !std::isfinite(item.Value))
            return std::unexpected(MakeError(ErrorCode::invalid_argument, "invalid metric aggregate"));
    // Prepare bounded private copies without holding the writer lock; no published files change in this phase.
    auto current = Read(runId);
    if (!current)
        return std::unexpected(current.error());
    if (current->status != RunStatus::staged)
        return std::unexpected(MakeError(ErrorCode::conflict, "only staged runs can be completed"));
    const auto staging = impl_->root / "staging" / NewId();
    std::error_code filesystem_error;
    std::filesystem::create_directories(staging, filesystem_error);
    if (filesystem_error)
        return std::unexpected(MakeError(ErrorCode::io, "cannot create staging directory"));
    std::vector<Artifact> artifacts;
    artifacts.reserve(inputs.size());
    std::unordered_set<std::string> artifact_paths;
    for (const auto& input: inputs) {
        Artifact artifact{};
        if (auto result = CopyArtifact(input, staging, artifact); !result) {
            std::filesystem::remove_all(staging, filesystem_error);
            return std::unexpected(result.error());
        }
        if (!artifact_paths.insert(artifact.relative_path.generic_string()).second) {
            std::filesystem::remove_all(staging, filesystem_error);
            return std::unexpected(MakeError(ErrorCode::invalid_argument, "duplicate canonical artifact path"));
        }
        artifacts.push_back(std::move(artifact));
    }
    auto rollback = [&] {
        // Call only after a successful rename: this directory belongs to this attempt.
        // Remove it before releasing the SQLite writer lock so recovery cannot race the cleanup.
        std::filesystem::remove_all(impl_->root / "runs" / runId, filesystem_error);
        sqlite3_exec(impl_->database, "ROLLBACK", nullptr, nullptr, nullptr);
    };
    if (auto result = Sql(impl_->database,
                          sqlite3_exec(impl_->database, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                          "begin completion");
        !result) {
        std::filesystem::remove_all(staging, filesystem_error);
        return std::unexpected(result.error());
    }
    const auto published = impl_->root / "runs" / runId;
    // Another writer may have finished while we copied. Recheck before touching its directory.
    current = Read(runId);
    if (!current || current->status != RunStatus::staged) {
        std::filesystem::remove_all(staging, filesystem_error);
        sqlite3_exec(impl_->database, "ROLLBACK", nullptr, nullptr, nullptr);
        return std::unexpected(current ? MakeError(ErrorCode::conflict, "only staged runs can be completed")
                                       : current.error());
    }
    if (std::filesystem::exists(published, filesystem_error) || filesystem_error) {
        std::filesystem::remove_all(staging, filesystem_error);
        sqlite3_exec(impl_->database, "ROLLBACK", nullptr, nullptr, nullptr);
        return std::unexpected(MakeError(ErrorCode::conflict, "published directory already exists; recovery required"));
    }
    // Move the entire directory before committing the rows that reference it. If the process
    // stops between rename and commit, recovery takes the same writer lock and removes the
    // directory because the run is not completed. It keeps directories for completed runs.
    std::filesystem::rename(staging, published, filesystem_error);
    if (filesystem_error) {
        std::filesystem::remove_all(staging, filesystem_error);
        sqlite3_exec(impl_->database, "ROLLBACK", nullptr, nullptr, nullptr);
        return std::unexpected(MakeError(ErrorCode::io, "cannot atomically publish artifacts"));
    }
    CrashAfterTestPoint("after-artifact-rename");
    Statement insert(impl_->database,
                     "INSERT INTO artifacts(run_id,relative_path,content_hash,byte_size,type) VALUES(?,?,?,?,?)");
    if (auto result = insert.ready(); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    for (const auto& artifact: artifacts) {
        sqlite3_reset(insert.get());
        sqlite3_clear_bindings(insert.get());
        const std::array<std::string, 5> values{runId,
                                                artifact.relative_path.generic_string(),
                                                artifact.content_hash,
                                                std::to_string(artifact.size),
                                                artifact.type};
        for (std::size_t index = 0; index < values.size(); ++index)
            if (auto result = Bind(impl_->database, insert.get(), static_cast<int>(index + 1U), values[index]);
                !result) {
                rollback();
                return std::unexpected(result.error());
            }
        if (auto result = Sql(impl_->database, sqlite3_step(insert.get()), "insert artifact"); !result) {
            rollback();
            return std::unexpected(result.error());
        }
    }
    // Samples, aggregates, descriptors and terminal status share one SQLite transaction.
    Statement caseInsert(impl_->database, "INSERT INTO run_cases(run_id,case_key,outcome) VALUES(?,?,?)");
    Statement descriptorInsert(impl_->database,
                               "INSERT OR IGNORE INTO metric_descriptors(metric_id,group_path,unit,optimization,"
                               "allowed_aggregates) VALUES(?,?,?,?,?)");
    Statement descriptorRead(impl_->database,
                             "SELECT group_path,unit,optimization,allowed_aggregates FROM metric_descriptors "
                             "WHERE metric_id=?");
    Statement sampleInsert(impl_->database,
                           "INSERT INTO metric_samples(run_id,case_key,metric_id,repetition,value) VALUES(?,?,?,?,?)");
    Statement aggregateInsert(impl_->database,
                              "INSERT INTO metric_aggregates(run_id,case_key,metric_id,aggregate_name,value) "
                              "VALUES(?,?,?,?,?)");
    for (const auto* statement: {&caseInsert, &descriptorInsert, &descriptorRead, &sampleInsert, &aggregateInsert})
        if (auto result = statement->ready(); !result) {
            rollback();
            return std::unexpected(result.error());
        }
    auto bindTexts = [&](sqlite3_stmt* statement, const std::vector<std::string_view>& values) -> Result<void> {
        sqlite3_reset(statement);
        sqlite3_clear_bindings(statement);
        for (std::size_t index = 0; index < values.size(); ++index)
            if (auto result = Bind(impl_->database, statement, static_cast<int>(index + 1U), values[index]); !result)
                return result;
        return {};
    };
    for (const auto& item: measurements.Cases) {
        if (auto result = bindTexts(caseInsert.get(), {runId, item.Key, item.Outcome});
            !result || !(result = Sql(impl_->database, sqlite3_step(caseInsert.get()), "insert run case"))) {
            rollback();
            return std::unexpected(result.error());
        }
    }
    for (const auto& item: measurements.Descriptors) {
        if (auto result = bindTexts(descriptorInsert.get(),
                                    {item.Id, item.GroupPath, item.Unit, item.Optimization, item.AllowedAggregates});
            !result || !(result = Sql(impl_->database, sqlite3_step(descriptorInsert.get()), "insert descriptor"))) {
            rollback();
            return std::unexpected(result.error());
        }
        if (auto result = bindTexts(descriptorRead.get(), {item.Id}); !result) {
            rollback();
            return std::unexpected(result.error());
        }
        if (sqlite3_step(descriptorRead.get()) != SQLITE_ROW ||
            std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(descriptorRead.get(), 0))) !=
                    item.GroupPath ||
            std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(descriptorRead.get(), 1))) !=
                    item.Unit ||
            std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(descriptorRead.get(), 2))) !=
                    item.Optimization ||
            std::string_view(reinterpret_cast<const char*>(sqlite3_column_text(descriptorRead.get(), 3))) !=
                    item.AllowedAggregates) {
            rollback();
            return std::unexpected(MakeError(ErrorCode::conflict, "metric descriptor identity changed"));
        }
    }
    for (const auto& item: measurements.Samples) {
        if (auto result = bindTexts(sampleInsert.get(), {runId, item.CaseKey, item.MetricId});
            !result || sqlite3_bind_int(sampleInsert.get(), 4, item.Repetition) != SQLITE_OK ||
            sqlite3_bind_double(sampleInsert.get(), 5, item.Value) != SQLITE_OK ||
            !(result = Sql(impl_->database, sqlite3_step(sampleInsert.get()), "insert metric sample"))) {
            rollback();
            return std::unexpected(result ? MakeError(ErrorCode::database, "bind metric sample") : result.error());
        }
    }
    for (const auto& item: measurements.Aggregates) {
        if (auto result = bindTexts(aggregateInsert.get(), {runId, item.CaseKey, item.MetricId, item.Name});
            !result || sqlite3_bind_double(aggregateInsert.get(), 5, item.Value) != SQLITE_OK ||
            !(result = Sql(impl_->database, sqlite3_step(aggregateInsert.get()), "insert metric aggregate"))) {
            rollback();
            return std::unexpected(result ? MakeError(ErrorCode::database, "bind metric aggregate") : result.error());
        }
    }
    Statement update(impl_->database,
                     "UPDATE runs SET status='completed', ended_at_utc=? WHERE run_id=? AND status='staged'");
    if (auto result = update.ready(); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    const auto ended = NowUtc();
    if (auto result = Bind(impl_->database, update.get(), 1, ended); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (auto result = Bind(impl_->database, update.get(), 2, runId); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (auto result = Sql(impl_->database, sqlite3_step(update.get()), "complete run");
        !result || sqlite3_changes(impl_->database) != 1) {
        rollback();
        return std::unexpected(MakeError(ErrorCode::conflict, "run completion was not applied"));
    }
    CrashAfterTestPoint("before-completion-commit");
    if (auto result = Sql(impl_->database,
                          sqlite3_exec(impl_->database, "COMMIT", nullptr, nullptr, nullptr),
                          "commit completion");
        !result) {
        rollback();
        return std::unexpected(result.error());
    }
    CrashAfterTestPoint("after-completion-commit");
    return {};
}

Result<Run> Storage::EnsureJobRun(const RunDraft& draft, const std::string_view job_id, const std::string_view run_id) {
    if (job_id.empty() || run_id.empty() || draft.source.empty() || draft.run_config_json.empty() ||
        draft.job_id != job_id)
        return std::unexpected(
                MakeError(ErrorCode::invalid_argument, "job identity and immutable snapshot are required"));
    RunDraft normalized = draft;
    if (auto result = NormalizeRunDraftProvenance(normalized); !result)
        return std::unexpected(result.error());
    if (auto result = Sql(impl_->database,
                          sqlite3_exec(impl_->database, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                          "begin ensure job run");
        !result)
        return std::unexpected(result.error());
    const auto rollback = [&] { sqlite3_exec(impl_->database, "ROLLBACK", nullptr, nullptr, nullptr); };
    Statement existing(
            impl_->database,
            "SELECT run_id,status,source,started_at_utc,ended_at_utc,run_config_json,job_id,git_revision,"
            "environment_fingerprint,build_fingerprint,failure_reason,canonical_job_id,created_at_utc,git_branch,"
            "git_dirty,tags_json,build_profile,preset_id,preset_revision,machine_name,os,architecture,compiler,cpu,gpu "
            "FROM runs WHERE run_id=? OR canonical_job_id=?");
    if (auto result = existing.ready(); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (auto result = Bind(impl_->database, existing.get(), 1, run_id); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (auto result = Bind(impl_->database, existing.get(), 2, job_id); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    const int found = sqlite3_step(existing.get());
    if (found == SQLITE_ROW) {
        const auto column_text = [&](const int index) {
            const auto* value = sqlite3_column_text(existing.get(), index);
            return value == nullptr ? std::string{} : std::string(reinterpret_cast<const char*>(value));
        };
        const auto optional_text = [&](const int index) -> std::optional<std::string> {
            if (sqlite3_column_type(existing.get(), index) == SQLITE_NULL)
                return std::nullopt;
            return column_text(index);
        };
        auto run = ReadRow(existing.get());
        const std::string stored_run = column_text(0);
        const std::string stored_source = column_text(2);
        const std::string stored_started = column_text(3);
        const std::string stored_snapshot = column_text(5);
        const std::string stored_legacy_job = column_text(6);
        const std::string stored_revision = column_text(7);
        const std::string stored_environment = column_text(8);
        const std::string stored_build = column_text(9);
        const std::string stored_canonical_job = column_text(11);
        const std::string stored_created = column_text(12);
        const auto stored_git_branch = optional_text(13);
        const auto stored_git_dirty = sqlite3_column_type(existing.get(), 14) == SQLITE_NULL
                                            ? std::optional<bool>{}
                                            : std::optional<bool>{sqlite3_column_int(existing.get(), 14) != 0};
        const auto stored_tags_json = optional_text(15);
        const auto stored_build_profile = optional_text(16);
        const auto stored_preset_id = optional_text(17);
        const auto stored_preset_revision = sqlite3_column_type(existing.get(), 18) == SQLITE_NULL
                                                  ? std::optional<int>{}
                                                  : std::optional<int>{sqlite3_column_int(existing.get(), 18)};
        const auto stored_machine_name = optional_text(19);
        const auto stored_os = optional_text(20);
        const auto stored_architecture = optional_text(21);
        const auto stored_compiler = optional_text(22);
        const auto stored_cpu = optional_text(23);
        const auto stored_gpu = optional_text(24);
        const int duplicate = sqlite3_step(existing.get());
        const bool same =
                duplicate == SQLITE_DONE && stored_run == run_id && stored_source == draft.source &&
                stored_legacy_job == job_id && stored_canonical_job == job_id &&
                stored_snapshot == draft.run_config_json && stored_started == draft.started_at_utc.value_or("") &&
                stored_created == draft.created_at_utc.value_or("") && stored_revision == draft.git_revision &&
                stored_environment == draft.environment_fingerprint && stored_build == draft.build_fingerprint &&
                stored_git_branch == normalized.git_branch && stored_git_dirty == normalized.git_dirty &&
                stored_tags_json == normalized.tags_json && stored_build_profile == normalized.build_profile &&
                stored_preset_id == normalized.preset_id && stored_preset_revision == normalized.preset_revision &&
                stored_machine_name == normalized.machine_name && stored_os == normalized.os &&
                stored_architecture == normalized.architecture && stored_compiler == normalized.compiler &&
                stored_cpu == normalized.cpu && stored_gpu == normalized.gpu &&
                RunTagsMatch(impl_->database, run_id, normalized.tags);
        if (!same) {
            rollback();
            return std::unexpected(
                    MakeError(ErrorCode::conflict, "JobId is already linked to a different immutable Run"));
        }
        if (auto result = Sql(impl_->database,
                              sqlite3_exec(impl_->database, "COMMIT", nullptr, nullptr, nullptr),
                              "commit idempotent ensure");
            !result) {
            rollback();
            return std::unexpected(result.error());
        }
        return run;
    }
    if (found != SQLITE_DONE) {
        auto error =
                MakeError(ErrorCode::database, "lookup ensured Run: " + std::string(sqlite3_errmsg(impl_->database)));
        rollback();
        return std::unexpected(error);
    }
    Statement insert(impl_->database,
                     "INSERT INTO runs(run_id,status,source,started_at_utc,created_at_utc,job_id,git_revision,"
                     "environment_fingerprint,build_fingerprint,run_config_json,canonical_job_id,import_key,git_branch,"
                     "git_dirty,"
                     "tags_json,build_profile,preset_id,preset_revision,machine_name,os,architecture,compiler,cpu,gpu,"
                     "history_seq) "
                     "VALUES(?,'staged',?,CASE WHEN ?='' THEN NULL ELSE ? END,CASE WHEN ?='' THEN NULL ELSE ? END,"
                     "?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,(SELECT COALESCE(MAX(history_seq),0)+1 FROM runs))");
    if (auto result = insert.ready(); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    const std::string started_at = draft.started_at_utc.value_or("");
    const std::string created_at = draft.created_at_utc.value_or("");
    int index = 1;
    const auto bind_text = [&](const std::string_view value) {
        return Bind(impl_->database, insert.get(), index++, value);
    };
    const auto bind_optional_text = [&](const std::optional<std::string>& value) {
        return BindOptionalText(impl_->database, insert.get(), index++, value);
    };
    const std::array<Result<void>, 25> bindings{
            bind_text(run_id),
            bind_text(draft.source),
            bind_text(started_at),
            bind_text(started_at),
            bind_text(created_at),
            bind_text(created_at),
            bind_text(job_id),
            bind_text(draft.git_revision),
            bind_text(draft.environment_fingerprint),
            bind_text(draft.build_fingerprint),
            bind_text(draft.run_config_json),
            bind_text(job_id),
            bind_text(job_id),
            bind_optional_text(normalized.git_branch),
            BindOptionalBool(impl_->database, insert.get(), index++, normalized.git_dirty),
            bind_optional_text(normalized.tags_json),
            bind_optional_text(normalized.build_profile),
            bind_optional_text(normalized.preset_id),
            BindOptionalInt(impl_->database, insert.get(), index++, normalized.preset_revision),
            bind_optional_text(normalized.machine_name),
            bind_optional_text(normalized.os),
            bind_optional_text(normalized.architecture),
            bind_optional_text(normalized.compiler),
            bind_optional_text(normalized.cpu),
            bind_optional_text(normalized.gpu),
    };
    for (const auto& result: bindings)
        if (!result) {
            rollback();
            return std::unexpected(result.error());
        }
    if (auto result = Sql(impl_->database, sqlite3_step(insert.get()), "insert ensured Run"); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (auto result = InsertRunTags(impl_->database, run_id, normalized.tags); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (auto result = Sql(impl_->database,
                          sqlite3_exec(impl_->database, "COMMIT", nullptr, nullptr, nullptr),
                          "commit ensured Run");
        !result) {
        rollback();
        return std::unexpected(result.error());
    }
    return Run{.id = std::string(run_id),
               .status = RunStatus::staged,
               .source = draft.source,
               .started_at_utc = draft.started_at_utc.value_or(""),
               .ended_at_utc = std::nullopt,
               .run_config_json = draft.run_config_json,
               .job_id = std::string(job_id),
               .git_revision = draft.git_revision,
               .environment_fingerprint = draft.environment_fingerprint,
               .build_fingerprint = draft.build_fingerprint,
               .failure_reason = std::nullopt};
}

Result<void> Storage::ReconcileJobRunLink(const std::string_view job_id,
                                          const std::string_view run_id,
                                          const std::string_view immutable_snapshot) {
    if (job_id.empty() || run_id.empty() || immutable_snapshot.empty())
        return std::unexpected(MakeError(ErrorCode::invalid_argument, "verified legacy link evidence is incomplete"));
    if (auto result = Sql(impl_->database,
                          sqlite3_exec(impl_->database, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                          "begin legacy Job link reconciliation");
        !result)
        return std::unexpected(result.error());
    const auto rollback = [&] { sqlite3_exec(impl_->database, "ROLLBACK", nullptr, nullptr, nullptr); };
    Statement existing(impl_->database,
                       "SELECT canonical_job_id FROM runs WHERE run_id=? AND job_id=? AND run_config_json=? "
                       "AND source='import' AND status IN ('completed','failed')");
    if (auto result = existing.ready(); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    const std::array<std::string_view, 3> lookup{run_id, job_id, immutable_snapshot};
    for (std::size_t index = 0; index < lookup.size(); ++index)
        if (auto result = Bind(impl_->database, existing.get(), static_cast<int>(index + 1U), lookup[index]); !result) {
            rollback();
            return std::unexpected(result.error());
        }
    if (sqlite3_step(existing.get()) != SQLITE_ROW) {
        rollback();
        return std::unexpected(MakeError(ErrorCode::conflict, "legacy Run does not match verified Job evidence"));
    }
    const auto* canonical = sqlite3_column_text(existing.get(), 0);
    if (canonical != nullptr && std::string_view(reinterpret_cast<const char*>(canonical)) != job_id) {
        rollback();
        return std::unexpected(MakeError(ErrorCode::conflict, "legacy Run is already linked to another Job"));
    }
    if (sqlite3_reset(existing.get()) != SQLITE_OK) {
        rollback();
        return std::unexpected(MakeError(ErrorCode::database, "cannot release legacy Run lookup"));
    }
    Statement update(impl_->database,
                     "UPDATE runs SET canonical_job_id=? WHERE run_id=? AND job_id=? "
                     "AND run_config_json=? AND source='import' AND status IN ('completed','failed') "
                     "AND (canonical_job_id IS NULL OR canonical_job_id=?)");
    if (auto result = update.ready(); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    const std::array<std::string_view, 5> values{job_id, run_id, job_id, immutable_snapshot, job_id};
    for (std::size_t index = 0; index < values.size(); ++index)
        if (auto result = Bind(impl_->database, update.get(), static_cast<int>(index + 1), values[index]); !result) {
            rollback();
            return std::unexpected(result.error());
        }
    if (auto result = Sql(impl_->database, sqlite3_step(update.get()), "reconcile legacy Job link"); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (sqlite3_changes(impl_->database) != 1) {
        rollback();
        return std::unexpected(MakeError(ErrorCode::conflict, "legacy Run link was not reconciled"));
    }
    return Sql(impl_->database,
               sqlite3_exec(impl_->database, "COMMIT", nullptr, nullptr, nullptr),
               "commit legacy Job link reconciliation");
}

Result<void>
Storage::FinalizeJobRun(const std::string_view run_id, const RunStatus status, const std::string_view reason) {
    std::string_view state;
    switch (status) {
    case RunStatus::failed:
        state = "failed";
        break;
    case RunStatus::interrupted:
        state = "interrupted";
        break;
    case RunStatus::cancelled:
        state = "cancelled";
        break;
    default:
        return std::unexpected(
                MakeError(ErrorCode::invalid_argument, "terminal status must be failed, interrupted or cancelled"));
    }
    if (run_id.empty() || (status == RunStatus::failed && reason.empty()))
        return std::unexpected(
                MakeError(ErrorCode::invalid_argument, "terminal Run identity and failure reason are required"));
    if (auto result = Sql(impl_->database,
                          sqlite3_exec(impl_->database, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr),
                          "begin terminal Run finalization");
        !result)
        return std::unexpected(result.error());
    const auto rollback = [&] { sqlite3_exec(impl_->database, "ROLLBACK", nullptr, nullptr, nullptr); };
    Statement current(impl_->database, "SELECT status,failure_reason FROM runs WHERE run_id=?");
    if (auto result = current.ready(); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (auto result = Bind(impl_->database, current.get(), 1, run_id); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (sqlite3_step(current.get()) != SQLITE_ROW) {
        rollback();
        return std::unexpected(MakeError(ErrorCode::not_found, "Run to finalize does not exist"));
    }
    const auto* current_status = sqlite3_column_text(current.get(), 0);
    const auto* current_reason = sqlite3_column_text(current.get(), 1);
    const std::string stored_status = current_status == nullptr ? "" : reinterpret_cast<const char*>(current_status);
    const std::string stored_reason = current_reason == nullptr ? "" : reinterpret_cast<const char*>(current_reason);
    if (sqlite3_reset(current.get()) != SQLITE_OK) {
        rollback();
        return std::unexpected(MakeError(ErrorCode::database, "cannot release terminal Run lookup"));
    }
    if (stored_status == state && stored_reason == reason) {
        return Sql(impl_->database,
                   sqlite3_exec(impl_->database, "COMMIT", nullptr, nullptr, nullptr),
                   "commit idempotent terminal Run finalization");
    }
    if (stored_status != "staged") {
        rollback();
        return std::unexpected(MakeError(ErrorCode::conflict, "only staged Runs can be finalized"));
    }
    Statement update(impl_->database,
                     "UPDATE runs SET status=?,ended_at_utc=?,failure_reason=? WHERE run_id=? AND status='staged'");
    if (auto result = update.ready(); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    const auto now = NowUtc();
    const std::array<std::string_view, 4> values{state, now, reason, run_id};
    for (std::size_t index = 0; index < values.size(); ++index)
        if (auto result = Bind(impl_->database, update.get(), static_cast<int>(index + 1), values[index]); !result) {
            rollback();
            return std::unexpected(result.error());
        }
    if (auto result = Sql(impl_->database, sqlite3_step(update.get()), "finalize terminal Run"); !result) {
        rollback();
        return std::unexpected(result.error());
    }
    if (sqlite3_changes(impl_->database) != 1) {
        rollback();
        return std::unexpected(MakeError(ErrorCode::conflict, "terminal Run transition was not applied"));
    }
    return Sql(impl_->database,
               sqlite3_exec(impl_->database, "COMMIT", nullptr, nullptr, nullptr),
               "commit terminal Run finalization");
}

Result<void> Storage::Fail(const std::string& run_id, const std::string_view reason) {
    return FinalizeJobRun(run_id, RunStatus::failed, reason);
}

Result<Run> Storage::Read(std::string_view run_id) const {
    Statement statement(impl_->database,
                        "SELECT "
                        "run_id,status,source,started_at_utc,ended_at_utc,run_config_json,job_id,git_revision,"
                        "environment_fingerprint,build_fingerprint,failure_reason FROM runs WHERE run_id=?");
    if (auto result = statement.ready(); !result)
        return std::unexpected(result.error());
    if (auto result = Bind(impl_->database, statement.get(), 1, run_id); !result)
        return std::unexpected(result.error());
    const int step = sqlite3_step(statement.get());
    if (step == SQLITE_DONE)
        return std::unexpected(MakeError(ErrorCode::not_found, "run does not exist"));
    if (auto result = Sql(impl_->database, step, "read run"); !result)
        return std::unexpected(result.error());
    auto run = ReadRow(statement.get());
    if (run.status == RunStatus::completed) {
        if (auto result = VerifyArtifacts(impl_->database, impl_->root, run); !result)
            return std::unexpected(result.error());
    }
    return run;
}

Result<RunPage> Storage::List(const std::size_t limit, const std::optional<std::string_view> after_id) const {
    if (limit == 0U || limit > 1000U)
        return std::unexpected(MakeError(ErrorCode::invalid_argument, "page limit must be 1..1000"));
    Statement statement(impl_->database,
                        "SELECT "
                        "run_id,status,source,started_at_utc,ended_at_utc,run_config_json,job_id,git_revision,"
                        "environment_fingerprint,build_fingerprint,failure_reason FROM runs WHERE "
                        "(?1='' OR run_id>?1) ORDER BY run_id LIMIT ?2");
    if (auto result = statement.ready(); !result)
        return std::unexpected(result.error());
    const std::string_view cursor = after_id.value_or("");
    if (auto result = Bind(impl_->database, statement.get(), 1, cursor); !result)
        return std::unexpected(result.error());
    if (auto result = Sql(impl_->database,
                          sqlite3_bind_int64(statement.get(), 2, static_cast<sqlite3_int64>(limit + 1U)),
                          "bind limit");
        !result)
        return std::unexpected(result.error());
    RunPage page{};
    int step = SQLITE_DONE;
    while ((step = sqlite3_step(statement.get())) == SQLITE_ROW) {
        if (page.runs.size() == limit) {
            page.next_cursor = page.runs.back().id;
            break;
        }
        page.runs.push_back(ReadRow(statement.get()));
    }
    if (step != SQLITE_ROW && step != SQLITE_DONE)
        return std::unexpected(
                MakeError(ErrorCode::database, "list runs: " + std::string(sqlite3_errmsg(impl_->database))));
    return page;
}

} // namespace graphics_engine::performance_hub
