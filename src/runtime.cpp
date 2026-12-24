// ============================================================================
// Runtime facade implementation.
// ============================================================================

#include "numafabric/runtime/runtime.hpp"

#include "numafabric/core/digest.hpp"
#include "numafabric/core/freshness.hpp"
#include "numafabric/core/json.hpp"
#include "numafabric/persistence/persistence_store.hpp"

#include <algorithm>
#include <chrono>
#include <sstream>

namespace numafabric {

namespace {
// The declared capacity, or else the measured available memory; nullopt when neither is known.
std::optional<Capacity> known_capacity(const topo::NumaNode& n) {
    if (!n.memory_capacity.is_zero()) return n.memory_capacity;
    if (n.memory_info_available) return Capacity::from(n.free_memory.value());
    return std::nullopt;
}
} // namespace

std::function<Capacity(NumaNodeId)> Runtime::node_capacity_provider() const {
    return [this](NumaNodeId node) -> Capacity {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto* n = topo_.find_node(node);
        return n ? known_capacity(*n).value_or(Capacity::zero()) : Capacity::zero();
    };
}

placement::PlacementModel Runtime::build_placement_model(const topo::HostTopology& topo) const {
    placement::PlacementModel model;
    model.distance = [this](NumaNodeId a, NumaNodeId b) -> LocalityCost {
        return backend_->node_distance(a, b);
    };
    {
        std::lock_guard<std::mutex> lk(mutex_);
        for (const auto& a : accelerators_) model.accelerator_locality[a.id] = a.locality;
    }
    const auto all_res = reservations_.all();
    for (const auto& r : all_res) {
        if (r.active) model.reserved_capacity[r.node] = model.reserved_capacity[r.node] + r.bytes;
    }
    // Facts that are not known stay out of the model.
    for (const auto& n : topo.nodes) {
        const auto allocated = memory_.per_node_allocated(n.id);
        model.allocated_capacity[n.id] = Bytes::from(allocated);
        const auto capacity = known_capacity(n);
        if (capacity) model.node_capacity[n.id] = *capacity;
        if (!n.memory_info_available) continue;
        const auto committed = std::max(allocated, model.reserved_capacity[n.id].value());
        const auto left = capacity->value() > committed ? capacity->value() - committed : 0;
        model.node_free[n.id] = AvailableMemory::from(std::min(n.free_memory.value(), left));
    }
    return model;
}

Runtime::Runtime(std::unique_ptr<backend::Backend> backend)
    : backend_(std::move(backend)),
      memory_(*backend_),
      reservations_(node_capacity_provider(),
                    [this](NumaNodeId node) -> std::optional<std::uint32_t> {
                        std::lock_guard<std::mutex> lk(mutex_);
                        const auto* n = topo_.find_node(node);
                        if (!n) return std::nullopt;
                        return static_cast<std::uint32_t>(n->processor_count());
                    }),
      migrator_(memory_) {}

Runtime::~Runtime() = default;

std::unique_ptr<Runtime> Runtime::create_windows() {
    return std::make_unique<Runtime>(backend::make_windows_backend());
}
std::unique_ptr<Runtime> Runtime::create_synthetic(const backend::SyntheticConfig& cfg) {
    return std::make_unique<Runtime>(backend::make_synthetic_backend(cfg));
}

topo::HostTopology Runtime::discover() {
    auto found = backend_->discover_host();
    topo::HostTopology current;
    bool changed = false;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (topo_.host_id.is_valid()) {
            found.generation = topo_.generation;
            changed = found.semantic_digest().value() != topo_.semantic_digest().value();
            if (changed) found.generation = topo_.generation.next();
        }
        if (found.generation < host_generation_floor_) found.generation = host_generation_floor_;
        topo_ = std::move(found);
        evidence_stale_ = false;
        current = topo_;
    }
    if (changed) memory_.invalidate_locality_stale();
    return current;
}

topo::TopologySnapshot Runtime::snapshot() const {
    topo::TopologySnapshot s;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        s.host = topo_;
    }
    s.digest = s.host.semantic_digest().value();
    s.snapshot_id = SnapshotId::from(1);
    return s;
}

