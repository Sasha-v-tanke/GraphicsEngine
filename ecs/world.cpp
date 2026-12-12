#include "world.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <exception>
#include <iterator>
#include <limits>
#include <numeric>

#include <GraphicsEngine/ecs/entity_ref.h>
#include <GraphicsEngine/lib/thread/task/task_system.h>
#include <ecs/internal/scoped_batch.h>
#include <ecs/internal/system_run.h>
#include <ecs/internal/topology.h>
#include <ecs/internal/world_changes.h>

namespace NEcs {
namespace {
void ValidateDeltaTime(double deltaTime) {
    if (!std::isfinite(deltaTime) || deltaTime < 0.0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "ECS delta time must be finite and nonnegative");
    }
}

std::uint64_t AllocateWorldId() {
    static std::atomic<std::uint64_t> next{1};
    std::uint64_t value = next.load();
    do {
        if (value == std::numeric_limits<std::uint64_t>::max()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "World identity exhausted");
        }
    } while (!next.compare_exchange_weak(value, value + 1));
    return value;
}
} // namespace

World::QueryReadGuard::QueryReadGuard(const World& world)
    : m_world(world) {
    if (m_world.m_isCommitting) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Query cannot enter structural publication");
    }
    m_world.m_activeQueries.fetch_add(1);
    if (m_world.m_isCommitting) {
        m_world.m_activeQueries.fetch_sub(1);
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Query raced structural publication");
    }
}
World::QueryReadGuard::~QueryReadGuard() {
    m_world.m_activeQueries.fetch_sub(1);
}

World::StructuralWriteGuard::StructuralWriteGuard(World& world)
    : m_world(world) {
    std::scoped_lock lock{world.m_queryAdmissionMutex};
    if (world.m_activeRanges.load() != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Structural mutation requires retired Query ranges");
    }
    m_world.m_topology->BeginWrite();
    ++world.m_structuralWriters;
    world.m_queryEpoch.fetch_add(1);
}
World::StructuralWriteGuard::~StructuralWriteGuard() {
    m_world.m_topology->EndWrite();
    std::scoped_lock lock{m_world.m_queryAdmissionMutex};
    --m_world.m_structuralWriters;
}
EntityReference World::GetEntityReference(Entity entity) const noexcept {
    return {m_topology->WorldId, entity};
}
TopologySnapshot World::AcquireTopologySnapshot() const {
    if (ExecutionPoisoned_) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "ECS World is poisoned");
    }
    return TopologySnapshot{std::make_shared<NInternal::TopologyLease>(m_topology)};
}
void World::SetLocalTransform(EntityReference entity, const NMath::Mat4& local) {
    ValidateStructuralWriteAllowed();
    StructuralWriteGuard structuralGuard{*this};
    m_pendingChanges.AllDomains = true;
    m_topology->SetLocal(entity, local);
}
World::DeferredReparentCommand::DeferredReparentCommand(EntityReference child,
                                                        EntityReference parent,
                                                        EReparentMode mode)
    : m_child(child)
    , m_parent(parent)
    , m_mode(mode) {
    Description = {.Kind = ECommandKind::REPARENT,
                   .Identity = child.Identity,
                   .WorldId = child.WorldId,
                   .Parent = parent,
                   .ReparentMode = mode};
}
void World::DeferredReparentCommand::Apply(World& world) {
    world.m_pendingChanges.AllDomains = true;
    world.m_topology->Reparent(m_child, m_parent, m_mode);
}
void World::DeferReparent(EntityReference child, EntityReference parent, EReparentMode mode) {
    PushDeferredCommand(std::make_unique<DeferredReparentCommand>(child, parent, mode));
}
void World::DeferReparent(DeferredStructuralCommandBuffer& buffer,
                          EntityReference child,
                          EntityReference parent,
                          EReparentMode mode) {
    PushDeferredCommand(buffer, std::make_unique<DeferredReparentCommand>(child, parent, mode));
}

struct NInternal::EntityAccessScope {
    explicit EntityAccessScope(std::thread::id thread)
        : Thread(thread) {
    }
    const std::thread::id Thread;
    std::atomic_bool Active = true;
};

struct World::SystemInvocation {
    World* Owner = nullptr;
    std::size_t SystemIndex = 0;
    std::shared_ptr<NInternal::EntityAccessScope> EntityScope;
    std::vector<std::weak_ptr<QueryLease>> QueryLeases;
    std::optional<std::uint32_t> StructuralOrder;
    std::uint64_t Id = 0;
    double DeltaTime = 0.0;
    std::vector<std::unique_ptr<IDeferredCommand>> Commands;
    std::vector<DeferredEntityReservation> EntityReservations;
    std::size_t NextEntityReservation = 0;
    std::vector<DeferredCommandBatch> WorkerBatches;
    std::exception_ptr Error;
    std::shared_ptr<NInternal::ResolvedBatch> Batch;
    std::vector<NInternal::AccessFootprint> Footprints;
    bool Invoked = false;
    NCommon::DirtySummary Changes;
};

NCommon::ChangeDomainKey World::GetChangeDomain(std::type_index type, bool entityRevisions) {
    if (entityRevisions) {
        m_entityRevisionTypes.insert(type);
    }
    auto found = m_changeDomains.find(type);
    if (found == m_changeDomains.end()) {
        const NCommon::ChangeDomainKey key{m_topology->WorldId, m_changeDomains.size() + 1, 1};
        m_changes.RegisterDomain(key, entityRevisions);
        found = m_changeDomains.emplace(type, key).first;
        m_pendingChanges.MarkAll(key);
    } else if (entityRevisions) {
        m_changes.RegisterDomain(found->second, true);
    }
    return found->second;
}

void World::TrackComponentAccess(std::type_index type) {
    if (auto* invocation = GetCurrentSystemInvocation()) {
        const auto found = m_changeDomains.find(type);
        if (found == m_changeDomains.end()) {
            invocation->Changes.AllDomains = true;
            return;
        }
        for (auto& dirty: invocation->Changes.Domains) {
            if (dirty.Domain == found->second) {
                dirty.WholeStorage = true;
                return;
            }
        }
        invocation->Changes.AllDomains = true;
        return;
    }
    if (IsRunningSystems_.load() && CommittingWorld_ != this) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Mutable World access requires an active invocation");
    }
    m_pendingChanges.MarkAll(GetChangeDomain(type));
}

NCommon::WorldEpoch NInternal::WorldChangeAccess::PublishEpoch(World& world) {
    world.ValidateStructuralWriteAllowed();
    const NCommon::DirtySummary* summary = &world.m_pendingChanges;
    const auto epoch = world.m_changes.PublishEpoch({&summary, 1});
    world.m_pendingChanges.Clear();
    return epoch;
}

NCommon::ChangeSnapshot NInternal::WorldChangeAccess::CaptureSnapshot(World& world) {
    world.ValidateStructuralWriteAllowed();
    return world.m_changes.CaptureSnapshot(world.m_pendingChanges.HasChanges());
}

thread_local World::SystemInvocation* World::CurrentSystemInvocation_ = nullptr;
thread_local World* World::CommittingWorld_ = nullptr;

World::SystemInvocation* World::GetCurrentSystemInvocation() const noexcept {
    return CurrentSystemInvocation_ != nullptr && CurrentSystemInvocation_->Owner == this ? CurrentSystemInvocation_
                                                                                          : nullptr;
}

std::uint32_t World::IDeferredCommand::GetReservedEntityCount() const noexcept {
    return 0;
}

void World::IDeferredCommand::RollbackReservation(World& world) {
    static_cast<void>(world);
}

struct World::SystemRunState final: NInternal::SystemRunControl, std::enable_shared_from_this<SystemRunState> {
    std::shared_ptr<World> Lease;
    NCommon::TaskSystem* Tasks = nullptr;
    SystemExecutionGraph Graph;
    std::vector<SystemInvocation> Invocations;
    std::vector<NCommon::TaskHandle> Handles;
    std::vector<std::vector<NCommon::TaskHandle>> Dependencies;
    std::unique_ptr<NInternal::AccessCoordinator> Coordinator;
    std::vector<NInternal::OperationKey> Operations;
    std::vector<std::vector<NInternal::OperationKey>> OperationDependencies;
    std::function<void()> OnDrained;
    std::function<void(NInternal::SystemRunOutcome)> OnFinished;
    mutable std::mutex Mutex;
    std::optional<NInternal::SystemRunOutcome> Outcome;
    std::atomic_bool Cancelled = false;
    std::atomic_bool Failed = false;
    std::atomic_bool Started = false;
    // The initial participant owns publication; no final Submit can fail after partial publication.
    std::atomic_size_t Outstanding{1};
    std::exception_ptr PublicationError;

