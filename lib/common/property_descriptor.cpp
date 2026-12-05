#include "property_descriptor.h"

#include <algorithm>
#include <bit>
#include <climits>
#include <cmath>
#include <limits>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>

#include <GraphicsEngine/lib/common/error/error.h>
#include <GraphicsEngine/lib/common/error/exception.h>
#include <GraphicsEngine/lib/common/type_registry.h>

namespace NCommon {

namespace {

// FNV-1a over fixed-width little-endian integers and length-prefixed strings.
void HashByte(std::uint64_t& hash, std::uint8_t byte) noexcept {
    hash = (hash ^ byte) * 1099511628211ULL;
}

void HashInteger(std::uint64_t& hash, std::uint64_t value) noexcept {
    for (unsigned shift = 0; shift < 64; shift += 8) {
        HashByte(hash, static_cast<std::uint8_t>(value >> shift));
    }
}

void HashString(std::uint64_t& hash, std::string_view value) noexcept {
    HashInteger(hash, value.size());
    for (const char byte: value) {
        HashByte(hash, static_cast<std::uint8_t>(byte));
    }
}

void HashValue(std::uint64_t& hash, const PropertyValue& value) noexcept {
    HashInteger(hash, value.index());
    std::visit(
            [&hash]<typename T>(const T& item) {
                if constexpr (std::is_same_v<T, std::string>) {
                    HashString(hash, item);
                } else if constexpr (std::is_same_v<T, double>) {
                    HashInteger(hash, std::bit_cast<std::uint64_t>(item == 0.0 ? 0.0 : item));
                } else if constexpr (std::is_same_v<T, PropertyCollectionSize>) {
                    HashInteger(hash, item.Count);
                } else {
                    HashInteger(hash, static_cast<std::uint64_t>(item));
                }
            },
            value);
}

void HashOptionalValue(std::uint64_t& hash, const std::optional<PropertyValue>& value) noexcept {
    HashInteger(hash, value.has_value());
    if (value) {
        HashValue(hash, *value);
    }
}

void HashPropertyType(std::uint64_t& hash, std::span<const PropertyType> layers) noexcept {
    HashInteger(hash, layers.size());
    for (const PropertyType& type: layers) {
        HashInteger(hash, static_cast<std::uint8_t>(type.Kind));
        HashInteger(hash, type.Bits);
        HashInteger(hash, type.Extent);
        HashInteger(hash, type.IsSigned);
    }
}

enum class EFloatRounding {
    NEAREST,
    UP,
    DOWN,
};

std::optional<EPropertyError> ValidateRepresentation(const PropertyType& type, const PropertyValue& value) {
    switch (type.Kind) {
    case EPropertyKind::BOOLEAN:
        if (std::holds_alternative<bool>(value)) {
            return {};
        }
        break;
    case EPropertyKind::FLOAT:
        if (const double* number = std::get_if<double>(&value)) {
            if (!std::isfinite(*number) || (type.Bits == 32 && std::abs(*number) > std::numeric_limits<float>::max())) {
                return EPropertyError::OUT_OF_RANGE;
            }
            return {};
        }
        break;
    case EPropertyKind::STRING:
        if (std::holds_alternative<std::string>(value)) {
            return {};
        }
        break;
    case EPropertyKind::SIGNED_INTEGER:
    case EPropertyKind::UNSIGNED_INTEGER:
    case EPropertyKind::ENUM:
        if (type.Kind == EPropertyKind::SIGNED_INTEGER || type.IsSigned) {
            if (const std::int64_t* number = std::get_if<std::int64_t>(&value)) {
                const std::int64_t max = std::numeric_limits<std::int64_t>::max() >> (64 - type.Bits);
                return *number < -max - 1 || *number > max ? std::optional{EPropertyError::OUT_OF_RANGE} : std::nullopt;
            }
        } else if (const std::uint64_t* number = std::get_if<std::uint64_t>(&value)) {
            const std::uint64_t max = std::numeric_limits<std::uint64_t>::max() >> (64 - type.Bits);
            return *number > max ? std::optional{EPropertyError::OUT_OF_RANGE} : std::nullopt;
        }
        break;
    case EPropertyKind::VECTOR:
    case EPropertyKind::ARRAY:
    case EPropertyKind::OBJECT:
        break;
    }
    return EPropertyError::TYPE_MISMATCH;
}

// Find the adjacent floats first so normalization is independent of the current rounding mode.
float RoundToFloat(double value, EFloatRounding rounding) noexcept {
    const float converted = static_cast<float>(value);
    if (static_cast<double>(converted) == value) {
        return converted;
    }
    const float infinity = std::numeric_limits<float>::infinity();
    const bool isLower = static_cast<double>(converted) < value;
    const float lower = isLower ? converted : std::nextafter(converted, -infinity);
    const float upper = isLower ? std::nextafter(converted, infinity) : converted;
    if (rounding == EFloatRounding::UP) {
        return upper;
    }
    if (rounding == EFloatRounding::DOWN) {
        return lower;
    }
    const double midpoint = (static_cast<double>(lower) + static_cast<double>(upper)) * 0.5;
    if (value == midpoint) {
        return (std::bit_cast<std::uint32_t>(lower) & 1U) == 0 ? lower : upper;
    }
    return value < midpoint ? lower : upper;
}

void NormalizeFloatMetadata(const PropertyType& type, std::optional<PropertyValue>& value, EFloatRounding rounding) {
    if (value && !ValidateRepresentation(type, *value)) {
        *value = static_cast<double>(RoundToFloat(std::get<double>(*value), rounding));
    }
}

} // namespace

PropertyBinding::PropertyBinding(std::vector<PropertyType> type,
                                 std::type_index leafType,
                                 std::type_index ownerType,
                                 std::type_index fieldType,
                                 PropertyOptions options,
                                 Read read,
                                 Write write)
    : m_type(std::move(type))
    , m_leafType(leafType)
    , m_ownerType(ownerType)
    , m_fieldType(fieldType)
    , m_options(std::move(options))
    , m_read(read)
    , m_write(write) {
    const PropertyType& leaf = m_type.back();
    if (leaf.Kind == EPropertyKind::FLOAT && leaf.Bits == 32) {
        // Round bounds inward so every accepted stored value obeys the declared interval.
        NormalizeFloatMetadata(leaf, m_options.Minimum, EFloatRounding::UP);
        NormalizeFloatMetadata(leaf, m_options.Maximum, EFloatRounding::DOWN);
        NormalizeFloatMetadata(leaf, m_options.Default, EFloatRounding::NEAREST);
    }
    std::ranges::sort(m_options.Attributes, {}, &PropertyAttribute::Name);
    // Validate enum variants before sorting so the ordering never sees NaN.
    if (m_type.back().Kind == EPropertyKind::ENUM &&
        std::ranges::none_of(m_options.EnumValues, [this](const PropertyValue& value) {
            return ValidateRepresentation(m_type.back(), value).has_value();
        })) {
        std::ranges::sort(m_options.EnumValues);
    }
}

std::span<const PropertyType> PropertyBinding::GetType() const noexcept {
    return m_type;
}

const PropertyOptions& PropertyBinding::GetOptions() const noexcept {
    return m_options;
}

std::optional<EPropertyError> PropertyBinding::ValidateValue(const PropertyValue& value) const {
    if (const auto error = ValidateRepresentation(m_type.back(), value)) {
        return error;
    }
    if ((m_options.Minimum && value < *m_options.Minimum) || (m_options.Maximum && value > *m_options.Maximum)) {
        return EPropertyError::OUT_OF_RANGE;
    }
    if (m_type.back().Kind == EPropertyKind::ENUM && !std::ranges::binary_search(m_options.EnumValues, value)) {
        return EPropertyError::INVALID_ENUM;
    }
    return {};
}

std::expected<float, EPropertyError> PropertyBinding::ValidateFloatValue(const PropertyValue& input) const {
    if (const auto error = ValidateRepresentation(m_type.back(), input)) {
        return std::unexpected(*error);
    }
    const float value = RoundToFloat(std::get<double>(input), EFloatRounding::NEAREST);
    if (const auto error = ValidateValue(PropertyValue{static_cast<double>(value)})) {
        return std::unexpected(*error);
    }
    return value;
}

void PropertyBinding::ValidateDeclaration(TypeId owner, PropertyId property) const {
    const PropertyType& leaf = m_type.back();
    const bool isEnum = leaf.Kind == EPropertyKind::ENUM;
    const bool hasReference = isEnum || leaf.Kind == EPropertyKind::OBJECT;
    const bool isNumeric = leaf.Kind == EPropertyKind::FLOAT || leaf.Kind == EPropertyKind::SIGNED_INTEGER ||
                           leaf.Kind == EPropertyKind::UNSIGNED_INTEGER;
    const bool hasRange = m_options.Minimum.has_value() || m_options.Maximum.has_value();

    if (static_cast<unsigned>(m_options.Flags) > 15 ||
        (HasPropertyFlag(m_options.Flags, EPropertyFlag::TRANSIENT) &&
         HasPropertyFlag(m_options.Flags, EPropertyFlag::PERSISTENT)) ||
        hasReference != m_options.ReferencedType.IsValid() || (hasRange && !isNumeric) ||
        (m_options.Minimum && ValidateRepresentation(leaf, *m_options.Minimum)) ||
        (m_options.Maximum && ValidateRepresentation(leaf, *m_options.Maximum)) ||
        (m_options.Minimum && m_options.Maximum && *m_options.Minimum > *m_options.Maximum) ||
        isEnum != !m_options.EnumValues.empty() ||
        std::ranges::any_of(
                m_options.EnumValues,
                [&leaf](const PropertyValue& value) { return ValidateRepresentation(leaf, value).has_value(); }) ||
        std::ranges::adjacent_find(m_options.EnumValues) != m_options.EnumValues.end() ||
        (m_options.Default && ValidateValue(*m_options.Default)) ||
        std::ranges::any_of(m_options.Attributes,
                            [](const PropertyAttribute& attribute) { return attribute.Name.empty(); }) ||
        std::ranges::adjacent_find(m_options.Attributes, {}, &PropertyAttribute::Name) != m_options.Attributes.end()) {
        GRAPHICS_ENGINE_THROW(EError::INVALID_ARGUMENT,
                              "Invalid metadata for TypeId {}, PropertyId {}",
                              owner.Value,
                              property.Value);
    }
}

void PropertyBinding::AddToFingerprint(std::uint64_t& hash) const noexcept {
    HashPropertyType(hash, m_type);
    HashInteger(hash, static_cast<std::uint8_t>(m_options.Flags));
    HashInteger(hash, m_options.ReferencedType.Value);
    HashOptionalValue(hash, m_options.Minimum);
    HashOptionalValue(hash, m_options.Maximum);
    HashOptionalValue(hash, m_options.Default);
    HashInteger(hash, m_options.EnumValues.size());
    for (const PropertyValue& value: m_options.EnumValues) {
        HashValue(hash, value);
    }
    HashInteger(hash, m_options.Attributes.size());
    for (const PropertyAttribute& attribute: m_options.Attributes) {
        HashString(hash, attribute.Name);
        HashString(hash, attribute.Value);
    }
}

std::optional<std::uint64_t> TypeRegistry::BuildSchemaFingerprint() const {
    std::uint64_t hash = 14695981039346656037ULL;
    HashString(hash, "GraphicsEngine.PropertySchema.v2");
    bool hasCompleteSchema = true;
    HashInteger(hash, m_types.size());
    for (const std::shared_ptr<const TypeDescriptor>& type: m_types) {
        HashInteger(hash, type->GetId().Value);
        HashString(hash, type->GetName());
        HashInteger(hash, type->GetSchemaVersion());
        HashInteger(hash, static_cast<unsigned>(type->GetKind()));
        if (const std::optional<EnumTypeInfo> info = type->GetEnumInfo()) {
            HashInteger(hash, info->UnderlyingSize * CHAR_BIT);
            HashInteger(hash, info->IsSigned);
        }
        HashInteger(hash, type->GetFields().size());
        for (const PropertyDescriptor& property: type->GetFields()) {
            HashInteger(hash, property.Id.Value);
            HashString(hash, property.Name);
            HashInteger(hash, property.Binding != nullptr);
            if (property.Binding == nullptr) {
                hasCompleteSchema &= property.DeclaredTypeId.IsValid() || !property.DeclaredType.empty();
                HashInteger(hash, property.DeclaredTypeId.Value);
                HashPropertyType(hash, property.DeclaredType);
                continue;
            }
            const PropertyBinding& binding = *property.Binding;
            const TypeId referencedId = binding.GetOptions().ReferencedType;
            if (referencedId.IsValid()) {
                const auto referenced =
                        std::ranges::lower_bound(m_types,
                                                 referencedId.Value,
                                                 {},
                                                 [](const std::shared_ptr<const TypeDescriptor>& candidate) {
                                                     return candidate->GetId().Value;
                                                 });
                const ETypeKind expectedKind =
                        binding.GetType().back().Kind == EPropertyKind::ENUM ? ETypeKind::ENUM : ETypeKind::VALUE;
                if (referenced == m_types.end() || (*referenced)->GetId() != referencedId ||
                    (*referenced)->GetCppType() != binding.m_leafType || (*referenced)->GetKind() != expectedKind) {
                    GRAPHICS_ENGINE_THROW(EError::INVALID_ARGUMENT,
                                          "Invalid reference {} for TypeId {}, PropertyId {}",
                                          referencedId.Value,
                                          type->GetId().Value,
                                          property.Id.Value);
                }
            }
            binding.AddToFingerprint(hash);
        }
    }
    return hasCompleteSchema ? std::optional{hash} : std::nullopt;
}

} // namespace NCommon