std::vector<accel::AcceleratorInfo> Runtime::refresh_accelerators() {
    auto found = backend_->enumerate_accelerators();
    std::lock_guard<std::mutex> lk(mutex_);
    accelerators_ = std::move(found);
    return accelerators_;
}

void Runtime::register_accelerators(std::vector<accel::AcceleratorInfo> accelerators) {
    std::lock_guard<std::mutex> lk(mutex_);
    // One record per accelerator: registering it again replaces what was known about it.
    for (auto& a : accelerators) {
        const auto it = std::find_if(accelerators_.begin(), accelerators_.end(),
                                     [&](const accel::AcceleratorInfo& known) { return known.id == a.id; });
        if (it == accelerators_.end()) accelerators_.push_back(std::move(a));
        else *it = std::move(a);
    }
}

const accel::AcceleratorLocality* Runtime::accelerator_locality(AcceleratorId id) const {
    for (const auto& a : accelerators_) {
        if (a.id == id) return &a.locality;
    }
    return nullptr;
}

memory::MemoryRegion Runtime::allocate(memory::MemoryManager::AllocateRequest req) {
    return memory_.allocate(req);
}

void Runtime::release(MemoryRegionId id) { memory_.release(id); }

memory::MemoryRegion Runtime::allocate_on_node(Bytes bytes, NumaNodeId node, AllocationKind kind) {
    memory::MemoryManager::AllocateRequest req;
    req.bytes = bytes;
    req.mode = PlacementMode::PreferredNode;
    req.preferred_node = node;
    req.intended_node = node;
    req.kind = kind;
    req.touch = true;
    req.alignment = Alignment::from(64 * 1024);
    return memory_.allocate(req);
}

std::uint64_t Runtime::allocated_bytes() const { return memory_.total_allocated(); }
std::uint64_t Runtime::node_allocated(NumaNodeId id) const { return memory_.per_node_allocated(id); }

placement::PlacementDecision Runtime::plan(const placement::PlacementRequest& req) const {
    topo::HostTopology topo;
    placement::PlacementRequest r = req;
    PolicyGeneration policy;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        topo = topo_;
        policy = PolicyGeneration::from(policy_generation_);
        // Recovered evidence, or a request made under another policy, is not current.
        if (evidence_stale_) r.revalidation_pending = true;
    }
    if (req.policy_generation.is_valid() && req.policy_generation != policy) r.revalidation_pending = true;
    r.policy_generation = policy;
    auto decision = engine_.plan(topo, r, build_placement_model(topo));
    decision.host_generation = topo.generation;
    return decision;
}

std::string Runtime::execute(const placement::PlacementDecision& decision, const ExecuteOptions& opts) {
    switch (decision.kind) {
        case PlacementDecisionKind::Reject:
            return "REJECT: " + decision.reason;
        case PlacementDecisionKind::Defer:
            return "DEFER: " + decision.reason;
        case PlacementDecisionKind::RevalidationRequired:
            return "REVALIDATION_REQUIRED: " + decision.reason;
        default:
            break;
    }
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (evidence_stale_ ||
            (decision.host_generation.is_valid() && decision.host_generation != topo_.generation) ||
            (decision.policy_generation.is_valid() && decision.policy_generation.value() != policy_generation_))
            return "REVALIDATION_REQUIRED: the decision was made under an earlier topology or policy generation";
    }
    std::ostringstream out;
    const auto node = decision.selected_node;
    out << decision.kind << " -> node " << node.value() << " (penalty " << decision.expected_penalty.value() << ")";

    if (opts.allocate_memory) {
        memory::MemoryManager::AllocateRequest areq;
        areq.bytes = opts.memory_footprint;
        areq.mode = PlacementMode::RequiredNode;
        areq.required_node = node;
        areq.preferred_node = node;
        areq.intended_node = node;
        areq.touch = true;
        areq.alignment = Alignment::from(64 * 1024);
        areq.provenance = decision.provenance;
        auto region = memory_.allocate(areq);
        if (region.state == LifecycleState::Failed)
            return "FAILED: node " + node.to_string() + " could not provide the memory (region " + region.id.to_string() + ")";
        if (opts.verify_memory && region.kind != AllocationKind::Synthetic &&
            region.backend_result.ptr_valid && region.backend_result.ptr) {
            auto* p = static_cast<volatile unsigned char*>(region.backend_result.ptr);
            const auto n = static_cast<std::size_t>(region.granted_bytes.value());
            for (std::size_t i = 0; i < n; ++i) p[i] = static_cast<unsigned char>((i * 131) + 17);
            bool ok = true;
            for (std::size_t i = 0; i < n; ++i) {
                if (p[i] != static_cast<unsigned char>((i * 131) + 17)) { ok = false; break; }
                p[i] = 0;
            }
            out << " region=" << region.id.value();
            out << " granted=" << region.granted_bytes.value();
            out << " verify=" << (ok ? "ok" : "FAILED");
        } else {
            out << " region=" << region.id.value() << " kind=" << region.kind;
        }
    }
    if (opts.bind_worker) out << " (binding delegated to bind_worker)";
    return out.str();
}

