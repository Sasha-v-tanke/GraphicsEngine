#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <resources/image_loader.h>
#include <resources/image_loader_internal.h>
#include <resources/mesh_loader.h>
#include <resources/mesh_loader_internal.h>
#include <resources/resource_manager.h>
#include <resources/shader_artifact_loader.h>
#include <resources/shader_artifact_loader_internal.h>
#include <tests/common/test_error.h>

namespace {

thread_local std::ptrdiff_t AllocationBudget = -1;
thread_local bool PersistentAllocationFailure = false;

} // namespace

// Only this executable replaces allocation, and only the requesting thread injects failures.
// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
void* operator new(std::size_t size) {
    if (AllocationBudget == 0) {
        if (!PersistentAllocationFailure) {
            AllocationBudget = -1;
        }
        throw std::bad_alloc{};
    }
    if (AllocationBudget > 0) {
        --AllocationBudget;
    }
#ifdef GRAPHICS_ENGINE_RESOURCE_FAULT_ASAN
    // Preserve ASan's operator-new provenance for allocations from the shared C++ runtime.
    if (void* memory = ::operator new(size, std::nothrow)) {
        return memory;
    }
#else
    if (void* memory = std::malloc(size == 0 ? 1 : size)) {
        return memory;
    }
#endif
    throw std::bad_alloc{};
}

#ifndef GRAPHICS_ENGINE_RESOURCE_FAULT_ASAN
// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
void operator delete(void* memory) noexcept {
    std::free(memory);
}

// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
void operator delete(void* memory, std::size_t) noexcept {
    std::free(memory);
}

// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
void* operator new(std::size_t size, const std::nothrow_t&) noexcept {
    try {
        return ::operator new(size);
    } catch (...) {
        return nullptr;
    }
}

// NOLINTNEXTLINE(readability-inconsistent-declaration-parameter-name)
void operator delete(void* memory, const std::nothrow_t&) noexcept {
    ::operator delete(memory);
}
#endif

namespace {

using NResources::EResourceState;
using NResources::ResourceHandle;
using NResources::ResourceIdentity;
using NResources::ResourceManager;

thread_local std::optional<NResources::ESyncLoadStep> FaultStep;
thread_local bool InjectLengthError = false;
thread_local bool InjectUnexpectedError = false;
thread_local bool DenyDiagnosticAllocations = false;
thread_local ResourceManager* StaleResources = nullptr;
thread_local ResourceHandle<NResources::ImageData> StaleImage;

void InjectLoaderFault(NResources::ESyncLoadStep step) {
    if (FaultStep != step) {
        return;
    }
    if (InjectLengthError) {
        const std::length_error error{"injected size overflow"};
        if (DenyDiagnosticAllocations) {
            PersistentAllocationFailure = true;
            AllocationBudget = 0;
        }
        throw std::length_error{error};
    }
    if (DenyDiagnosticAllocations) {
        PersistentAllocationFailure = true;
        AllocationBudget = 0;
        return;
    }
    if (InjectUnexpectedError) {
        throw std::runtime_error{"injected unexpected failure"};
    }
    throw std::bad_alloc{};
}

void ReplaceImageDuringRead(NResources::ESyncLoadStep step) {
    if (step != NResources::ESyncLoadStep::IMAGE_READ) {
        return;
    }
    StaleResources->RequestUnload(StaleImage);
    StaleResources->CompleteUnload(StaleImage);
    const auto replacement = StaleResources->BeginLoading(StaleImage);
    StaleResources->PublishReady(replacement,
                                 std::make_shared<NResources::ImageData>(1,
                                                                         1,
                                                                         NResources::EImagePixelFormat::RGBA8,
                                                                         std::vector<std::uint8_t>{0, 0, 255, 255}));
    throw std::bad_alloc{};
}

class SyncLoaderFault: public testing::Test {
protected:
    void SetUp() override {
        for (std::size_t index = 0;; ++index) {
            Directory =
                    std::filesystem::temp_directory_path() / ("graphics-engine-sync-fault-" + std::to_string(index));
            if (std::filesystem::create_directory(Directory)) {
                break;
            }
        }
    }

