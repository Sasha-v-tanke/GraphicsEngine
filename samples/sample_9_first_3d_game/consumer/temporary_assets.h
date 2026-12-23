#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>

namespace NFirst3DGame {

class TemporaryAssets final {
public:
    TemporaryAssets() {
        for (std::size_t index = 0;; ++index) {
            m_path = std::filesystem::temp_directory_path() / ("graphics-engine-startup-" + std::to_string(index));
            if (std::filesystem::create_directory(m_path)) {
                break;
            }
        }
    }

    ~TemporaryAssets() {
        std::error_code error;
        std::filesystem::remove_all(m_path, error);
    }

    TemporaryAssets(const TemporaryAssets&) = delete;
    TemporaryAssets& operator=(const TemporaryAssets&) = delete;

    [[nodiscard]] const std::filesystem::path& GetPath() const noexcept {
        return m_path;
    }

private:
    std::filesystem::path m_path;
};

} // namespace NFirst3DGame
