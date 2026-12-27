#include "dyld_observer.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <sstream>
#include <string_view>
#include <thread>
#if defined(__APPLE__)
    #include <fcntl.h>
    #include <libproc.h>
    #include <unistd.h>

    #include <mach-o/dyld.h>
    #include <mach-o/dyld_images.h>
    #include <mach-o/loader.h>
    #include <mach/mach.h>
    #include <mach/mach_time.h>
    #include <mach/mach_vm.h>
    #include <mach/task_info.h>
    #include <sys/proc_info.h>
    #include <sys/stat.h>
#endif

static_assert(std::atomic<uint64_t>::is_always_lock_free);
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(std::atomic<bool>::is_always_lock_free);
static_assert(std::atomic<NBenchmarks::NDyldObserver::EPhase>::is_always_lock_free);

namespace NBenchmarks::NDyldObserver {

bool CopyBoundedPath(char* destination, std::size_t capacity, const char* source) noexcept {
    if (destination == nullptr || source == nullptr || capacity == 0) {
        return false;
    }
    std::size_t length = 0;
    while (length < capacity && source[length] != '\0') {
        ++length;
    }
    if (length == 0 || length >= capacity) {
        return false;
    }
    std::memcpy(destination, source, length + 1);
    return true;
}

bool SelectRuntimePath(bool isCacheImage,
                       const char* backingPath,
                       const char* installId,
                       char* runtimePath,
                       std::size_t capacity) noexcept {
    if (runtimePath == nullptr || capacity == 0 || backingPath == nullptr || backingPath[0] != '/') {
        return false;
    }
    runtimePath[0] = '\0';
    std::size_t backingPathLength = 0;
    while (backingPathLength < PATH_CAPACITY && backingPath[backingPathLength] != '\0') {
        ++backingPathLength;
    }
    if (backingPathLength == 0 || backingPathLength >= PATH_CAPACITY) {
        return false;
    }
    if (installId != nullptr) {
        std::size_t installIdLength = 0;
        while (installIdLength < PATH_CAPACITY && installId[installIdLength] != '\0') {
            ++installIdLength;
        }
        if (installIdLength >= PATH_CAPACITY) {
            return false;
        }
    }
    return isCacheImage || CopyBoundedPath(runtimePath, capacity, backingPath);
}

bool CEventJournal::Record(EEventKind kind,
                           uintptr_t header,
                           intptr_t slide,
                           const std::array<uint8_t, 16>& uuid,
                           uint64_t timestamp,
                           bool isValid) noexcept {
    return RecordImpl(kind, header, slide, uuid, timestamp, isValid, nullptr, nullptr);
}

bool CEventJournal::RecordImage(const SEvent& event) noexcept {
    return RecordImpl(event.Kind,
                      event.Header,
                      event.Slide,
                      event.Uuid,
                      event.Timestamp,
                      event.IsValid,
                      nullptr,
                      nullptr,
                      &event);
}

bool CEventJournal::RecordImpl(EEventKind kind,
                               uintptr_t header,
                               intptr_t slide,
                               const std::array<uint8_t, 16>& uuid,
                               uint64_t timestamp,
                               bool isValid,
                               std::atomic<uint32_t>* entered,
                               const std::atomic<bool>* release,
                               const SEvent* image) noexcept {
    const uint32_t previous = m_callbacksInFlight.fetch_add(1, std::memory_order_acq_rel);
    if (previous != 0) {
        m_failed.store(true, std::memory_order_release);
    }

#ifdef GRAPHICS_ENGINE_DYLD_OBSERVER_TESTING
    if (entered != nullptr) {
        entered->fetch_add(1, std::memory_order_acq_rel);
    }
    while (release != nullptr && !release->load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
#else
    (void)entered;
    (void)release;
#endif

    const uint64_t sequence = m_nextSequence.fetch_add(1, std::memory_order_acq_rel);
    if (sequence >= EVENT_CAPACITY) {
        m_failed.store(true, std::memory_order_release);
        m_callbacksInFlight.fetch_sub(1, std::memory_order_release);
        return false;
    }

    const EPhase phase = m_phase.load(std::memory_order_acquire);
    if (phase == EPhase::TRANSITION || phase == EPhase::MEASUREMENT_WINDOW) {
        m_failed.store(true, std::memory_order_release);
    }
    if (!isValid) {
        m_failed.store(true, std::memory_order_release);
    }

    SSlot& slot = m_slots[static_cast<std::size_t>(sequence)];
    if (slot.Ready.load(std::memory_order_relaxed) != 0) {
        m_failed.store(true, std::memory_order_release);
        m_callbacksInFlight.fetch_sub(1, std::memory_order_release);
        return false;
    }

    slot.Event.Sequence = sequence;
    slot.Event.Timestamp = timestamp;
    slot.Event.Header = header;
    slot.Event.Slide = slide;
    slot.Event.Uuid = uuid;
    slot.Event.Kind = kind;
    slot.Event.Phase = phase;
    slot.Event.IsValid = isValid;
    if (image != nullptr) {
        slot.Event.FileType = image->FileType;
        slot.Event.Flags = image->Flags;
        slot.Event.TextVmAddress = image->TextVmAddress;
        slot.Event.TextVmSize = image->TextVmSize;
        slot.Event.TextFileOffset = image->TextFileOffset;
        slot.Event.InstallId = image->InstallId;
        slot.Event.InstallIdLength = image->InstallIdLength;
    }
    slot.Ready.store(1, std::memory_order_release);
    m_callbacksInFlight.fetch_sub(1, std::memory_order_release);
    const bool phaseAllowsEvent = phase != EPhase::TRANSITION && phase != EPhase::MEASUREMENT_WINDOW;
    return isValid && previous == 0 && phaseAllowsEvent;
}

void CEventJournal::SetPhase(EPhase phase) noexcept {
    m_phase.store(phase, std::memory_order_seq_cst);
}

bool CEventJournal::TryStableSnapshot(uint64_t& sequence) const noexcept {
    const uint64_t before = m_nextSequence.load(std::memory_order_acquire);
    const uint32_t activeBefore = m_callbacksInFlight.load(std::memory_order_acquire);
    const uint64_t after = m_nextSequence.load(std::memory_order_acquire);
    const uint32_t activeAfter = m_callbacksInFlight.load(std::memory_order_acquire);
    if (activeBefore != 0 || activeAfter != 0 || before != after) {
        return false;
    }
    sequence = after;
    return true;
}

bool CEventJournal::CopyEvents(std::vector<SEvent>& events) const {
    events.clear();
    const uint64_t count = m_nextSequence.load(std::memory_order_acquire);
    if (count > EVENT_CAPACITY || m_callbacksInFlight.load(std::memory_order_acquire) != 0) {
        return false;
    }
    events.reserve(static_cast<std::size_t>(count));
    for (uint64_t sequence = 0; sequence < count; ++sequence) {
        const SSlot& slot = m_slots[static_cast<std::size_t>(sequence)];
        if (slot.Ready.load(std::memory_order_acquire) != 1 || slot.Event.Sequence != sequence || !slot.Event.IsValid) {
            events.clear();
            return false;
        }
        events.push_back(slot.Event);
    }
    return true;
}

bool CEventJournal::Replay(const std::vector<SEvent>& events, std::vector<SEvent>& active) const {
    active.clear();
    for (const SEvent& event: events) {
        if (!event.IsValid) {
            return false;
        }
        auto it = std::find_if(active.begin(), active.end(), [&event](const SEvent& current) {
            return current.Header == event.Header && current.Slide == event.Slide && current.Uuid == event.Uuid;
        });
        if (event.Kind == EEventKind::ADD) {
            if (it != active.end()) {
                return false;
            }
            active.push_back(event);
        } else {
            if (it == active.end()) {
                return false;
            }
            active.erase(it);
        }
    }
    return true;
}

bool CEventJournal::IsFailed() const noexcept {
    return m_failed.load(std::memory_order_acquire);
}

void CEventJournal::MarkFailed() noexcept {
    m_failed.store(true, std::memory_order_release);
}

uint64_t CEventJournal::GetCount() const noexcept {
    return m_nextSequence.load(std::memory_order_acquire);
}

#ifdef GRAPHICS_ENGINE_DYLD_OBSERVER_TESTING
bool CEventJournal::RecordForTesting(EEventKind kind,
                                     uintptr_t header,
                                     intptr_t slide,
                                     const std::array<uint8_t, 16>& uuid,
                                     uint64_t timestamp,
                                     std::atomic<uint32_t>* entered,
                                     const std::atomic<bool>* release) noexcept {
    return RecordImpl(kind, header, slide, uuid, timestamp, true, entered, release);
}

void CEventJournal::ReserveUnpublishedForTesting() noexcept {
    m_nextSequence.fetch_add(1, std::memory_order_acq_rel);
}
#endif

#if defined(__APPLE__)

    #include <cstddef>

namespace {

constexpr uint32_t MH_DYLIB_IN_CACHE_FLAG = 0x80000000U;
constexpr uint32_t MAX_LOAD_COMMANDS = 65536;
constexpr uint32_t MAX_LOAD_COMMAND_BYTES = 16U * 1024U * 1024U;

std::atomic<CObserver*> g_activeObserver{nullptr};
std::atomic<uint32_t> g_callbackEntrants{0};
static_assert(std::atomic<CObserver*>::is_always_lock_free);

std::string Hex(const uint8_t* bytes, std::size_t size) {
    constexpr char digits[] = "0123456789abcdef";
    std::string result;
    result.resize(size * 2);
    for (std::size_t index = 0; index < size; ++index) {
        result[index * 2] = digits[bytes[index] >> 4];
        result[index * 2 + 1] = digits[bytes[index] & 0x0f];
    }
    return result;
}

bool AddSlide(uint64_t address, intptr_t slide, uint64_t& result) {
    if (slide >= 0) {
        const uint64_t positive = static_cast<uint64_t>(slide);
        if (address > UINT64_MAX - positive) {
            return false;
        }
        result = address + positive;
        return true;
    }
    const uint64_t negative = static_cast<uint64_t>(-(slide + 1)) + 1;
    if (address < negative) {
        return false;
    }
    result = address - negative;
    return true;
}

bool ParseCallbackImage(const mach_header* header, intptr_t slide, SEvent& event) noexcept {
    if (header == nullptr || header->magic != MH_MAGIC_64) {
        return false;
    }
    const auto* header64 = reinterpret_cast<const mach_header_64*>(header);
    if (header64->ncmds == 0 || header64->ncmds > MAX_LOAD_COMMANDS ||
        header64->sizeofcmds < header64->ncmds * sizeof(load_command) ||
        header64->sizeofcmds > MAX_LOAD_COMMAND_BYTES) {
        return false;
    }

    const auto* commands = reinterpret_cast<const uint8_t*>(header64 + 1);
    uint32_t cursor = 0;
    uint32_t uuidCount = 0;
    uint32_t textCount = 0;
    uint32_t installIdCount = 0;
    for (uint32_t index = 0; index < header64->ncmds; ++index) {
        if (cursor > header64->sizeofcmds - sizeof(load_command)) {
            return false;
        }
        const auto* command = reinterpret_cast<const load_command*>(commands + cursor);
        if (command->cmdsize < sizeof(load_command) || command->cmdsize % 8 != 0 ||
            command->cmdsize > header64->sizeofcmds - cursor) {
            return false;
        }
        if (command->cmd == LC_UUID) {
            if (command->cmdsize != sizeof(uuid_command)) {
                return false;
            }
            const auto* uuidCommand = reinterpret_cast<const uuid_command*>(command);
            std::memcpy(event.Uuid.data(), uuidCommand->uuid, event.Uuid.size());
            ++uuidCount;
        } else if (command->cmd == LC_SEGMENT_64) {
            if (command->cmdsize < sizeof(segment_command_64)) {
                return false;
            }
            const auto* segment = reinterpret_cast<const segment_command_64*>(command);
            if (std::strncmp(segment->segname, "__TEXT", sizeof(segment->segname)) == 0) {
                event.TextVmAddress = segment->vmaddr;
                event.TextVmSize = segment->vmsize;
                event.TextFileOffset = segment->fileoff;
                ++textCount;
            }
        } else if (command->cmd == LC_ID_DYLIB) {
            if (command->cmdsize < sizeof(dylib_command)) {
                return false;
            }
            const auto* dylib = reinterpret_cast<const dylib_command*>(command);
            if (dylib->dylib.name.offset < sizeof(dylib_command) || dylib->dylib.name.offset >= command->cmdsize) {
                return false;
            }
            const char* name = reinterpret_cast<const char*>(command) + dylib->dylib.name.offset;
            const std::size_t remaining = command->cmdsize - dylib->dylib.name.offset;
            const std::size_t length = strnlen(name, remaining);
            if (length == 0 || length >= remaining || length >= PATH_CAPACITY) {
                return false;
            }
            std::memcpy(event.InstallId.data(), name, length + 1);
            event.InstallIdLength = static_cast<uint16_t>(length);
            ++installIdCount;
        }
        cursor += command->cmdsize;
    }

    uint64_t textAddress = 0;
    if (cursor != header64->sizeofcmds || uuidCount != 1 || textCount != 1 || installIdCount > 1 ||
        event.TextVmSize == 0 || event.TextVmAddress > UINT64_MAX - event.TextVmSize ||
        !AddSlide(event.TextVmAddress, slide, textAddress) || textAddress != reinterpret_cast<uintptr_t>(header)) {
        return false;
    }
    event.FileType = header64->filetype;
    event.Flags = header64->flags;
    return true;
}

std::string JsonEscape(std::string_view value) {
    std::string result;
    result.reserve(value.size() + 2);
    result.push_back('"');
    for (const char rawCharacter: value) {
        const unsigned char character = static_cast<unsigned char>(rawCharacter);
        switch (character) {
        case '"':
            result += "\\\"";
            break;
        case '\\':
            result += "\\\\";
            break;
        case '\b':
            result += "\\b";
            break;
        case '\f':
            result += "\\f";
            break;
        case '\n':
            result += "\\n";
            break;
        case '\r':
            result += "\\r";
            break;
        case '\t':
            result += "\\t";
            break;
        default:
            if (character < 0x20) {
                constexpr char digits[] = "0123456789abcdef";
                result += "\\u00";
                result.push_back(digits[character >> 4]);
                result.push_back(digits[character & 0x0f]);
            } else {
                result.push_back(static_cast<char>(character));
            }
        }
    }
    result.push_back('"');
    return result;
}


bool GetCanonicalPath(const char* path, std::string& canonicalPath) {
    if (path == nullptr || path[0] != '/') {
        return false;
    }
    std::array<char, PATH_MAX> buffer{};
    if (realpath(path, buffer.data()) == nullptr) {
        return false;
    }
    canonicalPath.assign(buffer.data());
    return canonicalPath.size() < PATH_CAPACITY;
}

bool GetFileIdentity(const std::string& path, const struct vnode_info_path& vnode, CObserver::SFileIdentity& identity) {
    struct stat status{};
    if (lstat(path.c_str(), &status) != 0 || !S_ISREG(status.st_mode) || S_ISLNK(status.st_mode)) {
        return false;
    }
    if (static_cast<uint32_t>(status.st_dev) != vnode.vip_vi.vi_stat.vst_dev ||
        static_cast<uint64_t>(status.st_ino) != vnode.vip_vi.vi_stat.vst_ino ||
        status.st_size != vnode.vip_vi.vi_stat.vst_size || status.st_mtime != vnode.vip_vi.vi_stat.vst_mtime ||
        status.st_mtimespec.tv_nsec != vnode.vip_vi.vi_stat.vst_mtimensec) {
        return false;
    }
    identity.Device = static_cast<uint64_t>(status.st_dev);
    identity.Inode = static_cast<uint64_t>(status.st_ino);
    identity.Size = static_cast<uint64_t>(status.st_size);
    identity.MtimeSeconds = status.st_mtime;
    identity.MtimeNanoseconds = status.st_mtimespec.tv_nsec;
    return true;
}

bool GetRegionMapping(uint64_t address, CObserver::SMapping& mapping) {
    mach_vm_address_t regionAddress = static_cast<mach_vm_address_t>(address);
    mach_vm_size_t regionSize = 0;
    vm_region_basic_info_data_64_t regionInfo{};
    mach_msg_type_number_t regionCount = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t objectName = MACH_PORT_NULL;
    const kern_return_t regionResult = mach_vm_region(mach_task_self(),
                                                      &regionAddress,
                                                      &regionSize,
                                                      VM_REGION_BASIC_INFO_64,
                                                      reinterpret_cast<vm_region_info_t>(&regionInfo),
                                                      &regionCount,
                                                      &objectName);
    if (objectName != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), objectName);
    }
    if (regionResult != KERN_SUCCESS || regionSize == 0 || regionAddress > address ||
        regionAddress > UINT64_MAX - regionSize || address >= regionAddress + regionSize) {
        return false;
    }

    struct proc_regionwithpathinfo information{};
    const int result = proc_pidinfo(getpid(), PROC_PIDREGIONPATHINFO, address, &information, sizeof(information));
    if (result != sizeof(information)) {
        return false;
    }
    const uint64_t procStart = information.prp_prinfo.pri_address;
    const uint64_t procSize = information.prp_prinfo.pri_size;
    if (procSize == 0 || procStart > UINT64_MAX - procSize || procStart != regionAddress || procSize != regionSize ||
        address < procStart || address >= procStart + procSize) {
        return false;
    }

    const std::size_t pathLength = strnlen(information.prp_vip.vip_path, sizeof(information.prp_vip.vip_path));
    if (pathLength == 0 || pathLength >= sizeof(information.prp_vip.vip_path)) {
        return false;
    }
    std::string path;
    if (!GetCanonicalPath(information.prp_vip.vip_path, path)) {
        return false;
    }
    CObserver::SFileIdentity identity;
    if (!GetFileIdentity(path, information.prp_vip, identity)) {
        return false;
    }

    mapping.Pid = getpid();
    mapping.Path = std::move(path);
    mapping.Start = procStart;
    mapping.End = procStart + procSize;
    mapping.FileOffset = information.prp_prinfo.pri_offset;
    mapping.FileIdentity = identity;
    return true;
}

bool ParseImage(const mach_header* header, intptr_t slide, CObserver::SImage& image) {
    if (header == nullptr || header->magic != MH_MAGIC_64) {
        return false;
    }
    const auto* header64 = reinterpret_cast<const mach_header_64*>(header);
    if (header64->ncmds == 0 || header64->ncmds > MAX_LOAD_COMMANDS ||
        header64->sizeofcmds < header64->ncmds * sizeof(load_command) ||
        header64->sizeofcmds > MAX_LOAD_COMMAND_BYTES) {
        return false;
    }

    const auto* commands = reinterpret_cast<const uint8_t*>(header64 + 1);
    uint32_t cursor = 0;
    uint32_t uuidCount = 0;
    uint32_t textCount = 0;
    uint32_t idCount = 0;
    std::array<uint8_t, 16> uuid{};
    std::string installId;

    for (uint32_t index = 0; index < header64->ncmds; ++index) {
        if (cursor > header64->sizeofcmds - sizeof(load_command)) {
            return false;
        }
        const auto* command = reinterpret_cast<const load_command*>(commands + cursor);
        if (command->cmdsize < sizeof(load_command) || command->cmdsize % 8 != 0 ||
            command->cmdsize > header64->sizeofcmds - cursor) {
            return false;
        }
        if (command->cmd == LC_UUID) {
            if (command->cmdsize != sizeof(uuid_command)) {
                return false;
            }
            const auto* uuidCommand = reinterpret_cast<const uuid_command*>(command);
            std::memcpy(uuid.data(), uuidCommand->uuid, uuid.size());
            ++uuidCount;
        } else if (command->cmd == LC_SEGMENT_64) {
            if (command->cmdsize < sizeof(segment_command_64)) {
                return false;
            }
            const auto* segment = reinterpret_cast<const segment_command_64*>(command);
            if (std::strncmp(segment->segname, "__TEXT", sizeof(segment->segname)) == 0) {
                image.TextVmAddress = segment->vmaddr;
                image.TextVmSize = segment->vmsize;
                image.TextFileOffset = segment->fileoff;
                ++textCount;
            }
        } else if (command->cmd == LC_ID_DYLIB) {
            if (command->cmdsize < sizeof(dylib_command)) {
                return false;
            }
            const auto* dylib = reinterpret_cast<const dylib_command*>(command);
            if (dylib->dylib.name.offset < sizeof(dylib_command) || dylib->dylib.name.offset >= command->cmdsize) {
                return false;
            }
            const char* name = reinterpret_cast<const char*>(command) + dylib->dylib.name.offset;
            const std::size_t remaining = command->cmdsize - dylib->dylib.name.offset;
            const std::size_t length = strnlen(name, remaining);
            if (length == 0 || length >= remaining || length >= PATH_CAPACITY) {
                return false;
            }
            installId.assign(name, length);
            ++idCount;
        }
        cursor += command->cmdsize;
    }

    if (cursor != header64->sizeofcmds || uuidCount != 1 || textCount != 1 || idCount > 1 || image.TextVmSize == 0 ||
        image.TextVmAddress > UINT64_MAX - image.TextVmSize) {
        return false;
    }

    uint64_t textAddress = 0;
    if (!AddSlide(image.TextVmAddress, slide, textAddress) || textAddress != reinterpret_cast<uintptr_t>(header) ||
        textAddress > UINT64_MAX - image.TextVmSize) {
        return false;
    }

    image.HeaderAddress = reinterpret_cast<uintptr_t>(header);
    image.Slide = slide;
    image.Uuid = Hex(uuid.data(), uuid.size());
    image.InstallId = std::move(installId);
    image.FileType = header64->filetype;
    image.Flags = header64->flags;
    image.IsCacheImage = (header64->flags & MH_DYLIB_IN_CACHE_FLAG) != 0;
    return true;
}

bool WriteAll(int descriptor, const std::string& content) {
    std::size_t written = 0;
    while (written < content.size()) {
        const ssize_t result = write(descriptor, content.data() + written, content.size() - written);
        if (result < 0 && errno == EINTR) {
            continue;
        }
        if (result <= 0) {
            return false;
        }
        written += static_cast<std::size_t>(result);
    }
    return true;
}

} // namespace

