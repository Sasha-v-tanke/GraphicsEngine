#pragma once

#include <array>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <iterator>
#include <memory>
#include <string>
#include <type_traits>
#include <typeindex>
#include <utility>
#include <vector>

#include <GraphicsEngine/lib/common/type_registry.h>

namespace NCommon {

class EcsPropertyAccess;

namespace NMetadataInternal {

template<typename T>
struct MemberTraits;

template<typename Owner, typename Field>
struct MemberTraits<Field Owner::*> {
    using OwnerType = Owner;
    using FieldType = Field;
};

template<typename T>
struct PropertySequence {
    static constexpr bool IS_SEQUENCE = false;
};

template<typename T, typename Allocator>
struct PropertySequence<std::vector<T, Allocator>> {
    using Element = T;
    static constexpr bool IS_SEQUENCE = true;
    static constexpr PropertyType TYPE = {.Kind = EPropertyKind::VECTOR};
};

template<typename T, std::size_t Size>
struct PropertySequence<std::array<T, Size>> {
    using Element = T;
    static constexpr bool IS_SEQUENCE = true;
    static constexpr PropertyType TYPE = {.Kind = EPropertyKind::ARRAY, .Extent = Size};
};

template<typename T, std::size_t Size>
struct PropertySequence<T[Size]>: PropertySequence<std::array<T, Size>> {};

template<typename T>
struct PropertyNumber {
    using Type = T;
};

template<typename T>
    requires std::is_enum_v<T>
struct PropertyNumber<T> {
    using Type = std::underlying_type_t<T>;
};

template<typename T>
constexpr PropertyType DescribeLeaf() {
    using Number = typename PropertyNumber<T>::Type;
    if constexpr (std::is_enum_v<T>) {
        return {.Kind = EPropertyKind::ENUM, .Bits = sizeof(Number) * CHAR_BIT, .IsSigned = std::is_signed_v<Number>};
    } else if constexpr (std::is_same_v<T, bool>) {
        return {.Kind = EPropertyKind::BOOLEAN};
    } else if constexpr (std::is_integral_v<T>) {
        static_assert(sizeof(T) <= sizeof(std::uint64_t));
        return {.Kind = std::is_signed_v<T> ? EPropertyKind::SIGNED_INTEGER : EPropertyKind::UNSIGNED_INTEGER,
                .Bits = sizeof(T) * CHAR_BIT};
    } else if constexpr (std::is_floating_point_v<T>) {
        static_assert(std::is_same_v<T, float> || std::is_same_v<T, double>);
        return {.Kind = EPropertyKind::FLOAT, .Bits = sizeof(T) * CHAR_BIT};
    } else if constexpr (std::is_same_v<T, std::string>) {
        return {.Kind = EPropertyKind::STRING};
    } else {
        static_assert(std::is_class_v<T>, "Property requires a supported value or registered nested class");
        return {.Kind = EPropertyKind::OBJECT};
    }
}

template<typename T, typename Sequence = PropertySequence<std::remove_cv_t<T>>>
struct PropertyLeaf {
    using Type = std::remove_cv_t<T>;
};

template<typename T, typename Sequence>
    requires Sequence::IS_SEQUENCE
struct PropertyLeaf<T, Sequence>: PropertyLeaf<typename Sequence::Element> {};

template<typename T>
void DescribeProperty(std::vector<PropertyType>& layers) {
    using Value = std::remove_cv_t<T>;
    using Sequence = PropertySequence<Value>;
    if constexpr (Sequence::IS_SEQUENCE) {
        layers.push_back(Sequence::TYPE);
        DescribeProperty<typename Sequence::Element>(layers);
    } else {
        layers.push_back(DescribeLeaf<Value>());
    }
}

template<typename T>
std::vector<PropertyType> DescribeDeclaredProperty() {
    using Leaf = typename PropertyLeaf<T>::Type;
    std::vector<PropertyType> type;
    if constexpr (std::is_integral_v<Leaf> || std::is_same_v<Leaf, float> || std::is_same_v<Leaf, double> ||
                  std::is_same_v<Leaf, std::string>) {
        DescribeProperty<T>(type);
    }
    return type;
}

template<typename T>
using CanonicalPropertyValue =
        std::conditional_t<std::is_same_v<T, bool> || std::is_same_v<T, std::string>,
                           T,
                           std::conditional_t<std::is_floating_point_v<T>,
                                              double,
                                              std::conditional_t<std::is_signed_v<T>, std::int64_t, std::uint64_t>>>;

class PropertyAccess final {
public:
    template<typename Owner, auto Member>
    [[nodiscard]] static std::shared_ptr<const PropertyBinding> Bind(PropertyOptions options) {
        using Field = typename MemberTraits<decltype(Member)>::FieldType;
        static_assert(!std::is_volatile_v<Field>, "Volatile properties are unsupported");
        std::vector<PropertyType> type;
        DescribeProperty<Field>(type);
        if constexpr (std::is_const_v<Field>) {
            options.Flags = options.Flags | EPropertyFlag::READ_ONLY;
        }
        return std::shared_ptr<const PropertyBinding>{new PropertyBinding{
                std::move(type),
                typeid(typename PropertyLeaf<Field>::Type),
                typeid(Owner),
                typeid(Field),
                std::move(options),
                [](const void* owner,
                   const TypeRegistry& registry,
                   const PropertyBinding& property,
                   PropertyPath path,
                   PropertyError context) {
                    const Field& field = static_cast<const Owner*>(owner)->*Member;
                    return Visit(field, registry, property, path, context, nullptr);
                },
                [](void* owner,
                   const TypeRegistry& registry,
                   const PropertyBinding& property,
                   PropertyPath path,
                   PropertyError context,
                   const PropertyValue& input) {
                    Field& field = static_cast<Owner*>(owner)->*Member;
                    return Visit(field, registry, property, path, context, &input);
                },
        }};
    }

private:
    friend class NCommon::EcsPropertyAccess;

