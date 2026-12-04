#include "sinks.h"

#include <chrono>
#include <cstdio>
#include <format>
#include <ios>
#include <string_view>

#include <GraphicsEngine/lib/common/error/error.h>
#include <GraphicsEngine/lib/common/error/exception.h>

namespace {

std::string_view SeverityName(NLogging::ESeverity severity) noexcept {
    switch (severity) {
    case NLogging::ESeverity::TRACE:
        return "TRACE";
    case NLogging::ESeverity::DEBUG:
        return "DEBUG";
    case NLogging::ESeverity::INFO:
        return "INFO";
    case NLogging::ESeverity::WARNING:
        return "WARNING";
    case NLogging::ESeverity::ERROR:
        return "ERROR";
    case NLogging::ESeverity::FATAL:
        return "FATAL";
    }
    return "UNKNOWN";
}

void AppendQuoted(std::string& text, std::string_view value) {
    constexpr std::string_view hex = "0123456789ABCDEF";
    text.push_back('"');
    for (const char character: value) {
        switch (character) {
        case '\\':
        case '"':
            text.push_back('\\');
            text.push_back(character);
            break;
        case '\n':
            text += "\\n";
            break;
        case '\r':
            text += "\\r";
            break;
        case '\t':
            text += "\\t";
            break;
        default: {
            const unsigned char byte = static_cast<unsigned char>(character);
            if (byte < 0x20 || byte == 0x7F) {
                text += "\\x";
                text.push_back(hex[byte >> 4]);
                text.push_back(hex[byte & 0x0F]);
            } else {
                text.push_back(character);
            }
            break;
        }
        }
    }
    text.push_back('"');
}

std::FILE* ConsoleStream(NLogging::EConsoleStream stream) noexcept {
    return stream == NLogging::EConsoleStream::STANDARD_OUTPUT ? stdout : stderr;
}

} // namespace

namespace NLogging {

std::string FormatLogRecord(const LogRecord& record, LogFormatOptions options) {
    if (options.Format == ELogFormat::MESSAGE_ONLY) {
        return record.Message;
    }
    const auto timestamp = std::chrono::floor<std::chrono::milliseconds>(record.Timestamp);
    std::string text = std::format("{:%FT%T}Z #{} {} ", timestamp, record.Sequence, SeverityName(record.Severity));
    AppendQuoted(text, record.Category);
    text.push_back(' ');
    AppendQuoted(text, record.Message);
    if (!record.ThreadContext.empty()) {
        text += " thread=";
        AppendQuoted(text, record.ThreadContext);
    }
    if (!record.TaskTraceContext.empty()) {
        text += " task=";
        AppendQuoted(text, record.TaskTraceContext);
    }
    for (const LogField& field: record.Fields) {
        text.push_back(' ');
        AppendQuoted(text, field.Name);
        text.push_back('=');
        AppendQuoted(text, field.Value);
    }
    return text;
}

ConsoleLogSink::ConsoleLogSink(EConsoleStream stream, LogFormatOptions options)
    : m_stream(stream)
    , m_options(options) {
}

void ConsoleLogSink::Consume(const LogRecord& record) {
    const std::string line = FormatLogRecord(record, m_options) + '\n';
    if (std::fwrite(line.data(), 1, line.size(), ConsoleStream(m_stream)) != line.size()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::IO_ERROR, "Cannot write to logging console");
    }
}

void ConsoleLogSink::Flush() {
    if (std::fflush(ConsoleStream(m_stream)) != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::IO_ERROR, "Cannot flush logging console");
    }
}

FileLogSink::FileLogSink(const std::filesystem::path& path, LogFormatOptions options)
    : m_path(path)
    , m_options(options)
    , m_file(path, std::ios::binary | std::ios::app) {
    if (!m_file) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::IO_ERROR, "Cannot open logging file {}", m_path.string());
    }
}

void FileLogSink::Consume(const LogRecord& record) {
    const std::string line = FormatLogRecord(record, m_options) + '\n';
    std::scoped_lock lock(m_mutex);
    if (!(m_file << line)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::IO_ERROR, "Cannot write logging file {}", m_path.string());
    }
}

void FileLogSink::Flush() {
    std::scoped_lock lock(m_mutex);
    if (!m_file.flush()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::IO_ERROR, "Cannot flush logging file {}", m_path.string());
    }
}

RingLogSink::RingLogSink(std::size_t capacity)
    : m_capacity(capacity) {
}

void RingLogSink::Consume(const LogRecord& record) {
    if (m_capacity == 0) {
        return;
    }
    std::scoped_lock lock(m_mutex);
    m_records.push_back(record);
    if (m_records.size() > m_capacity) {
        m_records.pop_front();
    }
}

std::vector<LogRecord> RingLogSink::Snapshot() const {
    std::scoped_lock lock(m_mutex);
    return {m_records.begin(), m_records.end()};
}

} // namespace NLogging