    void TearDown() override {
        AllocationBudget = -1;
        PersistentAllocationFailure = false;
        FaultStep.reset();
        InjectLengthError = false;
        InjectUnexpectedError = false;
        DenyDiagnosticAllocations = false;
        StaleResources = nullptr;
        StaleImage = {};
        std::filesystem::remove_all(Directory);
    }

    void WriteImage() const {
        std::ofstream file{Directory / "image.ppm", std::ios::binary};
        file << "P6\n1\n1\n255\n";
        const char pixel[3] = {char(255), 0, 0};
        file.write(pixel, 3);
        ASSERT_TRUE(file.good());
    }

    void WriteShader() const {
        std::ofstream file{Directory / "shader.spv", std::ios::binary};
        const std::uint32_t words[5] = {0x07230203, 0x00010000, 0, 1, 0};
        file.write(reinterpret_cast<const char*>(words), sizeof(words));
        ASSERT_TRUE(file.good());
    }

    std::filesystem::path Directory;
};

void ExerciseLifecycle(ResourceManager& resources, ResourceHandle<int> handle, const ResourceIdentity& identity) {
    EXPECT_EQ(resources.GetIdentity(handle), identity);
    EXPECT_EQ(resources.Request<int>(identity), handle);
    NTest::ExpectError(NCommon::EError::INVALID_ARGUMENT,
                       [&] { static_cast<void>(resources.Request<double>(identity)); });
    const auto operation = resources.BeginLoading(handle);
    resources.PublishReady(operation, std::make_shared<int>(42));
    auto lease = resources.TryAcquire(handle);
    ASSERT_TRUE(lease);
    EXPECT_EQ(**lease, 42);
    resources.RequestUnload(handle);
    EXPECT_FALSE(resources.TryAcquire(handle));
    resources.CompleteUnload(handle);
    resources.Forget(handle);
    EXPECT_EQ(**lease, 42);
    NTest::ExpectError(NCommon::EError::INVALID_STATE, [&] { static_cast<void>(resources.GetState(handle)); });
    const auto next = resources.Request<int>(identity);
    EXPECT_EQ(next.GetSlotIndex(), handle.GetSlotIndex());
    EXPECT_EQ(next.GetGeneration(), handle.GetGeneration() + 2);
    EXPECT_EQ(resources.Request<int>(identity), next);
}

void CheckConcurrentCoalescing(ResourceManager& resources,
                               const ResourceIdentity& identity,
                               ResourceHandle<int> expected) {
    std::array<ResourceHandle<int>, 8> handles;
    std::array<std::jthread, 8> threads;
    for (std::size_t index = 0; index < threads.size(); ++index) {
        threads[index] = std::jthread([&, index] { handles[index] = resources.Request<int>(identity); });
    }
    for (std::jthread& thread: threads) {
        thread.join();
    }
    for (const ResourceHandle<int> handle: handles) {
        EXPECT_EQ(handle, expected);
    }
}

TEST(ResourceRegistrationFault, IndexNodeFailurePreservesReusedSlotAndGeneration) {
    ResourceManager resources;
    const auto stable = resources.Request<int>({"test", "stable"});
    const auto stableOperation = resources.BeginLoading(stable);
    resources.PublishReady(stableOperation, std::make_shared<int>(7));
    const auto old = resources.Request<int>({"test", "old"});
    resources.Forget(old);
    ResourceIdentity identity{"test", "new"};
    // Short strings need no allocation and the vector and hash buckets already have capacity.
    // The first allocation can only be the new identity-index node.
    AllocationBudget = 0;
    bool failed = false;
    try {
        static_cast<void>(resources.Request<int>(std::move(identity)));
    } catch (const std::bad_alloc&) {
        failed = true;
    }
    AllocationBudget = -1;
    ASSERT_TRUE(failed);
    EXPECT_EQ(resources.GetState(stable), EResourceState::READY);
    EXPECT_EQ(*resources.GetCpuResource(stable), 7);
    const auto recovered = resources.Request<int>({"test", "new"});
    EXPECT_EQ(recovered.GetSlotIndex(), old.GetSlotIndex());
    EXPECT_EQ(recovered.GetGeneration(), old.GetGeneration() + 2);
    CheckConcurrentCoalescing(resources, {"test", "new"}, recovered);
    ExerciseLifecycle(resources, recovered, {"test", "new"});
}

TEST(ResourceRegistrationFault, EveryAllocationPrefixPreservesNewAndReusedSlots) {
    for (const bool reuse: {false, true}) {
        bool reachedSuccess = false;
        std::size_t failures = 0;
        for (std::ptrdiff_t failureIndex = 0; failureIndex < 32; ++failureIndex) {
            ResourceManager resources;
            const auto stable = resources.Request<int>({"test", "stable"});
            const auto operation = resources.BeginLoading(stable);
            resources.PublishReady(operation, std::make_shared<int>(7));
            std::uint64_t expectedGeneration = 1;
            if (reuse) {
                const auto old = resources.Request<int>({"test", "old"});
                resources.Forget(old);
                expectedGeneration = old.GetGeneration() + 2;
            }
            const ResourceIdentity identity{std::string(128, 'c'), std::string(256, 'k')};
            ResourceHandle<int> requested;
            bool failed = false;
            AllocationBudget = failureIndex;
            try {
                requested = resources.Request<int>(identity);
            } catch (const std::bad_alloc&) {
                failed = true;
            }
            AllocationBudget = -1;
            SCOPED_TRACE(::testing::Message() << "reuse=" << reuse << " failureIndex=" << failureIndex);
            EXPECT_EQ(resources.GetState(stable), EResourceState::READY);
            EXPECT_EQ(*resources.GetCpuResource(stable), 7);
            EXPECT_EQ(resources.Request<int>({"test", "stable"}), stable);
            const auto recovered = resources.Request<int>(identity);
            EXPECT_EQ(recovered.GetSlotIndex(), 1U);
            EXPECT_EQ(recovered.GetGeneration(), expectedGeneration);
            if (!failed) {
                EXPECT_EQ(requested, recovered);
            }
            ExerciseLifecycle(resources, recovered, identity);
            if (!failed) {
                reachedSuccess = true;
                break;
            }
            ++failures;
        }
        EXPECT_TRUE(reachedSuccess);
        EXPECT_GT(failures, 0U);
    }
}

TEST(ResourceRegistrationFault, ConcurrentFirstRequestsCoalesceAfterFailedInsertion) {
    for (std::size_t cycle = 0; cycle < 50; ++cycle) {
        ResourceManager resources;
        const auto old = resources.Request<int>({"test", "old"});
        resources.Forget(old);
        AllocationBudget = 0;
        bool failed = false;
        try {
            static_cast<void>(resources.Request<int>({"test", "new"}));
        } catch (const std::bad_alloc&) {
            failed = true;
        }
        AllocationBudget = -1;
        ASSERT_TRUE(failed);
        std::array<ResourceHandle<int>, 8> handles;
        std::array<std::jthread, 8> threads;
        for (std::size_t index = 0; index < threads.size(); ++index) {
            threads[index] = std::jthread([&, index] { handles[index] = resources.Request<int>({"test", "new"}); });
        }
        for (std::jthread& thread: threads) {
            thread.join();
        }
        for (const ResourceHandle<int> handle: handles) {
            EXPECT_EQ(handle, handles.front());
            EXPECT_EQ(handle.GetSlotIndex(), old.GetSlotIndex());
            EXPECT_EQ(handle.GetGeneration(), old.GetGeneration() + 2);
        }
        ExerciseLifecycle(resources, handles.front(), {"test", "new"});
    }
}

TEST(ResourceRegistrationFault, PublicationAllocationFailuresPreserveReservationAndOperation) {
    bool succeeded = false;
    std::size_t failures = 0;
    for (std::ptrdiff_t prefix = 0; prefix < 64; ++prefix) {
        ResourceManager resources{NResources::ResourceMemoryBudget{sizeof(int)}};
        auto pending = resources.ReserveDecode("test", sizeof(int));
        auto handle = resources.Request<int>({"test", "fault"});
        auto op = resources.BeginLoading(handle);
        auto payload = std::make_shared<int>(42);
        AllocationBudget = prefix;
        bool failed = false;
        try {
            resources.PublishReady(op, payload, &pending);
        } catch (const std::bad_alloc&) {
            failed = true;
        }
        AllocationBudget = -1;
        if (failed) {
            ++failures;
            EXPECT_TRUE(pending.IsValid());
            EXPECT_EQ(resources.GetState(handle), EResourceState::LOADING);
            EXPECT_EQ(resources.GetMemorySnapshot().Total.PendingDecodeBytes, sizeof(int));
            EXPECT_EQ(resources.GetMemorySnapshot().Total.DecodedBytes, 0U);
            resources.PublishReady(op, payload, &pending);
        }
        EXPECT_EQ(resources.GetState(handle), EResourceState::READY);
        EXPECT_EQ(resources.GetMemorySnapshot().Total.HighWaterBytes, sizeof(int));
        EXPECT_EQ(**resources.TryAcquire(handle), 42);
        if (!failed) {
            succeeded = true;
            break;
        }
    }
    EXPECT_TRUE(succeeded);
    EXPECT_GT(failures, 0U);
}

TEST(ResourceRegistrationFault, ReservationAllocationFailureLeavesNoChargeOrClass) {
    bool succeeded = false;
    std::size_t failures = 0;
    for (std::ptrdiff_t prefix = 0; prefix < 32; ++prefix) {
        ResourceManager resources{NResources::ResourceMemoryBudget{4}};
        NResources::ResourceMemoryReservation pending;
        AllocationBudget = prefix;
        bool failed = false;
        try {
            pending = resources.ReserveDecode("test", 4);
        } catch (const std::bad_alloc&) {
            failed = true;
        }
        AllocationBudget = -1;
        if (failed) {
            ++failures;
            EXPECT_FALSE(pending.IsValid());
            const auto snapshot = resources.GetMemorySnapshot();
            EXPECT_EQ(snapshot.Total.PendingDecodeBytes, 0U);
            EXPECT_EQ(snapshot.Total.HighWaterBytes, 0U);
            EXPECT_TRUE(snapshot.Classes.empty());
            pending = resources.ReserveDecode("test", 4);
        }
        EXPECT_EQ(resources.GetMemorySnapshot().Total.PendingDecodeBytes, 4U);
        pending = {};
        EXPECT_EQ(resources.GetMemorySnapshot().Total.PendingDecodeBytes, 0U);
        if (!failed) {
            succeeded = true;
            break;
        }
    }
    EXPECT_TRUE(succeeded);
    EXPECT_GT(failures, 0U);
}

TEST_F(SyncLoaderFault, ImageReadPixelBufferAndPayloadExceptionsCompleteAndRetry) {
    WriteImage();
    const auto path = Directory / "image.ppm";
    for (const auto step: {NResources::ESyncLoadStep::IMAGE_READ,
                           NResources::ESyncLoadStep::IMAGE_PIXELS,
                           NResources::ESyncLoadStep::IMAGE_PAYLOAD}) {
        ResourceManager resources;
        const ResourceIdentity identity{"image", "fault"};
        FaultStep = step;
        const auto handle =
                NResources::NImageLoaderInternal::LoadImageWithFaultHook(resources, identity, path, InjectLoaderFault);
        FaultStep.reset();
        ASSERT_EQ(resources.GetState(handle), EResourceState::FAILED);
        ASSERT_TRUE(resources.GetFailure(handle));
        EXPECT_EQ(resources.GetFailure(handle)->Code, NCommon::make_error_code(NCommon::EError::OUT_OF_MEMORY));
        EXPECT_EQ(NResources::LoadImage(resources, identity, path), handle);
        EXPECT_EQ(resources.GetState(handle), EResourceState::READY);
    }
}

TEST_F(SyncLoaderFault, ShaderReadAndPayloadExceptionsCompleteAndRetry) {
    WriteShader();
    const auto path = Directory / "shader.spv";
    for (const auto step: {NResources::ESyncLoadStep::SHADER_READ, NResources::ESyncLoadStep::SHADER_PAYLOAD}) {
        ResourceManager resources;
        const ResourceIdentity identity{"shader", "fault"};
        FaultStep = step;
        const auto handle =
                NResources::NShaderArtifactLoaderInternal::LoadShaderWithFaultHook(resources,
                                                                                   identity,
                                                                                   path,
                                                                                   NResources::EShaderStage::VERTEX,
                                                                                   InjectLoaderFault);
        FaultStep.reset();
        ASSERT_EQ(resources.GetState(handle), EResourceState::FAILED);
        ASSERT_TRUE(resources.GetFailure(handle));
        EXPECT_EQ(resources.GetFailure(handle)->Code, NCommon::make_error_code(NCommon::EError::OUT_OF_MEMORY));
        EXPECT_EQ(NResources::LoadShaderArtifact(resources, identity, path, NResources::EShaderStage::VERTEX), handle);
        EXPECT_EQ(resources.GetState(handle), EResourceState::READY);
    }
}

TEST_F(SyncLoaderFault, LengthErrorsAreClassifiedAndDoNotStrandOperations) {
    WriteImage();
    WriteShader();
    InjectLengthError = true;
    FaultStep = NResources::ESyncLoadStep::IMAGE_PIXELS;
    ResourceManager images;
    const auto image = NResources::NImageLoaderInternal::LoadImageWithFaultHook(images,
                                                                                {"image", "length"},
                                                                                Directory / "image.ppm",
                                                                                InjectLoaderFault);
    FaultStep = NResources::ESyncLoadStep::SHADER_READ;
    ResourceManager shaders;
    const auto shader =
            NResources::NShaderArtifactLoaderInternal::LoadShaderWithFaultHook(shaders,
                                                                               {"shader", "length"},
                                                                               Directory / "shader.spv",
                                                                               NResources::EShaderStage::VERTEX,
                                                                               InjectLoaderFault);
    FaultStep.reset();
    InjectLengthError = false;
    ASSERT_EQ(images.GetState(image), EResourceState::FAILED);
    ASSERT_EQ(shaders.GetState(shader), EResourceState::FAILED);
    ASSERT_TRUE(images.GetFailure(image));
    ASSERT_TRUE(shaders.GetFailure(shader));
    EXPECT_EQ(images.GetFailure(image)->Code, NCommon::make_error_code(NCommon::EError::INVALID_ARGUMENT));
    EXPECT_EQ(shaders.GetFailure(shader)->Code, NCommon::make_error_code(NCommon::EError::INVALID_ARGUMENT));
}

TEST_F(SyncLoaderFault, UnexpectedExceptionsFinishCurrentOperationBeforeRethrow) {
    WriteShader();
    ResourceManager resources;
    const ResourceIdentity identity{"shader", "unexpected"};
    FaultStep = NResources::ESyncLoadStep::SHADER_READ;
    InjectUnexpectedError = true;
    EXPECT_THROW(static_cast<void>(NResources::NShaderArtifactLoaderInternal::LoadShaderWithFaultHook(
                         resources,
                         identity,
                         Directory / "shader.spv",
                         NResources::EShaderStage::VERTEX,
                         InjectLoaderFault)),
                 std::runtime_error);
    FaultStep.reset();
    InjectUnexpectedError = false;
    const auto handle = resources.Request<NResources::ShaderArtifact>(identity);
    ASSERT_EQ(resources.GetState(handle), EResourceState::FAILED);
    ASSERT_TRUE(resources.GetFailure(handle));
    EXPECT_EQ(resources.GetFailure(handle)->Code, NCommon::make_error_code(NCommon::EError::UNKNOWN));
    EXPECT_EQ(NResources::LoadShaderArtifact(resources,
                                             identity,
                                             Directory / "shader.spv",
                                             NResources::EShaderStage::VERTEX),
              handle);
    EXPECT_EQ(resources.GetState(handle), EResourceState::READY);
}

class SyncLoaderDiagnosticFault: public SyncLoaderFault, public testing::WithParamInterface<bool> {};

TEST_P(SyncLoaderDiagnosticFault, DiagnosticAllocationFailureUsesPreparedFallback) {
    for (const auto step: {NResources::ESyncLoadStep::IMAGE_FAILURE,
                           NResources::ESyncLoadStep::SHADER_FAILURE,
                           NResources::ESyncLoadStep::MESH_FAILURE}) {
        ResourceManager resources;
        FaultStep = step;
        DenyDiagnosticAllocations = true;
        InjectLengthError = GetParam();
        if (step == NResources::ESyncLoadStep::IMAGE_FAILURE) {
            const auto handle = NResources::NImageLoaderInternal::LoadImageWithFaultHook(resources,
                                                                                         {"image", "missing"},
                                                                                         Directory / "missing.ppm",
                                                                                         InjectLoaderFault);
            AllocationBudget = -1;
            PersistentAllocationFailure = false;
            EXPECT_EQ(resources.GetState(handle), EResourceState::FAILED);
            ASSERT_TRUE(resources.GetFailure(handle));
            EXPECT_EQ(resources.GetFailure(handle)->Code, NCommon::make_error_code(NCommon::EError::OUT_OF_MEMORY));
        } else if (step == NResources::ESyncLoadStep::SHADER_FAILURE) {
            const auto handle =
                    NResources::NShaderArtifactLoaderInternal::LoadShaderWithFaultHook(resources,
                                                                                       {"shader", "missing"},
                                                                                       Directory / "missing.spv",
                                                                                       NResources::EShaderStage::VERTEX,
                                                                                       InjectLoaderFault);
            AllocationBudget = -1;
            PersistentAllocationFailure = false;
            EXPECT_EQ(resources.GetState(handle), EResourceState::FAILED);
            ASSERT_TRUE(resources.GetFailure(handle));
            EXPECT_EQ(resources.GetFailure(handle)->Code, NCommon::make_error_code(NCommon::EError::OUT_OF_MEMORY));
        } else {
            const auto handle = NResources::NMeshLoaderInternal::LoadMeshWithFaultHook(resources,
                                                                                       {"mesh", "missing"},
                                                                                       Directory / "missing.obj",
                                                                                       InjectLoaderFault);
            AllocationBudget = -1;
            PersistentAllocationFailure = false;
            EXPECT_EQ(resources.GetState(handle), EResourceState::FAILED);
            ASSERT_TRUE(resources.GetFailure(handle));
            EXPECT_EQ(resources.GetFailure(handle)->Code, NCommon::make_error_code(NCommon::EError::OUT_OF_MEMORY));
        }
        FaultStep.reset();
        DenyDiagnosticAllocations = false;
        InjectLengthError = false;
    }
}

INSTANTIATE_TEST_SUITE_P(DirectFailureAndExceptionHandling, SyncLoaderDiagnosticFault, testing::Bool());

TEST_F(SyncLoaderFault, StaleImageFailureCannotOverwriteNewGenerationOrLease) {
    WriteImage();
    const auto path = Directory / "image.ppm";
    ResourceManager resources;
    const ResourceIdentity identity{"image", "stale"};
    const auto original = NResources::LoadImage(resources, identity, path);
    auto oldLease = resources.TryAcquire(original);
    ASSERT_TRUE(oldLease);
    ASSERT_EQ((*oldLease)->GetPixels()[0], 255U);
    const auto oldVersion = oldLease->GetVersion();
    resources.RequestUnload(original);
    resources.CompleteUnload(original);

    StaleResources = &resources;
    StaleImage = original;
    const auto returned =
            NResources::NImageLoaderInternal::LoadImageWithFaultHook(resources, identity, path, ReplaceImageDuringRead);
    StaleResources = nullptr;
    StaleImage = {};

    EXPECT_EQ(returned, original);
    ASSERT_EQ(resources.GetState(original), EResourceState::READY);
    EXPECT_FALSE(resources.GetFailure(original));
    auto newLease = resources.TryAcquire(original);
    ASSERT_TRUE(newLease);
    EXPECT_EQ(newLease->GetVersion(), oldVersion + 1);
    EXPECT_EQ((*newLease)->GetPixels()[2], 255U);
    EXPECT_EQ((*oldLease)->GetPixels()[0], 255U);
}

} // namespace