void CObserver::AddImageCallback(const mach_header* header, intptr_t slide) noexcept {
    const uint32_t entrants = g_callbackEntrants.fetch_add(1, std::memory_order_acq_rel);
    CObserver* observer = g_activeObserver.load(std::memory_order_acquire);
    if (observer != nullptr) {
        if (entrants != 0) {
            observer->m_journal.MarkFailed();
        }
        observer->OnImage(EEventKind::ADD, header, slide);
    }
    g_callbackEntrants.fetch_sub(1, std::memory_order_release);
}

void CObserver::RemoveImageCallback(const mach_header* header, intptr_t slide) noexcept {
    const uint32_t entrants = g_callbackEntrants.fetch_add(1, std::memory_order_acq_rel);
    CObserver* observer = g_activeObserver.load(std::memory_order_acquire);
    if (observer != nullptr) {
        if (entrants != 0) {
            observer->m_journal.MarkFailed();
        }
        observer->OnImage(EEventKind::REMOVE, header, slide);
    }
    g_callbackEntrants.fetch_sub(1, std::memory_order_release);
}

void CObserver::OnImage(EEventKind kind, const mach_header* header, intptr_t slide) noexcept {
    SEvent event{};
    event.Header = reinterpret_cast<uintptr_t>(header);
    event.Slide = slide;
    event.Kind = kind;
    event.Phase = EPhase::STARTUP;
    event.Timestamp = mach_absolute_time();
    event.IsValid = ParseCallbackImage(header, slide, event);
    m_journal.RecordImage(event);
}

