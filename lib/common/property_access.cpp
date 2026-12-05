#include "property_access.h"

#include <memory>
#include <variant>

namespace NCommon::NMetadataInternal {

namespace {

PropertyResult<const PropertyDescriptor*>
ResolveProperty(const TypeRegistry& registry, TypeId type, PropertyPath path, PropertyError& context) {
    const PropertyId* id = path.empty() ? nullptr : std::get_if<PropertyId>(&path.front());
    if (id == nullptr) {
        context.Code = EPropertyError::INVALID_PATH;
        return std::unexpected(context);
    }
    context.Type = type;
    context.Property = *id;
    const std::shared_ptr<const TypeDescriptor> descriptor = registry.Find(type);
    if (descriptor == nullptr) {
        context.Code = EPropertyError::UNKNOWN_TYPE;
        return std::unexpected(context);
    }
    const PropertyDescriptor* property = descriptor->FindProperty(*id);
    if (property == nullptr || property->Binding == nullptr) {
        context.Code = EPropertyError::UNKNOWN_PROPERTY;
        return std::unexpected(context);
    }
    return property;
}

} // namespace

std::unexpected<PropertyError> PropertyAccess::Fail(PropertyError context, EPropertyError code) noexcept {
    context.Code = code;
    return std::unexpected(context);
}

PropertyResult<PropertyValue> PropertyAccess::ReadObject(const void* object,
                                                         const TypeRegistry& registry,
                                                         TypeId type,
                                                         PropertyPath path,
                                                         PropertyError context) {
    const PropertyResult<const PropertyDescriptor*> property = ResolveProperty(registry, type, path, context);
    if (!property) {
        return std::unexpected(property.error());
    }
    const PropertyBinding& binding = *(*property)->Binding;
    return binding.m_read(object, registry, binding, path.subspan(1), context);
}

PropertyResult<void> PropertyAccess::WriteObject(void* object,
                                                 const TypeRegistry& registry,
                                                 TypeId type,
                                                 PropertyPath path,
                                                 PropertyError context,
                                                 const PropertyValue& value) {
    const PropertyResult<const PropertyDescriptor*> property = ResolveProperty(registry, type, path, context);
    if (!property) {
        return std::unexpected(property.error());
    }
    const PropertyBinding& binding = *(*property)->Binding;
    if (HasPropertyFlag(binding.GetOptions().Flags, EPropertyFlag::READ_ONLY)) {
        return Fail(context, EPropertyError::READ_ONLY);
    }
    return binding.m_write(object, registry, binding, path.subspan(1), context, value);
}

} // namespace NCommon::NMetadataInternal
