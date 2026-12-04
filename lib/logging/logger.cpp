#include "logger.h"

#include <algorithm>
#include <limits>
#include <utility>

#include <GraphicsEngine/lib/common/error/error.h>
#include <GraphicsEngine/lib/common/error/exception.h>

namespace {

thread_local bool isInSinkCallback = false;

class SinkCallbackScope final {
public:
    SinkCallbackScope() noexcept
        : m_wasInCallback(std::exchange(isInSinkCallback, true)) {
    }

    ~SinkCallbackScope() {
        isInSinkCallback = m_wasInCallback;
    }

private:
    bool m_wasInCallback;
};

} // namespace

namespace NLogging {

struct Logger::SinkRegistration final {
    LogSinkId Id{};
    LogSinkOptions Options;
    std::shared_ptr<ILogSink> Sink;
    // Retirement links are changed under m_mutex. Only the dispatcher records flushes.
    std::shared_ptr<SinkRegistration> NextRetired{};
    std::uint64_t RetireAfter = 0;
    std::uint64_t LastFlushed = 0;
};

Logger::Logger(LoggerConfig config)
    : m_config(std::make_shared<LoggerRoutingConfig>(LoggerRoutingConfig{.Filter = std::move(config)})) {
}

Logger::~Logger() noexcept {
    Shutdown();
    const SinkCallbackScope callbackScope;
    m_sinks.reset();
}

void Logger::Start() {
    std::scoped_lock lock(m_mutex);
    if (m_state != ELoggerState::STOPPING) {
        m_state = ELoggerState::RUNNING;
    }
}

void Logger::Stop() noexcept {
    Shutdown();
}

void Logger::Shutdown() noexcept {
    if (isInSinkCallback) {
        return;
    }
    std::shared_ptr<const SinkList> sinks;
    std::uint64_t operation = 0;
    {
        std::unique_lock lock(m_mutex);
        if (m_state == ELoggerState::SHUTDOWN) {
            return;
        }
        if (m_state == ELoggerState::STOPPING) {
            const std::uint64_t shutdownOperation = m_shutdownOperation;
            m_turn.wait(lock, [this, shutdownOperation] { return m_completedOperation >= shutdownOperation; });
            return;
        }
        m_state = ELoggerState::STOPPING;
        operation = ++m_admittedOperation;
        m_shutdownOperation = operation;
        sinks = m_sinks;
        WaitForTurn(lock, operation);
    }
    FlushSinks(sinks, operation);
    sinks.reset();
    CompleteOperation(operation, true);
}

void Logger::Flush() noexcept {
    if (isInSinkCallback) {
        return;
    }
    std::shared_ptr<const SinkList> sinks;
    std::uint64_t operation = 0;
    {
        std::unique_lock lock(m_mutex);
        if (m_state == ELoggerState::STOPPING) {
            const std::uint64_t shutdownOperation = m_shutdownOperation;
            m_turn.wait(lock, [this, shutdownOperation] { return m_completedOperation >= shutdownOperation; });
            return;
        }
        operation = ++m_admittedOperation;
        sinks = m_sinks;
        WaitForTurn(lock, operation);
    }
    FlushSinks(sinks, operation);
    sinks.reset();
    CompleteOperation(operation);
}

void Logger::FlushSink(SinkRegistration& registration, std::uint64_t operation) noexcept {
    const SinkCallbackScope callbackScope;
    try {
        registration.Sink->Flush();
    } catch (...) {
        m_sinkFailures.fetch_add(1, std::memory_order_relaxed);
    }
    registration.LastFlushed = operation;
}

void Logger::FlushSinks(const std::shared_ptr<const SinkList>& sinks, std::uint64_t operation) noexcept {
    if (sinks != nullptr) {
        for (const std::shared_ptr<SinkRegistration>& registration: *sinks) {
            FlushSink(*registration, operation);
        }
    }
}

void Logger::SetConfig(LoggerConfig config) {
    std::scoped_lock lock(m_mutex);
    std::shared_ptr<LoggerRoutingConfig> updated = std::make_shared<LoggerRoutingConfig>(*m_config);
    updated->Filter = std::move(config);
    m_config = std::move(updated);
}

LoggerConfig Logger::GetConfig() const {
    std::scoped_lock lock(m_mutex);
    return m_config->Filter;
}

void Logger::SetRoutingConfig(LoggerRoutingConfig config) {
    std::shared_ptr<const LoggerRoutingConfig> updated = std::make_shared<LoggerRoutingConfig>(std::move(config));
    std::scoped_lock lock(m_mutex);
    m_config.swap(updated);
}

LoggerRoutingConfig Logger::GetRoutingConfig() const {
    std::scoped_lock lock(m_mutex);
    return *m_config;
}

ELoggerState Logger::GetState() const noexcept {
    std::scoped_lock lock(m_mutex);
    return m_state;
}

std::uint64_t Logger::GetSinkFailureCount() const noexcept {
    return m_sinkFailures.load(std::memory_order_relaxed);
}

LogSinkId Logger::RegisterSink(std::shared_ptr<ILogSink> sink, LogSinkOptions options) {
    if (sink == nullptr) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Cannot register a null logging sink");
    }
    // Keep ownership outside the lock even if copying the registry fails.
    const std::shared_ptr<SinkRegistration> registration =
            std::make_shared<SinkRegistration>(SinkRegistration{.Options = options, .Sink = std::move(sink)});
    std::scoped_lock lock(m_mutex);
    if (m_state == ELoggerState::STOPPING || m_nextSinkId == std::numeric_limits<std::uint64_t>::max()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Logger cannot register a sink in its current state");
    }
    const std::shared_ptr<SinkList> updated =
            m_sinks == nullptr ? std::make_shared<SinkList>() : std::make_shared<SinkList>(*m_sinks);
    updated->push_back(registration);
    registration->Id = LogSinkId{++m_nextSinkId};
    registration->Id.m_owner = m_sinkOwner;
    m_sinks = updated;
    return registration->Id;
}