    std::optional<NInternal::SystemRunOutcome> TryGetOutcome() const override {
        std::lock_guard lock{Mutex};
        return Outcome;
    }
    void RequestCancel() noexcept override {
        Cancelled.store(true);
    }
    void Abandon() noexcept override {
        if (!Started.exchange(true)) {
            RequestCancel();
            if (Coordinator) {
                Coordinator->Seal(std::move(OnDrained));
            } else {
                Retire();
            }
        }
    }
    void Start() override {
        if (Started.exchange(true)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "ECS run was already started");
        }
        const std::shared_ptr<SystemRunState> pin = shared_from_this();
        if (Coordinator) {
            StartScoped();
            return;
        }
        for (const std::size_t index: Graph.Order) {
            if (Cancelled || Failed) {
                break;
            }
            Outstanding.fetch_add(1);
            try {
                for (std::size_t dependency = 0; dependency < Graph.Dependencies[index].size(); ++dependency) {
                    Dependencies[index][dependency] = Handles[Graph.Dependencies[index][dependency]];
                }
                Handles[index] = Tasks->Submit(
                        [weak = weak_from_this(), index](NCommon::TaskContext&) {
                            const std::shared_ptr<SystemRunState> state = weak.lock();
                            if (!state) {
                                return;
                            }
                            if (!state->Cancelled && !state->Failed) {
                                try {
                                    state->Lease->ExecuteSystem(index, state->Invocations[index]);
                                } catch (...) {
                                    state->Failed.store(true);
                                }
                            }
                            state->Retire();
                        },
                        Dependencies[index]);
            } catch (...) {
                PublicationError = std::current_exception();
                Failed.store(true);
                Retire();
                break;
            }
        }
        Retire();
    }
    void StartScoped() {
        for (const std::size_t index: Graph.Order) {
            if (Cancelled || Failed) {
                break;
            }
            try {
                for (std::size_t dependency = 0; dependency < Graph.Dependencies[index].size(); ++dependency) {
                    OperationDependencies[index][dependency] = Operations[Graph.Dependencies[index][dependency]];
                }
                Operations[index] = Coordinator->Schedule(
                        std::move(Invocations[index].Footprints),
                        [weak = weak_from_this(), index] {
                            const auto state = weak.lock();
                            if (state && !state->Cancelled && !state->Failed) {
                                try {
                                    state->Lease->ExecuteSystem(index, state->Invocations[index]);
                                } catch (...) {
                                    state->Failed.store(true);
                                }
                            }
                        },
                        OperationDependencies[index]);
            } catch (...) {
                PublicationError = std::current_exception();
                Failed.store(true);
                break;
            }
        }
        Coordinator->Seal(std::move(OnDrained));
    }
    void Retire() noexcept {
        if (Outstanding.fetch_sub(1) != 1) {
            return;
        }
        // No participant may access invocation or World storage after its retirement.
        std::shared_ptr<World> world = Lease;
        NInternal::SystemRunOutcome result;
        result.Error = PublicationError;
        for (const std::size_t index: Graph.Order) {
            if (!result.Error && Invocations[index].Error) {
                result.Error = Invocations[index].Error;
                result.FailedSystem = world->Systems_[index].Schedule ? world->Systems_[index].Schedule->Id : index;
            }
        }
        result.Status = (result.Error || Failed) ? NInternal::ESystemRunStatus::FAILED
                                                 : (Cancelled ? NInternal::ESystemRunStatus::CANCELLED
                                                              : NInternal::ESystemRunStatus::COMPLETED);
        World* previous = CommittingWorld_;
        try {
            if (result.Status == NInternal::ESystemRunStatus::COMPLETED) {
                world->PublishSystemCommands(Invocations);
                CommittingWorld_ = world.get();
                world->ApplyDeferredStructuralChanges();
            } else {
                world->DiscardSystemCommands(Invocations);
            }
        } catch (...) {
            result.Error = std::current_exception();
            result.Status = NInternal::ESystemRunStatus::FAILED;
            try {
                world->DiscardSystemCommands(Invocations);
                world->DiscardPublishedCommands();
            } catch (...) {
                world->ExecutionPoisoned_ = true;
            }
            if (!world->m_commitRejectedBeforePublication) {
                // Legacy/publishing failures may have changed live data; preflight rejection has not.
                world->ExecutionPoisoned_ = true;
            }
        }
        CommittingWorld_ = previous;
        world->CollectScopedDirty(Invocations);
        Invocations.clear();
        world->ActiveSystemRun_.reset();
        Lease.reset();
        world->IsRunningSystems_.store(false);
        // Releasing the last lease may run registry capture destructors; it precedes terminal publication.
        world.reset();
        {
            std::lock_guard lock{Mutex};
            Outcome = result;
        }
        std::function<void(NInternal::SystemRunOutcome)> callback = std::move(OnFinished);
        if (callback) {
            try {
                callback(result);
            } catch (...) { /* Runtime subscribers must contain their own errors. */
            }
        }
    }
};

NInternal::PreparedSystemRun
NInternal::WorldExecutionAccess::Prepare(std::shared_ptr<World> world,
                                         NCommon::TaskSystem& tasks,
                                         std::function<void(NInternal::SystemRunOutcome)> onFinished,
                                         double deltaTime) {
    ValidateDeltaTime(deltaTime);
    const std::shared_ptr<World> owner = std::move(world);
    if (!owner) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Async ECS requires a World owner");
    }
    {
        std::scoped_lock lock{owner->DeferredStructuralMutex_};
        std::scoped_lock admissionLock{owner->m_queryAdmissionMutex};
        if (owner->m_activeRanges.load() != 0 || owner->m_structuralWriters != 0 ||
            owner->IsRunningSystems_.exchange(true)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "ECS systems are already running");
        }
        owner->m_queryEpoch.fetch_add(1);
    }
    std::shared_ptr<World::SystemRunState> state;
    try {
        if (owner->ExecutionPoisoned_) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                                  "ECS execution requires recovery after cleanup failure");
        }
        owner->CommitUserInitialization();
        state = std::make_shared<World::SystemRunState>();
        state->Lease = owner;
        state->Tasks = &tasks;
        state->OnFinished = std::move(onFinished);
        state->Graph = owner->BuildSystemExecutionGraph(true);
        state->Invocations.resize(owner->Systems_.size());
        state->Handles.resize(owner->Systems_.size());
        state->Dependencies.resize(owner->Systems_.size());
        for (const std::size_t index: state->Graph.Order) {
            state->Dependencies[index].resize(state->Graph.Dependencies[index].size());
            auto& invocation = state->Invocations[index];
            invocation.Owner = owner.get();
            invocation.StructuralOrder = owner->Systems_[index].StructuralOrder;
            invocation.Id = ++owner->NextSystemInvocationId_;
            invocation.DeltaTime = deltaTime;
        }
        owner->ReserveSystemEntities(state->Invocations, state->Graph);
        owner->PrepareScopedInvocations(state->Invocations);
        if (std::ranges::any_of(owner->Systems_, [](const auto& system) { return system.Scoped != nullptr; })) {
            state->Coordinator = std::make_unique<NInternal::AccessCoordinator>(tasks);
            state->Operations.resize(owner->Systems_.size());
            state->OperationDependencies.resize(owner->Systems_.size());
            std::vector<NInternal::DataDomainKey> domains;
            for (const auto index: state->Graph.Order) {
                state->OperationDependencies[index].resize(state->Graph.Dependencies[index].size());
                for (const auto& footprint: state->Invocations[index].Footprints) {
                    if (std::ranges::find(domains, footprint.Domain) == domains.end()) {
                        domains.push_back(footprint.Domain);
                        state->Coordinator->RegisterDomain(footprint.Domain, owner);
                    }
                }
            }
            state->OnDrained = [weak = std::weak_ptr<World::SystemRunState>{state}] {
                const auto run = weak.lock();
                if (!run) {
                    return;
                }
                for (const auto operation: run->Operations) {
                    if (operation.GetSequence() != 0 && !run->PublicationError) {
                        run->PublicationError = run->Coordinator->GetError(operation);
                    }
                }
                run->Retire();
            };
        }
        owner->ActiveSystemRun_ = state;
        return NInternal::PreparedSystemRun{std::move(state)};
    } catch (...) {
        if (state) {
            owner->DiscardSystemCommands(state->Invocations);
        }
        owner->ActiveSystemRun_.reset();
        owner->IsRunningSystems_.store(false);
        throw;
    }
}

struct World::DeferredStructuralCommandBuffer::State {
    World* Owner = nullptr;
    std::weak_ptr<bool> OwnerLifetime;
    std::uint32_t ProducerOrder = 0;
    std::optional<std::uint32_t> SystemOrder;
    std::uint64_t SystemInvocationId = 0;
    ~State();
    std::shared_ptr<SystemRunState> Run;
    std::size_t InvocationIndex = 0;
    bool DeclaredProducer = false;
    bool Counted = false;
    bool Submitted = false;
    bool HasClaimedReservations = false;
    std::vector<std::unique_ptr<IDeferredCommand>> Commands;
    std::vector<DeferredEntityReservation> EntityReservations;
    std::size_t NextEntityReservation = 0;
};

World::World()
    : m_topology(std::make_shared<NInternal::TopologyState>(AllocateWorldId()))
    , LifetimeToken_(std::make_shared<bool>(true)) {
}

World::~World() {
    LifetimeToken_.reset();
}

World::DeferredStructuralCommandBuffer::DeferredStructuralCommandBuffer(World& owner, std::uint32_t producerOrder)
    : State_(std::make_unique<State>()) {
    State_->Owner = &owner;
    State_->OwnerLifetime = owner.LifetimeToken_;
    State_->ProducerOrder = producerOrder;
}

World::DeferredStructuralCommandBuffer::DeferredStructuralCommandBuffer(DeferredStructuralCommandBuffer&&) noexcept =
        default;

World::DeferredStructuralCommandBuffer&
World::DeferredStructuralCommandBuffer::operator=(DeferredStructuralCommandBuffer&&) noexcept = default;
World::DeferredStructuralCommandBuffer::~DeferredStructuralCommandBuffer() = default;

World::DeferredStructuralCommandBuffer::State::~State() {
    if (Owner != nullptr && !OwnerLifetime.expired() && !Submitted) {
        try {
            Owner->RollbackDeferredStructuralCommands(Commands);
            {
                std::scoped_lock lock{Owner->DeferredStructuralMutex_};
                Owner->ReleaseUnusedDeferredEntityReservationsLocked(EntityReservations, NextEntityReservation);
                if (Counted) {
                    --Owner->m_outstandingDeferredBuffers;
                }
                if (HasClaimedReservations) {
                    --Owner->OutstandingDeferredReservationBufferCount_;
                }
            }
        } catch (...) {
            if (Run) {
                Run->Failed.store(true);
            }
            Owner->ExecutionPoisoned_ = true;
        }
    }
    Commands.clear();
    EntityReservations.clear();
    if (Run) {
        Run->Retire();
    }
}

Entity World::CreateEntity() {
    ValidateStructuralWriteAllowed();
    StructuralWriteGuard structuralGuard{*this};
    m_pendingChanges.AllDomains = true;

    if (PendingDeferredEntityCreateCount_ > 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "ECS deferred entity creates must be committed before immediate entity creation");
    }

    if (!FreeEntityIndices_.empty()) {
        const std::uint32_t index = FreeEntityIndices_.back();
        m_topology->Prepare(index);
        FreeEntityIndices_.pop_back();
        Entities_[index].Alive = true;
        m_topology->Create({index, Entities_[index].Generation});

        return {
                .Index = index,
                .Generation = Entities_[index].Generation,
        };
    }

    const std::uint32_t index = static_cast<std::uint32_t>(Entities_.size());
    m_topology->Prepare(index);
    const std::uint32_t generation = NextNewEntityGeneration_++;
    Entities_.push_back({
            .Generation = generation,
            .Alive = true,
    });

    m_topology->Create({index, generation});
    return {
            .Index = index,
            .Generation = generation,
    };
}

World::DeferredCreateEntityCommand::DeferredCreateEntityCommand(Entity entity, bool reusedFreeSlot)
    : Entity_(entity)
    , ReusedFreeSlot_(reusedFreeSlot) {
    Description = {.Kind = ECommandKind::CREATE, .Identity = entity};
}

void World::DeferredCreateEntityCommand::Apply(World& world) {
    world.m_pendingChanges.AllDomains = true;
    world.m_topology->Prepare(Entity_.Index);
    if (ReusedFreeSlot_) {
        auto& state = world.Entities_[Entity_.Index];
        if (state.Alive || state.Reserved || state.Generation != Entity_.Generation) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Deferred ECS entity create is no longer valid");
        }

        state.Alive = true;
        world.m_topology->Create(Entity_);
        --world.PendingDeferredEntityCreateCount_;
        return;
    }

    while (Entity_.Index >= world.Entities_.size()) {
        const std::uint32_t index = static_cast<std::uint32_t>(world.Entities_.size());
        const std::optional<std::uint32_t> generation = world.FindPendingDeferredAppendGeneration(index);
        if (!generation.has_value() && index == Entity_.Index) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Deferred ECS entity create is no longer valid");
        }
        world.Entities_.push_back({
                .Generation = generation.value_or(world.NextNewEntityGeneration_++),
                .Alive = false,
                .Reserved = generation.has_value(),
        });
        if (!generation.has_value()) {
            world.FreeEntityIndices_.push_back(index);
        }
    }

    auto& state = world.Entities_[Entity_.Index];
    if (state.Alive || !state.Reserved || state.Generation != Entity_.Generation) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Deferred ECS entity create is no longer valid");
    }

    state.Alive = true;
    world.m_topology->Create(Entity_);
    state.Reserved = false;
    --world.PendingDeferredEntityCreateCount_;
    world.RemovePendingDeferredAppendReservation(Entity_.Index);
}

