#include "GraphicsEngine/assets/asset_meta.h"

#include <barrier>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <thread>
#include <unistd.h>

#include <gtest/gtest.h>
#include <sys/file.h>
#include <sys/wait.h>

namespace {

class RootIdentityTest: public testing::Test {
protected:
    void SetUp() override {
        std::string pattern = (std::filesystem::temp_directory_path() / "asset-root-XXXXXX").string();
        const auto path = ::mkdtemp(pattern.data());
        ASSERT_NE(path, nullptr);
        Root = path;
        std::filesystem::create_directories(Root / "sub");
        std::ofstream(Root / "one") << "one";
        std::ofstream(Root / "sub/two") << "two";
    }
    void TearDown() override {
        if (!Root.empty())
            std::filesystem::remove_all(Root);
    }
    NAssets::AssetMeta Meta{.Id = *NAssets::AssetId::Parse("0123456789abcdef0123456789abcdef"),
                            .Importer = "test",
                            .Settings = {}};
    std::filesystem::path Root;
};

TEST_F(RootIdentityTest, SequentialDuplicateAcrossDirectoriesAndOrphanReserveIdentity) {
    ASSERT_TRUE(NAssets::CreateMeta(Root, "one", Meta));
    auto duplicate = NAssets::CreateMeta(Root, "sub/two", Meta);
    ASSERT_FALSE(duplicate);
    EXPECT_NE(duplicate.error().find(Meta.Id.ToString()), std::string::npos);
    EXPECT_NE(duplicate.error().find("one.meta"), std::string::npos);
    EXPECT_NE(duplicate.error().find("two.meta"), std::string::npos);
    std::filesystem::remove(Root / "one");
    EXPECT_FALSE(NAssets::CreateMeta(Root, "sub/two", Meta));
    EXPECT_FALSE(std::filesystem::exists(Root / "sub/two.meta"));
}

TEST_F(RootIdentityTest, NonCanonicalMetadataCaseCannotBypassUniquenessScan) {
    for (const auto* suffix: {".META", ".Meta", ".mEtA"}) {
        ASSERT_TRUE(NAssets::CreateMeta(Root, "one", Meta));
        const auto nonCanonical = Root / (std::string("one") + suffix);
        std::filesystem::rename(Root / "one.meta", nonCanonical);
        if (std::filesystem::exists(Root / "one.meta")) {
            const auto localRead = NAssets::ReadMeta(Root / "one");
            ASSERT_TRUE(localRead);
            EXPECT_EQ(localRead->Id, Meta.Id);
        }
        // The rejection is portable; it must not depend on the host's case sensitivity.
        const auto result = NAssets::CreateMeta(Root, "sub/two", Meta);
        ASSERT_FALSE(result);
        EXPECT_NE(result.error().find("non-canonical metadata suffix"), std::string::npos);
        EXPECT_FALSE(std::filesystem::exists(Root / "sub/two.meta"));
        EXPECT_TRUE(std::filesystem::exists(nonCanonical));
        EXPECT_FALSE(NAssets::CreateMeta(Root, nonCanonical, Meta));
        std::filesystem::rename(nonCanonical, Root / "one.meta");
        const auto duplicate = NAssets::CreateMeta(Root, "sub/two", Meta);
        ASSERT_FALSE(duplicate);
        EXPECT_NE(duplicate.error().find("duplicate AssetId"), std::string::npos);
        std::filesystem::remove(Root / "one.meta");
    }
}

TEST_F(RootIdentityTest, ThreadsCannotPublishSameIdentityAtDifferentSources) {
    std::barrier start(3);
    auto create = [&](const char* source) {
        start.arrive_and_wait();
        return NAssets::CreateMeta(Root, source, Meta);
    };
    auto first = std::async(std::launch::async, create, "one");
    auto second = std::async(std::launch::async, create, "sub/two");
    start.arrive_and_wait();
    const auto one = first.get();
    const auto two = second.get();
    EXPECT_NE(one.has_value(), two.has_value());
    const auto retry = NAssets::CreateMeta(Root, one ? "sub/two" : "one", Meta);
    ASSERT_FALSE(retry);
    EXPECT_NE(retry.error().find("duplicate AssetId"), std::string::npos);
}

TEST_F(RootIdentityTest, DistinctIdsSerializeAndIndependentRootsDoNotShareIdentityDomain) {
    auto other = Meta;
    other.Id = *NAssets::AssetId::Parse("fedcba9876543210fedcba9876543210");
    auto first = std::async(std::launch::async, [&] { return NAssets::CreateMeta(Root, "one", Meta); });
    auto second = std::async(std::launch::async, [&] { return NAssets::CreateMeta(Root, "sub/two", other); });
    EXPECT_TRUE(first.get());
    EXPECT_TRUE(second.get());
    const auto independent = Root.string() + "-other";
    std::filesystem::create_directory(independent);
    std::ofstream(std::filesystem::path(independent) / "source") << "data";
    EXPECT_TRUE(NAssets::CreateMeta(independent, "source", Meta));
    std::filesystem::remove_all(independent);
}

TEST_F(RootIdentityTest, RejectsRootEscapeSymlinksMissingSourceAndMalformedMetadata) {
    EXPECT_FALSE(NAssets::CreateMeta(Root, "../outside", Meta));
    EXPECT_FALSE(NAssets::CreateMeta(Root, Root.parent_path() / "outside", Meta));
    EXPECT_FALSE(NAssets::CreateMeta(Root, "missing", Meta));
    std::filesystem::create_directory_symlink(Root / "sub", Root / "alias");
    EXPECT_FALSE(NAssets::CreateMeta(Root, "alias/two", Meta));
    EXPECT_FALSE(NAssets::CreateMeta(Root, "one", Meta));
    std::filesystem::remove(Root / "alias");
    std::ofstream(Root / "sub/broken.meta") << "broken";
    EXPECT_FALSE(NAssets::CreateMeta(Root, "one", Meta));
    EXPECT_FALSE(std::filesystem::exists(Root / "one.meta"));
    std::filesystem::remove(Root / "sub/broken.meta");
    EXPECT_TRUE(NAssets::CreateMeta(Root, "one", Meta));
}

TEST_F(RootIdentityTest, ScanEntryAndDepthLimitsFailClosedAndReleaseLock) {
    for (std::size_t index = 0; index < NAssets::MaxMetaScanEntries; ++index)
        std::ofstream(Root / "sub" / std::to_string(index)) << 'x';
    EXPECT_FALSE(NAssets::CreateMeta(Root, "one", Meta));
    EXPECT_FALSE(std::filesystem::exists(Root / "one.meta"));
    std::filesystem::remove_all(Root / "sub");
    auto deep = Root;
    for (std::size_t index = 0; index <= NAssets::MaxMetaScanDepth; ++index)
        deep /= "dir";
    std::filesystem::create_directories(deep);
    EXPECT_FALSE(NAssets::CreateMeta(Root, "one", Meta));
    std::filesystem::remove_all(Root / "dir");
    EXPECT_TRUE(NAssets::CreateMeta(Root, "one", Meta));
}

TEST_F(RootIdentityTest, UnreadableDirectoryAndMetadataFailClosed) {
    if (::geteuid() == 0)
        GTEST_SKIP() << "requires POSIX permissions enforced for non-root user";
    std::filesystem::permissions(Root / "sub", std::filesystem::perms::none);
    EXPECT_FALSE(NAssets::CreateMeta(Root, "one", Meta));
    std::filesystem::permissions(Root / "sub", std::filesystem::perms::owner_all);
    ASSERT_TRUE(NAssets::CreateMeta(Root, "sub/two", Meta));
    std::filesystem::permissions(Root / "sub/two.meta", std::filesystem::perms::none);
    EXPECT_FALSE(NAssets::CreateMeta(Root, "one", Meta));
    std::filesystem::permissions(Root / "sub/two.meta",
                                 std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
    EXPECT_FALSE(std::filesystem::exists(Root / "one.meta"));
}

TEST_F(RootIdentityTest, TemporaryOpenFailureReleasesRootLockForRetry) {
    const std::string longName(245, 'x');
    std::ofstream(Root / longName) << "source";
    EXPECT_FALSE(NAssets::CreateMeta(Root, longName, Meta));
    EXPECT_FALSE(std::filesystem::exists(NAssets::MetaPathFor(Root / longName)));
    EXPECT_TRUE(NAssets::CreateMeta(Root, "one", Meta));
    for (const auto& entry: std::filesystem::directory_iterator(Root))
        EXPECT_EQ(entry.path().filename().string().find(".meta.tmp."), std::string::npos);
}

TEST_F(RootIdentityTest, AggregateMetadataByteLimitFailsClosed) {
    for (std::size_t index = 0; index < 270; ++index) {
        NAssets::AssetId::Bytes bytes{};
        bytes[14] = static_cast<std::uint8_t>(index >> 8);
        bytes[15] = static_cast<std::uint8_t>(index & 255);
        std::ofstream output(Root / "sub" / (std::to_string(index) + ".meta"));
        output << "asset_id=" << NAssets::AssetId(bytes).ToString() << "\nimporter=test\nschema_version=1\n";
        for (int setting = 0; setting < 16; ++setting)
            output << "setting." << setting << '=' << std::string(4000, 'x') << '\n';
    }
    const auto result = NAssets::CreateMeta(Root, "one", Meta);
    ASSERT_FALSE(result);
    EXPECT_NE(result.error().find("byte limit"), std::string::npos);
    EXPECT_FALSE(std::filesystem::exists(Root / "one.meta"));
}

TEST_F(RootIdentityTest, IndependentProcessesCannotPublishDuplicateIdentity) {
    int gate[2];
    ASSERT_EQ(::pipe(gate), 0);
    const auto first = ::fork();
    ASSERT_GE(first, 0);
    if (first == 0) {
        ::close(gate[1]);
        char byte;
        if (::read(gate[0], &byte, 1) != 1)
            ::_exit(3);
        const auto result = NAssets::CreateMeta(Root, "one", Meta);
        ::_exit(result ? 0
                       : (result.error().starts_with("duplicate AssetId") || result.error() == "asset root busy" ? 1
                                                                                                                 : 2));
    }
    const auto second = ::fork();
    if (second == 0) {
        ::close(gate[1]);
        char byte;
        if (::read(gate[0], &byte, 1) != 1)
            ::_exit(3);
        const auto result = NAssets::CreateMeta(Root, "sub/two", Meta);
        ::_exit(result ? 0
                       : (result.error().starts_with("duplicate AssetId") || result.error() == "asset root busy" ? 1
                                                                                                                 : 2));
    }
    ::close(gate[0]);
    EXPECT_EQ(::write(gate[1], "xx", 2), 2);
    ::close(gate[1]);
    int firstStatus = 0, secondStatus = 0;
    EXPECT_EQ(::waitpid(first, &firstStatus, 0), first);
    ASSERT_GT(second, 0);
    EXPECT_EQ(::waitpid(second, &secondStatus, 0), second);
    ASSERT_TRUE(WIFEXITED(firstStatus));
    ASSERT_TRUE(WIFEXITED(secondStatus));
    EXPECT_EQ(WEXITSTATUS(firstStatus) + WEXITSTATUS(secondStatus), 1);
    const auto retry = NAssets::CreateMeta(Root, WEXITSTATUS(firstStatus) == 0 ? "sub/two" : "one", Meta);
    ASSERT_FALSE(retry);
    EXPECT_NE(retry.error().find("duplicate AssetId"), std::string::npos);
}

TEST_F(RootIdentityTest, RootAliasesShareBoundedLockAndProcessDeathReleasesIt) {
    int ready[2];
    ASSERT_EQ(::pipe(ready), 0);
    const auto child = ::fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        ::close(ready[0]);
        const int descriptor = ::open((Root / ".asset-meta.lock").c_str(), O_RDWR | O_CREAT, 0600);
        if (descriptor < 0 || ::flock(descriptor, LOCK_EX) != 0)
            ::_exit(3);
        if (::write(ready[1], "x", 1) != 1)
            ::_exit(3);
        for (;;)
            ::pause();
    }
    ::close(ready[1]);
    char byte;
    EXPECT_EQ(::read(ready[0], &byte, 1), 1);
    ::close(ready[0]);
    const auto alias = Root.string() + "-alias";
    std::filesystem::create_directory_symlink(Root, alias);
    const auto start = std::chrono::steady_clock::now();
    const auto busy = NAssets::CreateMeta(alias, "one", Meta);
    EXPECT_FALSE(busy);
    if (!busy)
        EXPECT_EQ(busy.error(), "asset root busy");
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(2));
    const auto independent = Root.string() + "-independent";
    std::filesystem::create_directory(independent);
    std::ofstream(std::filesystem::path(independent) / "source") << "data";
    EXPECT_TRUE(NAssets::CreateMeta(independent, "source", Meta));
    std::filesystem::remove_all(independent);
    EXPECT_EQ(::kill(child, SIGKILL), 0);
    int status;
    EXPECT_EQ(::waitpid(child, &status, 0), child);
    EXPECT_TRUE(std::filesystem::exists(Root / ".asset-meta.lock"));
    EXPECT_TRUE(NAssets::CreateMeta(alias, "one", Meta));
    std::filesystem::remove(alias);
}

} // namespace
