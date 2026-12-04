#pragma once

#include <array>
#include <cstdint>
#include <expected>
#include <filesystem>
#include <limits>
#include <string>

namespace NAssets::NDetail {

using SourceFingerprint = std::array<std::uint32_t, 8>;

// SHA-256 encodes the input length in bits in an unsigned 64-bit field.
inline constexpr std::uint64_t MAX_FINGERPRINT_BYTES = std::numeric_limits<std::uint64_t>::max() / 8;

[[nodiscard]] std::expected<SourceFingerprint, std::string> FingerprintSource(const std::filesystem::path& path,
                                                                              std::uint64_t size);

} // namespace NAssets::NDetail
