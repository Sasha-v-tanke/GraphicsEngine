#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace NResources {

enum class EResourceIdentityDomain : std::uint8_t {
    LEGACY,
    ASSET,
};

enum class EResourceIdentityScope : std::uint8_t {
    GLOBAL,
};

class ResourceIdentity final {
public:
    ResourceIdentity() = default;

    ResourceIdentity(std::string resourceClass, std::string key)
        : m_resourceClass(std::move(resourceClass))
        , m_key(std::move(key)) {
    }

    [[nodiscard]] static ResourceIdentity FromPath(std::string resourceClass, const std::filesystem::path& path) {
        return ResourceIdentity{std::move(resourceClass), path.lexically_normal().generic_string()};
    }

    [[nodiscard]] static ResourceIdentity FromAsset(std::string resourceType, std::string canonicalLocalKey) {
        return ResourceIdentity{EResourceIdentityDomain::ASSET, std::move(resourceType), std::move(canonicalLocalKey)};
    }

    [[nodiscard]] EResourceIdentityDomain GetDomain() const noexcept {
        return m_domain;
    }

    [[nodiscard]] EResourceIdentityScope GetScope() const noexcept {
        return m_scope;
    }

    [[nodiscard]] std::string_view GetResourceClass() const noexcept {
        return m_resourceClass;
    }

    [[nodiscard]] std::string_view GetKey() const noexcept {
        return m_key;
    }

    [[nodiscard]] std::string_view GetResourceType() const noexcept {
        return m_resourceClass;
    }

    [[nodiscard]] std::string_view GetCanonicalLocalKey() const noexcept {
        return m_key;
    }

    [[nodiscard]] bool IsValid() const noexcept {
        return !m_resourceClass.empty() && !m_key.empty();
    }

    [[nodiscard]] friend bool operator==(const ResourceIdentity& lhs, const ResourceIdentity& rhs) noexcept = default;

private:
    ResourceIdentity(EResourceIdentityDomain domain, std::string resourceType, std::string canonicalLocalKey)
        : m_resourceClass(std::move(resourceType))
        , m_key(std::move(canonicalLocalKey))
        , m_domain(domain) {
    }

    std::string m_resourceClass;
    std::string m_key;
    EResourceIdentityDomain m_domain = EResourceIdentityDomain::LEGACY;
    EResourceIdentityScope m_scope = EResourceIdentityScope::GLOBAL;
};

struct ResourceIdentityHash final {
    [[nodiscard]] std::size_t operator()(const ResourceIdentity& identity) const noexcept;
};

} // namespace NResources
