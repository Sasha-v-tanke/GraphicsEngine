#include <algorithm>
#include <atomic>
#include <barrier>
#include <condition_variable>
#include <functional>
#include <latch>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <GraphicsEngine/lib/logging/logger.h>
#include <GraphicsEngine/lib/logging/sinks.h>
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

TEST(Logger, ConcurrentPublishersDeliverIncreasingSequences) {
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
    EXPECT_EQ(std::ranges::adjacent_find(sequences, std::greater_equal{}), sequences.end());
}

TEST(Logger, LongestPrefixOverridesSeverityAndRoutesToSelectedSinks) {
    Logger logger;
    const std::shared_ptr<NLogging::RingLogSink> general = std::make_shared<NLogging::RingLogSink>(8);
    const std::shared_ptr<NLogging::RingLogSink> scene = std::make_shared<NLogging::RingLogSink>(8);
    logger.AddSink(general);
    const NLogging::LogSinkId sceneId =
            logger.RegisterSink(scene, {.MinimumSeverity = ESeverity::DEBUG, .UseByDefault = false});
    logger.SetRoutingConfig(
            {.Filter = {.MinimumSeverity = ESeverity::WARNING, .DisabledCategories = {"game.scene.secret"}},
             .Categories = {
                     {.Prefix = "game.", .Enabled = false},
                     {.Prefix = "game.scene.", .MinimumSeverity = ESeverity::TRACE, .Sinks = {{sceneId}}},
                     {.Prefix = "game.scene.", .Enabled = false},
                     {.Prefix = "mute.", .Sinks = std::vector<NLogging::LogSinkId>{}},
             }});
    const auto [minimumSeverity, isEnabled, disabledCategories] = logger.GetConfig();
    EXPECT_EQ(minimumSeverity, ESeverity::WARNING);
    EXPECT_TRUE(isEnabled);
    EXPECT_EQ(disabledCategories, (std::vector<std::string>{"game.scene.secret"}));
    logger.Start();

    EXPECT_FALSE(logger.Log(ESeverity::INFO, "other", "below default"));
    EXPECT_TRUE(logger.Log(ESeverity::WARNING, "other", "general"));
    EXPECT_FALSE(logger.Log(ESeverity::FATAL, "game.menu", "disabled prefix"));
    EXPECT_FALSE(logger.Log(ESeverity::FATAL, "game.scene.secret", "legacy exact exclusion"));
    EXPECT_TRUE(logger.Log(ESeverity::TRACE, "game.scene.load", "below sink minimum"));
    EXPECT_TRUE(logger.Log(ESeverity::INFO, "game.scene.load", "scene"));
    EXPECT_TRUE(logger.Log(ESeverity::ERROR, "mute.events", "empty route"));
    EXPECT_FALSE(logger.Log(ESeverity::INFO, "Game.scene.load", "case-sensitive"));
    ASSERT_EQ(general->Snapshot().size(), 1U);
    EXPECT_EQ(general->Snapshot().front().Message, "general");
    ASSERT_EQ(scene->Snapshot().size(), 1U);
    EXPECT_EQ(scene->Snapshot().front().Message, "scene");

    EXPECT_TRUE(logger.UnregisterSink(sceneId));
    EXPECT_FALSE(logger.UnregisterSink(sceneId));
    const NLogging::LogSinkId replacement = logger.RegisterSink(scene);
    EXPECT_NE(sceneId, replacement);
    EXPECT_TRUE(logger.Log(ESeverity::ERROR, "game.scene.load", "stale route"));
    EXPECT_EQ(scene->Snapshot().size(), 1U);
    logger.SetRoutingConfig({.DefaultSinks = {{replacement}}});
    logger.SetConfig({.MinimumSeverity = ESeverity::INFO, .DisabledCategories = {}});
    EXPECT_EQ(logger.GetRoutingConfig().DefaultSinks, (std::vector<NLogging::LogSinkId>{replacement}));
    EXPECT_FALSE(logger.Log(ESeverity::TRACE, "other", "filtered by compatibility API"));
    EXPECT_TRUE(logger.Log(ESeverity::INFO, "other", "new route"));
    EXPECT_EQ(general->Snapshot().size(), 1U);
    ASSERT_EQ(scene->Snapshot().size(), 2U);
    EXPECT_EQ(scene->Snapshot().back().Message, "new route");
}