std::uint32_t World::DeferredCreateEntityCommand::GetReservedEntityCount() const noexcept {
    return ReusedFreeSlot_ ? 0 : 1;
}

void World::DeferredCreateEntityCommand::RollbackReservation(World& world) {
    --world.PendingDeferredEntityCreateCount_;

    if (ReusedFreeSlot_) {
        ++world.Entities_[Entity_.Index].Generation;
        world.FreeEntityIndices_.push_back(Entity_.Index);
    } else {
        world.RemovePendingDeferredAppendReservation(Entity_.Index);
    }
}

World::DeferredDestroyEntityCommand::DeferredDestroyEntityCommand(Entity entity)
    : Entity_(entity) {
    Description = {.Kind = ECommandKind::DESTROY, .Identity = entity};
}

void World::DeferredDestroyEntityCommand::Apply(World& world) {
    world.DestroyEntity(Entity_);
}

Entity World::DeferCreateEntity() {
    Entity entity;

    {
        std::scoped_lock lock{DeferredStructuralMutex_};
        if (IsRunningSystems_) {
            ValidateSystemDeferredCommandCollectionLocked();
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                                  "ECS system entity creates require a planned producer-local buffer");
        }
        entity = ReserveDeferredEntityLocked(DeferredStructuralCommands_);
    }

    return entity;
}

Entity World::DeferCreateEntity(DeferredStructuralCommandBuffer& buffer) {
    ValidateDeferredStructuralCommandBuffer(buffer);

    Entity entity;

    {
        std::scoped_lock lock{DeferredStructuralMutex_};
        if (buffer.State_->NextEntityReservation == buffer.State_->EntityReservations.size()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                                  "ECS producer did not declare enough deferred entity reservations");
        }
        const DeferredEntityReservation& reservation =
                buffer.State_->EntityReservations[buffer.State_->NextEntityReservation];
        buffer.State_->Commands.push_back(
                std::make_unique<DeferredCreateEntityCommand>(reservation.Identity, reservation.ReusesFreeSlot));
        ++buffer.State_->NextEntityReservation;
        entity = reservation.Identity;
    }

    return entity;
}

Entity World::ReserveDeferredEntityLocked(std::vector<std::unique_ptr<IDeferredCommand>>& commands) {
    commands.reserve(commands.size() + 1);
    const DeferredEntityReservation reservation = ReserveDeferredEntityLocked();
    try {
        commands.push_back(
                std::make_unique<DeferredCreateEntityCommand>(reservation.Identity, reservation.ReusesFreeSlot));
    } catch (...) {
        ReleaseDeferredEntityReservationLocked(reservation);
        throw;
    }
    return reservation.Identity;
}

std::vector<std::unique_ptr<World::IDeferredCommand>>& World::GetCreateCommandsLocked() {
    SystemInvocation* invocation = GetCurrentSystemInvocation();
    return invocation != nullptr && invocation->Owner == this ? invocation->Commands : DeferredStructuralCommands_;
}

Entity World::ReserveSystemEntityLocked(SystemInvocation& invocation) {
    if (invocation.NextEntityReservation == invocation.EntityReservations.size()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "System exceeded MAX_ENTITY_CREATES");
    }
    const DeferredEntityReservation& reservation = invocation.EntityReservations[invocation.NextEntityReservation];
    invocation.Commands.push_back(
            std::make_unique<DeferredCreateEntityCommand>(reservation.Identity, reservation.ReusesFreeSlot));
    ++invocation.NextEntityReservation;
    return reservation.Identity;
}

void World::ReleaseSystemReservations(SystemInvocation& invocation) {
    ReleaseUnusedDeferredEntityReservationsLocked(invocation.EntityReservations, invocation.NextEntityReservation);
    invocation.EntityReservations.clear();
    invocation.NextEntityReservation = 0;
}

void World::ReserveSystemEntities(std::vector<SystemInvocation>& invocations, const SystemExecutionGraph& graph) {
    std::scoped_lock lock{DeferredStructuralMutex_};
    for (const std::size_t index: graph.Order) {
        const RegisteredSystem& system = Systems_[index];
        const std::uint32_t count = system.Schedule ? system.Schedule->MaxEntityCreates : 0;
        if (count != 0 && !system.Typed) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Only typed systems declare MAX_ENTITY_CREATES");
        }
        SystemInvocation& invocation = invocations[index];
        invocation.EntityReservations.reserve(count);
        for (std::uint32_t created = 0; created < count; ++created) {
            invocation.EntityReservations.push_back(ReserveDeferredEntityLocked());
        }
    }
}

World::DeferredEntityReservation World::ReserveDeferredEntityLocked() {
    DeferredEntityReservation reservation;
    FreeEntityIndices_.reserve(Entities_.size() + PendingDeferredEntityCreateCount_ + 1);
    PendingDeferredAppendEntities_.reserve(PendingDeferredAppendEntities_.size() + 1);

    if (!FreeEntityIndices_.empty()) {
        const std::uint32_t index = FreeEntityIndices_.back();
        FreeEntityIndices_.pop_back();
        reservation = {.Identity = {.Index = index, .Generation = Entities_[index].Generation}, .ReusesFreeSlot = true};
    } else {
        reservation = {.Identity = {.Index = FindNextDeferredAppendIndex(), .Generation = NextNewEntityGeneration_++}};
        PendingDeferredAppendEntities_.push_back(reservation.Identity);
    }

    if (!reservation.ReusesFreeSlot) {
        ++ReservedDeferredEntityCount_;
    }
    ++PendingDeferredEntityCreateCount_;
    return reservation;
}

void World::ReleaseDeferredEntityReservationLocked(const DeferredEntityReservation& reservation) {
    --PendingDeferredEntityCreateCount_;
    if (reservation.ReusesFreeSlot) {
        ++Entities_[reservation.Identity.Index].Generation;
        FreeEntityIndices_.push_back(reservation.Identity.Index);
        return;
    }
    --ReservedDeferredEntityCount_;
    RemovePendingDeferredAppendReservation(reservation.Identity.Index);
}

void World::ReleaseUnusedDeferredEntityReservationsLocked(std::vector<DeferredEntityReservation>& reservations,
                                                          std::size_t firstUnused) {
    for (std::size_t index = firstUnused; index < reservations.size(); ++index) {
        ReleaseDeferredEntityReservationLocked(reservations[index]);
    }
    reservations.resize(firstUnused);
}

std::optional<std::uint32_t> World::FindPendingDeferredAppendGeneration(std::uint32_t index) const noexcept {
    const auto iterator = std::ranges::find_if(PendingDeferredAppendEntities_,
                                               [index](Entity entity) { return entity.Index == index; });

    if (iterator == PendingDeferredAppendEntities_.end()) {
        return std::nullopt;
    }

    return iterator->Generation;
}

bool World::HasPendingDeferredAppendReservation(std::uint32_t index) const noexcept {
    return FindPendingDeferredAppendGeneration(index).has_value();
}

void World::RemovePendingDeferredAppendReservation(std::uint32_t index) {
    const auto iterator = std::ranges::find_if(PendingDeferredAppendEntities_,
                                               [index](Entity entity) { return entity.Index == index; });

    if (iterator != PendingDeferredAppendEntities_.end()) {
        PendingDeferredAppendEntities_.erase(iterator);
    }
}

std::uint32_t World::FindNextDeferredAppendIndex() const noexcept {
    std::uint32_t index = static_cast<std::uint32_t>(Entities_.size());

    while (HasPendingDeferredAppendReservation(index)) {
        ++index;
    }

    return index;
}

void World::DeferDestroyEntity(Entity entity) {
    PushDeferredCommand(std::make_unique<DeferredDestroyEntityCommand>(entity));
}

void World::DeferDestroyEntity(DeferredStructuralCommandBuffer& buffer, Entity entity) {
    PushDeferredCommand(buffer, std::make_unique<DeferredDestroyEntityCommand>(entity));
}

void World::DestroyEntity(Entity entity) {
    ValidateStructuralWriteAllowed();
    StructuralWriteGuard structuralGuard{*this};

    if (!IsAlive(entity)) {
        return;
    }

    m_pendingChanges.AllDomains = true;

    FreeEntityIndices_.reserve(FreeEntityIndices_.size() + 1);
    for (auto& [componentType, storage]: ComponentStorageByType_) {
        static_cast<void>(componentType);
        storage->RemoveEntity(entity.Index);
    }

    m_topology->Destroy(entity);
    m_disabledEntities.erase(entity.Index);
    for (auto& [type, disabled]: m_disabledComponents) {
        static_cast<void>(type);
        disabled.erase(entity.Index);
    }
    auto& state = Entities_[entity.Index];
    state.Alive = false;
    state.Reserved = false;
    ++state.Generation;
    FreeEntityIndices_.push_back(entity.Index);
}

bool World::IsAlive(Entity entity) const noexcept {
    return entity.IsValid() && entity.Index < Entities_.size() && Entities_[entity.Index].Alive &&
           Entities_[entity.Index].Generation == entity.Generation;
}

std::size_t World::GetAliveEntityCount() const noexcept {
    return static_cast<std::size_t>(
            std::ranges::count_if(Entities_, [](const EntityState& state) { return state.Alive; }));
}

void World::RegisterSystem(SystemAccessList access, SystemCallback callback) {
    ValidateStructuralWriteAllowed();
    if (!callback) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "ECS system callback must be callable");
    }

    Systems_.push_back({
            .Access = std::move(access),
            .Callback = std::move(callback),
            .StructuralOrder = std::nullopt,
    });
}

void World::RegisterSystem(SystemAccessList access, SystemCallback callback, std::uint32_t structuralOrder) {
    ValidateStructuralWriteAllowed();
    if (!callback) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "ECS system callback must be callable");
    }
    if (std::ranges::any_of(Systems_, [structuralOrder](const RegisteredSystem& system) {
            return system.StructuralOrder == structuralOrder;
        })) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "ECS system structural orders must be unique");
    }

    Systems_.push_back({
            .Access = std::move(access),
            .Callback = std::move(callback),
            .StructuralOrder = structuralOrder,
    });
}