void Logger::AddSink(std::shared_ptr<ILogSink> sink) {
    if (sink != nullptr) {
        static_cast<void>(RegisterSink(std::move(sink)));
    }
}

// NOLINTNEXTLINE(performance-unnecessary-value-param) -- Preserve the published by-value API.
bool Logger::UnregisterSink(LogSinkId id) {
    std::uint64_t operation = 0;
    {
        std::scoped_lock lock(m_mutex);
        if (m_sinks == nullptr) {
            return false;
        }
        const auto found = std::ranges::find(*m_sinks, id, &SinkRegistration::Id);
        if (found == m_sinks->end()) {
            return false;
        }
        const std::shared_ptr<SinkList> updated = std::make_shared<SinkList>();
        updated->reserve(m_sinks->size() - 1);
        for (const std::shared_ptr<SinkRegistration>& registration: *m_sinks) {
            if (registration->Id != id) {
                updated->push_back(registration);
            }
        }
        RetireLocked(*found);
        m_sinks = updated;
        operation = BeginIdleRetirementLocked();
    }
    if (operation != 0) {
        CompleteOperation(operation);
    }
    return true;
}

void Logger::ClearSinks() noexcept {
    std::uint64_t operation = 0;
    {
        std::scoped_lock lock(m_mutex);
        if (m_sinks == nullptr || m_sinks->empty()) {
            return;
        }
        for (const std::shared_ptr<SinkRegistration>& registration: *m_sinks) {
            RetireLocked(registration);
        }
        m_sinks.reset();
        operation = BeginIdleRetirementLocked();
    }
    if (operation != 0) {
        CompleteOperation(operation);
    }
}

void Logger::RetireLocked(const std::shared_ptr<SinkRegistration>& registration) noexcept {
    registration->RetireAfter = m_admittedOperation;
    if (m_retiredTail != nullptr) {
        m_retiredTail->NextRetired = registration;
    } else {
        m_retired = registration;
    }
    m_retiredTail = registration.get();
}

std::uint64_t Logger::BeginIdleRetirementLocked() noexcept {
    return m_admittedOperation == m_completedOperation ? ++m_admittedOperation : 0;
}

void Logger::WaitForTurn(std::unique_lock<std::mutex>& lock, std::uint64_t operation) noexcept {
    m_turn.wait(lock, [this, operation] { return m_completedOperation + 1 == operation; });
}