bool CObserver::Start(const SRequest& request) {
    if (m_started || request.SidecarPath.empty() || request.SidecarPath.size() >= PATH_MAX ||
        request.IdentityDigest.size() != 64 || request.BuildSnapshotId.size() != 64 ||
        request.ExecutableSha256.size() != 64 || request.MeasurementId.empty() ||
        request.MeasurementId.size() >= PATH_CAPACITY || request.BenchmarkCase.empty() ||
        request.BenchmarkCase.size() >= PATH_CAPACITY || request.Repetition > 4) {
        return false;
    }

    m_request = request;
    CObserver* expected = nullptr;
    if (!g_activeObserver.compare_exchange_strong(expected, this, std::memory_order_acq_rel)) {
        return false;
    }
    m_started = true;
    m_journal.SetPhase(EPhase::STARTUP);
    _dyld_register_func_for_remove_image(&CObserver::RemoveImageCallback);
    _dyld_register_func_for_add_image(&CObserver::AddImageCallback);
    return !m_journal.IsFailed();
}

bool CObserver::GetSharedCacheIdentity() {
    task_dyld_info_data_t taskInfo{};
    mach_msg_type_number_t count = TASK_DYLD_INFO_COUNT;
    const kern_return_t result =
            task_info(mach_task_self(), TASK_DYLD_INFO, reinterpret_cast<task_info_t>(&taskInfo), &count);
    if (result != KERN_SUCCESS || count != TASK_DYLD_INFO_COUNT ||
        taskInfo.all_image_info_format != TASK_DYLD_ALL_IMAGE_INFO_64 || taskInfo.all_image_info_addr == 0 ||
        taskInfo.all_image_info_size < offsetof(dyld_all_image_infos, sharedCacheBaseAddress) + sizeof(uintptr_t) ||
        taskInfo.all_image_info_size > 64 * 1024) {
        return false;
    }

    mach_vm_address_t regionAddress = static_cast<mach_vm_address_t>(taskInfo.all_image_info_addr);
    mach_vm_size_t regionSize = 0;
    vm_region_basic_info_data_64_t regionInfo{};
    mach_msg_type_number_t regionCount = VM_REGION_BASIC_INFO_COUNT_64;
    mach_port_t objectName = MACH_PORT_NULL;
    const kern_return_t regionResult = mach_vm_region(mach_task_self(),
                                                      &regionAddress,
                                                      &regionSize,
                                                      VM_REGION_BASIC_INFO_64,
                                                      reinterpret_cast<vm_region_info_t>(&regionInfo),
                                                      &regionCount,
                                                      &objectName);
    if (objectName != MACH_PORT_NULL) {
        mach_port_deallocate(mach_task_self(), objectName);
    }
    const mach_vm_address_t infoAddress = static_cast<mach_vm_address_t>(taskInfo.all_image_info_addr);
    if (regionResult != KERN_SUCCESS || regionAddress > infoAddress || (regionInfo.protection & VM_PROT_READ) == 0 ||
        regionSize < infoAddress - regionAddress ||
        taskInfo.all_image_info_size > regionSize - (infoAddress - regionAddress)) {
        return false;
    }

    const auto* information =
            reinterpret_cast<const dyld_all_image_infos*>(static_cast<uintptr_t>(taskInfo.all_image_info_addr));
    const bool emptyUuid = std::all_of(std::begin(information->sharedCacheUUID),
                                       std::end(information->sharedCacheUUID),
                                       [](uint8_t value) { return value == 0; });
    if (information->version < 17 || information->processDetachedFromSharedRegion ||
        information->sharedCacheBaseAddress == 0 || emptyUuid) {
        return false;
    }
    const bool aotUuidPresent = std::any_of(std::begin(information->aotSharedCacheUUID),
                                            std::end(information->aotSharedCacheUUID),
                                            [](uint8_t value) { return value != 0; });
    if (taskInfo.all_image_info_size <
                offsetof(dyld_all_image_infos, aotSharedCacheUUID) + sizeof(information->aotSharedCacheUUID) ||
        information->aotInfoCount != 0 || information->aotInfoArray != nullptr ||
        information->aotSharedCacheBaseAddress != 0 || aotUuidPresent) {
        return false;
    }

    struct proc_archinfo processArchitecture{};
    if (proc_pidinfo(getpid(), PROC_PIDARCHINFO, 0, &processArchitecture, sizeof(processArchitecture)) !=
        sizeof(processArchitecture)) {
        return false;
    }
    host_basic_info_data_t hostInformation{};
    mach_msg_type_number_t hostCount = HOST_BASIC_INFO_COUNT;
    if (host_info(mach_host_self(), HOST_BASIC_INFO, reinterpret_cast<host_info_t>(&hostInformation), &hostCount) !=
                KERN_SUCCESS ||
        processArchitecture.p_cputype != hostInformation.cpu_type) {
        return false;
    }

    m_dyldInfoVersion = information->version;
    m_processDetached = information->processDetachedFromSharedRegion;
    m_translated = false;
    m_aotPresent = false;
    m_sharedCacheBaseAddress = information->sharedCacheBaseAddress;
    m_sharedCacheSlide = information->sharedCacheSlide;
    m_sharedCacheUuid = Hex(information->sharedCacheUUID, sizeof(information->sharedCacheUUID));
    return true;
}