reservation::Reservation Runtime::reserve(reservation::ReserveRequest req) {
    {
        std::lock_guard<std::mutex> lk(mutex_);
        const auto* n = topo_.find_node(req.node);
        if (!n) throw RuntimeError("cannot reserve on unknown node " + req.node.to_string());
        const auto capacity = known_capacity(*n);
        if (!req.bytes.is_zero() && capacity && capacity->is_zero())
            throw RuntimeError("node " + req.node.to_string() + " has no memory to reserve");
        if (req.accelerator_capacity &&
            std::none_of(accelerators_.begin(), accelerators_.end(),
                         [&](const accel::AcceleratorInfo& a) { return a.id == req.accelerator; }))
            throw RuntimeError("cannot reserve on unknown accelerator " + req.accelerator.to_string());
    }
    return reservations_.reserve(req);
}
void Runtime::release_reservation(ReservationId id) { reservations_.release(id); }
std::uint64_t Runtime::reserved_bytes() const { return reservations_.total_reserved_memory(); }
bool Runtime::reservations_clean() const { return reservations_.accounting_clean(); }
std::uint64_t Runtime::node_reserved(NumaNodeId id) const { return reservations_.node_reserved_memory(id); }

affinity::Worker Runtime::register_worker(WorkerId id, ProcessId pid) { return registry_.register_worker(id, pid, epoch()); }
affinity::Worker Runtime::restart_worker(WorkerId id, ProcessId pid) { return registry_.restart_worker(id, pid, epoch()); }
affinity::Worker Runtime::admit_worker(WorkerId id, ProcessId pid) { return registry_.admit(id, pid, epoch()); }
void Runtime::mark_worker_dead(WorkerId id, WorkerBootId boot) { registry_.mark_dead(id, boot); }
const affinity::Worker* Runtime::worker(WorkerId id) const { return registry_.find(id); }
std::optional<affinity::Worker> Runtime::worker_snapshot(WorkerId id) const { return registry_.snapshot(id); }
std::vector<affinity::Worker> Runtime::workers() const { return registry_.all(); }

Runtime::BindResult Runtime::bind_worker(WorkerId id, WorkerBootId boot, NumaNodeId node, bool apply_affinity) {
    if (!registry_.validate_boot(id, boot)) throw RuntimeError("stale worker boot for binding " + id.to_string());
    const auto topo = topology_copy();
    if (!topo.find_node(node)) throw RuntimeError("cannot bind to unknown node " + node.to_string());

    affinity::AffinitySet set;
    for (const auto& p : topo.processors_) {
        if (p.node == node) set.add_processor(p.group, p.index_in_group.value());
    }
    // An empty set would mean "unrestricted".
    if (set.empty()) throw RuntimeError("cannot bind to node " + node.to_string() + " without processors");
    bool applied = false;
    affinity::AffinitySet original;
    if (apply_affinity) {
        original = backend_->current_thread_affinity();
        applied = backend_->apply_thread_affinity(set);
    }
    BindResult r;
    r.binding_id = BindingId::from(next_binding_.fetch_add(1));
    r.applied = applied;
    // The incarnation is re-checked when the binding is recorded: one superseded meanwhile
    // (worker restarted) must not have its binding land on the new incarnation.
    if (!registry_.commit_binding(id, boot, r.binding_id, node, set, r.generation, applied)) {
        if (applied) backend_->apply_thread_affinity(original);
        throw RuntimeError("stale worker boot for binding " + id.to_string());
    }
    return r;
}