TEST(Logger, ForeignRegistrationIdsCannotRouteOrUnregister) {
    Logger first;
    Logger second;
    const std::shared_ptr<NLogging::RingLogSink> firstRing = std::make_shared<NLogging::RingLogSink>(4);
    const std::shared_ptr<NLogging::RingLogSink> secondRing = std::make_shared<NLogging::RingLogSink>(4);
    const NLogging::LogSinkId firstId = first.RegisterSink(firstRing);
    const NLogging::LogSinkId secondId = second.RegisterSink(secondRing);
    ASSERT_EQ(firstId.Value, secondId.Value);
    EXPECT_NE(firstId, secondId);
    EXPECT_FALSE(first.UnregisterSink(secondId));
    EXPECT_FALSE(second.UnregisterSink(firstId));
    EXPECT_FALSE(first.UnregisterSink(NLogging::LogSinkId{firstId.Value}));

    first.Start();
    second.Start();
    first.SetRoutingConfig({.DefaultSinks = {{secondId}}});
    second.SetRoutingConfig({.Categories = {{.Prefix = "core.", .Sinks = {{firstId}}}}});
    EXPECT_TRUE(first.Log(ESeverity::INFO, "core.frame", "foreign default route"));
    EXPECT_TRUE(second.Log(ESeverity::INFO, "core.frame", "foreign category route"));
    EXPECT_TRUE(firstRing->Snapshot().empty());
    EXPECT_TRUE(secondRing->Snapshot().empty());

    first.SetRoutingConfig({.DefaultSinks = {{secondId, firstId}}});
    second.SetRoutingConfig({.DefaultSinks = {{firstId, secondId}}});
    EXPECT_TRUE(first.Log(ESeverity::INFO, "core.frame", "first local route"));
    EXPECT_TRUE(second.Log(ESeverity::INFO, "core.frame", "second local route"));
    const std::vector<LogRecord> firstRecords = firstRing->Snapshot();
    const std::vector<LogRecord> secondRecords = secondRing->Snapshot();
    ASSERT_EQ(firstRecords.size(), 1U);
    ASSERT_EQ(secondRecords.size(), 1U);
    EXPECT_EQ(firstRecords.front().Message, "first local route");
    EXPECT_EQ(secondRecords.front().Message, "second local route");
    EXPECT_TRUE(first.UnregisterSink(firstId));
    EXPECT_TRUE(second.UnregisterSink(secondId));
}

TEST(Logger, RegistrationIdDoesNotRetainSinkOrMatchRecreatedLogger) {
    std::optional<Logger> logger(std::in_place);
    std::shared_ptr<NLogging::RingLogSink> ring = std::make_shared<NLogging::RingLogSink>(1);
    const std::weak_ptr<NLogging::RingLogSink> lifetime = ring;
    const NLogging::LogSinkId retiredId = logger->RegisterSink(std::move(ring));
    logger.reset();
    EXPECT_TRUE(lifetime.expired());

    logger.emplace();
    const NLogging::LogSinkId currentId = logger->RegisterSink(std::make_shared<NLogging::RingLogSink>(1));
    ASSERT_EQ(retiredId.Value, currentId.Value);
    EXPECT_NE(retiredId, currentId);
    EXPECT_FALSE(logger->UnregisterSink(retiredId));
    EXPECT_TRUE(logger->UnregisterSink(currentId));
}

class RetiringSink final: public ILogSink {
public:
    RetiringSink(std::latch& entered, std::latch& release, std::atomic_int& flushes)
        : m_entered(entered)
        , m_release(release)
        , m_flushes(flushes) {
    }

    void Consume(const LogRecord&) override {
        m_entered.count_down();
        m_release.wait();
    }

    void Flush() override {
        ++m_flushes;
    }

private:
    std::latch& m_entered;
    std::latch& m_release;
    std::atomic_int& m_flushes;
};