bool CObserver::GetExecutableIdentity() {
    std::array<char, PROC_PIDPATHINFO_MAXSIZE> path{};
    if (proc_pidpath(getpid(), path.data(), static_cast<uint32_t>(path.size())) <= 0) {
        return false;
    }
    std::array<char, PATH_MAX> canonicalPath{};
    if (realpath(path.data(), canonicalPath.data()) == nullptr) {
        return false;
    }
    struct stat status{};
    if (lstat(canonicalPath.data(), &status) != 0 || !S_ISREG(status.st_mode) || S_ISLNK(status.st_mode)) {
        return false;
    }
    m_executablePath.assign(canonicalPath.data());
    m_executableDevice = static_cast<uint64_t>(status.st_dev);
    m_executableInode = static_cast<uint64_t>(status.st_ino);
    m_executableSize = static_cast<uint64_t>(status.st_size);
    m_executableMtimeSeconds = status.st_mtime;
    m_executableMtimeNanoseconds = status.st_mtimespec.tv_nsec;
    return true;
}

bool CObserver::CollectMappings(const SImage& image, std::vector<SMapping>& mappings) {
    uint64_t textStart = 0;
    if (!AddSlide(image.TextVmAddress, image.Slide, textStart) || textStart > UINT64_MAX - image.TextVmSize) {
        return false;
    }
    const uint64_t textEnd = textStart + image.TextVmSize;
    uint64_t cursor = textStart;
    while (cursor < textEnd) {
        SMapping mapping;
        if (!GetRegionMapping(cursor, mapping) || mapping.End <= cursor) {
            return false;
        }
        const uint64_t end = std::min(textEnd, mapping.End);
        const uint64_t delta = cursor - mapping.Start;
        if (mapping.FileOffset > UINT64_MAX - delta) {
            return false;
        }
        mapping.Start = cursor;
        mapping.End = end;
        mapping.FileOffset += delta;
        if (!image.IsCacheImage) {
            const uint64_t expectedOffset = image.TextFileOffset + (cursor - textStart);
            if (mapping.FileOffset != expectedOffset) {
                return false;
            }
        }
        const auto duplicate = std::find_if(mappings.begin(), mappings.end(), [&mapping](const SMapping& current) {
            return current.Path == mapping.Path && current.Start == mapping.Start && current.End == mapping.End &&
                   current.FileOffset == mapping.FileOffset;
        });
        if (duplicate == mappings.end()) {
            mappings.push_back(std::move(mapping));
        }
        cursor = end;
    }
    return true;
}

