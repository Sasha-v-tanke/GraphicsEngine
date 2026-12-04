#pragma once

#include "resource_manager.h"

#include <exception>
#include <type_traits>
#include <utility>

namespace NResources {

// The fallback is prepared before admission so an allocation failure cannot strand LOADING.
template<typename T>
class SyncLoadFailureGuard final {
public:
    static_assert(std::is_nothrow_move_assignable_v<NCommon::ErrorInfo>);

    SyncLoadFailureGuard(ResourceManager& resources,
                         ResourceOperation<T> operation,
                         NCommon::ErrorInfo fallback) noexcept
        : m_resources(resources)
        , m_operation(operation)
        , m_fallback(std::move(fallback)) {
    }

    SyncLoadFailureGuard(const SyncLoadFailureGuard&) = delete;
    SyncLoadFailureGuard& operator=(const SyncLoadFailureGuard&) = delete;

    ~SyncLoadFailureGuard() noexcept {
        try {
            m_resources.TryFail(m_operation, std::move(m_fallback));
        } catch (...) {
            std::terminate();
        }
    }

    void SetFallbackCode(NCommon::EError code) noexcept {
        m_fallback.Code = code;
    }

private:
    ResourceManager& m_resources;
    ResourceOperation<T> m_operation;
    NCommon::ErrorInfo m_fallback;
};

} // namespace NResources
