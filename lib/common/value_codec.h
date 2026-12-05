#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <variant>
#include <vector>

#include <GraphicsEngine/lib/common/property_descriptor.h>

namespace NCommon {

enum class ECodecError {
    MALFORMED,
    LIMIT,
    ALLOCATION,
    INVALID_UTF8,
    INVALID_VALUE,
    DUPLICATE,
    UNKNOWN_SCHEMA,
    SCHEMA_MISMATCH,
    INVALID_SCHEMA,
    MISSING_REQUIRED,
    UNKNOWN_REQUIRED,
    PROJECTION,
    MISSING_MIGRATION,
    MIGRATION_FAILED,
};

struct CodecError {
    ECodecError Code;
    TypeId Type = {};
    PropertyId Property = {};
    std::uint32_t Version = 0;
    std::size_t Offset = 0;

    bool operator==(const CodecError&) const = default;
};

template<typename T>
using CodecResult = std::expected<T, CodecError>;

struct CodecLimits {
    std::size_t MaxBytes = 8 * 1024 * 1024;
    std::size_t MaxAllocation = 32 * 1024 * 1024;
    std::size_t MaxNodes = 65536;
    std::size_t MaxElements = 16384;
    std::size_t MaxDepth = 32;
    std::size_t MaxMigrationSteps = 32;
};

enum class ECodecKind : std::uint8_t {
    BOOLEAN = 1,
    SIGNED_INTEGER = 2,
    UNSIGNED_INTEGER = 3,
    FLOAT = 4,
    STRING = 5,
    VECTOR = 6,
    ARRAY = 7,
    MAP = 8,
    STRUCT = 9,
};

struct CodecValue {
    using Vector = std::vector<CodecValue>;

    struct Array {
        Vector Elements;
        bool operator==(const Array&) const;
    };

    struct MapEntry;
    struct StructEntry;

    using Map = std::vector<MapEntry>;
    using Struct = std::vector<StructEntry>;

    std::variant<bool, std::int64_t, std::uint64_t, double, std::string, Vector, Array, Map, Struct> Data;

    [[nodiscard]] ECodecKind GetKind() const noexcept;
    bool operator==(const CodecValue&) const;
};

struct CodecValue::MapEntry {
    std::string Key;
    CodecValue Value;

    bool operator==(const MapEntry&) const = default;
};

struct CodecValue::StructEntry {
    PropertyId Id;
    CodecValue Value;

    bool operator==(const StructEntry&) const = default;
};

// One canonical value. Integers and binary64 are little endian, strings and map keys are UTF-8.
[[nodiscard]] CodecResult<std::vector<std::byte>> EncodeCodecValue(const CodecValue& value,
                                                                   const CodecLimits& limits = {});
[[nodiscard]] CodecResult<CodecValue> DecodeCodecValue(std::span<const std::byte> bytes,
                                                       const CodecLimits& limits = {});

} // namespace NCommon
