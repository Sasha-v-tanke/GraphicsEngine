#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

struct mach_header;

namespace NBenchmarks::NDyldObserver {

constexpr std::size_t EVENT_CAPACITY = 1024;
constexpr std::size_t PATH_CAPACITY = 1024;
constexpr int UNQUALIFIED_EXIT_CODE = 86;

#ifdef GRAPHICS_ENGINE_DYLD_OBSERVER_TESTING
bool IsDyldInfoSizeSufficientForTesting(std::size_t declaredSize, std::size_t requiredSize) noexcept;
#endif

enum class EEventKind : uint8_t {
    ADD,
    REMOVE,
};

enum class EPhase : uint8_t {
    STARTUP,
    RECONCILING,
    TRANSITION,
    MEASUREMENT_WINDOW,
    FINALIZING,
};

struct SEvent {
    uint64_t Sequence = 0;
    uint64_t Timestamp = 0;
    uintptr_t Header = 0;
    intptr_t Slide = 0;
    std::array<uint8_t, 16> Uuid{};
    std::array<char, PATH_CAPACITY> Path{};
    uint16_t PathLength = 0;
    uint32_t FileType = 0;
    uint32_t Flags = 0;
    uint64_t TextVmAddress = 0;
    uint64_t TextVmSize = 0;
    uint64_t TextFileOffset = 0;
    std::array<char, PATH_CAPACITY> InstallId{};
    uint16_t InstallIdLength = 0;
    EEventKind Kind = EEventKind::ADD;
    EPhase Phase = EPhase::STARTUP;
    bool IsValid = false;
};

bool CopyBoundedPath(char* destination, std::size_t capacity, const char* source) noexcept;
bool SelectRuntimePath(bool isCacheImage,
                       const char* backingPath,
                       const char* installId,
                       char* runtimePath,
                       std::size_t capacity) noexcept;

class CEventJournal {
public:
    bool Record(EEventKind kind,
                uintptr_t header,
                intptr_t slide,
                const std::array<uint8_t, 16>& uuid,
                uint64_t timestamp,
                bool isValid) noexcept;
    bool RecordImage(const SEvent& event) noexcept;
    void SetPhase(EPhase phase) noexcept;
    bool TryStableSnapshot(uint64_t& sequence) const noexcept;
    bool CopyEvents(std::vector<SEvent>& events) const;
    bool Replay(const std::vector<SEvent>& events, std::vector<SEvent>& active) const;
    bool IsFailed() const noexcept;
    void MarkFailed() noexcept;
    uint64_t GetCount() const noexcept;

#ifdef GRAPHICS_ENGINE_DYLD_OBSERVER_TESTING
    bool RecordForTesting(EEventKind kind,
                          uintptr_t header,
                          intptr_t slide,
                          const std::array<uint8_t, 16>& uuid,
                          uint64_t timestamp,
                          std::atomic<uint32_t>* entered,
                          const std::atomic<bool>* release) noexcept;
    void ReserveUnpublishedForTesting() noexcept;
#endif

private:
    struct SSlot {
        SEvent Event{};
        std::atomic<uint32_t> Ready{0};
    };

    bool RecordImpl(EEventKind kind,
                    uintptr_t header,
                    intptr_t slide,
                    const std::array<uint8_t, 16>& uuid,
                    uint64_t timestamp,
                    bool isValid,
                    std::atomic<uint32_t>* entered,
                    const std::atomic<bool>* release,
                    const SEvent* image = nullptr) noexcept;

    std::array<SSlot, EVENT_CAPACITY> m_slots{};
    std::atomic<uint64_t> m_nextSequence{0};
    std::atomic<uint32_t> m_callbacksInFlight{0};
    std::atomic<bool> m_failed{false};
    std::atomic<EPhase> m_phase{EPhase::STARTUP};
};

struct SRequest {
    std::string SidecarPath;
    std::string IdentityDigest;
    std::string MeasurementId;
    std::string BuildSnapshotId;
    std::string ExecutableSha256;
    std::string BenchmarkCase;
    uint32_t Repetition = 0;
};

class CObserver {
public:
    CObserver() = default;