void Runtime::observe(WorkerId id, WorkerBootId boot, NumaNodeId node, ProvenanceSource source, bool stale) {
    if (static_cast<int>(source) < 0 || source > ProvenanceSource::Unknown)
        throw RuntimeError("invalid provenance of an observation");
    Observation seen;
    {
        std::lock_guard<std::mutex> lk(mutex_);
        if (!topo_.find_node(node)) throw RuntimeError("observation of unknown node " + node.to_string());
        seen = Observation{ObservationGeneration::from(next_observation_++), boot, node, source, stale};
    }
    if (!registry_.record_observation(id, boot, seen.generation))
        throw RuntimeError("stale worker boot for observation " + id.to_string());
    std::lock_guard<std::mutex> lk(mutex_);
    auto& latest = observations_[id];
    if (latest.generation < seen.generation) latest = seen;
}

std::optional<Runtime::Observation> Runtime::observation(WorkerId id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    const auto it = observations_.find(id);
    if (it == observations_.end()) return std::nullopt;
    return it->second;
}

bool Runtime::migrate(MemoryRegionId region, NumaNodeId target, WorkerId worker,
                      const Auth& auth, std::string reason) {
    if (auth.epoch != epoch()) throw RuntimeError("stale coordinator epoch for migration");
    if (!registry_.validate_boot(worker, auth.boot)) throw RuntimeError("stale boot for migration");
    if (!topology_copy().find_node(target)) throw RuntimeError("cannot migrate to unknown node " + target.to_string());
    migration::MigrateRequest mreq;
    mreq.worker = worker;
    mreq.worker_boot = auth.boot;
    mreq.epoch = auth.epoch;
    mreq.memory_region = region;
    mreq.target_node = target;
    mreq.source_node = NumaNodeId::invalid();
    mreq.reason = std::move(reason);
    mreq.copy_data = true;
    auto attempt = migrator_.begin(mreq);
    const auto authorized = [&] { return registry_.validate_boot(worker, auth.boot) && epoch() == auth.epoch; };
    migrator_.execute(attempt, authorized);
    const auto* m = migrator_.get(attempt);
    const bool committed = m && m->committed;
    if (!committed && !authorized()) throw RuntimeError("the authority for the migration ended while it ran");
    return committed;
}

void Runtime::advance_epoch() {
    std::lock_guard<std::mutex> lk(mutex_);
    epoch_ = epoch_.next();
}
void Runtime::advance_policy_generation() {
    std::lock_guard<std::mutex> lk(mutex_);
    ++policy_generation_;
}

std::string Runtime::summary_text() const {
    std::ostringstream os;
    const auto topo = topology_copy();
    os << "NUMA Fabric (version 1.0.0)\n";
    os << "backend: " << backend_->kind_name() << "\n";
    os << "host id: " << topo.host_id.value() << " generation: " << topo.generation.value() << "\n";
    os << "NUMA nodes: " << topo.numa_node_count() << " (single=" << (topo.is_single_node() ? "yes" : "no") << ")\n";
    os << "processor groups: " << topo.groups.size() << "\n";
    os << "processors: " << topo.processor_count() << "\n";
    os << "page size: " << topo.system_page_size.value() << "\n";
    os << "allocation granularity: " << topo.allocation_granularity.value() << "\n";
    for (const auto& n : topo.nodes) {
        os << "  node " << n.id.value() << ": processors=" << n.processor_count()
           << " capacity=" << n.memory_capacity.value();
        if (n.memory_info_available) os << " free=" << n.free_memory.value();
        os << " provenance=" << n.provenance.source << "\n";
    }
    os << "allocated bytes: " << memory_.total_allocated() << "\n";
    os << "reserved bytes: " << reservations_.total_reserved_memory() << "\n";
    os << "workers: " << registry_.live_count() << "\n";
    os << "epoch: " << epoch().value() << " policy gen: " << policy_generation() << "\n";
    os << "digest: " << topo.semantic_digest().hex() << "\n";
    return os.str();
}

