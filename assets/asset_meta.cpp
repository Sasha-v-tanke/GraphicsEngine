#include "asset_meta.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <thread>
#include <unistd.h>
#include <vector>

#include <sys/file.h>
#include <sys/stat.h>

namespace NAssets {
namespace {

[[nodiscard]] std::expected<std::pair<std::string, std::string>, std::string> ParseLine(const std::string& line) {
    const auto separator = line.find('=');
    if (separator == std::string::npos || separator == 0 || separator + 1 == line.size()) {
        return std::unexpected("metadata lines must be non-empty key=value pairs");
    }
    return std::pair{line.substr(0, separator), line.substr(separator + 1)};
}

[[nodiscard]] bool IsSingleLineField(const std::string& value) {
    return !value.empty() && value.find_first_of("\r\n") == std::string::npos;
}

[[nodiscard]] bool IsSettingKey(const std::string& value) {
    return IsSingleLineField(value) && value.find('=') == std::string::npos;
}

[[nodiscard]] bool HasMetaSuffix(const std::filesystem::path& path) {
    const auto name = path.filename().string();
    if (name.size() < 5)
        return false;
    auto suffix = name.substr(name.size() - 5);
    for (char& character: suffix) {
        if (character >= 'A' && character <= 'Z')
            character = static_cast<char>(character - 'A' + 'a');
    }
    return suffix == ".meta";
}

class TemporaryFile final {
public:
    explicit TemporaryFile(const std::string& path) noexcept
        : Path(path) {
        Descriptor = ::open(Path.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    }
    ~TemporaryFile() {
        if (Descriptor >= 0)
            ::close(Descriptor);
        if (Created)
            ::unlink(Path.c_str());
    }
    TemporaryFile(const TemporaryFile&) = delete;
    TemporaryFile& operator=(const TemporaryFile&) = delete;
    const std::string& Path;
    int Descriptor = -1;
    bool Created = false;
};

class RootLock final {
public:
    explicit RootLock(const std::filesystem::path& path)
        : Descriptor(::open(path.c_str(), O_RDWR | O_CREAT | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC, 0600)) {
    }
    ~RootLock() {
        if (Descriptor >= 0)
            ::close(Descriptor);
    }
    RootLock(const RootLock&) = delete;
    RootLock& operator=(const RootLock&) = delete;

