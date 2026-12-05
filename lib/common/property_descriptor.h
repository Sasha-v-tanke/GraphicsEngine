#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <system_error>
#include <typeindex>
#include <variant>
#include <vector>

namespace NCommon {

struct TypeId {
    std::uint64_t Value = 0;

    [[nodiscard]] bool IsValid() const noexcept {
        return Value != 0;
    }

    bool operator==(const TypeId&) const noexcept = default;
};

// Assigned by the schema author, stable within its declaring TypeId. Zero is reserved.
struct PropertyId {
    std::uint64_t Value = 0;
    bool operator==(const PropertyId&) const noexcept = default;
};

enum class EPropertyFlag : std::uint8_t {
    NONE = 0,
    TRANSIENT = 1,
    PERSISTENT = 2,
    EDITOR_VISIBLE = 4,
    READ_ONLY = 8,
};

constexpr EPropertyFlag operator|(EPropertyFlag left, EPropertyFlag right) noexcept {
    return static_cast<EPropertyFlag>(static_cast<unsigned>(left) | static_cast<unsigned>(right));
}

constexpr bool HasPropertyFlag(EPropertyFlag flags, EPropertyFlag flag) noexcept {
    return (static_cast<unsigned>(flags) & static_cast<unsigned>(flag)) != 0;
}

enum class EPropertyKind : std::uint8_t {
    BOOLEAN = 1,
    SIGNED_INTEGER,
    UNSIGNED_INTEGER,
    FLOAT,
    STRING,
    ENUM,
    VECTOR,
    ARRAY,
    OBJECT,
};

// Layers run from outer container to leaf. Bits describes the numeric value or enum representation.
struct PropertyType {
    EPropertyKind Kind = EPropertyKind::OBJECT;
    std::size_t Bits = 0;
    std::size_t Extent = 0;
    bool IsSigned = false;
};

// A reflected leaf is returned by value. Enum values use the signedness of their underlying type.
struct PropertyCollectionSize {
    std::size_t Count = 0;
    bool operator==(const PropertyCollectionSize&) const noexcept = default;
    auto operator<=>(const PropertyCollectionSize&) const noexcept = default;
};

using PropertyValue = std::variant<bool, std::int64_t, std::uint64_t, double, std::string, PropertyCollectionSize>;
using PropertyPathSegment = std::variant<PropertyId, std::size_t>;
using PropertyPath = std::span<const PropertyPathSegment>;

struct PropertyAttribute {
    std::string Name;
    std::string Value;
};

struct PropertyOptions {
    EPropertyFlag Flags = EPropertyFlag::NONE;
    TypeId ReferencedType = {};
    std::optional<PropertyValue> Minimum = {};
    std::optional<PropertyValue> Maximum = {};
    std::vector<PropertyValue> EnumValues = {};
    // Applies to the scalar leaf, including each selected sequence element. Nested objects
    // carry their defaults on their own leaf properties.
    std::optional<PropertyValue> Default = {};
    std::vector<PropertyAttribute> Attributes = {};
};

enum class EPropertyError {
    UNKNOWN_TYPE,
    UNKNOWN_PROPERTY,
    TYPE_MISMATCH,
    INVALID_PATH,
    INDEX_OUT_OF_RANGE,
    READ_ONLY,
    OUT_OF_RANGE,
    INVALID_ENUM,
    ENTITY_UNAVAILABLE,
    ENTITY_PENDING,
    COMPONENT_MISSING,
    ECS_ACCESS,
};

struct PropertyError {
    EPropertyError Code;
    TypeId Type;
    PropertyId Property;
    std::size_t Segment = 0;
    std::error_code EcsError = {};
};

template<typename T>
using PropertyResult = std::expected<T, PropertyError>;

class TypeRegistry;
struct PropertyDescriptor;

namespace NMetadataInternal {
class PropertyAccess;
}

class PropertyBinding final {
public:
    [[nodiscard]] std::span<const PropertyType> GetType() const noexcept;
    [[nodiscard]] const PropertyOptions& GetOptions() const noexcept;

private:
    friend class NMetadataInternal::PropertyAccess;
    friend class TypeRegistry;

    using Read = PropertyResult<PropertyValue> (*)(const void*,
                                                   const TypeRegistry&,
                                                   const PropertyBinding&,
                                                   PropertyPath,
                                                   PropertyError);
    using Write = PropertyResult<void> (*)(void*,
                                           const TypeRegistry&,
                                           const PropertyBinding&,
                                           PropertyPath,
                                           PropertyError,
                                           const PropertyValue&);

    PropertyBinding(std::vector<PropertyType> type,
                    std::type_index leafType,
                    std::type_index ownerType,
                    std::type_index fieldType,
                    PropertyOptions options,
                    Read read,
                    Write write);

    [[nodiscard]] std::optional<EPropertyError> ValidateValue(const PropertyValue& value) const;
    [[nodiscard]] std::expected<float, EPropertyError> ValidateFloatValue(const PropertyValue& input) const;
    void ValidateDeclaration(TypeId owner, PropertyId property) const;
    void AddToFingerprint(std::uint64_t& hash) const noexcept;

private:
    std::vector<PropertyType> m_type;
    std::type_index m_leafType;
    std::type_index m_ownerType;
    std::type_index m_fieldType;
    PropertyOptions m_options;
    Read m_read;
    Write m_write;
};

struct PropertyDescriptor {
    PropertyId Id;
    std::string Name;
    std::type_index CppType = typeid(void);
    std::type_index OwnerType = typeid(void);
    std::shared_ptr<const PropertyBinding> Binding = {};
    // For declarations without a binding. An explicit ID identifies the entire schema type.
    std::vector<PropertyType> DeclaredType = {};
    TypeId DeclaredTypeId = {};
};

// Declaration-only registrations from FEATURE-0107 remain valid.
using FieldMetadata = PropertyDescriptor;

} // namespace NCommon