void Logger::CompleteOperation(std::uint64_t operation, bool isShutdown) noexcept {
    const SinkCallbackScope callbackScope;
    for (;;) {
        std::shared_ptr<SinkRegistration> retired;
        {
            std::scoped_lock lock(m_mutex);
            if (m_retired == nullptr || m_retired->RetireAfter > operation) {
                m_completedOperation = operation;
                if (isShutdown) {
                    m_state = ELoggerState::SHUTDOWN;
                }
                m_turn.notify_all();
                return;
            }
            retired = std::move(m_retired);
            m_retired = std::move(retired->NextRetired);
            if (m_retired == nullptr) {
                m_retiredTail = nullptr;
            }
        }
        if (retired->LastFlushed == 0 || retired->LastFlushed < retired->RetireAfter) {
            FlushSink(*retired, operation);
        }
    }
}

const LogCategoryRule* Logger::FindRule(const LoggerRoutingConfig& config, std::string_view category) noexcept {
    const LogCategoryRule* selected = nullptr;
    for (const LogCategoryRule& rule: config.Categories) {
        if (category.starts_with(rule.Prefix) &&
            (selected == nullptr || rule.Prefix.size() > selected->Prefix.size())) {
            selected = &rule;
        }
    }
    return selected;
}

bool Logger::IsEnabledLocked(ESeverity severity,
                             std::string_view category,
                             const LogCategoryRule* rule) const noexcept {
    const LoggerConfig& filter = m_config->Filter;
    const ESeverity minimum =
            rule == nullptr ? filter.MinimumSeverity : rule->MinimumSeverity.value_or(filter.MinimumSeverity);
    return m_state == ELoggerState::RUNNING && filter.Enabled && (rule == nullptr || rule->Enabled) &&
           severity >= minimum &&
           std::ranges::find(filter.DisabledCategories, category) == filter.DisabledCategories.end();
}

bool Logger::Publish(LogRecord record) noexcept {
    if (isInSinkCallback) {
        return false;
    }
    std::shared_ptr<const SinkList> sinks;
    std::shared_ptr<const LoggerRoutingConfig> config;
    const LogCategoryRule* rule = nullptr;
    std::uint64_t operation = 0;
    {
        std::unique_lock lock(m_mutex);
        config = m_config;
        rule = FindRule(*config, record.Category);
        if (!IsEnabledLocked(record.Severity, record.Category, rule)) {
            return false;
        }
        record.Timestamp = std::chrono::system_clock::now();
        record.Sequence = ++m_sequence;
        if (m_sinks == nullptr || m_sinks->empty()) {
            return true;
        }
        operation = ++m_admittedOperation;
        sinks = m_sinks;
        WaitForTurn(lock, operation);
    }
    const SinkCallbackScope callbackScope;
    const std::optional<std::vector<LogSinkId>>& route =
            rule != nullptr && rule->Sinks.has_value() ? rule->Sinks : config->DefaultSinks;
    for (const std::shared_ptr<SinkRegistration>& registration: *sinks) {
        const bool isRouted = route.has_value() ? std::ranges::contains(*route, registration->Id)
                                                : registration->Options.UseByDefault;
        if (isRouted && record.Severity >= registration->Options.MinimumSeverity) {
            try {
                registration->Sink->Consume(record);
            } catch (...) {
                m_sinkFailures.fetch_add(1, std::memory_order_relaxed);
            }
        }
    }
    sinks.reset();
    CompleteOperation(operation);
    return true;
}

bool Logger::Log(ESeverity severity,
                 std::string_view category,
                 std::string_view message,
                 std::vector<LogField> fields,
                 std::string_view threadContext,
                 std::string_view taskTraceContext) {
    if (isInSinkCallback) {
        return false;
    }
    {
        std::scoped_lock lock(m_mutex);
        if (!IsEnabledLocked(severity, category, FindRule(*m_config, category))) {
            return false;
        }
    }
    LogRecord record{.Severity = severity,
                     .Category = std::string(category),
                     .Message = std::string(message),
                     .Fields = std::move(fields),
                     .ThreadContext = std::string(threadContext),
                     .TaskTraceContext = std::string(taskTraceContext)};
    return Publish(std::move(record));
}

} // namespace NLogging