TEST(Logger, RemovedSinkFlushesAndReleasesAfterItsInFlightPublication) {
    std::latch entered{1};
    std::latch release{1};
    std::atomic_int flushes = 0;
    Logger logger;
    std::shared_ptr<RetiringSink> sink = std::make_shared<RetiringSink>(entered, release, flushes);
    const std::weak_ptr<RetiringSink> lifetime = sink;
    const NLogging::LogSinkId id = logger.RegisterSink(std::move(sink));
    logger.Start();
    std::jthread producer([&] { EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "in flight")); });
    entered.wait();

    EXPECT_TRUE(logger.UnregisterSink(id));
    EXPECT_FALSE(lifetime.expired());
    EXPECT_EQ(flushes.load(), 0);

    release.count_down();
    logger.Flush();
    producer.join();
    EXPECT_TRUE(lifetime.expired());
    EXPECT_EQ(flushes.load(), 1);
}

class ReentrantThrowingSink final: public ILogSink {
public:
    explicit ReentrantThrowingSink(Logger& logger)
        : m_logger(logger) {
    }

    void Consume(const LogRecord&) override {
        EXPECT_FALSE(m_logger.Log(ESeverity::ERROR, "sink", "nested logging"));
        m_logger.Flush();
        m_logger.Stop();
        m_logger.SetConfig({.MinimumSeverity = ESeverity::ERROR, .DisabledCategories = {}});
        throw std::runtime_error{"sink failure after reentry"};
    }

    void Flush() override {
        LogRecord record{};
        record.Message = "nested publish";
        EXPECT_FALSE(m_logger.Publish(std::move(record)));
    }

private:
    Logger& m_logger;
};

TEST(Logger, SinkReentryCanConfigureButCannotRecursivelyDispatch) {
    Logger logger;
    logger.AddSink(std::make_shared<ReentrantThrowingSink>(logger));
    const std::shared_ptr<NLogging::RingLogSink> ring = std::make_shared<NLogging::RingLogSink>(4);
    logger.AddSink(ring);
    logger.Start();
    EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "admitted with previous configuration"));
    EXPECT_FALSE(logger.Log(ESeverity::INFO, "core", "filtered with new configuration"));
    EXPECT_EQ(logger.GetState(), ELoggerState::RUNNING);
    EXPECT_EQ(logger.GetSinkFailureCount(), 1U);
    ASSERT_EQ(ring->Snapshot().size(), 1U);
    EXPECT_EQ(ring->Snapshot().front().Message, "admitted with previous configuration");
    logger.Stop();
}

TEST(Logger, ConcurrentRegistrationRoutingAndFlushKeepDeliveryOrdered) {
    constexpr int publisherCount = 4;
    constexpr int iterations = 150;
    Logger logger;
    const std::shared_ptr<NLogging::RingLogSink> ring =
            std::make_shared<NLogging::RingLogSink>(publisherCount * iterations);
    logger.AddSink(ring);
    logger.Start();
    std::barrier start{publisherCount + 2};
    std::vector<std::jthread> publishers;
    publishers.reserve(publisherCount);
    for (int producer = 0; producer < publisherCount; ++producer) {
        publishers.emplace_back([&] {
            start.arrive_and_wait();
            for (int index = 0; index < iterations; ++index) {
                EXPECT_TRUE(logger.Log(ESeverity::INFO, "core", "entry"));
            }
        });
    }
    std::jthread mutator([&] {
        start.arrive_and_wait();
        for (int index = 0; index < iterations; ++index) {
            const std::shared_ptr<CollectingSink> sink = std::make_shared<CollectingSink>();
            const NLogging::LogSinkId id = logger.RegisterSink(sink);
            logger.SetRoutingConfig({.Categories = {{.Prefix = "filtered.", .Enabled = false}}});
            EXPECT_TRUE(logger.UnregisterSink(id));
            logger.Flush();
            std::scoped_lock lock(sink->Mutex);
            EXPECT_TRUE(std::ranges::is_sorted(sink->Records, {}, &LogRecord::Sequence));
        }
    });
    std::jthread flusher([&] {
        start.arrive_and_wait();
        for (int index = 0; index < iterations; ++index) {
            logger.Flush();
        }
    });
    publishers.clear();
    mutator.join();
    flusher.join();
    logger.Stop();
    const std::vector<LogRecord> records = ring->Snapshot();
    ASSERT_EQ(records.size(), publisherCount * iterations);
    EXPECT_TRUE(std::ranges::is_sorted(records, {}, &LogRecord::Sequence));
    EXPECT_EQ(logger.GetSinkFailureCount(), 0U);
}
} // namespace
