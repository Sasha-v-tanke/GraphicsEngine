#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace NLogging {

enum class ESeverity : std::uint8_t {
    TRACE,
    DEBUG,
    INFO,
    WARNING,
    ERROR,
    FATAL,
};

struct LogField final {
    std::string Name;
    std::string Value;
};

// Values are owned by the record and remain valid for the whole sink invocation.
struct LogRecord final {
    std::chrono::system_clock::time_point Timestamp{};
    std::uint64_t Sequence = 0;
    ESeverity Severity = ESeverity::INFO;
    std::string Category;
    std::string Message;
    std::vector<LogField> Fields;
    std::string ThreadContext;
    std::string TaskTraceContext;
};

// Callbacks from one Logger are serialized. Synchronize shared state when using
// the same sink with different loggers or accessing it directly.
// Record references are valid only for the duration of Consume; copy to retain them.
class ILogSink {
public:
    virtual ~ILogSink() = default;
    virtual void Consume(const LogRecord& record) = 0;
    virtual void Flush() {
    }
};

enum class ELoggerState : std::uint8_t {
    CREATED,
    RUNNING,
    STOPPING,
    SHUTDOWN,
};

// Registration IDs belong to the Logger that issued them and are never reused there.
struct LogSinkId final {
    LogSinkId() noexcept = default;

    // A number alone has no issuing Logger and cannot identify a registration.
    explicit LogSinkId(std::uint64_t value) noexcept
        : Value(value) {
    }

    bool operator==(const LogSinkId&) const noexcept = default;

    std::uint64_t Value = 0;

private:
    friend class Logger;
    struct Owner final {};

    // Keeps only the identity alive, including after the issuing Logger is destroyed.
    std::shared_ptr<const Owner> m_owner;
};

struct LogSinkOptions final {
    ESeverity MinimumSeverity = ESeverity::TRACE;
    bool UseByDefault = true;
};

struct LogCategoryRule final {
    std::string Prefix;
    std::optional<ESeverity> MinimumSeverity{};
    bool Enabled = true;
    // An engaged empty list routes to no sinks. Disengaged inherits the default.
    std::optional<std::vector<LogSinkId>> Sinks{};
};

struct LoggerConfig final {
    ESeverity MinimumSeverity = ESeverity::TRACE;
    bool Enabled = true;
    std::vector<std::string> DisabledCategories;
};

struct LoggerRoutingConfig final {
    LoggerConfig Filter{};
    // Longest case-sensitive prefix wins. Equal prefixes use the first rule.
    std::vector<LogCategoryRule> Categories{};
    std::optional<std::vector<LogSinkId>> DefaultSinks{};
};

// Synchronous, application-owned logger. Callbacks run without internal locks.
// Callbacks may change configuration and registrations. Nested Log/Publish is
// rejected and nested Flush/Stop/Shutdown is ignored on the callback thread.
class Logger final {
public:
    explicit Logger(LoggerConfig config = {});
    ~Logger() noexcept;

    Logger(const Logger&) = delete;
    Logger& operator=(const Logger&) = delete;

    void Start();
    void Stop() noexcept;
    void Shutdown() noexcept;
    // Flushes preceding publications and retirements in admission order.
    void Flush() noexcept;

    // Updates the legacy filters while preserving routing rules.
    void SetConfig(LoggerConfig config);
    [[nodiscard]] LoggerConfig GetConfig() const;
    // A publication sees one complete configuration and the registrations at admission.
    void SetRoutingConfig(LoggerRoutingConfig config);
    [[nodiscard]] LoggerRoutingConfig GetRoutingConfig() const;
    [[nodiscard]] ELoggerState GetState() const noexcept;
    [[nodiscard]] std::uint64_t GetSinkFailureCount() const noexcept;

    // Registration is rejected during STOPPING. Registrations survive Stop/Start.
    [[nodiscard]] LogSinkId RegisterSink(std::shared_ptr<ILogSink> sink, LogSinkOptions options = {});
    void AddSink(std::shared_ptr<ILogSink> sink);
    // Retires from future publications immediately. Final flush and release follow the
    // last admitted operation using the sink. Flush() can be used to wait for retirement.
    bool UnregisterSink(LogSinkId id);
    void ClearSinks() noexcept;

    // Returns false when filtered, called from a sink callback, or not running.
    bool Publish(LogRecord record) noexcept;
    bool Log(ESeverity severity,
             std::string_view category,
             std::string_view message,
             std::vector<LogField> fields = {},
             std::string_view threadContext = {},
             std::string_view taskTraceContext = {});

private:
    struct SinkRegistration;
    using SinkList = std::vector<std::shared_ptr<SinkRegistration>>;

    [[nodiscard]] static const LogCategoryRule* FindRule(const LoggerRoutingConfig& config,
                                                         std::string_view category) noexcept;
    [[nodiscard]] bool
    IsEnabledLocked(ESeverity severity, std::string_view category, const LogCategoryRule* rule) const noexcept;
    void WaitForTurn(std::unique_lock<std::mutex>& lock, std::uint64_t operation) noexcept;
    void CompleteOperation(std::uint64_t operation, bool isShutdown = false) noexcept;
    void FlushSink(SinkRegistration& registration, std::uint64_t operation) noexcept;
    void FlushSinks(const std::shared_ptr<const SinkList>& sinks, std::uint64_t operation) noexcept;
    void RetireLocked(const std::shared_ptr<SinkRegistration>& registration) noexcept;
    [[nodiscard]] std::uint64_t BeginIdleRetirementLocked() noexcept;

private:
    mutable std::mutex m_mutex;
    std::condition_variable m_turn;
    std::shared_ptr<const LoggerRoutingConfig> m_config;
    ELoggerState m_state = ELoggerState::CREATED;
    std::shared_ptr<const SinkList> m_sinks;
    std::shared_ptr<SinkRegistration> m_retired;
    SinkRegistration* m_retiredTail = nullptr;
    std::uint64_t m_shutdownOperation = 0;
    std::uint64_t m_admittedOperation = 0;
    std::uint64_t m_completedOperation = 0;
    std::uint64_t m_sequence = 0;
    std::uint64_t m_nextSinkId = 0;
    const std::shared_ptr<const LogSinkId::Owner> m_sinkOwner = std::make_shared<const LogSinkId::Owner>();
    std::atomic_uint64_t m_sinkFailures = 0;
};

} // namespace NLogging

#ifndef GRAPHICS_ENGINE_LOG_COMPILED_MINIMUM_SEVERITY
    #define GRAPHICS_ENGINE_LOG_COMPILED_MINIMUM_SEVERITY 0
#endif

// The category/message expressions are not evaluated when the selected severity is compiled out.
#define GRAPHICS_ENGINE_LOG(logger, severity, category, message, ...)                                                  \
    do {                                                                                                               \
        if constexpr (static_cast<unsigned>(severity) >= GRAPHICS_ENGINE_LOG_COMPILED_MINIMUM_SEVERITY) {              \
            static_cast<void>((logger).Log((severity), (category), (message)__VA_OPT__(, ) __VA_ARGS__));              \
        }                                                                                                              \
    } while (false)
