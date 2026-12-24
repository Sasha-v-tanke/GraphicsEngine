#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <system_error>

#include <GraphicsEngine/lib/common/wrapper/non_transferable.h>

namespace NFirst3DGame {

class TemporaryAssets final: public NCommon::NonTransferable {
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

    [[nodiscard]] const std::filesystem::path& GetPath() const noexcept {
        return m_path;
    }

private:
    std::filesystem::path m_path;
};

} // namespace NFirst3DGame
