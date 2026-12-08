#include "submission_uses.h"

#include <algorithm>
#include <iterator>
#include <utility>

#include <GraphicsEngine/lib/common/error/error.h>
#include <GraphicsEngine/lib/common/error/exception.h>
#include <graphics/backend/completion_access.h>

namespace NGraphics::NBackend {

SubmissionRetirementQueue::Prepared::Prepared(SubmissionRetirementQueue& owner, Entries::iterator entry) noexcept
    : m_owner(&owner)
    , m_entry(entry) {
}

SubmissionRetirementQueue::Prepared::Prepared(Prepared&& other) noexcept
    : m_owner(std::exchange(other.m_owner, nullptr))
    , m_entry(other.m_entry) {
}

SubmissionRetirementQueue::Prepared::~Prepared() {
    if (m_owner != nullptr) {
        m_owner->m_entries.erase(m_entry);
    }
}

void SubmissionRetirementQueue::Prepared::Commit() noexcept {
    if (m_owner != nullptr) {
        m_entry->Accepted = true;
        if (m_entry->LegacyValue != 0) {
            m_owner->m_lastAccepted = m_entry->LegacyValue;
        }
        m_owner = nullptr;
    }
}

SubmissionRetirementQueue::SubmissionRetirementQueue()
    : m_ownerId(CompletionAccess::NewOwner()) {
}

CompletionPoint
SubmissionRetirementQueue::MakePoint(std::uint64_t value, std::uint32_t queue, std::uint64_t epoch) const noexcept {
    return CompletionAccess::Make(m_ownerId, value, queue, epoch);
}

SubmissionRetirementQueue::Prepared
SubmissionRetirementQueue::Prepare(std::uint64_t completion, std::span<const std::shared_ptr<const void>> uses) {
    if (completion == 0 || completion <= m_lastAccepted) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid submission timeline value");
    }
    Prepared prepared = Prepare(CompletionSet{MakePoint(completion, 1, 1)}, uses);
    prepared.m_entry->LegacyValue = completion;
    return prepared;
}

SubmissionRetirementQueue::Prepared
SubmissionRetirementQueue::Prepare(const CompletionSet& completion, std::span<const std::shared_ptr<const void>> uses) {
    const std::span<const CompletionPoint> points = completion.GetPoints();
    if (m_closed || points.empty() ||
        std::ranges::any_of(points,
                            [this](CompletionPoint point) { return !CompletionAccess::Owns(point, m_ownerId); }) ||
        std::ranges::any_of(m_entries, [](const Entry& entry) { return !entry.Accepted; }) ||
        std::ranges::any_of(uses, [](const auto& use) { return !use; })) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Invalid submission use-set reservation");
    }
    SubmissionUseSet captured(uses.begin(), uses.end());
    std::ranges::sort(captured, std::owner_less<std::shared_ptr<const void>>{});
    captured.erase(std::unique(captured.begin(),
                               captured.end(),
                               [](const auto& left, const auto& right) {
                                   return !left.owner_before(right) && !right.owner_before(left);
                               }),
                   captured.end());
    m_entries.push_back({.Completion = completion, .Uses = std::move(captured)});
    return Prepared{*this, std::prev(m_entries.end())};
}

SubmissionRetirementQueue::RetiredUses
SubmissionRetirementQueue::TakeCompleted(std::uint64_t observedCompletion) noexcept {
    const CompletionPoint observed = MakePoint(observedCompletion, 1, 1);
    return TakeCompleted(std::span{&observed, 1});
}

SubmissionRetirementQueue::RetiredUses
SubmissionRetirementQueue::TakeCompleted(std::span<const CompletionPoint> observed) noexcept {
    RetiredUses retired;
    for (auto iterator = m_entries.begin(); iterator != m_entries.end();) {
        const bool isComplete =
                iterator->Accepted && std::ranges::all_of(iterator->Completion.GetPoints(), [&](CompletionPoint point) {
                    return std::ranges::any_of(observed, [point](CompletionPoint observation) {
                        return CompletionAccess::IsCovered(point, observation);
                    });
                });
        if (isComplete) {
            const auto completed = iterator++;
            retired.splice(retired.end(), m_entries, completed);
        } else {
            ++iterator;
        }
    }
    return retired;
}

SubmissionRetirementQueue::RetiredUses SubmissionRetirementQueue::TakeAfterShutdown() noexcept {
    m_closed = true;
    RetiredUses retired;
    for (auto iterator = m_entries.begin(); iterator != m_entries.end();) {
        if (iterator->Accepted) {
            const auto completed = iterator++;
            retired.splice(retired.end(), m_entries, completed);
        } else {
            ++iterator;
        }
    }
    return retired;
}

std::vector<std::weak_ptr<const void>> SubmissionRetirementQueue::CopyPendingOwners() const {
    std::vector<std::weak_ptr<const void>> owners;
    owners.reserve(GetPendingUseCount());
    for (const Entry& entry: m_entries) {
        if (entry.Accepted) {
            owners.insert(owners.end(), entry.Uses.begin(), entry.Uses.end());
        }
    }
    return owners;
}

std::size_t SubmissionRetirementQueue::GetPendingSubmissionCount() const noexcept {
    return m_entries.size();
}

std::size_t SubmissionRetirementQueue::GetPendingUseCount() const noexcept {
    std::size_t count = 0;
    for (const auto& entry: m_entries) {
        count += entry.Uses.size();
    }
    return count;
}

} // namespace NGraphics::NBackend
