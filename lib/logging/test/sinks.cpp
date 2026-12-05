#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include <GraphicsEngine/lib/logging/sinks.h>
#include <gtest/gtest.h>
#include <tests/common/test_error.h>

namespace {

using NLogging::EConsoleStream;
using NLogging::ELogFormat;
using NLogging::ESeverity;
using NLogging::FileLogSink;
using NLogging::Logger;
using NLogging::LogRecord;
using NLogging::RingLogSink;

class LogFile: public testing::Test {
protected:
    void SetUp() override {
        for (std::size_t index = 0;; ++index) {
            Directory = std::filesystem::temp_directory_path() / ("graphics-engine-log-" + std::to_string(index));
            if (std::filesystem::create_directory(Directory)) {
                return;
            }
        }
    }

    void TearDown() override {
        std::filesystem::remove_all(Directory);
    }

    std::filesystem::path Directory;
};

TEST(LogSinks, FormatIncludesMetadataAndEscapesLineBreaks) {
    const LogRecord record{.Sequence = 7,
                           .Severity = ESeverity::WARNING,
                           .Category = "game.scene",
                           .Message = "loaded\nсцена",
                           .Fields = {{"id", "42"}},
                           .ThreadContext = "worker-0",
                           .TaskTraceContext = "task-7"};
    EXPECT_EQ(NLogging::FormatLogRecord(record),
              "1970-01-01T00:00:00.000Z #7 WARNING \"game.scene\" \"loaded\\nсцена\""
              " thread=\"worker-0\" task=\"task-7\" \"id\"=\"42\"");
    EXPECT_EQ(NLogging::FormatLogRecord(record, {.Format = ELogFormat::MESSAGE_ONLY}), "loaded\nсцена");
}

TEST(LogSinks, ConsoleWritesToSelectedStream) {
    NLogging::ConsoleLogSink sink(EConsoleStream::STANDARD_ERROR, {.Format = ELogFormat::MESSAGE_ONLY});
    testing::internal::CaptureStderr();
    LogRecord record{};
    record.Message = "console entry";
    sink.Consume(record);
    sink.Flush();
    EXPECT_EQ(testing::internal::GetCapturedStderr(), "console entry\n");
}

TEST(LogSinks, RingRetainsNewestOwnedRecordsInDeliveryOrder) {
    RingLogSink disabled(0);
    disabled.Consume({});
    EXPECT_TRUE(disabled.Snapshot().empty());

    Logger logger;
    const std::shared_ptr<RingLogSink> ring = std::make_shared<RingLogSink>(2);
    logger.AddSink(ring);
    logger.Start();
    EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "one"));
    EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "two"));
    EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "three"));
    const std::vector<LogRecord> records = ring->Snapshot();
    ASSERT_EQ(records.size(), 2U);
    EXPECT_EQ(records.front().Message, "two");
    EXPECT_EQ(records.back().Message, "three");
}

TEST_F(LogFile, FlushAndRetirementPersistAppendedRecords) {
    const std::filesystem::path path = Directory / "test.log";
    std::ofstream(path) << "existing\n";
    Logger logger;
    const NLogging::LogSinkId id = logger.RegisterSink(
            std::make_shared<FileLogSink>(path, NLogging::LogFormatOptions{.Format = ELogFormat::MESSAGE_ONLY}));
    logger.Start();
    EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "first"));
    logger.Flush();
    {
        std::ifstream file(path);
        const std::string contents{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
        EXPECT_EQ(contents, "existing\nfirst\n");
    }
    EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "second"));
    EXPECT_TRUE(logger.UnregisterSink(id));
    EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "after retirement"));
    std::ifstream file(path);
    const std::string contents{std::istreambuf_iterator<char>{file}, std::istreambuf_iterator<char>{}};
    EXPECT_EQ(contents, "existing\nfirst\nsecond\n");
    EXPECT_EQ(logger.GetSinkFailureCount(), 0U);
}

TEST_F(LogFile, PermissionFailureHasTypedErrorAndExistingRoutingSurvives) {
    const std::filesystem::path path = Directory / "read-only.log";
    std::ofstream(path) << "existing\n";
    using std::filesystem::perms;
    std::filesystem::permissions(path, perms::owner_read);
    if (std::ofstream(path, std::ios::app)) {
        GTEST_SKIP() << "Environment permits appending to a read-only file";
    }

    Logger logger;
    const std::shared_ptr<RingLogSink> ring = std::make_shared<RingLogSink>(1);
    logger.AddSink(ring);
    logger.Start();
    NTest::ExpectError(NCommon::EError::IO_ERROR, [&] { logger.AddSink(std::make_shared<FileLogSink>(path)); });
    EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "still running"));
    ASSERT_EQ(ring->Snapshot().size(), 1U);
    EXPECT_EQ(ring->Snapshot().front().Message, "still running");
}

} // namespace