std::string Runtime::summary_json() const {
    Json j = Json::object();
    const auto topo = topology_copy();
    j.object_ref()["backend"] = Json(backend_->kind_name());
    j.object_ref()["host_id"] = Json(topo.host_id.value());
    j.object_ref()["host_generation"] = Json(topo.generation.value());
    j.object_ref()["numa_nodes"] = Json(static_cast<std::uint64_t>(topo.numa_node_count()));
    j.object_ref()["processor_groups"] = Json(static_cast<std::uint64_t>(topo.groups.size()));
    j.object_ref()["processors"] = Json(static_cast<std::uint64_t>(topo.processor_count()));
    j.object_ref()["allocated_bytes"] = Json(memory_.total_allocated());
    j.object_ref()["reserved_bytes"] = Json(reservations_.total_reserved_memory());
    j.object_ref()["workers"] = Json(static_cast<std::uint64_t>(registry_.live_count()));
    j.object_ref()["epoch"] = Json(epoch().value());
    j.object_ref()["policy_generation"] = Json(policy_generation());
    j.object_ref()["digest"] = Json(topo.semantic_digest().hex());
    Json nodes = Json::array();
    for (const auto& n : topo.nodes) {
        Json nj = Json::object();
        nj.object_ref()["id"] = Json(n.id.value());
        nj.object_ref()["processors"] = Json(static_cast<std::uint64_t>(n.processor_count()));
        nj.object_ref()["capacity"] = Json(n.memory_capacity.value());
        nj.object_ref()["provenance"] = Json(std::string(numafabric::to_string(n.provenance.source)));
        nodes.array_ref().push_back(nj);
    }
    j.object_ref()["nodes"] = nodes;
    return Json::parse(j.dump()).dump(true);
}

std::string Runtime::explanation_text(const placement::PlacementDecision& d) const {
    std::ostringstream os;
    os << "Decision: " << d.kind << "\n";
    os << "Selected node: " << d.selected_node.value() << "\n";
    os << "Locality class: " << d.expected_locality_class << "\n";
    os << "Expected penalty: " << d.expected_penalty.value() << "\n";
    os << "Binding constraint: " << d.binding_constraint << "\n";
    os << "Reason: " << d.reason << "\n";
    os << "Would change: " << d.would_change << "\n";
    os << "Provenance: " << d.provenance.source << "\n";
    os << "Eligible alternatives: ";
    for (const auto& n : d.eligible_alternatives) os << n.value() << " ";
    os << "\nRanked candidates:\n";
    for (const auto& c : d.ranked_candidates) {
        os << "  node " << c.node.value() << " total=" << c.total.value() << " [";
        bool first = true;
        for (const auto& [k, v] : c.components) {
            if (!first) os << ", ";
            os << k << "=" << v.value();
            first = false;
        }
        os << "]\n";
    }
    os << "Eliminated:\n";
    for (const auto& e : d.eliminated_candidates) os << "  " << e << "\n";
    return os.str();
}

void Runtime::persist(const std::string& path) {
    persist::PersistedState state;
    for (const auto& w : registry_.all()) {
        persist::PersistedWorker pw;
        pw.id = w.id; pw.boot = w.boot_id; pw.incarnation = w.incarnation; pw.alive = w.alive;
        pw.node = w.node; pw.placement_generation = w.placement_generation;
        pw.binding_generation = w.binding_generation; pw.policy_generation = w.policy_generation;
        pw.live_generation = w.last_observation_generation.value();
        state.workers.push_back(pw);
    }
    for (const auto& r : reservations_.active(state.last_reservation_id, state.reservation_generation)) {
        persist::PersistedReservation pr;
        pr.id = r.id; pr.node = r.node; pr.bytes = r.bytes.value(); pr.cpu_slots = r.cpu_slots;
        pr.accelerator = r.accelerator; pr.accelerator_capacity = r.accelerator_capacity;
        pr.generation = r.generation; pr.active = r.active;
        pr.worker = r.worker; pr.owner = r.owner;
        state.reservations.push_back(pr);
    }
    {
        // Read last: the persisted epoch is never older than the workers persisted with it.
        std::lock_guard<std::mutex> lk(mutex_);
        state.coordinator_epoch = epoch_.value();
        state.host_generation = topo_.generation.value();
        state.policy_generation = policy_generation_;
        for (const auto& [id, o] : observations_) {
            persist::PersistedObservation po;
            po.id = ObservationId::from(o.generation.value()); po.generation = o.generation;
            po.worker = id; po.boot = o.boot; po.node = o.node; po.source = o.source; po.stale = o.stale;
            state.observations.push_back(po);
        }
    }
    persist::save(state, path);
}