void World::RegisterSystem(SystemAccessList access,
                           SystemCallback callback,
                           SystemSchedule schedule,
                           std::optional<std::uint32_t> structuralOrder) {
    if (std::ranges::any_of(Systems_, [&schedule](const RegisteredSystem& system) {
            return system.Schedule.has_value() && system.Schedule->Id == schedule.Id;
        })) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "ECS system scheduling IDs must be unique");
    }
    if (structuralOrder.has_value()) {
        RegisterSystem(std::move(access), std::move(callback), *structuralOrder);
    } else {
        RegisterSystem(std::move(access), std::move(callback));
    }
    Systems_.back().Schedule = std::move(schedule);
}

void World::RegisterTypedSystem(const std::vector<TypedComponentAccess>& access,
                                SystemCallback callback,
                                SystemSchedule schedule,
                                std::uint32_t structuralOrder) {
    std::vector<NInternal::ScopedComponentAccess> scoped;
    scoped.reserve(access.size());
    for (const auto& declaration: access) {
        scoped.push_back({declaration.Access, {}, declaration.Resolve});
    }
    NInternal::ScopedWorldAccess::Register(
            *this,
            std::move(scoped),
            [this, callback = std::move(callback)](NInternal::ScopedBatchContext&) { callback(*this); },
            std::move(schedule),
            structuralOrder);
    Systems_.back().Typed = true;
}

World::SystemExecutionGraph World::BuildSystemExecutionGraph(bool requireSchedules) const {
    const std::size_t count = Systems_.size();
    SystemExecutionGraph graph;
    graph.Order.resize(count);
    std::iota(graph.Order.begin(), graph.Order.end(), 0);
    graph.Dependencies.resize(count);
    const bool hasSchedules =
            std::ranges::any_of(Systems_, [](const RegisteredSystem& system) { return system.Schedule.has_value(); });
    if (!requireSchedules && !hasSchedules) {
        return graph;
    }

    const bool hasTyped = std::ranges::any_of(Systems_, [](const RegisteredSystem& system) { return system.Typed; });
    std::map<std::uint64_t, std::size_t> indices;
    for (std::size_t index = 0; index < count; ++index) {
        if (Systems_[index].Schedule.has_value()) {
            indices.emplace(Systems_[index].Schedule->Id, index);
        } else if (!hasTyped) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                                  "ECS scheduled execution requires a stable ID for every system");
        }
    }
    // Unscheduled legacy callbacks have no typed identity. Give them a run-local
    // order without changing the existing scheduled-only contract.
    std::uint64_t legacyId = 0;
    for (std::size_t index = 0; index < count; ++index) {
        if (!Systems_[index].Schedule.has_value()) {
            while (indices.contains(legacyId)) {
                ++legacyId;
            }
            indices.emplace(legacyId++, index);
        }
    }
    std::vector<std::vector<bool>> edges(count, std::vector<bool>(count, false));
    auto addConstraint = [&](std::uint64_t before, std::uint64_t after) {
        if (before == after || !indices.contains(before) || !indices.contains(after)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "ECS system ordering constraint is invalid");
        }
        edges[indices.at(before)][indices.at(after)] = true;
    };
    for (const auto& system: Systems_) {
        if (!system.Schedule) {
            continue;
        }
        for (const auto before: system.Schedule->Before) {
            addConstraint(system.Schedule->Id, before);
        }
        for (const auto after: system.Schedule->After) {
            addConstraint(after, system.Schedule->Id);
        }
    }

    std::vector<std::size_t> incoming(count, 0);
    for (const auto& outgoing: edges) {
        for (std::size_t target = 0; target < count; ++target) {
            incoming[target] += outgoing[target] ? 1 : 0;
        }
    }
    std::vector<bool> visited(count, false);
    graph.Order.clear();
    for (std::size_t position = 0; position < count; ++position) {
        std::optional<std::size_t> next;
        for (const auto& [id, index]: indices) {
            static_cast<void>(id);
            if (!visited[index] && incoming[index] == 0) {
                next = index;
                break;
            }
        }
        if (!next.has_value()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "ECS system ordering constraints contain a cycle");
        }
        visited[*next] = true;
        graph.Order.push_back(*next);
        for (std::size_t target = 0; target < count; ++target) {
            if (edges[*next][target]) {
                --incoming[target];
            }
        }
    }

    for (std::size_t left = 0; left < count; ++left) {
        const std::size_t before = graph.Order[left];
        for (std::size_t right = left + 1; right < count; ++right) {
            const std::size_t after = graph.Order[right];
            const bool conflicts = std::ranges::any_of(Systems_[before].Access, [&](const SystemAccess& lhs) {
                return std::ranges::any_of(Systems_[after].Access, [&](const SystemAccess& rhs) {
                    return lhs.Component == rhs.Component &&
                           (lhs.Mode == ESystemAccessMode::WRITE || rhs.Mode == ESystemAccessMode::WRITE);
                });
            });
            edges[before][after] =
                    edges[before][after] || (conflicts && !(Systems_[before].Scoped && Systems_[after].Scoped));
        }
    }
    for (const std::size_t after: graph.Order) {
        for (const std::size_t before: graph.Order) {
            if (edges[before][after]) {
                graph.Dependencies[after].push_back(before);
            }
        }
    }
    return graph;
}

const std::vector<SystemAccess>& World::GetSystemAccess(std::size_t index) const {
    ValidateSystemIndex(index);
    return Systems_[index].Access;
}

std::size_t World::GetSystemCount() const noexcept {
    return Systems_.size();
}

void World::BeginDeferredStructuralPhase(std::vector<DeferredProducer> producers) {
    std::ranges::sort(producers, [](const DeferredProducer& lhs, const DeferredProducer& rhs) {
        return std::tuple{!lhs.SystemOrder.has_value(), lhs.SystemOrder.value_or(0), lhs.Order} <
               std::tuple{!rhs.SystemOrder.has_value(), rhs.SystemOrder.value_or(0), rhs.Order};
    });

    for (std::size_t index = 1; index < producers.size(); ++index) {
        if (producers[index - 1].SystemOrder == producers[index].SystemOrder &&
            producers[index - 1].Order == producers[index].Order) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "ECS deferred producer orders must be unique");
        }
    }

    std::scoped_lock lock{DeferredStructuralMutex_};
    if (IsRunningSystems_) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "ECS create reservations must be planned before system execution");
    }
    if (!PlannedDeferredEntityReservations_.empty() || PendingDeferredEntityCreateCount_ != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "ECS deferred structural phase is already active");
    }

    for (const auto& producer: producers) {
        auto& reservations = PlannedDeferredEntityReservations_[producer.SystemOrder][producer.Order];
        reservations.reserve(producer.EntityCreateCount);
        for (std::uint32_t count = 0; count < producer.EntityCreateCount; ++count) {
            reservations.push_back(ReserveDeferredEntityLocked());
        }
    }
}

World::DeferredStructuralCommandBuffer World::CreateDeferredStructuralCommandBuffer(std::uint32_t producerOrder) {
    DeferredStructuralCommandBuffer buffer{*this, producerOrder};
    std::scoped_lock lock{DeferredStructuralMutex_};
    if (m_isCommitting || ExecutionPoisoned_) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Structural producer intake is closed");
    }
    if (IsRunningSystems_) {
        ValidateSystemDeferredCommandCollectionLocked();
        const auto* invocation = GetCurrentSystemInvocation();
        buffer.State_->SystemOrder = invocation->StructuralOrder;
        buffer.State_->SystemInvocationId = invocation->Id;
        if (ActiveSystemRun_) {
            if (ActiveSystemRun_->Cancelled || ActiveSystemRun_->Failed) {
                GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "ECS producer admission is closed");
            }
            buffer.State_->InvocationIndex =
                    static_cast<std::size_t>(invocation - ActiveSystemRun_->Invocations.data());
            ActiveSystemRun_->Outstanding.fetch_add(1);
            buffer.State_->Run = ActiveSystemRun_;
        }
    }
    if (const auto phase = PlannedDeferredEntityReservations_.find(buffer.State_->SystemOrder);
        phase != PlannedDeferredEntityReservations_.end()) {
        if (const auto iterator = phase->second.find(producerOrder); iterator != phase->second.end()) {
            buffer.State_->DeclaredProducer = true;
            buffer.State_->EntityReservations = std::move(iterator->second);
            phase->second.erase(iterator);
            if (!buffer.State_->EntityReservations.empty()) {
                buffer.State_->HasClaimedReservations = true;
                ++OutstandingDeferredReservationBufferCount_;
            }
        }
    }
    buffer.State_->Counted = true;
    ++m_outstandingDeferredBuffers;
    return buffer;
}

void World::SubmitDeferredStructuralCommands(DeferredStructuralCommandBuffer&& buffer) {
    ValidateDeferredStructuralCommandBuffer(buffer);

    {
        std::scoped_lock lock{DeferredStructuralMutex_};
        auto* invocation = GetCurrentSystemInvocation();
        if (buffer.State_->Run) {
            if (invocation == nullptr && !buffer.State_->DeclaredProducer) {
                GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Async producer must be declared before the run");
            }
            invocation = &buffer.State_->Run->Invocations[buffer.State_->InvocationIndex];
        }
        if (IsRunningSystems_) {
            if (invocation == nullptr || !invocation->StructuralOrder.has_value() ||
                buffer.State_->SystemOrder != invocation->StructuralOrder ||
                buffer.State_->SystemInvocationId != invocation->Id) {
                GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                                      "ECS worker buffer must be submitted by its owning structural system");
            }
        } else if (buffer.State_->SystemOrder.has_value()) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                                  "ECS worker buffer must be submitted before its system returns");
        }
        const auto& batches = invocation != nullptr ? invocation->WorkerBatches : DeferredStructuralBatches_;
        if (std::ranges::any_of(batches, [&](const DeferredCommandBatch& batch) {
                return batch.Source == (buffer.State_->SystemOrder.has_value()
                                                ? DeferredCommandBatch::ESource::SYSTEM
                                                : DeferredCommandBatch::ESource::EXTERNAL) &&
                       (!buffer.State_->SystemOrder.has_value() ||
                        (batch.IsWorker && batch.SystemOrder == *buffer.State_->SystemOrder)) &&
                       batch.ProducerOrder == buffer.State_->ProducerOrder;
            })) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                                  "ECS deferred command buffer producer order must be unique");
        }

        // Reserve before moving payload or releasing reservations; a failed allocation leaves the buffer intact.
        if (invocation) {
            invocation->WorkerBatches.reserve(invocation->WorkerBatches.size() + 1);
        } else {
            DeferredStructuralBatches_.reserve(DeferredStructuralBatches_.size() + 1);
        }
        DeferredCommandBatch batch{
                .Source = buffer.State_->SystemOrder.has_value() ? DeferredCommandBatch::ESource::SYSTEM
                                                                 : DeferredCommandBatch::ESource::EXTERNAL,
                .SystemOrder = buffer.State_->SystemOrder.value_or(0),
                .IsWorker = buffer.State_->SystemOrder.has_value(),
                .ProducerOrder = buffer.State_->ProducerOrder,
                .Commands = std::move(buffer.State_->Commands),
        };

        ReleaseUnusedDeferredEntityReservationsLocked(buffer.State_->EntityReservations,
                                                      buffer.State_->NextEntityReservation);
        if (invocation != nullptr) {
            invocation->WorkerBatches.push_back(std::move(batch));
        } else {
            AppendDeferredCommandBatch(std::move(batch));
        }
        if (buffer.State_->HasClaimedReservations) {
            --OutstandingDeferredReservationBufferCount_;
            buffer.State_->HasClaimedReservations = false;
        }
        if (buffer.State_->Counted) {
            --m_outstandingDeferredBuffers;
            buffer.State_->Counted = false;
        }
        buffer.State_->Submitted = true;
    }
    // Ticket retirement may finalize the entire run and must happen outside the World lock.
    buffer.State_.reset();
}

