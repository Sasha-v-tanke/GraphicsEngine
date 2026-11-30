#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#include <GraphicsEngine/lib/logging/logger.h>
#include <gtest/gtest.h>

namespace {
using NLogging::ELoggerState;
using NLogging::ESeverity;
using NLogging::ILogSink;
using NLogging::Logger;
using NLogging::LoggerConfig;
using NLogging::LogRecord;

class CollectingSink final: public ILogSink {
public:
    void Consume(const LogRecord& record) override {
        std::scoped_lock lock(Mutex);
        Records.push_back(record);
    }

public:
    std::mutex Mutex;
    std::vector<LogRecord> Records;
};

class ThrowingSink final: public ILogSink {
public:
    void Consume(const LogRecord&) override {
        throw std::runtime_error("sink failure");
    }
    void Flush() override {
        throw std::runtime_error("flush failure");
    }
};

class ReentrantDestructorSink final: public ILogSink {
public:
    explicit ReentrantDestructorSink(Logger& logger)
        : m_logger(logger) {
    }
    ~ReentrantDestructorSink() override {
        static_cast<void>(m_logger.GetState());
    }
    void Consume(const LogRecord&) override {
    }

private:
    Logger& m_logger;
};

class BlockingSink final: public ILogSink {
public:
    void Consume(const LogRecord&) override {
        std::unique_lock lock(m_mutex);
        m_hasEntered = true;
        m_enteredCv.notify_all();
        m_releaseCv.wait(lock, [this] { return m_isReleased; });
    }
    void Release() {
        std::scoped_lock lock(m_mutex);
        m_isReleased = true;
        m_releaseCv.notify_all();
    }
    void WaitUntilEntered() {
        std::unique_lock lock(m_mutex);
        m_enteredCv.wait(lock, [this] { return m_hasEntered; });
    }
    void Flush() override {
        std::unique_lock lock(m_mutex);
        m_hasFlushEntered = true;
        m_flushEnteredCv.notify_all();
        m_flushReleaseCv.wait(lock, [this] { return m_isFlushReleased; });
    }
    void WaitUntilFlushEntered() {
        std::unique_lock lock(m_mutex);
        m_flushEnteredCv.wait(lock, [this] { return m_hasFlushEntered; });
    }
    void ReleaseFlush() {
        std::scoped_lock lock(m_mutex);
        m_isFlushReleased = true;
        m_flushReleaseCv.notify_all();
    }

private:
    std::mutex m_mutex;
    std::condition_variable m_enteredCv;
    std::condition_variable m_releaseCv;
    std::condition_variable m_flushEnteredCv;
    std::condition_variable m_flushReleaseCv;
    bool m_hasEntered = false;
    bool m_isReleased = false;
    bool m_hasFlushEntered = false;
    bool m_isFlushReleased = false;
};

TEST(Logger, OwnsRecordAndSupportsUnicodeFields) {
    Logger logger;
    const std::shared_ptr<CollectingSink> sink = std::make_shared<CollectingSink>();
    logger.AddSink(sink);
    logger.Start();
    std::string message = "Привет, 世界";
    ASSERT_TRUE(logger.Log(ESeverity::WARNING, "renderer.frame", message, {{"frame", "42"}}, "worker-0", "task-12"));
    message.assign("changed");
    std::scoped_lock lock(sink->Mutex);
    ASSERT_EQ(sink->Records.size(), 1U);
    EXPECT_EQ(sink->Records[0].Severity, ESeverity::WARNING);
    EXPECT_EQ(sink->Records[0].Category, "renderer.frame");
    EXPECT_EQ(sink->Records[0].Message, "Привет, 世界");
    EXPECT_EQ(sink->Records[0].Fields[0].Name, "frame");
    EXPECT_EQ(sink->Records[0].ThreadContext, "worker-0");
}

TEST(Logger, EmptyAndThrowingSinksDoNotBreakPublication) {
    Logger logger;
    logger.Start();
    EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "no sink"));
    logger.AddSink(std::make_shared<ThrowingSink>());
    EXPECT_TRUE(logger.Log(ESeverity::ERROR, "core", "continues"));
    EXPECT_EQ(logger.GetSinkFailureCount(), 1U);
    logger.Shutdown();
    EXPECT_EQ(logger.GetSinkFailureCount(), 2U);
}

TEST(Logger, FlushAndShutdownContinueAfterSinkFailure) {
    Logger logger;
    logger.Start();
    logger.Flush();
    EXPECT_EQ(logger.GetSinkFailureCount(), 0U);
    logger.AddSink(std::make_shared<ThrowingSink>());
    logger.AddSink(std::make_shared<ThrowingSink>());
    logger.Flush();
    EXPECT_EQ(logger.GetSinkFailureCount(), 2U);
    EXPECT_EQ(logger.GetState(), ELoggerState::RUNNING);
    logger.Shutdown();
    EXPECT_EQ(logger.GetSinkFailureCount(), 4U);
    EXPECT_EQ(logger.GetState(), ELoggerState::SHUTDOWN);
    logger.Shutdown();
    EXPECT_EQ(logger.GetSinkFailureCount(), 4U);
}