bool CObserver::CollectImage(const SEvent& event, SImage& image, std::vector<SMapping>& mappings) {
    if (!event.IsValid || event.InstallIdLength >= PATH_CAPACITY || event.TextVmSize == 0) {
        return false;
    }
    image.HeaderAddress = event.Header;
    image.Slide = event.Slide;
    image.Uuid = Hex(event.Uuid.data(), event.Uuid.size());
    image.FileType = event.FileType;
    image.Flags = event.Flags;
    image.TextVmAddress = event.TextVmAddress;
    image.TextVmSize = event.TextVmSize;
    image.TextFileOffset = event.TextFileOffset;
    image.IsCacheImage = (event.Flags & MH_DYLIB_IN_CACHE_FLAG) != 0;
    if (event.InstallIdLength != 0) {
        image.InstallId.assign(event.InstallId.data(), event.InstallIdLength);
    }

    uint64_t textAddress = 0;
    if (!AddSlide(image.TextVmAddress, image.Slide, textAddress) || textAddress != image.HeaderAddress) {
        return false;
    }
    SMapping mapping;
    if (!GetRegionMapping(textAddress, mapping)) {
        return false;
    }
    image.BackingPath = mapping.Path;
    std::array<char, PATH_CAPACITY> runtimePath{};
    if (!SelectRuntimePath(image.IsCacheImage,
                           image.BackingPath.c_str(),
                           image.InstallId.c_str(),
                           runtimePath.data(),
                           runtimePath.size())) {
        return false;
    }
    image.RuntimePath.assign(runtimePath.data());
    image.FileIdentity = mapping.FileIdentity;
    return CollectMappings(image, mappings);
}

