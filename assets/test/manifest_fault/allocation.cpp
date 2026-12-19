#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <GraphicsEngine/assets/runtime_manifest.h>
#include <gtest/gtest.h>

namespace {

thread_local bool rejectAllocations = false;

} // namespace

void* operator new(std::size_t size) {
    if (rejectAllocations) {
        throw std::bad_alloc{};
    }
    void* memory = std::malloc(size == 0 ? 1 : size);
    if (memory == nullptr) {
        throw std::bad_alloc{};
    }
    return memory;
}

void* operator new[](std::size_t size) {
    return ::operator new(size);
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    if (rejectAllocations) {
        return nullptr;
    }
    return std::malloc(size == 0 ? 1 : size);
}

void* operator new[](std::size_t size, const std::nothrow_t& tag) noexcept {
    return ::operator new(size, tag);
}

void operator delete(void* memory) noexcept {
    std::free(memory);
}

void operator delete[](void* memory) noexcept {
    std::free(memory);
}

void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}

void operator delete[](void* memory, std::size_t) noexcept {
    std::free(memory);
}

void operator delete(void* memory, const std::nothrow_t&) noexcept {
    std::free(memory);
}

void operator delete[](void* memory, const std::nothrow_t&) noexcept {
    std::free(memory);
}

namespace {

using NAssets::AssetId;
using NAssets::EManifestError;
using NAssets::ManifestArtifact;
using NAssets::ManifestRecord;
using NAssets::RuntimeManifest;

AssetId MakeId(std::size_t index) {
    AssetId::Bytes bytes{};
    bytes[0] = static_cast<std::uint8_t>(index & 0xff);
    bytes[1] = static_cast<std::uint8_t>((index >> 8) & 0xff);
    return AssetId{bytes};
}

void ExpectPreflightRejection(const std::vector<ManifestRecord>& records,
                              const std::vector<ManifestArtifact>& artifacts) {
    bool allocated = false;
    bool rejected = false;
    EManifestError code = EManifestError::INVALID_FORMAT;
    rejectAllocations = true;
    try {
        const auto result = RuntimeManifest::Build(records, artifacts);
        rejected = !result;
        if (!result) {
            code = result.error().Code;
        }
    } catch (const std::bad_alloc&) {
        allocated = true;
    }
    rejectAllocations = false;
    EXPECT_FALSE(allocated);
    EXPECT_TRUE(rejected);
    EXPECT_EQ(code, EManifestError::LIMIT_EXCEEDED);
}

TEST(AssetsManifestFault, RejectsOversizedNestedVectorsBeforeCopy) {
    std::vector<ManifestRecord> records{
            {MakeId(0), std::nullopt, "mesh", {{"desktop", {std::string(64, 'a'), "base"}}}, {}}};
    records[0].Dependencies.resize(NAssets::MAX_DEPENDENCY_EDGES + 1);
    ExpectPreflightRejection(records, {});

    records[0].Dependencies.clear();
    records[0].Variants.resize(NAssets::MAX_MANIFEST_PROFILES_PER_RECORD + 1);
    ExpectPreflightRejection(records, {});
}

TEST(AssetsManifestFault, RejectsOversizedNestedStringsBeforeCopy) {
    std::vector<ManifestRecord> records{{MakeId(0), std::nullopt, std::string(1024 * 1024, 'x'), {}, {}}};
    ExpectPreflightRejection(records, {});

    records[0].Type = "mesh";
    records[0].Variants.push_back({std::string(1024 * 1024, 'x'), {std::string(64, 'a'), "base"}});
    ExpectPreflightRejection(records, {});

    records[0].Variants[0].Profile = "desktop";
    records[0].Dependencies.push_back(
            {MakeId(1), std::nullopt, std::string(1024 * 1024, 'x'), NAssets::EDependencyPolicy::OPTIONAL});
    ExpectPreflightRejection(records, {});
}

TEST(AssetsManifestFault, RejectsEncodedBudgetBeforeStagingOrBufferAllocation) {
    std::vector<ManifestArtifact> artifacts;
    artifacts.reserve(NAssets::MAX_MANIFEST_ARTIFACTS);
    for (std::size_t index = 0; index < NAssets::MAX_MANIFEST_ARTIFACTS; ++index) {
        std::string key(64, 'a');
        constexpr char HEX[] = "0123456789abcdef";
        for (std::size_t digit = 0; digit < 4; ++digit) {
            key[digit] = HEX[(index >> (digit * 4)) & 0xf];
        }
        artifacts.push_back({std::move(key), std::string(64, 'v')});
    }
    std::vector<ManifestRecord> records;
    records.reserve(1024);
    for (std::size_t index = 0; index < 1024; ++index) {
        ManifestRecord record{MakeId(index), std::nullopt, "mesh", {}, {}};
        record.Variants.reserve(NAssets::MAX_MANIFEST_PROFILES_PER_RECORD);
        for (std::size_t profile = 0; profile < NAssets::MAX_MANIFEST_PROFILES_PER_RECORD; ++profile) {
            std::string name(64, 'x');
            name[0] = 'p';
            name[1] = static_cast<char>('a' + profile / 26);
            name[2] = static_cast<char>('a' + profile % 26);
            record.Variants.push_back({std::move(name), {std::string(64, 'a'), std::string(64, 'v')}});
        }
        records.push_back(std::move(record));
    }
    ExpectPreflightRejection(records, artifacts);
}

} // namespace