void Runtime::recover(const std::string& path) {
    const auto state = persist::load(path);
    const auto topo = topology_copy();
    const auto known_node = [&](NumaNodeId node) { return !topo.host_id.is_valid() || topo.find_node(node); };

    // Everything that can fail comes first, so a refused recovery changes nothing.
    if (state.coordinator_epoch == 0 || state.policy_generation == 0)
        throw RuntimeError("persisted state carries an invalid generation");
    const auto next_epoch = std::max(epoch().value(), CoordinatorEpoch::from(state.coordinator_epoch).value());
    const auto epoch_after = CoordinatorEpoch::from(next_epoch).next();
    const auto host_after = HostGeneration::from(state.host_generation).next();
    std::uint64_t observed = 0;
    for (const auto& pw : state.workers) {
        if (!pw.boot.is_valid()) throw RuntimeError("persisted worker " + pw.id.to_string() + " has no boot id");
        const auto live = registry_.snapshot(pw.id);
        if (live && live->alive) throw RuntimeError("worker " + pw.id.to_string() + " is live in this runtime");
        observed = std::max(observed, pw.live_generation);
    }
    for (const auto& po : state.observations) observed = std::max(observed, po.generation.value());
    std::vector<reservation::Reservation> reservations;
    for (const auto& pr : state.reservations) {
        if (!pr.active) continue;
        if (!known_node(pr.node))
            throw RuntimeError("persisted reservation " + pr.id.to_string() + " names unknown node " + pr.node.to_string());
        reservation::Reservation r;
        r.id = pr.id; r.node = pr.node; r.bytes = Bytes::from(pr.bytes); r.cpu_slots = pr.cpu_slots;
        r.accelerator = pr.accelerator; r.accelerator_capacity = pr.accelerator_capacity;
        r.generation = pr.generation; r.active = true;
        r.worker = pr.worker; r.owner = pr.owner;
        reservations.push_back(r);
    }
    reservations_.restore_all(reservations, state.last_reservation_id, state.reservation_generation);

    for (const auto& pw : state.workers) {
        affinity::Worker w;
        w.id = pw.id;
        w.boot_id = pw.boot;
        w.incarnation = pw.incarnation;
        w.node = pw.node;
        w.placement_generation = pw.placement_generation;
        w.binding_generation = pw.binding_generation;
        w.policy_generation = pw.policy_generation;
        w.last_observation_generation = ObservationGeneration::from(pw.live_generation);
        // A recovered incarnation is not live: its boot carries no authority in this process
        // until the worker registers again (and is issued a fresh boot).
        w.alive = false;
        registry_.restore(w);
    }
    // Boots issued after the state was saved are not in it. Starting at the current time keeps
    // new boots clear of them.
    registry_.raise_boot_floor(static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count()));
    {
        std::lock_guard<std::mutex> lk(mutex_);
        epoch_ = epoch_after;
        policy_generation_ = std::max(policy_generation_, state.policy_generation);
        next_observation_ = std::max(next_observation_, observed + 1);
        for (const auto& po : state.observations)
            observations_[po.worker] = Observation{po.generation, po.boot, po.node, po.source, true};
        if (host_generation_floor_ < host_after) host_generation_floor_ = host_after;
        if (topo_.host_id.is_valid() && topo_.generation < host_generation_floor_) topo_.generation = host_generation_floor_;
        evidence_stale_ = true;
    }
    memory_.invalidate_locality_stale();
}

bool Runtime::memory_accounting_clean() const { return memory_.accounting_clean(); }
bool Runtime::fully_clean() const { return memory_.accounting_clean() && reservations_.accounting_clean(); }

ScopedAffinityApply::ScopedAffinityApply(backend::Backend& b, const affinity::AffinitySet& set)
    : backend_(b), original_(b.current_thread_affinity()) {
    applied_ = backend_.apply_thread_affinity(set);
}
ScopedAffinityApply::~ScopedAffinityApply() {
    if (applied_) backend_.apply_thread_affinity(original_);
}

} // namespace numafabric