bool CObserver::Reconcile(std::vector<SImage>& images, uint64_t& sequence) {
    m_journal.SetPhase(EPhase::RECONCILING);
    if (m_reconciled) {
        if (!GetSharedCacheIdentity() || m_sharedCacheUuid != m_initialSharedCacheUuid ||
            m_sharedCacheBaseAddress != m_initialSharedCacheBaseAddress ||
            m_sharedCacheSlide != m_initialSharedCacheSlide || m_dyldInfoVersion != m_initialDyldInfoVersion ||
            m_processDetached != m_initialProcessDetached || m_translated != m_initialTranslated ||
            m_aotPresent != m_initialAotPresent) {
            m_journal.MarkFailed();
            return false;
        }
    }

    for (uint32_t attempt = 0; attempt < 3; ++attempt) {
        uint64_t before = 0;
        if (g_callbackEntrants.load(std::memory_order_acquire) != 0 || !m_journal.TryStableSnapshot(before)) {
            continue;
        }
        std::vector<SEvent> events;
        if (!m_journal.CopyEvents(events) || events.size() != before) {
            continue;
        }
        std::vector<SEvent> active;
        if (!m_journal.Replay(events, active)) {
            m_journal.MarkFailed();
            return false;
        }

        std::vector<SImage> candidateImages;
        std::vector<SMapping> candidateMappings;
        candidateImages.reserve(active.size());
        for (const SEvent& event: active) {
            SImage image;
            if (!CollectImage(event, image, candidateMappings)) {
                m_journal.MarkFailed();
                return false;
            }
            candidateImages.push_back(std::move(image));
        }
        if (candidateImages.size() != active.size()) {
            m_journal.MarkFailed();
            return false;
        }

        bool valid = true;
        const auto matchesEvent = [](const SImage& image, const SEvent& event) {
            return image.HeaderAddress == event.Header && image.Slide == event.Slide &&
                   image.Uuid == Hex(event.Uuid.data(), event.Uuid.size());
        };
        for (const SEvent& event: active) {
            if (std::count_if(candidateImages.begin(),
                              candidateImages.end(),
                              [&matchesEvent, &event](const SImage& image) { return matchesEvent(image, event); }) !=
                1) {
                valid = false;
                break;
            }
        }

        for (SEvent& event: events) {
            const SImage* resolvedImage = nullptr;
            const auto current =
                    std::find_if(candidateImages.begin(),
                                 candidateImages.end(),
                                 [&matchesEvent, &event](const SImage& image) { return matchesEvent(image, event); });
            if (current != candidateImages.end()) {
                resolvedImage = &*current;
            } else {
                const auto known = std::find_if(
                        m_knownImages.begin(),
                        m_knownImages.end(),
                        [&matchesEvent, &event](const SImage& image) { return matchesEvent(image, event); });
                if (known != m_knownImages.end()) {
                    resolvedImage = &*known;
                }
            }
            const char* eventPath = resolvedImage != nullptr
                                          ? (resolvedImage->IsCacheImage ? resolvedImage->BackingPath.c_str()
                                                                         : resolvedImage->RuntimePath.c_str())
                                          : nullptr;
            if (eventPath == nullptr || !CopyBoundedPath(event.Path.data(), event.Path.size(), eventPath)) {
                valid = false;
                continue;
            }
            event.PathLength = static_cast<uint16_t>(std::strlen(event.Path.data()));
        }

        uint64_t after = 0;
        if (g_callbackEntrants.load(std::memory_order_acquire) != 0 || !m_journal.TryStableSnapshot(after) ||
            before != after) {
            continue;
        }
        for (const SImage& image: candidateImages) {
            const auto known =
                    std::find_if(m_knownImages.begin(), m_knownImages.end(), [&image](const SImage& current) {
                        return current.HeaderAddress == image.HeaderAddress && current.Slide == image.Slide &&
                               current.Uuid == image.Uuid;
                    });
            if (known == m_knownImages.end()) {
                if (m_knownImages.size() >= EVENT_CAPACITY) {
                    valid = false;
                    break;
                }
                m_knownImages.push_back(image);
            } else if (known->RuntimePath != image.RuntimePath || known->BackingPath != image.BackingPath ||
                       known->FileIdentity.Device != image.FileIdentity.Device ||
                       known->FileIdentity.Inode != image.FileIdentity.Inode ||
                       known->FileIdentity.Size != image.FileIdentity.Size ||
                       known->FileIdentity.MtimeSeconds != image.FileIdentity.MtimeSeconds ||
                       known->FileIdentity.MtimeNanoseconds != image.FileIdentity.MtimeNanoseconds) {
                valid = false;
                break;
            }
        }
        images.swap(candidateImages);
        m_mappings.swap(candidateMappings);
        m_lastEvents = events;
        sequence = after;
        if (!valid) {
            m_journal.MarkFailed();
        }
        return valid && !m_journal.IsFailed();
    }
    m_journal.MarkFailed();
    return false;
}