void World::RunSystems() {
    RunSystems(0.0);
}

void World::RunSystems(double deltaTime) {
    RunSystemsImpl(deltaTime);
}

void World::RunSystems(NCommon::TaskSystem& taskSystem) {
    RunSystems(taskSystem, 0.0);
}

void World::RunSystems(NCommon::TaskSystem& taskSystem, double deltaTime) {
    if (NCommon::TaskSystem::IsCurrentThreadWorker()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "ECS parallel execution must be coordinated by a host thread");
    }
    struct HostCompletion {
        std::mutex Mutex;
        std::condition_variable Condition;
        std::optional<NInternal::SystemRunOutcome> Outcome;
    };
    const auto completion = std::make_shared<HostCompletion>();
    // Borrowed admission is confined to this host wrapper, which cannot return before cleanup.
    auto prepared = NInternal::PrepareSystems(
            std::shared_ptr<World>{this, [](World*) {}},
            taskSystem,
            [completion](const NInternal::SystemRunOutcome& result) {
                {
                    std::lock_guard lock{completion->Mutex};
                    completion->Outcome = result;
                }
                completion->Condition.notify_one();
            },
            deltaTime);
    prepared.Start();
    std::unique_lock lock{completion->Mutex};
    completion->Condition.wait(lock, [&] { return completion->Outcome.has_value(); });
    if (completion->Outcome->Error) {
        std::rethrow_exception(completion->Outcome->Error);
    }
}

void World::PrepareScopedInvocations(std::vector<SystemInvocation>& invocations) {
    m_changeInputs.reserve(invocations.size() + 1);
    for (std::size_t index = 0; index < Systems_.size(); ++index) {
        const auto& system = Systems_[index];
        auto& changes = invocations[index].Changes;
        changes.AllDomains = !system.Scoped && system.Access.empty();
        for (const auto& access: system.Access) {
            auto& dirty = changes.Touch(GetChangeDomain(access.Component));
            dirty.WholeStorage = dirty.WholeStorage || (!system.Scoped && access.Mode == ESystemAccessMode::WRITE);
        }
    }
    if (!std::ranges::any_of(Systems_, [](const auto& system) { return system.Scoped != nullptr; })) {
        return;
    }
    const bool hasTyped = std::ranges::any_of(Systems_, [](const RegisteredSystem& system) { return system.Typed; });
    std::map<std::type_index, std::uint64_t> types;
    for (const auto& system: Systems_) {
        for (const auto& access: system.Access) {
            types.emplace(access.Component, 0);
        }
    }
    std::uint64_t typeId = 2; // Domain 1 is the conservative World barrier for undeclared legacy access.
    for (auto& [type, id]: types) {
        static_cast<void>(type);
        id = typeId++;
    }
    ScopedDirtyTypes_.reserve(ScopedDirtyTypes_.size() + types.size());
    const auto domain = [&](std::uint64_t id) {
        return NInternal::DataDomainKey{m_topology->WorldId, id, invocations.front().Id};
    };
    for (std::size_t index = 0; index < Systems_.size(); ++index) {
        const auto& system = Systems_[index];
        auto& invocation = invocations[index];
        invocation.Footprints.push_back({domain(1),
                                         {},
                                         !system.Scoped && (hasTyped || system.Access.empty())
                                                 ? NInternal::EAccessRequirement::EXCLUSIVE
                                                 : NInternal::EAccessRequirement::READ});
        if (system.Scoped) {
            invocation.Batch = NInternal::ScopedWorldAccess::Resolve(*this, *system.Scoped);
            for (const auto& entry: invocation.Batch->Entries) {
                if (entry.Writable) {
                    const auto key = m_changeDomains.at(entry.Type);
                    if (m_entityRevisionTypes.contains(entry.Type)) {
                        invocation.Changes.MarkEntity(key,
                                                      {entry.Entity.Identity.Index, entry.Entity.Identity.Generation});
                    } else {
                        invocation.Changes.MarkRange(key, entry.Entity.Identity.Index, 1);
                    }
                }
            }
            for (const auto& declaration: system.Scoped->Access) {
                NInternal::AccessScope scope{.Kind = declaration.Scope.Kind,
                                             .Begin = declaration.Scope.Begin,
                                             .Count = declaration.Scope.Count};
                if (scope.Kind == NInternal::EAccessScope::ENTITY) {
                    scope.Begin = declaration.Scope.Entities.front().Identity.Index;
                } else if (scope.Kind == NInternal::EAccessScope::ENTITY_SET) {
                    for (const auto entity: declaration.Scope.Entities) {
                        scope.Elements.push_back(entity.Identity.Index);
                    }
                }
                invocation.Footprints.push_back({domain(types.at(declaration.Access.Component)),
                                                 std::move(scope),
                                                 declaration.Access.Mode == ESystemAccessMode::WRITE
                                                         ? NInternal::EAccessRequirement::WRITE
                                                         : NInternal::EAccessRequirement::READ});
            }
        } else {
            for (const auto& access: system.Access) {
                invocation.Footprints.push_back({domain(types.at(access.Component)),
                                                 {},
                                                 access.Mode == ESystemAccessMode::WRITE
                                                         ? NInternal::EAccessRequirement::WRITE
                                                         : NInternal::EAccessRequirement::READ});
            }
        }
    }
}

void World::CollectScopedDirty(std::vector<SystemInvocation>& invocations) noexcept {
    try {
        m_changeInputs.clear();
        m_changeInputs.push_back(&m_pendingChanges);
        for (const auto& invocation: invocations) {
            if (invocation.Invoked) {
                m_changeInputs.push_back(&invocation.Changes);
            }
        }
        static_cast<void>(m_changes.PublishEpoch(m_changeInputs));
        m_pendingChanges.Clear();
    } catch (...) {
        m_changes.InvalidateAll();
        m_pendingChanges.AllDomains = true;
    }
    if (invocations.size() != Systems_.size() ||
        !std::ranges::any_of(Systems_, [](const auto& system) { return system.Scoped != nullptr; })) {
        return;
    }
    for (std::size_t index = 0; index < Systems_.size(); ++index) {
        if (!invocations[index].Invoked) {
            continue;
        }
        const auto& system = Systems_[index];
        ScopedDirtyAll_ = ScopedDirtyAll_ || (!system.Scoped && system.Access.empty());
        for (const auto& access: system.Access) {
            if (access.Mode == ESystemAccessMode::WRITE &&
                std::ranges::find(ScopedDirtyTypes_, access.Component) == ScopedDirtyTypes_.end()) {
                ScopedDirtyTypes_.push_back(access.Component);
            }
        }
    }
}

void World::ExecuteSystem(std::size_t index, SystemInvocation& invocation) {
    invocation.SystemIndex = index;
    auto* previous = CurrentSystemInvocation_;
    CurrentSystemInvocation_ = &invocation;
    try {
        invocation.Invoked = true;
        if (Systems_[index].Scoped) {
            NInternal::ScopedWorldAccess::Invoke(*this, *Systems_[index].Scoped, invocation.Batch);
        } else {
            Systems_[index].Callback(*this);
        }
    } catch (...) {
        invocation.Error = std::current_exception();
        for (auto& weak: invocation.QueryLeases) {
            if (const auto lease = weak.lock()) {
                lease->Retire();
            }
        }
        if (invocation.EntityScope) {
            invocation.EntityScope->Active.store(false);
        }
        CurrentSystemInvocation_ = previous;
        throw;
    }
    for (auto& weak: invocation.QueryLeases) {
        if (const auto lease = weak.lock()) {
            lease->Retire();
        }
    }
    if (invocation.EntityScope) {
        invocation.EntityScope->Active.store(false);
    }
    CurrentSystemInvocation_ = previous;
}

void World::DiscardSystemCommands(std::vector<SystemInvocation>& invocations) {
    for (auto& invocation: invocations) {
        RollbackDeferredStructuralCommands(invocation.Commands);
        for (auto& batch: invocation.WorkerBatches) {
            RollbackDeferredStructuralCommands(batch.Commands);
        }
        invocation.WorkerBatches.clear();
        std::scoped_lock lock{DeferredStructuralMutex_};
        ReleaseSystemReservations(invocation);
    }
    std::scoped_lock lock{DeferredStructuralMutex_};
    for (auto iterator = PlannedDeferredEntityReservations_.begin();
         iterator != PlannedDeferredEntityReservations_.end();) {
        if (!iterator->first.has_value()) {
            ++iterator;
            continue;
        }
        for (auto& [producerOrder, reservations]: iterator->second) {
            static_cast<void>(producerOrder);
            ReleaseUnusedDeferredEntityReservationsLocked(reservations, 0);
        }
        iterator = PlannedDeferredEntityReservations_.erase(iterator);
    }
    std::ranges::sort(FreeEntityIndices_);
}

void World::DiscardPublishedCommands() {
    std::vector<std::unique_ptr<IDeferredCommand>> commands;
    std::vector<DeferredCommandBatch> batches;
    {
        std::scoped_lock lock{DeferredStructuralMutex_};
        commands.swap(DeferredStructuralCommands_);
        batches.swap(DeferredStructuralBatches_);
    }
    RollbackDeferredStructuralCommands(commands);
    for (auto& batch: batches) {
        RollbackDeferredStructuralCommands(batch.Commands);
    }
}

void World::PublishSystemCommands(std::vector<SystemInvocation>& invocations) {
    std::scoped_lock lock{DeferredStructuralMutex_};
    if (OutstandingDeferredReservationBufferCount_ != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "ECS deferred reservation buffers must be submitted or discarded before commit");
    }
    std::size_t batchCount = DeferredStructuralBatches_.size();
    for (const auto& invocation: invocations) {
        batchCount += invocation.WorkerBatches.size() + (invocation.Commands.empty() ? 0 : 1);
    }
    DeferredStructuralBatches_.reserve(batchCount);
    for (auto& invocation: invocations) {
        ReleaseUnusedDeferredEntityReservationsLocked(invocation.EntityReservations, invocation.NextEntityReservation);
        if (!invocation.Commands.empty()) {
            AppendDeferredCommandBatch({
                    .Source = DeferredCommandBatch::ESource::SYSTEM,
                    .SystemOrder = *invocation.StructuralOrder,
                    .ProducerOrder = *invocation.StructuralOrder,
                    .Commands = std::move(invocation.Commands),
            });
        }
        for (auto& batch: invocation.WorkerBatches) {
            AppendDeferredCommandBatch(std::move(batch));
        }
        invocation.WorkerBatches.clear();
    }
}