    bool Start(const SRequest& request);
    bool ReconcileInitial();
    bool BeginInvocation();
    bool EndInvocation();
    bool WriteSidecar(bool qualified, int benchmarkExitStatus);
    bool IsQualified() const noexcept;

public:
    struct SFileIdentity {
        uint64_t Device = 0;
        uint64_t Inode = 0;
        uint64_t Size = 0;
        int64_t MtimeSeconds = 0;
        int64_t MtimeNanoseconds = 0;
    };

    struct SImage {
        uintptr_t HeaderAddress = 0;
        intptr_t Slide = 0;
        std::string Uuid;
        std::string RuntimePath;
        std::string BackingPath;
        std::string InstallId;
        uint32_t FileType = 0;
        uint32_t Flags = 0;
        uint64_t TextVmAddress = 0;
        uint64_t TextVmSize = 0;
        uint64_t TextFileOffset = 0;
        bool IsCacheImage = false;
        SFileIdentity FileIdentity{};
    };

    struct SMapping {
        int32_t Pid = 0;
        std::string Path;
        uint64_t Start = 0;
        uint64_t End = 0;
        uint64_t FileOffset = 0;
        SFileIdentity FileIdentity{};
    };

private:
    static void AddImageCallback(const ::mach_header* header, intptr_t slide) noexcept;
    static void RemoveImageCallback(const struct mach_header* header, intptr_t slide) noexcept;
    void OnImage(EEventKind kind, const struct mach_header* header, intptr_t slide) noexcept;
    bool Reconcile(std::vector<SImage>& images, uint64_t& sequence);
    bool CollectImage(const SEvent& event, SImage& image, std::vector<SMapping>& mappings);
    bool CollectMappings(const SImage& image, std::vector<SMapping>& mappings);
    bool GetSharedCacheIdentity();
    bool GetExecutableIdentity();
    std::string WriteAtomicSidecar(const std::string& content) const;

    CEventJournal m_journal;
    SRequest m_request;
    std::vector<SImage> m_initialImages;
    std::vector<SImage> m_finalImages;
    std::vector<SImage> m_knownImages;
    std::vector<SEvent> m_initialEvents;
    std::vector<SEvent> m_finalEvents;
    std::vector<SEvent> m_lastEvents;
    std::vector<SMapping> m_initialMappings;
    std::vector<SMapping> m_finalMappings;
    std::vector<SMapping> m_mappings;
    uint64_t m_invocationStartSequence = 0;
    uint64_t m_invocationEndSequence = 0;
    uint64_t m_finalSequence = 0;
    uint64_t m_sharedCacheBaseAddress = 0;
    uint64_t m_sharedCacheSlide = 0;
    std::string m_sharedCacheUuid;
    std::string m_executablePath;
    uint64_t m_executableDevice = 0;
    uint64_t m_executableInode = 0;
    uint64_t m_executableSize = 0;
    int64_t m_executableMtimeSeconds = 0;
    int64_t m_executableMtimeNanoseconds = 0;
    uint32_t m_dyldInfoVersion = 0;
    uint64_t m_initialSharedCacheBaseAddress = 0;
    uint64_t m_initialSharedCacheSlide = 0;
    std::string m_initialSharedCacheUuid;
    uint32_t m_initialDyldInfoVersion = 0;
    bool m_initialProcessDetached = true;
    bool m_initialTranslated = true;
    bool m_initialAotPresent = true;
    bool m_processDetached = true;
    bool m_translated = true;
    bool m_aotPresent = true;
    bool m_started = false;
    bool m_reconciled = false;
    bool m_qualified = false;
};

} // namespace NBenchmarks::NDyldObserver