bool CObserver::ReconcileInitial() {
    if (!m_started || m_journal.IsFailed() || !GetSharedCacheIdentity() || !GetExecutableIdentity()) {
        m_journal.MarkFailed();
        return false;
    }
    if (!Reconcile(m_initialImages, m_invocationStartSequence)) {
        return false;
    }
    m_initialSharedCacheUuid = m_sharedCacheUuid;
    m_initialSharedCacheBaseAddress = m_sharedCacheBaseAddress;
    m_initialSharedCacheSlide = m_sharedCacheSlide;
    m_initialDyldInfoVersion = m_dyldInfoVersion;
    m_initialProcessDetached = m_processDetached;
    m_initialTranslated = m_translated;
    m_initialAotPresent = m_aotPresent;
    m_initialEvents = m_lastEvents;
    m_initialMappings = m_mappings;
    m_reconciled = true;
    return true;
}

bool CObserver::BeginInvocation() {
    if (!m_reconciled || m_journal.IsFailed()) {
        return false;
    }
    m_journal.SetPhase(EPhase::TRANSITION);
    uint64_t sequence = 0;
    if (g_callbackEntrants.load(std::memory_order_acquire) != 0 || !m_journal.TryStableSnapshot(sequence) ||
        sequence != m_invocationStartSequence) {
        m_journal.MarkFailed();
        return false;
    }
    m_journal.SetPhase(EPhase::MEASUREMENT_WINDOW);
    uint64_t confirmed = 0;
    if (g_callbackEntrants.load(std::memory_order_acquire) != 0 || !m_journal.TryStableSnapshot(confirmed) ||
        confirmed != sequence || m_journal.IsFailed()) {
        m_journal.MarkFailed();
        return false;
    }
    m_invocationStartSequence = confirmed;
    return true;
}

bool CObserver::EndInvocation() {
    m_journal.SetPhase(EPhase::TRANSITION);
    uint64_t sequence = 0;
    if (g_callbackEntrants.load(std::memory_order_acquire) != 0 || !m_journal.TryStableSnapshot(sequence) ||
        sequence != m_invocationStartSequence || m_journal.IsFailed()) {
        m_journal.MarkFailed();
        return false;
    }
    m_invocationEndSequence = sequence;
    m_journal.SetPhase(EPhase::FINALIZING);
    if (!Reconcile(m_finalImages, m_finalSequence)) {
        return false;
    }
    m_finalEvents = m_lastEvents;
    m_finalMappings = m_mappings;
    return !m_journal.IsFailed();
}