void World::RunSystemsImpl(double deltaTime) {
    ValidateDeltaTime(deltaTime);
    {
        std::scoped_lock lock{DeferredStructuralMutex_};
        std::scoped_lock admissionLock{m_queryAdmissionMutex};
        if (m_activeRanges.load() != 0 || m_structuralWriters != 0 || IsRunningSystems_.exchange(true)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "ECS systems are already running");
        }
        m_queryEpoch.fetch_add(1);
    }
    std::vector<SystemInvocation> invocations;
    try {
        if (ExecutionPoisoned_) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                                  "ECS execution requires recovery after cleanup failure");
        }
        CommitUserInitialization();
        const SystemExecutionGraph graph = BuildSystemExecutionGraph(false);
        invocations.resize(Systems_.size());
        for (const std::size_t index: graph.Order) {
            invocations[index].Owner = this;
            invocations[index].StructuralOrder = Systems_[index].StructuralOrder;
            invocations[index].Id = ++NextSystemInvocationId_;
            invocations[index].DeltaTime = deltaTime;
        }
        ReserveSystemEntities(invocations, graph);
        PrepareScopedInvocations(invocations);
        std::exception_ptr error;
        try {
            for (const std::size_t index: graph.Order) {
                ExecuteSystem(index, invocations[index]);
            }
        } catch (...) {
            error = std::current_exception();
        }
        if (error == nullptr) {
            for (const std::size_t index: graph.Order) {
                if (invocations[index].Error != nullptr) {
                    error = invocations[index].Error;
                    break;
                }
            }
        }
        if (error != nullptr) {
            std::rethrow_exception(error);
        }
        PublishSystemCommands(invocations);
        auto* previous = CommittingWorld_;
        CommittingWorld_ = this;
        try {
            ApplyDeferredStructuralChanges();
        } catch (...) {
            CommittingWorld_ = previous;
            throw;
        }
        CommittingWorld_ = previous;
    } catch (...) {
        CollectScopedDirty(invocations);
        DiscardSystemCommands(invocations);
        IsRunningSystems_ = false;
        throw;
    }
    CollectScopedDirty(invocations);
    IsRunningSystems_ = false;
}

void World::ApplyDeferredStructuralChanges() {
    ApplyDeferredStructuralChanges(false);
}

void World::ApplyDeferredStructuralChanges(bool requireAllBuffers) {
    m_commitRejectedBeforePublication = false;
    if (ExecutionPoisoned_) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "ECS World is poisoned after structural publication failure");
    }
    StructuralWriteGuard structuralGuard{*this};
    if (m_isCommitting.exchange(true)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Structural commit is not reentrant");
    }
    struct CommitGuard {
        std::atomic_bool& Active;
        ~CommitGuard() {
            Active.store(false);
        }
    } commitGuard{m_isCommitting};
    if (IsRunningSystems_ && CommittingWorld_ != this) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "ECS deferred structural changes cannot be explicitly committed during system execution");
    }

    std::vector<std::unique_ptr<IDeferredCommand>> commands;

    {
        std::scoped_lock lock{DeferredStructuralMutex_};
        const auto hasStrict = [](const auto& pending) {
            return std::ranges::any_of(pending, [](const auto& command) { return command->Description.Strict; });
        };
        const bool userCommit = requireAllBuffers || hasStrict(DeferredStructuralCommands_) ||
                                std::ranges::any_of(DeferredStructuralBatches_,
                                                    [&](const auto& batch) { return hasStrict(batch.Commands); });
        if (userCommit && m_activeQueries.load() != 0) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "User commit requires retired Query readers");
        }
        if (OutstandingDeferredReservationBufferCount_ != 0 || (userCommit && m_outstandingDeferredBuffers != 0)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                                  "ECS deferred reservation buffers must be submitted or discarded before commit");
        }
        for (auto& [systemOrder, phase]: PlannedDeferredEntityReservations_) {
            static_cast<void>(systemOrder);
            for (auto& [producerOrder, reservations]: phase) {
                static_cast<void>(producerOrder);
                ReleaseUnusedDeferredEntityReservationsLocked(reservations, 0);
            }
        }
        PlannedDeferredEntityReservations_.clear();
        std::ranges::sort(DeferredStructuralBatches_,
                          [](const DeferredCommandBatch& lhs, const DeferredCommandBatch& rhs) {
                              if (lhs.Source != rhs.Source) {
                                  return lhs.Source < rhs.Source;
                              }
                              if (lhs.SystemOrder != rhs.SystemOrder) {
                                  return lhs.SystemOrder < rhs.SystemOrder;
                              }
                              if (lhs.IsWorker != rhs.IsWorker) {
                                  return lhs.IsWorker < rhs.IsWorker;
                              }
                              if (lhs.ProducerOrder != rhs.ProducerOrder) {
                                  return lhs.ProducerOrder < rhs.ProducerOrder;
                              }

                              return lhs.SubmissionOrder < rhs.SubmissionOrder;
                          });

        std::size_t commandCount = DeferredStructuralCommands_.size();
        for (const auto& batch: DeferredStructuralBatches_) {
            commandCount += batch.Commands.size();
        }
        DeferredStructuralCommands_.reserve(commandCount);
        commands.reserve(commandCount);
        for (auto& batch: DeferredStructuralBatches_) {
            DeferredStructuralCommands_.insert(DeferredStructuralCommands_.end(),
                                               std::make_move_iterator(batch.Commands.begin()),
                                               std::make_move_iterator(batch.Commands.end()));
        }
        DeferredStructuralBatches_.clear();
        commands.swap(DeferredStructuralCommands_);
    }

    const bool strict = std::ranges::any_of(commands, [](const auto& command) { return command->Description.Strict; });
    if (strict) {
        try {
            PreflightStructuralCommands(commands);
        } catch (...) {
            RollbackDeferredStructuralCommands(commands);
            m_commitRejectedBeforePublication = true;
            throw;
        }
    }
    std::size_t nextCommand = 0;

    try {
        for (auto& command: commands) {
            command->Apply(*this);
            ++nextCommand;
        }
    } catch (...) {
        if (strict) {
            // Preflight is non-mutating. Publication may allocate/construct T: after such a failure
            // the partial World is quarantined and can only be torn down, never extracted or run again.
            ExecutionPoisoned_ = true;
            for (std::size_t index = nextCommand + 1; index < commands.size(); ++index) {
                std::scoped_lock lock{DeferredStructuralMutex_};
                ReservedDeferredEntityCount_ -= commands[index]->GetReservedEntityCount();
                commands[index]->RollbackReservation(*this);
            }
            throw;
        }
        {
            std::scoped_lock lock{DeferredStructuralMutex_};
            DeferredStructuralCommands_.insert(
                    DeferredStructuralCommands_.begin(),
                    std::make_move_iterator(commands.begin() + static_cast<std::ptrdiff_t>(nextCommand + 1)),
                    std::make_move_iterator(commands.end()));
            ReservedDeferredEntityCount_ = 0;
            for (const auto& command: DeferredStructuralCommands_) {
                ReservedDeferredEntityCount_ += command->GetReservedEntityCount();
            }
        }
        throw;
    }

    PendingDeferredEntityCreateCount_ = 0;
    PendingDeferredAppendEntities_.clear();
    ReservedDeferredEntityCount_ = 0;
    std::ranges::sort(FreeEntityIndices_);
}

void World::ValidateAlive(Entity entity) const {
    if (!IsAlive(entity)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "ECS entity is not alive");
    }
}

void World::ValidateSystemIndex(std::size_t index) const {
    if (index >= Systems_.size()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "ECS system index is out of range");
    }
}

void World::ValidateUnscopedAccess() const {
    if (ExecutionPoisoned_) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "ECS World is poisoned");
    }
    const auto* invocation = GetCurrentSystemInvocation();
    if (invocation && invocation->Batch) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Scoped systems must access components through views");
    }
}

void World::ValidateStructuralWriteAllowed() const {
    if (ExecutionPoisoned_) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "ECS World is poisoned");
    }
    if (IsRunningSystems_ && CommittingWorld_ != this) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "ECS structural changes during system execution must be deferred");
    }
}

void World::ValidateDeferredStructuralCommandBuffer(const DeferredStructuralCommandBuffer& buffer) const {
    if (buffer.State_ == nullptr || buffer.State_->Owner != this || buffer.State_->OwnerLifetime.expired() ||
        buffer.State_->Submitted) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "ECS deferred command buffer does not belong to world");
    }
}

void World::PushDeferredCommand(std::unique_ptr<IDeferredCommand> command) {
    std::scoped_lock lock{DeferredStructuralMutex_};
    if (IsRunningSystems_) {
        ValidateSystemDeferredCommandCollectionLocked();
        GetCurrentSystemInvocation()->Commands.push_back(std::move(command));
        return;
    }
    DeferredStructuralCommands_.push_back(std::move(command));
}

void World::ValidateSystemDeferredCommandCollectionLocked() const {
    const auto* invocation = GetCurrentSystemInvocation();
    if (invocation == nullptr) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "ECS parallel workers must use producer-local deferred command buffers");
    }
    if (!invocation->StructuralOrder.has_value()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE,
                              "ECS system structural commands require an explicit structural order");
    }
}

void World::PushDeferredCommand(DeferredStructuralCommandBuffer& buffer, std::unique_ptr<IDeferredCommand> command) {
    if (buffer.State_ == nullptr || buffer.State_->Owner == nullptr || buffer.State_->OwnerLifetime.expired() ||
        buffer.State_->Submitted) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT,
                              "ECS deferred command buffer does not belong to world");
    }

    buffer.State_->Commands.push_back(std::move(command));
}

void World::AppendDeferredCommandBatch(DeferredCommandBatch batch) {
    batch.SubmissionOrder = NextDeferredBatchSubmissionOrder_++;
    DeferredStructuralBatches_.push_back(std::move(batch));
}

void World::RollbackDeferredStructuralCommands(std::vector<std::unique_ptr<IDeferredCommand>>& commands) {
    {
        std::scoped_lock lock{DeferredStructuralMutex_};
        for (const auto& command: commands) {
            ReservedDeferredEntityCount_ -= command->GetReservedEntityCount();
            command->RollbackReservation(*this);
        }
    }
    commands.clear();
}

bool World::IsPendingIdentity(Entity entity) const {
    if (FindPendingDeferredAppendGeneration(entity.Index) == entity.Generation) {
        return true;
    }
    return entity.Index < Entities_.size() && !Entities_[entity.Index].Alive &&
           Entities_[entity.Index].Generation == entity.Generation &&
           std::ranges::find(FreeEntityIndices_, entity.Index) == FreeEntityIndices_.end();
}

