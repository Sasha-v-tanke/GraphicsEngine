#pragma once

#include <cstdint>
#include <string>
#include <type_traits>
#include <utility>

#include <GraphicsEngine/lib/common/property_access.h>

namespace NCommon {

namespace NMetadataInternal {

template<typename Owner, auto Member, std::uint64_t Id>
[[nodiscard]] FieldMetadata MakeMemberDescriptor(std::string name) {
    static_assert(Id != 0, "metadata property ID must be nonzero");
    static_assert(std::is_member_object_pointer_v<decltype(Member)>, "metadata requires a non-static data member");
    if constexpr (std::is_member_object_pointer_v<decltype(Member)>) {
        using Traits = MemberTraits<decltype(Member)>;
        static_assert(std::is_same_v<Owner, typename Traits::OwnerType>, "metadata member owner mismatch");
        return {.Id = {Id},
                .Name = std::move(name),
                .CppType = typeid(typename Traits::FieldType),
                .OwnerType = typeid(Owner)};
    }
}

} // namespace NMetadataInternal

// Portable opt-in annotation. Opaque declarations can provide an author-assigned schema type ID.
template<typename Owner, auto Member, std::uint64_t Id>
[[nodiscard]] FieldMetadata MakeFieldMetadata(std::string name, TypeId declaredTypeId = {}) {
    FieldMetadata field = NMetadataInternal::MakeMemberDescriptor<Owner, Member, Id>(std::move(name));
    if constexpr (std::is_member_object_pointer_v<decltype(Member)>) {
        if (declaredTypeId.IsValid()) {
            field.DeclaredTypeId = declaredTypeId;
        } else {
            using Field = typename NMetadataInternal::MemberTraits<decltype(Member)>::FieldType;
            field.DeclaredType = NMetadataInternal::DescribeDeclaredProperty<Field>();
        }
    }
    return field;
}

// Only explicit descriptors acquire capabilities to read and edit a member.
template<typename Owner, auto Member, std::uint64_t Id>
[[nodiscard]] PropertyDescriptor MakeProperty(std::string name, PropertyOptions options = {}) {
    PropertyDescriptor descriptor = NMetadataInternal::MakeMemberDescriptor<Owner, Member, Id>(std::move(name));
    descriptor.Binding = NMetadataInternal::PropertyAccess::Bind<Owner, Member>(std::move(options));
    return descriptor;
}

} // namespace NCommon

#define GRAPHICS_ENGINE_METADATA_FIELD(Type, Member, Id, Name)                                                         \
    ::NCommon::MakeFieldMetadata<Type, &Type::Member, Id>(Name)