std::string CObserver::WriteAtomicSidecar(const std::string& content) const {
    const std::size_t separator = m_request.SidecarPath.find_last_of('/');
    if (separator == std::string::npos || separator == 0 || separator + 1 >= m_request.SidecarPath.size()) {
        return "sidecar path must be absolute and include a parent directory";
    }
    const std::string directory = m_request.SidecarPath.substr(0, separator);
    const std::string filename = m_request.SidecarPath.substr(separator + 1);
    if (filename.find('/') != std::string::npos || filename == "." || filename == "..") {
        return "sidecar filename is invalid";
    }
    const int directoryFd = open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (directoryFd < 0) {
        return "cannot open sidecar directory";
    }
    const std::string temporary = filename + ".tmp." + std::to_string(getpid());
    const int descriptor = openat(directoryFd, temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (descriptor < 0) {
        close(directoryFd);
        return "cannot create exclusive sidecar staging file";
    }
    const bool written = WriteAll(descriptor, content);
    const bool synced = written && fsync(descriptor) == 0;
    close(descriptor);
    if (!synced || linkat(directoryFd, temporary.c_str(), directoryFd, filename.c_str(), 0) != 0) {
        unlinkat(directoryFd, temporary.c_str(), 0);
        close(directoryFd);
        return "cannot durably publish sidecar";
    }
    const bool removed = unlinkat(directoryFd, temporary.c_str(), 0) == 0;
    const bool directorySynced = removed && fsync(directoryFd) == 0;
    close(directoryFd);
    if (!directorySynced) {
        return "cannot durably sync sidecar directory";
    }
    return {};
}

bool CObserver::WriteSidecar(bool qualified, int benchmarkExitStatus) {
    m_journal.SetPhase(EPhase::TRANSITION);
    CObserver* expectedObserver = this;
    g_activeObserver.compare_exchange_strong(expectedObserver, nullptr, std::memory_order_acq_rel);
    while (g_callbackEntrants.load(std::memory_order_acquire) != 0) {
        std::this_thread::yield();
    }
    uint64_t stableSequence = 0;
    const bool callbacksQuiescent = m_journal.TryStableSnapshot(stableSequence) && stableSequence == m_finalSequence;
    const std::vector<SEvent>& events = m_finalEvents;
    const bool copied = events.size() == m_finalSequence;
    bool eventPathsValid = true;
    for (const SEvent& event: events) {
        if (event.PathLength == 0 || event.PathLength >= PATH_CAPACITY || event.Path[event.PathLength] != '\0') {
            eventPathsValid = false;
            break;
        }
    }
    const bool valid = qualified && copied && eventPathsValid && callbacksQuiescent && !m_journal.IsFailed() &&
                       m_invocationEndSequence == m_invocationStartSequence && !m_initialImages.empty() &&
                       !m_finalImages.empty();

    std::ostringstream stream;
    stream << "{"
           << "\"schema_version\":1,"
           << "\"observer_protocol_version\":1,"
           << "\"status\":" << JsonEscape(valid ? "QUALIFIED" : "UNQUALIFIED") << ","
           << "\"child_pid\":" << getpid() << ","
           << "\"identity_digest\":" << JsonEscape(m_request.IdentityDigest) << ","
           << "\"measurement_id\":" << JsonEscape(m_request.MeasurementId) << ","
           << "\"build_snapshot_id\":" << JsonEscape(m_request.BuildSnapshotId) << ","
           << "\"executable_sha256\":" << JsonEscape(m_request.ExecutableSha256) << ","
           << "\"executable_path\":" << JsonEscape(m_executablePath) << ","
           << "\"executable_file_identity\":{"
           << "\"device\":" << m_executableDevice << ","
           << "\"inode\":" << m_executableInode << ","
           << "\"size\":" << m_executableSize << ","
           << "\"mtime_seconds\":" << m_executableMtimeSeconds << ","
           << "\"mtime_nanoseconds\":" << m_executableMtimeNanoseconds << "},"
           << "\"benchmark_case\":" << JsonEscape(m_request.BenchmarkCase) << ","
           << "\"repetition\":" << m_request.Repetition << ","
           << "\"repetition_count\":1,"
           << "\"dyld_info_version\":" << m_dyldInfoVersion << ","
           << "\"shared_cache\":{"
           << "\"uuid\":" << JsonEscape(m_sharedCacheUuid) << ","
           << "\"base_address\":" << m_sharedCacheBaseAddress << ","
           << "\"slide\":" << m_sharedCacheSlide << ","
           << "\"detached\":" << (m_processDetached ? "true" : "false") << ","
           << "\"translated\":" << (m_translated ? "true" : "false") << ","
           << "\"aot_present\":" << (m_aotPresent ? "true" : "false") << "},"
           << "\"invocation_start_sequence\":" << m_invocationStartSequence << ","
           << "\"invocation_end_sequence\":" << m_invocationEndSequence << ","
           << "\"final_sequence\":" << m_finalSequence << ","
           << "\"event_log_complete\":" << (copied && callbacksQuiescent && eventPathsValid ? "true" : "false") << ","
           << "\"events\":[";

    for (std::size_t index = 0; index < events.size(); ++index) {
        const SEvent& event = events[index];
        if (index != 0) {
            stream << ",";
        }
        stream << "{"
               << "\"sequence\":" << event.Sequence << ","
               << "\"timestamp\":" << event.Timestamp << ","
               << "\"clock_domain\":\"mach_absolute_time\","
               << "\"kind\":" << JsonEscape(event.Kind == EEventKind::ADD ? "ADD" : "REMOVE") << ","
               << "\"phase\":" << static_cast<uint32_t>(event.Phase) << ","
               << "\"header_address\":" << event.Header << ","
               << "\"slide\":" << event.Slide << ","
               << "\"uuid\":" << JsonEscape(Hex(event.Uuid.data(), event.Uuid.size())) << ","
               << "\"path\":" << JsonEscape(std::string(event.Path.data(), event.PathLength)) << "}";
    }
    stream << "],\"initial_images\":[";

    const auto writeImages = [&stream](const std::vector<SImage>& images) {
        for (std::size_t index = 0; index < images.size(); ++index) {
            const SImage& image = images[index];
            if (index != 0) {
                stream << ",";
            }
            stream << "{"
                   << "\"header_address\":" << image.HeaderAddress << ","
                   << "\"slide\":" << image.Slide << ","
                   << "\"uuid\":" << JsonEscape(image.Uuid) << ","
                   << "\"path\":" << JsonEscape(image.BackingPath) << ","
                   << "\"runtime_path\":" << JsonEscape(image.RuntimePath) << ","
                   << "\"install_id\":" << JsonEscape(image.InstallId) << ","
                   << "\"filetype\":" << image.FileType << ","
                   << "\"flags\":" << image.Flags << ","
                   << "\"text_vmaddr\":" << image.TextVmAddress << ","
                   << "\"text_vmsize\":" << image.TextVmSize << ","
                   << "\"text_fileoff\":" << image.TextFileOffset << ","
                   << "\"is_cache_image\":" << (image.IsCacheImage ? "true" : "false") << ","
                   << "\"file_identity\":{"
                   << "\"device\":" << image.FileIdentity.Device << ","
                   << "\"inode\":" << image.FileIdentity.Inode << ","
                   << "\"size\":" << image.FileIdentity.Size << ","
                   << "\"mtime_seconds\":" << image.FileIdentity.MtimeSeconds << ","
                   << "\"mtime_nanoseconds\":" << image.FileIdentity.MtimeNanoseconds << "}}";
        }
    };
    writeImages(m_initialImages);
    stream << "],\"final_images\":[";
    writeImages(m_finalImages);
    const auto writeMappings = [&stream](const std::vector<SMapping>& mappings) {
        for (std::size_t index = 0; index < mappings.size(); ++index) {
            const SMapping& mapping = mappings[index];
            if (index != 0) {
                stream << ",";
            }
            stream << "{"
                   << "\"pid\":" << mapping.Pid << ","
                   << "\"path\":" << JsonEscape(mapping.Path) << ","
                   << "\"start\":" << mapping.Start << ","
                   << "\"end\":" << mapping.End << ","
                   << "\"file_offset\":" << mapping.FileOffset << ","
                   << "\"device\":" << mapping.FileIdentity.Device << ","
                   << "\"inode\":" << mapping.FileIdentity.Inode << ","
                   << "\"size\":" << mapping.FileIdentity.Size << ","
                   << "\"mtime_seconds\":" << mapping.FileIdentity.MtimeSeconds << ","
                   << "\"mtime_nanoseconds\":" << mapping.FileIdentity.MtimeNanoseconds << "}";
        }
    };
    stream << "],\"initial_mappings\":[";
    writeMappings(m_initialMappings);
    stream << "],\"final_mappings\":[";
    writeMappings(m_finalMappings);
    stream << "],\"mappings\":[";
    writeMappings(m_finalMappings);
    stream << "],\"failure_flags\":[";

    if (!valid) {
        stream << JsonEscape("observer event, identity, mapping, or publication validation failed");
    }
    stream << "],\"benchmark_exit_status\":" << benchmarkExitStatus << "}";

    const std::string error = WriteAtomicSidecar(stream.str());
    m_qualified = valid && error.empty();
    return error.empty() && valid;
}

bool CObserver::IsQualified() const noexcept {
    return m_qualified;
}

#else

bool CObserver::Start(const SRequest&) {
    return false;
}

bool CObserver::ReconcileInitial() {
    return false;
}

bool CObserver::BeginInvocation() {
    return false;
}

bool CObserver::EndInvocation() {
    return false;
}

bool CObserver::WriteSidecar(bool, int) {
    return false;
}

bool CObserver::IsQualified() const noexcept {
    return false;
}

#endif

} // namespace NBenchmarks::NDyldObserver
