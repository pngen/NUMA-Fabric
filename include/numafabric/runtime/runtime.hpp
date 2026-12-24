#pragma once
// ============================================================================
// NUMA Fabric - composed runtime facade.
//
// This is the composition root: it owns one backend and wires together the
// topology, memory, affinity, placement, reservation, migration and
// accelerator concerns. The logic lives in the individual managers (no giant
// god object); the Runtime exposes the high-level operations the CLI,
// coordinator, workers, examples and tests drive. Vendor-neutral: it talks to
// the machine only through the Backend interface.
// ============================================================================

#include "numafabric/accelerator/accelerator.hpp"
#include "numafabric/affinity/worker.hpp"
#include "numafabric/backend/backend.hpp"
#include "numafabric/core/enums.hpp"
#include "numafabric/core/ids.hpp"
#include "numafabric/core/provenance.hpp"
#include "numafabric/core/quantities.hpp"
#include "numafabric/memory/memory_manager.hpp"
#include "numafabric/migration/migration.hpp"
#include "numafabric/placement/placement_engine.hpp"
#include "numafabric/reservation/reservation_store.hpp"
#include "numafabric/topology/topology.hpp"

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace numafabric {

class RuntimeError final : public std::exception {
public:
    explicit RuntimeError(std::string m) : message_(std::move(m)) {}
    const char* what() const noexcept override { return message_.c_str(); }
private:
    std::string message_;
};

// Optional behaviour modifiers for executing a placement.
struct ExecuteOptions {
    bool allocate_memory = false;  // also allocate the memory footprint at the node
    bool bind_worker = false;      // also bind the worker (thread affinity)
    bool verify_memory = false;    // write/verify a pattern (real allocation proof)
    Bytes memory_footprint = Bytes::zero();
    MemoryRegionId existing_region = MemoryRegionId::invalid();
};

// Thread-affinity apply + restore helper used by the runtime's in-process path.
class ScopedAffinityApply {
public:
    ScopedAffinityApply(backend::Backend& b, const affinity::AffinitySet& set);
    ~ScopedAffinityApply();
    ScopedAffinityApply(const ScopedAffinityApply&) = delete;
    ScopedAffinityApply& operator=(const ScopedAffinityApply&) = delete;

private:
    backend::Backend& backend_;
    affinity::AffinitySet original_;
    bool applied_ = false;
};

class Runtime {
public:
    explicit Runtime(std::unique_ptr<backend::Backend> backend);
    static std::unique_ptr<Runtime> create_windows();
    static std::unique_ptr<Runtime> create_synthetic(const backend::SyntheticConfig& cfg);
    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    // ---- discovery --------------------------------------------------------
    // Discovers (or revalidates) the physical topology. A topology that differs from the
    // previous one starts a new host generation and makes recorded locality stale.
    topo::HostTopology discover();
    topo::TopologySnapshot snapshot() const;
    // The current topology; the reference is valid until the next discover().
    const topo::HostTopology& topology() const { return topo_; }
    topo::HostTopology topology_copy() const { std::lock_guard<std::mutex> lk(mutex_); return topo_; }
    std::uint64_t host_generation() const { std::lock_guard<std::mutex> lk(mutex_); return topo_.generation.value(); }

    // ---- accelerators -----------------------------------------------------
    std::vector<accel::AcceleratorInfo> refresh_accelerators();
    void register_accelerators(std::vector<accel::AcceleratorInfo> accelerators);
    const std::vector<accel::AcceleratorInfo>& accelerators() const { return accelerators_; }
    const accel::AcceleratorLocality* accelerator_locality(AcceleratorId id) const;

    // ---- memory allocation -----------------------------------------------
    memory::MemoryRegion allocate(memory::MemoryManager::AllocateRequest req);
    void release(MemoryRegionId id);
    memory::MemoryRegion allocate_on_node(Bytes bytes, NumaNodeId node, AllocationKind kind = AllocationKind::Host);
    std::uint64_t allocated_bytes() const;
    std::uint64_t node_allocated(NumaNodeId id) const;

    // ---- placement --------------------------------------------------------
    placement::PlacementDecision plan(const placement::PlacementRequest& req) const;
    // Execute a placement: optionally allocate memory at the selected node and
    // bind/migrate the worker.
    std::string execute(const placement::PlacementDecision& decision,
                        const ExecuteOptions& opts = ExecuteOptions{});

    // ---- reservations -----------------------------------------------------
    reservation::Reservation reserve(reservation::ReserveRequest req);
    void release_reservation(ReservationId id);
    std::uint64_t reserved_bytes() const;
    bool reservations_clean() const;
    std::uint64_t node_reserved(NumaNodeId id) const;

    // ---- workers & binding -----------------------------------------------
    affinity::Worker register_worker(WorkerId id, ProcessId pid);
    affinity::Worker restart_worker(WorkerId id, ProcessId pid);
    // Registers an unknown worker or restarts a known one (fresh boot either way).
    affinity::Worker admit_worker(WorkerId id, ProcessId pid);
    void mark_worker_dead(WorkerId id, WorkerBootId boot);
    const affinity::Worker* worker(WorkerId id) const;
    // A consistent copy of a worker record (taken under the registry lock).
    std::optional<affinity::Worker> worker_snapshot(WorkerId id) const;
    std::vector<affinity::Worker> workers() const;

    struct BindResult {
        BindingId binding_id = BindingId::invalid();
        BindingGeneration generation = BindingGeneration::initial();
        bool applied = false;
    };
    BindResult bind_worker(WorkerId id, WorkerBootId boot, NumaNodeId node, bool apply_affinity);

    // ---- observations -----------------------------------------------------
    // Records the latest observation of a worker (persisted; stale after recovery).
    void observe(WorkerId id, WorkerBootId boot, NumaNodeId node, ProvenanceSource source, bool stale);
    struct Observation {
        ObservationGeneration generation = ObservationGeneration::initial();
        WorkerBootId boot = WorkerBootId::invalid();
        NumaNodeId node = NumaNodeId::invalid();
        ProvenanceSource source = ProvenanceSource::Unknown;
        bool stale = false;
    };
    std::optional<Observation> observation(WorkerId id) const;

    // ---- migration / rebinding -------------------------------------------
    // The actual reallocate+copy+rebind is performed by MemoryManager; the
    // migration attempt (authority + reason + lifecycle) is tracked by the
    // migration manager.
    struct Auth { CoordinatorEpoch epoch; WorkerBootId boot; };
    bool migrate(MemoryRegionId region, NumaNodeId target, WorkerId worker,
                 const Auth& auth, std::string reason);

    // ---- authority --------------------------------------------------------
    void advance_epoch();
    CoordinatorEpoch epoch() const { std::lock_guard<std::mutex> lk(mutex_); return epoch_; }
    std::uint64_t policy_generation() const { std::lock_guard<std::mutex> lk(mutex_); return policy_generation_; }
    void advance_policy_generation();

    // ---- observability ----------------------------------------------------
    std::string summary_text() const;
    std::string summary_json() const;
    std::string explanation_text(const placement::PlacementDecision& d) const;

    // ---- persistence ------------------------------------------------------
    void persist(const std::string& path);
    // Takes over a persisted state completely or not at all. It starts a new coordinator epoch,
    // and placement answers REVALIDATION_REQUIRED until discover() has run again.
    void recover(const std::string& path);

    // ---- accounting -------------------------------------------------------
    bool memory_accounting_clean() const;
    bool fully_clean() const;

    // ---- access -----------------------------------------------------------
    memory::MemoryManager& memory_manager() { return memory_; }
    reservation::ReservationStore& reservations() { return reservations_; }
    affinity::WorkerRegistry& workers_registry() { return registry_; }

private:
    std::unique_ptr<backend::Backend> backend_;
    topo::HostTopology topo_;
    std::vector<accel::AcceleratorInfo> accelerators_;
    memory::MemoryManager memory_;
    affinity::WorkerRegistry registry_;
    reservation::ReservationStore reservations_;
    placement::PlacementEngine engine_;
    migration::MigrationManager migrator_;
    CoordinatorEpoch epoch_ = CoordinatorEpoch::from(1);
    std::uint64_t policy_generation_ = 1;
    std::atomic<std::uint64_t> next_binding_{1};
    std::uint64_t next_observation_ = 1;
    std::map<WorkerId, Observation> observations_;
    HostGeneration host_generation_floor_ = HostGeneration::initial(); // set by recovery
    bool evidence_stale_ = false; // recovered, physical topology not revalidated yet
    // Guards the topology, accelerators, epoch, generations and observations. The managers call
    // back into the runtime under their own locks, so none is called while this is held.
    mutable std::mutex mutex_;

    std::function<Capacity(NumaNodeId)> node_capacity_provider() const;
    placement::PlacementModel build_placement_model(const topo::HostTopology& topo) const;
};

} // namespace numafabric
