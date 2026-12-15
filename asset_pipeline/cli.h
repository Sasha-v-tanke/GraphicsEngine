#pragma once

#include "GraphicsEngine/asset_pipeline/importer.h"

#include <iosfwd>
#include <span>
#include <string_view>

namespace NAssetPipeline {

// Exit codes: 0 success/help, 2 usage, 3 import/validation/cook failure, 4 publication failure.
[[nodiscard]] int RunCli(std::span<const std::string_view> arguments,
                         const ImporterRegistry& registry,
                         std::ostream& output,
                         std::ostream& errors);

} // namespace NAssetPipeline