void World::ValidateUserIdentity(EntityReference entity) const {
    if (ExecutionPoisoned_) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "ECS World is poisoned");
    }
    if (entity.WorldId != m_topology->WorldId || !entity.Identity.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Entity belongs to another World");
    }
    if (!IsAlive(entity.Identity) && !IsPendingIdentity(entity.Identity)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Entity generation is stale");
    }
}

World::EStructuralState World::GetStructuralState(EntityReference entity) const {
    if (m_isCommitting || (IsRunningSystems_ && !GetCurrentSystemInvocation())) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Entity state requires an owner phase");
    }
    std::scoped_lock lock{DeferredStructuralMutex_};
    if (entity.WorldId != m_topology->WorldId || !entity.Identity.IsValid()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Entity belongs to another World");
    }
    if (IsPendingIdentity(entity.Identity)) {
        return EStructuralState::PENDING_CREATE;
    }
    if (!IsAlive(entity.Identity)) {
        return EStructuralState::DESTROYED;
    }
    const auto destroys = [entity](const auto& commands) {
        return std::ranges::any_of(commands, [entity](const auto& command) {
            return command->Description.Kind == ECommandKind::DESTROY &&
                   command->Description.Identity == entity.Identity;
        });
    };
    if (destroys(DeferredStructuralCommands_)) {
        return EStructuralState::PENDING_DESTROY;
    }
    for (const auto& batch: DeferredStructuralBatches_) {
        if (destroys(batch.Commands)) {
            return EStructuralState::PENDING_DESTROY;
        }
    }
    if (const auto* invocation = GetCurrentSystemInvocation()) {
        if (destroys(invocation->Commands)) {
            return EStructuralState::PENDING_DESTROY;
        }
        for (const auto& batch: invocation->WorkerBatches) {
            if (destroys(batch.Commands)) {
                return EStructuralState::PENDING_DESTROY;
            }
        }
    }
    return EStructuralState::ALIVE;
}

void World::CommitUserInitialization() {
    const auto strict = [](const auto& commands) {
        return std::ranges::any_of(commands, [](const auto& command) { return command->Description.Strict; });
    };
    if (!strict(DeferredStructuralCommands_) &&
        !std::ranges::any_of(DeferredStructuralBatches_, [&](const auto& batch) { return strict(batch.Commands); })) {
        return;
    }
    World* previous = CommittingWorld_;
    CommittingWorld_ = this;
    try {
        ApplyDeferredStructuralChanges();
    } catch (...) {
        CommittingWorld_ = previous;
        throw;
    }
    CommittingWorld_ = previous;
}

void World::CommitPending() {
    if (NCommon::TaskSystem::IsCurrentThreadWorker() || IsRunningSystems_ || CommittingWorld_ != nullptr) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "CommitPending requires a quiescent host");
    }
    {
        std::scoped_lock lock{DeferredStructuralMutex_};
        if (m_outstandingDeferredBuffers != 0) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "CommitPending requires retired producer buffers");
        }
    }
    ApplyDeferredStructuralChanges(true);
}

void World::ValidateUserCreateAllowed() const {
    const SystemInvocation* invocation = GetCurrentSystemInvocation();
    if (invocation != nullptr && invocation->Owner == this && Systems_[invocation->SystemIndex].Typed) {
        if (ExecutionPoisoned_ || m_isCommitting ||
            (ActiveSystemRun_ && (ActiveSystemRun_->Cancelled || ActiveSystemRun_->Failed))) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "ECS structural intake is closed");
        }
        return;
    }
    ValidateStructuralWriteAllowed();
    if (NCommon::TaskSystem::IsCurrentThreadWorker()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Worker creates require a producer capability");
    }
    if (m_isCommitting) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Structural publication cannot enqueue commands");
    }
}

EntityReference World::QueueCreateEntity() {
    std::scoped_lock lock{DeferredStructuralMutex_};
    ValidateUserCreateAllowed();
    SystemInvocation* invocation = GetCurrentSystemInvocation();
    const Entity identity = invocation ? ReserveSystemEntityLocked(*invocation)
                                       : ReserveDeferredEntityLocked(DeferredStructuralCommands_);
    GetCreateCommandsLocked().back()->Description.Strict = true;
    return GetEntityReference(identity);
}

EntityReference World::QueueCreateEntity(DeferredStructuralCommandBuffer& buffer) {
    ValidateDeferredStructuralCommandBuffer(buffer);
    std::scoped_lock lock{DeferredStructuralMutex_};
    if (ExecutionPoisoned_ || m_isCommitting ||
        (buffer.State_->Run && (buffer.State_->Run->Cancelled || buffer.State_->Run->Failed))) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Structural intake is closed");
    }
    auto& state = *buffer.State_;
    if (state.NextEntityReservation == state.EntityReservations.size()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Producer has no remaining create reservation");
    }
    const auto& reservation = state.EntityReservations[state.NextEntityReservation];
    auto command = std::make_unique<DeferredCreateEntityCommand>(reservation.Identity, reservation.ReusesFreeSlot);
    command->Description.Strict = true;
    state.Commands.push_back(std::move(command));
    ++state.NextEntityReservation;
    return GetEntityReference(reservation.Identity);
}

void World::ValidateUserBatch(const std::vector<std::unique_ptr<IDeferredCommand>>& commands,
                              const CommandDescription& incoming) {
    for (const auto& command: commands) {
        const auto& previous = command->Description;
        if (previous.Identity != incoming.Identity) {
            continue;
        }
        if (previous.Kind == ECommandKind::DESTROY && incoming.Kind != ECommandKind::DESTROY) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Entity is pending destruction");
        }
        if (previous.Component == incoming.Component &&
            (incoming.Kind == ECommandKind::ADD || incoming.Kind == ECommandKind::REMOVE) &&
            (previous.Kind == ECommandKind::ADD || previous.Kind == ECommandKind::REMOVE)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::ALREADY_EXISTS, "Conflicting component commands in one epoch");
        }
    }
}

void World::QueueUserCommand(EntityReference entity, std::unique_ptr<IDeferredCommand> command) {
    command->Description.Strict = true;
    std::scoped_lock lock{DeferredStructuralMutex_};
    if (m_isCommitting) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Structural publication cannot enqueue commands");
    }
    ValidateUserIdentity(entity);
    if (IsRunningSystems_) {
        ValidateSystemDeferredCommandCollectionLocked();
        if (ActiveSystemRun_ && (ActiveSystemRun_->Cancelled || ActiveSystemRun_->Failed)) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Structural intake is closed");
        }
    } else if (NCommon::TaskSystem::IsCurrentThreadWorker()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Detached worker has no structural capability");
    }
    auto& commands = IsRunningSystems_ ? GetCurrentSystemInvocation()->Commands : DeferredStructuralCommands_;
    ValidateUserBatch(commands, command->Description);
    if (!IsRunningSystems_ && IsAlive(entity.Identity)) {
        const auto& description = command->Description;
        const auto storage = ComponentStorageByType_.find(description.Component);
        bool present = storage != ComponentStorageByType_.end() && storage->second->Contains(entity.Identity.Index);
        if (description.Kind == ECommandKind::ENABLE && description.Component != typeid(void)) {
            // A queued Add on a committed entity may be followed by an enabled change.
            // Reads still see only the committed component; preflight rechecks this order.
            for (const auto& previous: commands) {
                const auto& queued = previous->Description;
                if (queued.Identity == entity.Identity && queued.Component == description.Component) {
                    if (queued.Kind == ECommandKind::ADD) {
                        present = true;
                    } else if (queued.Kind == ECommandKind::REMOVE) {
                        present = false;
                    }
                }
            }
        }
        if (description.Kind == ECommandKind::ADD && present) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::ALREADY_EXISTS, "ECS component already exists");
        }
        if ((description.Kind == ECommandKind::REMOVE ||
             (description.Kind == ECommandKind::ENABLE && description.Component != typeid(void))) &&
            !present) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::NOT_FOUND, "ECS component does not exist");
        }
    }
    commands.push_back(std::move(command));
}

void World::QueueUserCommand(DeferredStructuralCommandBuffer& buffer,
                             EntityReference entity,
                             std::unique_ptr<IDeferredCommand> command) {
    if (!buffer.State_ || !buffer.State_->Owner || buffer.State_->OwnerLifetime.expired() || buffer.State_->Submitted) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Structural producer capability expired");
    }
    World& world = *buffer.State_->Owner;
    command->Description.Strict = true;
    std::scoped_lock lock{world.DeferredStructuralMutex_};
    if (world.m_isCommitting || (buffer.State_->Run && (buffer.State_->Run->Cancelled || buffer.State_->Run->Failed))) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Structural intake is closed");
    }
    world.ValidateUserIdentity(entity);
    ValidateUserBatch(buffer.State_->Commands, command->Description);
    buffer.State_->Commands.push_back(std::move(command));
}

void World::QueueDestroyEntity(EntityReference entity) {
    QueueUserCommand(entity, std::make_unique<DeferredDestroyEntityCommand>(entity.Identity));
}
void World::QueueDestroyEntity(DeferredStructuralCommandBuffer& buffer, EntityReference entity) {
    QueueUserCommand(buffer, entity, std::make_unique<DeferredDestroyEntityCommand>(entity.Identity));
}
void World::QueueReparent(EntityReference child, EntityReference parent, EReparentMode mode) {
    if (parent != EntityReference{} && parent.WorldId != child.WorldId) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Parent belongs to another World");
    }
    QueueUserCommand(child, std::make_unique<DeferredReparentCommand>(child, parent, mode));
}
void World::QueueReparent(DeferredStructuralCommandBuffer& buffer,
                          EntityReference child,
                          EntityReference parent,
                          EReparentMode mode) {
    if (parent != EntityReference{} && parent.WorldId != child.WorldId) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Parent belongs to another World");
    }
    QueueUserCommand(buffer, child, std::make_unique<DeferredReparentCommand>(child, parent, mode));
}
World::DeferredEnabledCommand::DeferredEnabledCommand(Entity entity, std::type_index component, bool enabled) {
    Description = {.Kind = ECommandKind::ENABLE, .Identity = entity, .Component = component, .Enabled = enabled};
}
void World::DeferredEnabledCommand::Apply(World& world) {
    world.m_pendingChanges.AllDomains = true;
    auto& disabled = Description.Component == typeid(void) ? world.m_disabledEntities
                                                           : world.m_disabledComponents[Description.Component];
    if (Description.Enabled) {
        disabled.erase(Description.Identity.Index);
    } else {
        disabled.insert(Description.Identity.Index);
    }
}
void World::QueueSetEnabled(EntityReference entity, bool enabled) {
    QueueUserCommand(entity, std::make_unique<DeferredEnabledCommand>(entity.Identity, typeid(void), enabled));
}
void World::QueueSetEnabled(DeferredStructuralCommandBuffer& buffer, EntityReference entity, bool enabled) {
    QueueUserCommand(buffer, entity, std::make_unique<DeferredEnabledCommand>(entity.Identity, typeid(void), enabled));
}
bool World::IsEntityEnabled(EntityReference entity) const {
    ValidateUnscopedAccess();
    ValidateUserIdentity(entity);
    return IsAlive(entity.Identity) && !m_disabledEntities.contains(entity.Identity.Index);
}
bool World::IsComponentDisabled(Entity entity, std::type_index component) const {
    const auto found = m_disabledComponents.find(component);
    return found != m_disabledComponents.end() && found->second.contains(entity.Index);
}