    [[nodiscard]] std::expected<void, std::string> Acquire() const {
        struct stat info{};
        if (Descriptor < 0 || ::fstat(Descriptor, &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1)
            return std::unexpected("cannot open regular exclusive root lock");
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(MetaLockWaitMilliseconds);
        for (;;) {
            if (::flock(Descriptor, LOCK_EX | LOCK_NB) == 0)
                return {};
            if (errno != EWOULDBLOCK && errno != EAGAIN && errno != EINTR)
                return std::unexpected("root lock unsupported or unavailable");
            if (std::chrono::steady_clock::now() >= deadline)
                return std::unexpected("asset root busy");
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
    }

private:
    int Descriptor;
};

[[nodiscard]] std::expected<std::filesystem::path, std::string> ResolveSource(const std::filesystem::path& suppliedRoot,
                                                                              const std::filesystem::path& root,
                                                                              const std::filesystem::path& source) {
    const auto relative =
            source.is_absolute() ? source.lexically_relative(std::filesystem::absolute(suppliedRoot)) : source;
    if (relative.empty() || relative.is_absolute())
        return std::unexpected("source must be inside asset root");
    auto path = root;
    for (const auto& component: relative) {
        if (component == "..")
            return std::unexpected("source escapes asset root");
        if (component == ".")
            continue;
        path /= component;
        if (std::filesystem::is_symlink(std::filesystem::symlink_status(path)))
            return std::unexpected("symlink source paths are not supported");
    }
    struct stat info{};
    if (path == root || ::stat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) || info.st_nlink != 1)
        return std::unexpected("source must be an existing unaliased regular file");
    if (HasMetaSuffix(path) || path.filename() == ".asset-meta.lock" ||
        path.filename().string().find(".meta.tmp.") != std::string::npos)
        return std::unexpected("source uses reserved metadata name");
    return path;
}

[[nodiscard]] std::expected<void, std::string>
CheckRoot(const std::filesystem::path& root, const std::filesystem::path& target, AssetId candidate) {
    std::vector<std::filesystem::path> paths;
    std::size_t entries = 0;
    std::filesystem::recursive_directory_iterator iterator(root), end;
    for (; iterator != end; ++iterator) {
        if (++entries > MaxMetaScanEntries || static_cast<std::size_t>(iterator.depth()) >= MaxMetaScanDepth)
            return std::unexpected("asset root traversal limit exceeded");
        const auto status = iterator->symlink_status();
        if (std::filesystem::is_symlink(status))
            return std::unexpected("symlink in asset root: " + iterator->path().string());
        if (HasMetaSuffix(iterator->path())) {
            if (!iterator->path().filename().string().ends_with(".meta"))
                return std::unexpected("non-canonical metadata suffix (expected .meta): " + iterator->path().string());
            if (!std::filesystem::is_regular_file(status))
                return std::unexpected("non-regular metadata: " + iterator->path().string());
            paths.push_back(iterator->path());
        }
    }
    std::sort(paths.begin(), paths.end());
    std::map<AssetId, std::filesystem::path> identities;
    std::uintmax_t bytes = 0;
    for (const auto& path: paths) {
        const auto size = std::filesystem::file_size(path);
        if (size > MaxMetaBytes || size > MaxMetaScanBytes - bytes)
            return std::unexpected("asset root metadata byte limit exceeded");
        bytes += size;
        auto source = path;
        source.replace_extension();
        const auto metadata = ReadMeta(source);
        if (!metadata)
            return std::unexpected(path.string() + ": " + metadata.error());
        const auto [existing, inserted] = identities.emplace(metadata->Id, path);
        if (!inserted)
            return std::unexpected("duplicate AssetId " + metadata->Id.ToString() + ": " + existing->second.string() +
                                   " / " + path.string());
    }
    const auto conflict = identities.find(candidate);
    if (conflict != identities.end())
        return std::unexpected("duplicate AssetId " + candidate.ToString() + ": " + conflict->second.string() + " / " +
                               target.string());
    return {};
}

[[nodiscard]] std::expected<void, std::string> WriteAll(int descriptor, const std::string& data) {
    std::size_t offset = 0;
    while (offset < data.size()) {
        const auto written = ::write(descriptor, data.data() + offset, data.size() - offset);
        if (written <= 0)
            return std::unexpected("cannot write asset metadata");
        offset += static_cast<std::size_t>(written);
    }
    return {};
}

} // namespace

std::filesystem::path MetaPathFor(const std::filesystem::path& source) {
    return source.string() + ".meta";
}

std::expected<AssetMeta, std::string> ReadMeta(const std::filesystem::path& source) {
    std::ifstream input(MetaPathFor(source), std::ios::binary);
    if (!input)
        return std::unexpected("cannot open asset metadata");

    AssetMeta result;
    bool idSeen = false, importerSeen = false, schemaSeen = false;
    std::string line;
    std::size_t bytes = 0;
    while (input.peek() != std::char_traits<char>::eof()) {
        line.clear();
        char character;
        while (input.get(character)) {
            if (++bytes > MaxMetaBytes)
                return std::unexpected("metadata exceeds byte limit");
            if (character == '\n')
                break;
            if (line.size() == MaxMetaLineBytes)
                return std::unexpected("metadata exceeds line limit");
            line.push_back(character);
        }
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const auto parsed = ParseLine(line);
        if (!parsed)
            return std::unexpected(parsed.error());
        const auto& [fieldName, value] = *parsed;
        if (!IsSingleLineField(value) || !IsSingleLineField(fieldName))
            return std::unexpected("metadata fields must be non-empty single-line fields");
        if (fieldName == "asset_id") {
            if (idSeen)
                return std::unexpected("duplicate asset_id");
            const auto id = AssetId::Parse(value);
            if (!id)
                return std::unexpected(id.error());
            result.Id = *id;
            idSeen = true;
        } else if (fieldName == "importer") {
            if (importerSeen)
                return std::unexpected("duplicate importer");
            result.Importer = value;
            importerSeen = true;
        } else if (fieldName == "schema_version") {
            if (schemaSeen)
                return std::unexpected("duplicate schema_version");
            const auto [pointer, error] =
                    std::from_chars(value.data(), value.data() + value.size(), result.SchemaVersion);
            if (error != std::errc{} || pointer != value.data() + value.size() || result.SchemaVersion == 0)
                return std::unexpected("invalid schema_version");
            schemaSeen = true;
        } else if (fieldName.starts_with("setting.")) {
            const std::string settingKey = fieldName.substr(8);
            if (result.Settings.size() == MaxMetaSettings || !IsSettingKey(settingKey) ||
                !result.Settings.emplace(settingKey, value).second)
                return std::unexpected("duplicate or empty setting key");
        } else
            return std::unexpected("unknown metadata key");
    }
    if (input.bad() || (!input.eof() && input.fail()))
        return std::unexpected("cannot read asset metadata");
    if (!idSeen || !importerSeen || !schemaSeen || result.Importer.empty())
        return std::unexpected("missing required asset metadata field");
    return result;
}

std::expected<void, std::string>
CreateMeta(const std::filesystem::path& assetRoot, const std::filesystem::path& source, const AssetMeta& meta) try {
    if (!IsSingleLineField(meta.Importer) || meta.SchemaVersion == 0)
        return std::unexpected("metadata importer and schema version are required");
    if (meta.Settings.size() > MaxMetaSettings || meta.Importer.size() > MaxMetaLineBytes - 9)
        return std::unexpected("metadata exceeds field limits");
    for (const auto& [settingName, value]: meta.Settings) {
        if (!IsSettingKey(settingName) || !IsSingleLineField(value))
            return std::unexpected("metadata settings must be non-empty single-line key=value fields");
        if (settingName.size() > MaxMetaLineBytes - 9 || value.size() > MaxMetaLineBytes - 9 - settingName.size())
            return std::unexpected("metadata exceeds line limit");
    }
    std::string serialized = "asset_id=" + meta.Id.ToString() + "\nimporter=" + meta.Importer +
                             "\nschema_version=" + std::to_string(meta.SchemaVersion) + "\n";
    for (const auto& [settingName, value]: meta.Settings) {
        if (9 + settingName.size() + value.size() + 1 > MaxMetaBytes - serialized.size())
            return std::unexpected("metadata exceeds byte limit");
        serialized += "setting.";
        serialized += settingName;
        serialized += '=';
        serialized += value;
        serialized += '\n';
    }
    const auto root = std::filesystem::canonical(assetRoot);
    if (!std::filesystem::is_directory(root))
        return std::unexpected("asset root is not a directory");
    const auto resolved = ResolveSource(assetRoot, root, source);
    if (!resolved)
        return std::unexpected(resolved.error());
    const auto target = MetaPathFor(*resolved);
    RootLock lock(root / ".asset-meta.lock");
    if (const auto acquired = lock.Acquire(); !acquired)
        return acquired;
    if (std::filesystem::exists(std::filesystem::symlink_status(target)))
        return std::unexpected("asset metadata already exists");
    if (const auto valid = CheckRoot(root, target, meta.Id); !valid)
        return valid;
    static std::atomic_uint64_t sequence{};
    const auto temporary =
            target.string() + ".tmp." + std::to_string(::getpid()) + "." + std::to_string(sequence.fetch_add(1));
    TemporaryFile file(temporary);
    if (file.Descriptor < 0)
        return std::unexpected("cannot create unique asset metadata temporary file");
    file.Created = true;
    if (const auto write = WriteAll(file.Descriptor, serialized); !write || ::fsync(file.Descriptor) != 0) {
        return std::unexpected(write ? "cannot sync asset metadata" : write.error());
    }
    const int closeResult = ::close(file.Descriptor);
    file.Descriptor = -1;
    if (closeResult != 0) {
        return std::unexpected("cannot close asset metadata");
    }
    if (::link(temporary.c_str(), target.c_str()) != 0) {
        const int publishError = errno;
        if (publishError == EEXIST)
            return std::unexpected("asset metadata already exists");
        return std::unexpected("cannot publish asset metadata");
    }
    return {};
} catch (const std::filesystem::filesystem_error& error) {
    return std::unexpected(std::string("asset root traversal failed: ") + error.what());
}

} // namespace NAssets