TEST(Logger, RuntimeFilteringShutdownAndRestart) {
    Logger logger({.MinimumSeverity = ESeverity::WARNING, .DisabledCategories = {"disabled"}});
    const std::shared_ptr<CollectingSink> sink = std::make_shared<CollectingSink>();
    logger.AddSink(sink);
    EXPECT_FALSE(logger.Log(ESeverity::FATAL, "core", "before start"));
    logger.Start();
    EXPECT_FALSE(logger.Log(ESeverity::INFO, "core", "filtered"));
    EXPECT_FALSE(logger.Log(ESeverity::FATAL, "disabled", "filtered category"));
    EXPECT_TRUE(logger.Log(ESeverity::WARNING, "core", "kept"));
    logger.Shutdown();
    EXPECT_EQ(logger.GetState(), ELoggerState::SHUTDOWN);
    EXPECT_FALSE(logger.Log(ESeverity::FATAL, "core", "after shutdown"));
    logger.Start();
    EXPECT_TRUE(logger.Log(ESeverity::ERROR, "core", "after restart"));
    std::scoped_lock lock(sink->Mutex);
    ASSERT_EQ(sink->Records.size(), 2U);
    EXPECT_LT(sink->Records[0].Sequence, sink->Records[1].Sequence);
}

TEST(Logger, DisabledCategoryRejectsBeforeSinkDelivery) {
    Logger logger({.DisabledCategories = {"disabled"}});
    const std::shared_ptr<CollectingSink> sink = std::make_shared<CollectingSink>();
    logger.AddSink(sink);
    logger.Start();
    EXPECT_FALSE(logger.Log(ESeverity::INFO, "disabled", "ignored"));
    std::scoped_lock lock(sink->Mutex);
    EXPECT_TRUE(sink->Records.empty());
}

TEST(Logger, SinkDestructionDoesNotHoldLoggerMutex) {
    Logger logger;
    logger.AddSink(std::make_shared<ReentrantDestructorSink>(logger));
    logger.ClearSinks();
}

TEST(Logger, ShutdownDrainsAdmittedPublicationBeforeFinalFlush) {
    Logger logger;
    const std::shared_ptr<BlockingSink> sink = std::make_shared<BlockingSink>();
    logger.AddSink(sink);
    logger.Start();
    std::jthread publisher([&] { EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "in flight")); });
    sink->WaitUntilEntered();
    std::atomic_bool hasShutdownReturned = false;
    std::jthread shutdown([&] {
        logger.Shutdown();
        hasShutdownReturned.store(true);
    });
    std::this_thread::yield();
    EXPECT_FALSE(hasShutdownReturned.load());
    sink->Release();
    sink->WaitUntilFlushEntered();
    EXPECT_FALSE(hasShutdownReturned.load());
    EXPECT_ANY_THROW(logger.AddSink(std::make_shared<CollectingSink>()));
    sink->ReleaseFlush();
    shutdown.join();
    publisher.join();
    EXPECT_TRUE(hasShutdownReturned.load());
    EXPECT_FALSE(logger.Log(ESeverity::INFO, "core", "after shutdown"));
}

TEST(Logger, ConcurrentShutdownWaitsForFinalFlush) {
    Logger logger;
    const std::shared_ptr<BlockingSink> sink = std::make_shared<BlockingSink>();
    logger.AddSink(sink);
    logger.Start();
    std::jthread publisher([&] { EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "in flight")); });
    sink->WaitUntilEntered();
    std::atomic_bool hasFirstReturned = false;
    std::atomic_bool hasSecondReturned = false;
    std::jthread first([&] {
        logger.Shutdown();
        hasFirstReturned.store(true);
    });
    std::jthread second([&] {
        logger.Shutdown();
        hasSecondReturned.store(true);
    });
    sink->Release();
    sink->WaitUntilFlushEntered();
    EXPECT_FALSE(hasFirstReturned.load());
    EXPECT_FALSE(hasSecondReturned.load());
    sink->ReleaseFlush();
    first.join();
    second.join();
    publisher.join();
    EXPECT_TRUE(hasFirstReturned.load());
    EXPECT_TRUE(hasSecondReturned.load());
}

TEST(Logger, ConcurrentPublishersKeepUniqueSequences) {
    Logger logger;
    const std::shared_ptr<CollectingSink> sink = std::make_shared<CollectingSink>();
    logger.AddSink(sink);
    logger.Start();
    constexpr int producers = 8;
    constexpr int recordsPerProducer = 1000;
    std::vector<std::jthread> threads;
    threads.reserve(producers);
    for (int producer = 0; producer < producers; ++producer) {
        threads.emplace_back([&] {
            for (int index = 0; index < recordsPerProducer; ++index) {
                ASSERT_TRUE(logger.Log(ESeverity::DEBUG, "concurrent", std::to_string(index)));
            }
        });
    }
    threads.clear();
    std::scoped_lock lock(sink->Mutex);
    ASSERT_EQ(sink->Records.size(), producers * recordsPerProducer);
    std::vector<std::uint64_t> sequences;
    sequences.reserve(sink->Records.size());
    for (const LogRecord& record: sink->Records) {
        sequences.push_back(record.Sequence);
    }
    std::ranges::sort(sequences);
    EXPECT_EQ(std::ranges::adjacent_find(sequences), sequences.end());
}
} // namespace
