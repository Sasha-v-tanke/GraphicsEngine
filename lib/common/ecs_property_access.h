#pragma once

#include <expected>
#include <memory>
#include <type_traits>
#include <variant>

#include <GraphicsEngine/ecs/entity_ref.h>
#include <GraphicsEngine/lib/common/error/exception.h>
#include <GraphicsEngine/lib/common/property_access.h>

namespace NCommon {

// Use a quiescent owner EntityRef, or one obtained inside the current SystemContext. Each call
// reacquires authorized access. A write changes an existing leaf only, with no structural mutation.
class EcsPropertyAccess final {
public:
    template<typename Component>
    [[nodiscard]] static PropertyResult<PropertyValue>
    Read(const TypeRegistry& registry, TypeId type, const NEcs::EntityRef& entity, PropertyPath path) {
        PropertyError context = MakeContext(type, path);
        const auto component = Resolve<const Component>(registry, entity, context);
        if (!component) {
            return std::unexpected(component.error());
        }
        return NMetadataInternal::PropertyAccess::ReadObject(*component, registry, type, path, context);
    }

    template<typename Component>
    [[nodiscard]] static PropertyResult<void> Write(const TypeRegistry& registry,
                                                    TypeId type,
                                                    NEcs::EntityRef entity,
                                                    PropertyPath path,
                                                    const PropertyValue& value) {
        static_assert(std::is_same_v<Component, std::remove_cvref_t<Component>>);
        PropertyError context = MakeContext(type, path);
        const auto component = Resolve<Component>(registry, entity, context);
        if (!component) {
            return std::unexpected(component.error());
        }
        return NMetadataInternal::PropertyAccess::WriteObject(*component, registry, type, path, context, value);
    }

private:
    static PropertyError MakeContext(TypeId type, PropertyPath path) noexcept {
        const PropertyId* id = path.empty() ? nullptr : std::get_if<PropertyId>(&path.front());
        return {.Code = EPropertyError::UNKNOWN_TYPE, .Type = type, .Property = id == nullptr ? PropertyId{} : *id};
    }

    template<typename Component, typename Entity>
    static PropertyResult<Component*> Resolve(const TypeRegistry& registry, Entity& entity, PropertyError context) {
        const std::shared_ptr<const TypeDescriptor> descriptor = registry.Find(context.Type);
        if (descriptor == nullptr) {
            return std::unexpected(context);
        }
        if (descriptor->GetKind() != ETypeKind::COMPONENT || descriptor->GetCppType() != typeid(Component)) {
            context.Code = EPropertyError::TYPE_MISMATCH;
            return std::unexpected(context);
        }
        try {
            if (!entity.IsAlive()) {
                context.Code = entity.IsPending() ? EPropertyError::ENTITY_PENDING : EPropertyError::ENTITY_UNAVAILABLE;
                return std::unexpected(context);
            }
            if (Component* value = entity.template TryGetComponent<Component>()) {
                return value;
            }
            context.Code = EPropertyError::COMPONENT_MISSING;
        } catch (const Exception& exception) {
            context.Code = EPropertyError::ECS_ACCESS;
            context.EcsError = exception.code();
        }
        return std::unexpected(context);
    }
};

} // namespace NCommon