    static PropertyResult<PropertyValue>
    ReadObject(const void* object, const TypeRegistry& registry, TypeId type, PropertyPath path, PropertyError context);
    static PropertyResult<void> WriteObject(void* object,
                                            const TypeRegistry& registry,
                                            TypeId type,
                                            PropertyPath path,
                                            PropertyError context,
                                            const PropertyValue& value);
    static std::unexpected<PropertyError> Fail(PropertyError context, EPropertyError code) noexcept;

    template<typename Field, typename Input>
    static auto Visit(Field& field,
                      const TypeRegistry& registry,
                      const PropertyBinding& property,
                      PropertyPath path,
                      PropertyError context,
                      Input input)
            -> PropertyResult<std::conditional_t<std::is_null_pointer_v<Input>, PropertyValue, void>> {
        using Value = std::remove_cv_t<Field>;
        using Sequence = PropertySequence<Value>;
        constexpr bool isReading = std::is_null_pointer_v<Input>;
        if constexpr (Sequence::IS_SEQUENCE) {
            if constexpr (isReading) {
                if (path.empty()) {
                    return PropertyValue{PropertyCollectionSize{std::size(field)}};
                }
            }
            const std::size_t* index = path.empty() ? nullptr : std::get_if<std::size_t>(&path.front());
            ++context.Segment;
            if (index == nullptr) {
                return Fail(context, EPropertyError::INVALID_PATH);
            }
            if (*index >= std::size(field)) {
                return Fail(context, EPropertyError::INDEX_OUT_OF_RANGE);
            }
            if constexpr (std::is_same_v<typename Sequence::Element, bool> &&
                          !std::is_lvalue_reference_v<decltype(field[*index])>) {
                bool element = field[*index];
                auto result = Visit(element, registry, property, path.subspan(1), context, input);
                if constexpr (!isReading && !std::is_const_v<Field>) {
                    if (result) {
                        field[*index] = element;
                    }
                }
                return result;
            } else {
                return Visit(field[*index], registry, property, path.subspan(1), context, input);
            }
        } else if constexpr (DescribeLeaf<Value>().Kind == EPropertyKind::OBJECT) {
            ++context.Segment;
            if constexpr (isReading) {
                return ReadObject(std::addressof(field), registry, property.m_options.ReferencedType, path, context);
            } else if constexpr (!std::is_const_v<Field>) {
                return WriteObject(std::addressof(field),
                                   registry,
                                   property.m_options.ReferencedType,
                                   path,
                                   context,
                                   *input);
            } else {
                return Fail(context, EPropertyError::READ_ONLY);
            }
        } else {
            if (!path.empty()) {
                ++context.Segment;
                return Fail(context, EPropertyError::INVALID_PATH);
            }
            using Number = typename PropertyNumber<Value>::Type;
            using Canonical = CanonicalPropertyValue<Number>;
            if constexpr (isReading) {
                return PropertyValue{static_cast<Canonical>(field)};
            } else if constexpr (std::is_const_v<Field>) {
                return Fail(context, EPropertyError::READ_ONLY);
            } else if constexpr (std::is_same_v<Value, float>) {
                const std::expected<float, EPropertyError> value = property.ValidateFloatValue(*input);
                if (!value) {
                    return Fail(context, value.error());
                }
                field = *value;
                return {};
            } else {
                if (const auto error = property.ValidateValue(*input)) {
                    return Fail(context, *error);
                }
                field = static_cast<Value>(std::get<Canonical>(*input));
                return {};
            }
        }
    }
};

} // namespace NMetadataInternal

} // namespace NCommon
