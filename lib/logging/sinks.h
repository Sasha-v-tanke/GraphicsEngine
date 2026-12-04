#pragma once

#include <cstddef>
#include <deque>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <string>
#include <vector>

#include <GraphicsEngine/lib/logging/logger.h>

namespace NLogging {

enum class ELogFormat {
    DETAILED,
    MESSAGE_ONLY,
};

struct LogFormatOptions final {
    ELogFormat Format = ELogFormat::DETAILED;
};

[[nodiscard]] std::string FormatLogRecord(const LogRecord& record, LogFormatOptions options = {});

enum class EConsoleStream {
    STANDARD_OUTPUT,
    STANDARD_ERROR,
};

class ConsoleLogSink final: public ILogSink {
public:
    explicit ConsoleLogSink(EConsoleStream stream = EConsoleStream::STANDARD_ERROR, LogFormatOptions options = {});

    void Consume(const LogRecord& record) override;
    void Flush() override;

private:
    EConsoleStream m_stream;
    LogFormatOptions m_options;
};

class FileLogSink final: public ILogSink {
public:
    // Opens in append mode. Open, write and flush failures throw NCommon::EError::IO_ERROR.
    explicit FileLogSink(const std::filesystem::path& path, LogFormatOptions options = {});

    void Consume(const LogRecord& record) override;
    void Flush() override;

private:
    std::filesystem::path m_path;
    LogFormatOptions m_options;
    std::mutex m_mutex;
    std::ofstream m_file;
};

class RingLogSink final: public ILogSink {
public:
    // A zero capacity discards all records.
    explicit RingLogSink(std::size_t capacity);

    void Consume(const LogRecord& record) override;
    // An owned copy in delivery order, from oldest to newest.
    [[nodiscard]] std::vector<LogRecord> Snapshot() const;

private:
    const std::size_t m_capacity;
    mutable std::mutex m_mutex;
    std::deque<LogRecord> m_records;
};

} // namespace NLogging