void World::PreflightStructuralCommands(const std::vector<std::unique_ptr<IDeferredCommand>>& commands) const {
    // This shadow owns metadata only. No T is copied or constructed and no live topology is changed.
    NInternal::TopologyState topology{m_topology->WorldId};
    topology.Nodes = m_topology->Nodes;
    topology.Epoch = m_topology->Epoch;
    using ComponentKey = std::tuple<std::uint32_t, std::uint32_t, std::type_index>;
    struct ComponentState {
        bool Present = false;
        bool Added = false;
        bool Removed = false;
        bool Strict = false;
    };
    std::map<ComponentKey, ComponentState> components;
    std::set<std::pair<std::uint32_t, std::uint32_t>> destroyed;
    for (const auto& command: commands) {
        const auto& description = command->Description;
        const Entity entity = description.Identity;
        const EntityReference reference{topology.WorldId, entity};
        if (description.Kind == ECommandKind::CREATE) {
            if (topology.IsAlive(reference)) {
                GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Duplicate deferred create");
            }
            topology.Prepare(entity.Index);
            topology.Create(entity);
            continue;
        }
        const bool alive = topology.IsAlive(reference);
        if (description.Kind == ECommandKind::DESTROY && destroyed.contains({entity.Index, entity.Generation})) {
            continue;
        }
        if (!alive) {
            if (description.Strict || description.Kind == ECommandKind::REPARENT) {
                GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Structural command targets a stale entity");
            }
            continue;
        }
        if (description.Kind == ECommandKind::DESTROY) {
            destroyed.emplace(entity.Index, entity.Generation);
            topology.Destroy(entity);
        } else if (description.Kind == ECommandKind::REPARENT) {
            topology.Reparent({description.WorldId, entity}, description.Parent, description.ReparentMode);
        } else if (description.Kind == ECommandKind::ADD || description.Kind == ECommandKind::REMOVE ||
                   (description.Kind == ECommandKind::ENABLE && description.Component != typeid(void))) {
            const ComponentKey key{entity.Index, entity.Generation, description.Component};
            auto [found, inserted] = components.try_emplace(key);
            auto& component = found->second;
            if (inserted) {
                const auto storage = ComponentStorageByType_.find(description.Component);
                component.Present = storage != ComponentStorageByType_.end() &&
                                    storage->second->Contains(entity.Index) && IsAlive(entity);
            }
            if (description.Kind == ECommandKind::ADD) {
                if ((description.Strict && component.Present) ||
                    ((description.Strict || component.Strict) && (component.Added || component.Removed))) {
                    GRAPHICS_ENGINE_THROW(NCommon::EError::ALREADY_EXISTS, "Duplicate Add or implicit Replace");
                }
                component.Present = true;
                component.Added = true;
            } else if (description.Kind == ECommandKind::REMOVE) {
                if ((description.Strict || component.Strict) && (component.Added || component.Removed)) {
                    GRAPHICS_ENGINE_THROW(NCommon::EError::ALREADY_EXISTS, "Conflicting component removal");
                }
                if (description.Strict && !component.Present) {
                    GRAPHICS_ENGINE_THROW(NCommon::EError::NOT_FOUND, "Cannot remove missing component");
                }
                component.Present = false;
                component.Removed = true;
            } else if (!component.Present) {
                GRAPHICS_ENGINE_THROW(NCommon::EError::NOT_FOUND, "Cannot enable missing component");
            }
            component.Strict = component.Strict || description.Strict;
        }
    }
}

EntityRef World::GetEntityRef(EntityReference entity) {
    EntityRef result{*this, entity};
    ValidateEntityRefContext(result);
    {
        std::scoped_lock lock{DeferredStructuralMutex_};
        ValidateUserIdentity(entity);
    }
    if (auto* invocation = GetCurrentSystemInvocation()) {
        if (!invocation->EntityScope) {
            invocation->EntityScope = std::make_shared<NInternal::EntityAccessScope>(std::this_thread::get_id());
        }
        result.m_scope = invocation->EntityScope;
        result.m_scopeBound = true;
    }
    return result;
}

void World::ValidateEntityRefContext(const EntityRef& entity) const {
    const auto* invocation = GetCurrentSystemInvocation();
    if (ExecutionPoisoned_ || m_isCommitting || (IsRunningSystems_ && invocation == nullptr) ||
        (invocation == nullptr && std::this_thread::get_id() != m_ownerThread) ||
        (NCommon::TaskSystem::IsCurrentThreadWorker() && invocation == nullptr)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "EntityRef requires an owner phase or active invocation");
    }
    if (entity.m_scopeBound) {
        const auto scope = entity.m_scope.lock();
        if (!scope || !scope->Active.load() || scope->Thread != std::this_thread::get_id() || invocation == nullptr ||
            invocation->EntityScope != scope) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "EntityRef invocation capability has expired");
        }
    }
}

bool World::ResolveEntityRefEnabled(EntityReference entity) const {
    std::scoped_lock lock{DeferredStructuralMutex_};
    ValidateUserIdentity(entity);
    return IsAlive(entity.Identity) && !m_disabledEntities.contains(entity.Identity.Index);
}

std::uint64_t World::CaptureQueryInvocation() const {
    const auto* invocation = GetCurrentSystemInvocation();
    if (ExecutionPoisoned_ || m_isCommitting || (IsRunningSystems_ && invocation == nullptr) ||
        (invocation == nullptr && std::this_thread::get_id() != m_ownerThread) ||
        (NCommon::TaskSystem::IsCurrentThreadWorker() && invocation == nullptr)) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Query requires an owner phase or active invocation");
    }
    return invocation != nullptr ? invocation->Id : 0;
}

double World::GetSystemDeltaTime() const {
    const auto* invocation = GetCurrentSystemInvocation();
    if (invocation == nullptr) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Delta time requires an active system invocation");
    }
    return invocation->DeltaTime;
}

void World::ValidateQueryInvocation(std::uint64_t invocation) const {
    const auto current = CaptureQueryInvocation();
    if (invocation != current) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Query invocation capability has expired");
    }
}

World::QueryLease::QueryLease(World& owner)
    : Owner(&owner)
    , Lifetime(owner.LifetimeToken_) {
    owner.m_activeRanges.fetch_add(1);
    owner.m_activeQueries.fetch_add(1);
}
World::QueryLease::~QueryLease() {
    Retire();
}
void World::QueryLease::Retire() noexcept {
    if (Active.exchange(false) && !Lifetime.expired()) {
        Owner->m_activeQueries.fetch_sub(1);
        Owner->m_activeRanges.fetch_sub(1);
    }
}

std::shared_ptr<World::QueryLease> World::AcquireQueryLease(std::uint64_t invocation, std::uint64_t epoch) const {
    std::scoped_lock lock{DeferredStructuralMutex_};
    std::scoped_lock admissionLock{m_queryAdmissionMutex};
    ValidateQueryInvocation(invocation);
    if (m_structuralWriters != 0) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Query cannot enter structural mutation");
    }
    if (epoch != m_queryEpoch.load()) {
        GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_STATE, "Query crossed a structural/phase boundary");
    }
    auto lease = std::make_shared<QueryLease>(*const_cast<World*>(this));
    if (auto* current = GetCurrentSystemInvocation()) {
        current->QueryLeases.push_back(lease);
    }
    return lease;
}

void World::ValidateQueryType(std::type_index type, bool write) const {
    if (const auto* invocation = GetCurrentSystemInvocation()) {
        const auto& access = Systems_[invocation->SystemIndex].Access;
        if (!std::ranges::any_of(access, [=](const auto& declaration) {
                return declaration.Component == type && (!write || declaration.Mode == ESystemAccessMode::WRITE);
            })) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Query requires declared component access");
        }
    }
}

void* World::ResolveScopedQueryValue(Entity entity, std::type_index type, bool write, bool& scoped) const {
    const auto* invocation = GetCurrentSystemInvocation();
    scoped = invocation && invocation->Batch;
    if (!scoped) {
        return nullptr;
    }
    const auto* entry = invocation->Batch->Find(type, entity, write);
    return entry ? entry->Component : nullptr;
}

EntityRef World::MakeQueryEntityRef(EntityReference entity, bool readOnly) const {
    auto result = const_cast<World*>(this)->GetEntityRef(entity);
    result.m_readOnly = readOnly;
    return result;
}

bool World::ValidateEntityRefComponentAccess(EntityReference entity, std::type_index type, bool write) const {
    {
        std::scoped_lock lock{DeferredStructuralMutex_};
        ValidateUserIdentity(entity);
    }
    const auto* invocation = GetCurrentSystemInvocation();
    if (invocation != nullptr) {
        const auto& system = Systems_[invocation->SystemIndex];
        if (!std::ranges::any_of(system.Access, [type, write](const SystemAccess& access) {
                return access.Component == type && (!write || access.Mode == ESystemAccessMode::WRITE);
            })) {
            GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "Undeclared EntityRef component access");
        }
        if (system.Scoped) {
            const bool allowed = std::ranges::any_of(system.Scoped->Access, [&](const auto& declaration) {
                if (declaration.Access.Component != type ||
                    (write && declaration.Access.Mode != ESystemAccessMode::WRITE)) {
                    return false;
                }
                const auto& scope = declaration.Scope;
                switch (scope.Kind) {
                case NInternal::EAccessScope::ENTITY:
                case NInternal::EAccessScope::ENTITY_SET:
                    return std::ranges::find(scope.Entities, entity) != scope.Entities.end();
                case NInternal::EAccessScope::CHUNK:
                    return entity.Identity.Index >= scope.Begin && entity.Identity.Index - scope.Begin < scope.Count;
                case NInternal::EAccessScope::WHOLE_STORAGE:
                case NInternal::EAccessScope::UNKNOWN:
                    return true;
                case NInternal::EAccessScope::RESOURCE:
                    return false;
                }
                return false;
            });
            if (!allowed) {
                GRAPHICS_ENGINE_THROW(NCommon::EError::INVALID_ARGUMENT, "EntityRef is outside the declared scope");
            }
        }
    }
    return IsAlive(entity.Identity);
}

void World::TrackEntityRefWrite(std::type_index type) {
    const auto* invocation = GetCurrentSystemInvocation();
    if (invocation == nullptr || invocation->Batch == nullptr) {
        TrackComponentAccess(type);
    }
}
} // namespace NEcs
