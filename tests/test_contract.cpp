// ============================================================================
// Contract tests: admission limits, placement constraints, migration and
// binding authority, recovery, and the coordinator's connections.
//
// Runs every case, or one with `--only <case>`.
// ============================================================================

#include "test_util.hpp"

#include "numafabric/numafabric.hpp"

#include <winsock2.h>
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

using namespace numafabric;

namespace {

constexpr std::uint64_t kMi = 1024ull * 1024ull;
const NumaNodeId kNode1 = NumaNodeId::from(1);
const NumaNodeId kNode2 = NumaNodeId::from(2);

backend::SyntheticConfig two_nodes(std::uint64_t capacity = 64 * kMi) {
    backend::SyntheticConfig c;
    c.node_count = 2;
    c.processors_per_node = 4;
    c.node_capacities = {Capacity::from(capacity), Capacity::from(capacity)};
    return c;
}

std::unique_ptr<Runtime> make_runtime(const backend::SyntheticConfig& c = two_nodes()) {
    auto rt = Runtime::create_synthetic(c);
    rt->discover();
    rt->refresh_accelerators();
    return rt;
}

std::unique_ptr<coord::Coordinator> make_coordinator() {
    auto c = std::make_unique<coord::Coordinator>(backend::make_synthetic_backend(two_nodes()));
    c->runtime().discover();
    return c;
}

std::string temp_path(const char* tag) {
    return "nf_contract_" + std::to_string(GetCurrentProcessId()) + "_" + tag + ".state";
}

reservation::ReserveRequest claim(NumaNodeId node, std::uint64_t bytes, std::uint32_t slots = 0) {
    reservation::ReserveRequest r;
    r.node = node;
    r.bytes = Bytes::from(bytes);
    r.cpu_slots = slots;
    return r;
}

placement::PlacementRequest footprint(std::uint64_t bytes) {
    placement::PlacementRequest p;
    p.memory_footprint = Bytes::from(bytes);
    return p;
}

// Forwards to a synthetic backend, with hooks and call counts.
class HookBackend final : public backend::Backend {
public:
    HookBackend() : inner_(backend::make_synthetic_backend(two_nodes())) {}
    std::function<void()> on_allocate;                     // runs once inside allocate()
    std::function<void(topo::HostTopology&)> on_discover;  // edits every discovered topology
    std::atomic<int> affinity_calls{0};

    backend::BackendKind kind() const noexcept override { return inner_->kind(); }
    std::string kind_name() const override { return inner_->kind_name(); }
    std::string describe() const override { return inner_->describe(); }
    topo::HostTopology discover_host() override {
        auto t = inner_->discover_host();
        if (on_discover) on_discover(t);
        return t;
    }
    backend::AllocationResult allocate(const backend::AllocationSpec& spec) override {
        auto r = inner_->allocate(spec);
        if (on_allocate) { auto f = std::move(on_allocate); on_allocate = nullptr; f(); }
        return r;
    }
    void free(const backend::AllocationResult& a) override { inner_->free(a); }
    std::optional<NumaNodeId> probe_allocation_node(const backend::AllocationResult& a) override { return inner_->probe_allocation_node(a); }
    affinity::AffinitySet current_thread_affinity() override { return inner_->current_thread_affinity(); }
    bool apply_thread_affinity(const affinity::AffinitySet& set) override { ++affinity_calls; return inner_->apply_thread_affinity(set); }
    std::vector<accel::AcceleratorInfo> enumerate_accelerators() override { return inner_->enumerate_accelerators(); }

private:
    std::unique_ptr<backend::Backend> inner_;
};

// ---- frames ----------------------------------------------------------------
protocol::Frame call(coord::Coordinator& c, std::uint64_t conn, protocol::MsgType t, const protocol::WireWriter& w) {
    protocol::Frame f;
    f.type = static_cast<std::uint16_t>(t);
    f.payload = w.data();
    const auto bytes = c.handle_frame(conn, f);
    protocol::FrameStreamDecoder dec;
    return dec.push(bytes.data(), bytes.size()).value_or(protocol::Frame{});
}
bool is_type(const protocol::Frame& f, protocol::MsgType t) { return f.type == static_cast<std::uint16_t>(t); }

protocol::WireWriter fields(std::initializer_list<std::uint64_t> values) {
    protocol::WireWriter w;
    for (const auto v : values) w.u64(v);
    return w;
}
WorkerBootId enroll(coord::Coordinator& c, std::uint64_t conn, std::uint64_t id) {
    const auto r = call(c, conn, protocol::MsgType::Register, fields({id, 1000 + id}));
    return WorkerBootId::from(protocol::WireReader(r.payload).u64());
}
protocol::WireWriter reserve_frame(std::uint64_t id, WorkerBootId boot) {
    auto w = fields({id, boot.value(), 1, kMi});
    w.u32(1); w.u64(0); w.u8(0);
    return w;
}
protocol::WireWriter placement_frame(std::uint64_t id, WorkerBootId boot, std::uint64_t epoch) {
    auto w = fields({id, boot.value(), epoch, kMi, 0, 0});
    w.u8(0); w.u8(0); w.u64(0); w.u32(0); w.u8(1); w.u8(0);
    return w;
}
protocol::WireWriter observe_frame(std::uint64_t id, WorkerBootId boot, std::uint64_t node, std::uint8_t source) {
    auto w = fields({id, boot.value(), node});
    w.u8(source); w.u8(0);
    return w;
}

template <typename F>
bool eventually(F&& done) {
    for (int i = 0; i < 300; ++i) {
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

// ---- reservations ----------------------------------------------------------
void reservation_sums_never_wrap() {
    auto rt = make_runtime();
    (void)rt->reserve(claim(kNode1, kMi));
    CHECK_THROWS(rt->reserve(claim(kNode1, UINT64_MAX)));
    CHECK(rt->node_reserved(kNode1) == kMi);
    CHECK(!rt->reservations().has_capacity(kNode1, Bytes::from(UINT64_MAX)));
}

void execution_slots_are_limited() {
    auto rt = make_runtime();
    const auto a = rt->reserve(claim(kNode1, 0, 3));
    CHECK_THROWS(rt->reserve(claim(kNode1, kMi, 2)));
    CHECK(rt->reserved_bytes() == 0);
    (void)rt->reserve(claim(kNode1, 0, 1));
    (void)rt->reserve(claim(kNode2, 0, 4));
    rt->release_reservation(a.id);
    (void)rt->reserve(claim(kNode1, 0, 3));
}

void unknown_resources_are_refused() {
    auto rt = make_runtime();
    CHECK_THROWS(rt->reserve(claim(NumaNodeId::from(9), kMi)));
    auto r = claim(kNode1, kMi);
    r.accelerator_capacity = true;
    CHECK_THROWS(rt->reserve(r)); // names no accelerator
    r.accelerator = AcceleratorId::from(7);
    CHECK_THROWS(rt->reserve(r)); // names one that is not there
    CHECK(rt->reservations_clean());
}

void memoryless_node_holds_no_memory() {
    auto c = two_nodes();
    c.node_capacities[0] = Capacity::zero();
    auto rt = make_runtime(c);
    CHECK_THROWS(rt->reserve(claim(kNode1, kMi)));
    (void)rt->reserve(claim(kNode1, 0, 1)); // its processors are usable
    CHECK(rt->plan(footprint(kMi)).selected_node == kNode2);
}

// ---- placement -------------------------------------------------------------
void impossible_footprint_is_not_placed() {
    auto rt = make_runtime();
    (void)rt->reserve(claim(kNode1, kMi));
    (void)rt->reserve(claim(kNode2, kMi));
    CHECK(!rt->plan(footprint(UINT64_MAX)).is_placement());
}

void placement_counts_allocated_memory() {
    auto rt = make_runtime();
    const auto region = rt->allocate_on_node(Bytes::from(60 * kMi), kNode1);
    CHECK(rt->plan(footprint(16 * kMi)).selected_node == kNode2);
    rt->release(region.id);
    CHECK(rt->plan(footprint(16 * kMi)).selected_node == kNode1);
    // Memory allocated within a reservation is not counted twice.
    (void)rt->reserve(claim(kNode1, 40 * kMi));
    (void)rt->allocate_on_node(Bytes::from(40 * kMi), kNode1);
    auto p = footprint(20 * kMi);
    p.has_required_node = true;
    p.required_node = kNode1;
    CHECK(rt->plan(p).is_placement());
    p.memory_footprint = Bytes::from(25 * kMi);
    CHECK(!rt->plan(p).is_placement());
}

void required_node_outweighs_a_preference() {
    auto rt = make_runtime();
    auto p = footprint(kMi);
    p.has_required_node = true;
    p.required_node = kNode1;
    p.preferred_node = kNode2;
    const auto d = rt->plan(p);
    CHECK(d.is_placement());
    CHECK(d.selected_node == kNode1);
    CHECK(d.binding_constraint == "required_node");
}

void accelerator_requirement_is_not_dropped() {
    auto rt = make_runtime();
    auto p = footprint(kMi);
    p.require_accelerator_locality = true;
    CHECK(rt->plan(p).kind == PlacementDecisionKind::Reject);
}

void bound_worker_on_the_best_node_stays() {
    auto rt = make_runtime();
    (void)rt->reserve(claim(kNode2, 64 * kMi));
    auto p = footprint(kMi);
    p.preferred_node = kNode2;
    p.current_node = kNode1;
    p.worker_already_bound = true;
    const auto d = rt->plan(p);
    CHECK(d.selected_node == kNode1);
    CHECK(d.is_placement());
}

void capacity_shortage_defers() {
    auto owned = std::make_unique<HookBackend>();
    auto* hook = owned.get();
    // Node 1 has too few processors, node 2 has too little memory left.
    hook->on_discover = [](topo::HostTopology& t) {
        for (auto& pr : t.processors_) { if (pr.id.value() >= 2) pr.node = kNode2; }
        t.sort_canonical();
    };
    Runtime rt(std::move(owned));
    rt.discover();
    (void)rt.reserve(claim(kNode2, 64 * kMi));
    auto p = footprint(kMi);
    p.required_cpu_count = 3;
    const auto d = rt.plan(p);
    CHECK(d.kind == PlacementDecisionKind::Defer);
    CHECK(d.binding_constraint == "capacity");
}

void locality_is_not_invented() {
    auto rt = make_runtime();
    CHECK(rt->plan(footprint(kMi)).expected_locality_class == LocalityClass::Unknown);
    auto p = footprint(kMi);
    p.preferred_node = kNode2;
    CHECK(rt->plan(p).expected_locality_class == LocalityClass::SameNumaNode);
    p.preferred_accelerator = AcceleratorId::from(42); // not registered
    CHECK(rt->plan(p).expected_locality_class == LocalityClass::Unknown);
}

void configured_distances_decide() {
    backend::SyntheticConfig c;
    c.node_count = 3;
    c.processors_per_node = 4;
    const auto d = [](std::uint64_t v) { return LocalityCost::from(v); };
    c.distances = {{d(0), d(300), d(10)}, {d(300), d(0), d(300)}, {d(10), d(300), d(0)}};
    c.node_capacities = {Capacity::from(kMi), Capacity::from(64 * kMi), Capacity::from(64 * kMi)};
    auto rt = make_runtime(c);
    auto p = footprint(8 * kMi); // does not fit on node 1, where the worker is
    p.current_node = kNode1;
    CHECK(rt->plan(p).selected_node == NumaNodeId::from(3));
    CHECK(c.distance(NumaNodeId::invalid(), kNode1).value() == 100);
}

void accelerator_is_registered_once() {
    auto c = two_nodes();
    c.accelerators.push_back({LocalityClass::SameNumaNode, kNode1});
    auto rt = make_runtime(c);
    auto known = rt->accelerators();
    known[0].locality.local_node = kNode2;
    rt->register_accelerators(known);
    CHECK(rt->accelerators().size() == 1);
    const auto* loc = rt->accelerator_locality(AcceleratorId::from(1));
    CHECK(loc && loc->local_node == kNode2);
    CHECK(loc && loc->provenance.source == ProvenanceSource::Synthetic);
}

// ---- memory ----------------------------------------------------------------
void interleaved_memory_is_accounted_per_node() {
    auto rt = make_runtime();
    const auto other = rt->allocate_on_node(Bytes::from(10 * kMi), kNode1);
    memory::MemoryManager::AllocateRequest req;
    req.mode = PlacementMode::Interleaved;
    req.bytes = Bytes::from(40 * kMi);
    const auto region = rt->allocate(req);
    CHECK(region.state == LifecycleState::Active);
    CHECK(rt->node_allocated(kNode1) == 30 * kMi);
    CHECK(rt->node_allocated(kNode2) == 20 * kMi);
    CHECK(!region.actual_node.is_valid());
    req.bytes = Bytes::from(100 * kMi); // node 1 has 34 MiB left
    CHECK(rt->allocate(req).state == LifecycleState::Failed);
    rt->release(region.id);
    // The model has exactly the released bytes back: 54 MiB on node 1, 64 on node 2.
    CHECK(rt->allocate_on_node(Bytes::from(64 * kMi), kNode2).actual_node == kNode2);
    CHECK(rt->allocate_on_node(Bytes::from(55 * kMi), kNode1).state == LifecycleState::Failed);
    rt->release(other.id);
}

void unknown_node_provides_no_memory() {
    backend::SyntheticConfig c; // default capacities
    c.node_count = 2;
    auto rt = make_runtime(c);
    CHECK(rt->allocate_on_node(Bytes::from(kMi), NumaNodeId::from(9)).state == LifecycleState::Failed);
    const auto w = rt->register_worker(WorkerId::from(1), ProcessId::from(1));
    const auto region = rt->allocate_on_node(Bytes::from(kMi), kNode1);
    bool moved = false;
    try { moved = rt->migrate(region.id, NumaNodeId::from(9), w.id, {rt->epoch(), w.boot_id}, "test"); } catch (const std::exception&) {}
    CHECK(!moved);
    CHECK(rt->node_allocated(kNode1) == kMi);
    CHECK_THROWS(backend::make_synthetic_backend([] { backend::SyntheticConfig z; z.node_count = 0; return z; }()));
}

void memory_without_a_known_node_is_counted() {
    auto rt = Runtime::create_windows();
    rt->discover();
    memory::MemoryManager::AllocateRequest req;
    req.bytes = Bytes::from(kMi);
    const auto region = rt->allocate(req);
    CHECK(region.state == LifecycleState::Active);
    CHECK(region.provenance.source == ProvenanceSource::Derived);
    CHECK(rt->allocated_bytes() == kMi);
    rt->release(region.id);
    CHECK(rt->allocated_bytes() == 0);
    CHECK(rt->memory_accounting_clean());
    req.mode = PlacementMode::Interleaved; // never silently something else
    CHECK(rt->allocate(req).state == LifecycleState::Failed);
}

void alignment_is_honoured() {
    auto rt = Runtime::create_windows();
    rt->discover();
    std::vector<memory::MemoryRegion> regions;
    for (int i = 0; i < 8; ++i) {
        memory::MemoryManager::AllocateRequest req;
        req.bytes = Bytes::from(100 * 1024);
        req.alignment = Alignment::from(4 * kMi);
        regions.push_back(rt->allocate(req));
        CHECK(regions.back().state == LifecycleState::Active);
        CHECK(reinterpret_cast<std::uintptr_t>(regions.back().backend_result.ptr) % (4 * kMi) == 0);
    }
    for (const auto& r : regions) rt->release(r.id);
    MEMORY_BASIC_INFORMATION info{};
    CHECK(VirtualQuery(regions[0].backend_result.ptr, &info, sizeof(info)) != 0 && info.State == MEM_FREE);
}

void windows_reports_free_memory_of_each_node() {
    auto rt = Runtime::create_windows();
    rt->discover();
    for (const auto& n : rt->topology().nodes) {
        CHECK(n.memory_info_available);
        CHECK(n.free_memory.value() > 0);
    }
}

void failed_allocation_is_reported() {
    auto rt = make_runtime();
    const auto d = rt->plan(footprint(40 * kMi));
    CHECK(d.selected_node == kNode1);
    (void)rt->allocate_on_node(Bytes::from(40 * kMi), kNode1);
    ExecuteOptions o;
    o.allocate_memory = true;
    o.memory_footprint = Bytes::from(40 * kMi);
    CHECK(rt->execute(d, o).rfind("FAILED", 0) == 0);
}

// ---- authority -------------------------------------------------------------
void migration_needs_the_current_epoch() {
    auto rt = make_runtime();
    const auto w = rt->register_worker(WorkerId::from(1), ProcessId::from(1));
    const auto region = rt->allocate_on_node(Bytes::from(kMi), kNode1);
    const Runtime::Auth old{rt->epoch(), w.boot_id};
    rt->advance_epoch();
    CHECK_THROWS(rt->migrate(region.id, kNode2, w.id, old, "stale"));
    CHECK(rt->node_allocated(kNode1) == kMi);
}

void superseded_migration_is_not_committed() {
    auto owned = std::make_unique<HookBackend>();
    auto* hook = owned.get();
    Runtime rt(std::move(owned));
    rt.discover();
    const auto w = rt.register_worker(WorkerId::from(1), ProcessId::from(1));
    const auto region = rt.allocate_on_node(Bytes::from(kMi), kNode1);
    hook->on_allocate = [&] { rt.restart_worker(WorkerId::from(1), ProcessId::from(2)); };
    CHECK_THROWS(rt.migrate(region.id, kNode2, w.id, {rt.epoch(), w.boot_id}, "superseded"));
    CHECK(rt.node_allocated(kNode1) == kMi);
    CHECK(rt.node_allocated(kNode2) == 0);
    rt.release(region.id);
    CHECK(rt.memory_accounting_clean());
}

void region_migrates_again_but_only_for_its_worker() {
    auto rt = make_runtime();
    const auto w = rt->register_worker(WorkerId::from(1), ProcessId::from(1));
    const auto other = rt->register_worker(WorkerId::from(2), ProcessId::from(2));
    memory::MemoryManager::AllocateRequest req;
    req.bytes = Bytes::from(kMi);
    req.mode = PlacementMode::RequiredNode;
    req.required_node = kNode1;
    req.associated_worker = w.id;
    const auto region = rt->allocate(req);
    CHECK_THROWS(rt->migrate(region.id, kNode2, other.id, {rt->epoch(), other.boot_id}, "foreign"));
    CHECK(rt->migrate(region.id, kNode2, w.id, {rt->epoch(), w.boot_id}, "there"));
    CHECK(rt->migrate(region.id, kNode1, w.id, {rt->epoch(), w.boot_id}, "and back"));
    CHECK(rt->node_allocated(kNode1) == kMi);
}

void bindings_are_distinct_and_honest() {
    auto rt = make_runtime();
    const auto w = rt->register_worker(WorkerId::from(1), ProcessId::from(1));
    const auto a = rt->bind_worker(w.id, w.boot_id, kNode1, false);
    CHECK(rt->worker_snapshot(w.id)->requested_affinity.count() == 4);
    CHECK(rt->worker_snapshot(w.id)->current_affinity.empty()); // not applied to any thread
    const auto b = rt->bind_worker(w.id, w.boot_id, kNode2, true);
    CHECK(a.binding_id != b.binding_id);
    CHECK(rt->worker_snapshot(w.id)->current_affinity.count() == 4);
}

void remote_bind_leaves_the_server_thread_alone() {
    auto owned = std::make_unique<HookBackend>();
    auto* hook = owned.get();
    coord::Coordinator c(std::move(owned));
    c.runtime().discover();
    const auto conn = c.open_controller();
    const auto boot = enroll(c, conn, 1);
    auto w = fields({1, boot.value(), 1});
    w.u8(1);
    const auto r = call(c, conn, protocol::MsgType::BindRequest, w);
    CHECK(is_type(r, protocol::MsgType::BindReply));
    protocol::WireReader rd(r.payload);
    (void)rd.u64(); (void)rd.u64();
    CHECK(rd.u8() == 0);
    CHECK(hook->affinity_calls.load() == 0);
}

void moved_binding_restores_once() {
    HookBackend b;
    affinity::AffinitySet set;
    set.add_processor(ProcessorGroupId::from(1), 1);
    {
        affinity::ScopedThreadBinding first(b, set);
        {
            affinity::ScopedThreadBinding second(std::move(first));
            CHECK(b.affinity_calls.load() == 1);
        }
        CHECK(b.affinity_calls.load() == 2);
    }
    CHECK(b.affinity_calls.load() == 2);
}

void changed_topology_ends_old_decisions() {
    auto owned = std::make_unique<HookBackend>();
    auto* hook = owned.get();
    Runtime rt(std::move(owned));
    rt.discover();
    const auto generation = rt.host_generation();
    const auto region = rt.allocate_on_node(Bytes::from(kMi), kNode1);
    const auto d = rt.plan(footprint(kMi));
    rt.discover();
    CHECK(rt.host_generation() == generation); // nothing changed
    CHECK(rt.memory_manager().get(region.id)->locality_current);
    hook->on_discover = [](topo::HostTopology& t) { t.nodes[1].memory_capacity = Capacity::from(32 * kMi); };
    rt.discover();
    CHECK(rt.host_generation() > generation);
    CHECK(!rt.memory_manager().get(region.id)->locality_current);
    ExecuteOptions o;
    o.allocate_memory = true;
    o.memory_footprint = Bytes::from(kMi);
    CHECK(rt.execute(d, o).rfind("REVALIDATION_REQUIRED", 0) == 0);
    CHECK(rt.allocated_bytes() == kMi);
}

void changed_policy_ends_old_decisions() {
    auto rt = make_runtime();
    const auto d = rt->plan(footprint(kMi));
    CHECK(d.policy_generation.value() == rt->policy_generation());
    auto p = footprint(kMi);
    p.policy_generation = PolicyGeneration::from(rt->policy_generation());
    rt->advance_policy_generation();
    CHECK(rt->execute(d).rfind("REVALIDATION_REQUIRED", 0) == 0);
    CHECK(rt->plan(p).kind == PlacementDecisionKind::RevalidationRequired);
}

// ---- recovery --------------------------------------------------------------
void recovery_starts_a_new_epoch() {
    const auto path = temp_path("epoch");
    auto before = make_runtime();
    before->advance_epoch();
    const auto saved = before->register_worker(WorkerId::from(1), ProcessId::from(1));
    before->persist(path);
    const auto unsaved = before->register_worker(WorkerId::from(2), ProcessId::from(2)); // after the save
    auto after = make_runtime();
    after->recover(path);
    CHECK(before->epoch() < after->epoch());
    CHECK(after->host_generation() > before->host_generation());
    const auto fresh = after->register_worker(WorkerId::from(2), ProcessId::from(3));
    CHECK(fresh.boot_id != unsaved.boot_id);
    CHECK(fresh.boot_id != saved.boot_id);
    // A runtime that is further on never goes back.
    auto ahead = make_runtime();
    for (int i = 0; i < 5; ++i) ahead->advance_epoch();
    const auto epoch = ahead->epoch();
    ahead->recover(path);
    CHECK(epoch < ahead->epoch());
    std::remove(path.c_str());
}

void recovery_requires_revalidation() {
    const auto path = temp_path("revalidate");
    make_runtime()->persist(path);
    auto rt = make_runtime();
    rt->recover(path);
    CHECK(rt->plan(footprint(kMi)).kind == PlacementDecisionKind::RevalidationRequired);
    rt->discover();
    CHECK(rt->plan(footprint(kMi)).is_placement());

    auto c = make_coordinator();
    c->recover(path);
    const auto conn = c->open_controller();
    const auto boot = enroll(*c, conn, 1);
    const auto ask = [&] {
        const auto r = call(*c, conn, protocol::MsgType::PlacementRequest, placement_frame(1, boot, c->epoch().value()));
        CHECK(is_type(r, protocol::MsgType::PlacementReply));
        return static_cast<PlacementDecisionKind>(r.payload.at(0));
    };
    CHECK(ask() == PlacementDecisionKind::RevalidationRequired);
    CHECK(is_type(call(*c, conn, protocol::MsgType::RevalidateRequest, fields({1, boot.value()})), protocol::MsgType::RevalidateReply));
    CHECK(ask() == PlacementDecisionKind::Place);
    std::remove(path.c_str());
}

void recovery_takes_all_or_nothing() {
    const auto path = temp_path("atomic");
    auto big = make_runtime(two_nodes(128 * kMi));
    big->register_worker(WorkerId::from(1), ProcessId::from(1));
    (void)big->reserve(claim(kNode1, 10 * kMi));
    (void)big->reserve(claim(kNode2, 100 * kMi)); // more than the recovering host has
    big->persist(path);
    auto rt = make_runtime();
    const auto epoch = rt->epoch();
    CHECK_THROWS(rt->recover(path));
    CHECK(rt->epoch() == epoch);
    CHECK(rt->workers().empty());
    CHECK(rt->reservations_clean());
    std::remove(path.c_str());
}

void recovered_reservations_keep_owner_and_ids() {
    const auto path = temp_path("owner");
    auto before = make_coordinator();
    auto conn = before->open_controller();
    const auto boot = enroll(*before, conn, 1);
    const auto held = call(*before, conn, protocol::MsgType::ReserveRequest, reserve_frame(1, boot));
    const auto gone = call(*before, conn, protocol::MsgType::ReserveRequest, reserve_frame(1, boot));
    const auto held_id = protocol::WireReader(held.payload).u64();
    const auto gone_id = protocol::WireReader(gone.payload).u64();
    CHECK(is_type(call(*before, conn, protocol::MsgType::ReleaseRequest, fields({1, boot.value(), gone_id})), protocol::MsgType::ReleaseReply));
    before->persist(path);

    auto after = make_coordinator();
    after->recover(path);
    conn = after->open_controller();
    const auto mine = enroll(*after, conn, 1);
    const auto other = enroll(*after, conn, 2);
    CHECK(is_type(call(*after, conn, protocol::MsgType::ReleaseRequest, fields({2, other.value(), held_id})), protocol::MsgType::Error));
    const auto next = call(*after, conn, protocol::MsgType::ReserveRequest, reserve_frame(1, mine));
    CHECK(protocol::WireReader(next.payload).u64() > gone_id); // released ids are not issued again
    CHECK(is_type(call(*after, conn, protocol::MsgType::ReleaseRequest, fields({1, mine.value(), held_id})), protocol::MsgType::ReleaseReply));
    std::remove(path.c_str());
}

void observations_are_validated_and_persisted() {
    const auto path = temp_path("observation");
    auto c = make_coordinator();
    const auto conn = c->open_controller();
    const auto boot = enroll(*c, conn, 1);
    const auto measured = static_cast<std::uint8_t>(ProvenanceSource::Measured);
    CHECK(is_type(call(*c, conn, protocol::MsgType::ObserveReport, observe_frame(1, boot, 1, 200)), protocol::MsgType::Error));
    CHECK(is_type(call(*c, conn, protocol::MsgType::ObserveReport, observe_frame(1, boot, 9, measured)), protocol::MsgType::Error));
    CHECK(is_type(call(*c, conn, protocol::MsgType::ObserveReport, observe_frame(1, boot, 2, measured)), protocol::MsgType::ObserveAck));
    c->persist(path);
    const auto state = persist::load(path);
    CHECK(state.observations.size() == 1);
    if (!state.observations.empty()) {
        CHECK(state.observations[0].node == kNode2);
        CHECK(state.observations[0].source == ProvenanceSource::Measured);
        CHECK(!state.observations[0].stale);
    }
    auto after = make_runtime();
    after->recover(path);
    after->persist(path);
    const auto again = persist::load(path);
    CHECK(again.observations.size() == 1 && again.observations[0].stale); // recovered evidence is not current
    std::remove(path.c_str());
}

void concurrent_saves_do_not_collide() {
    const auto path = temp_path("save");
    // Another writer's file under the plain temporary name does not stop a save.
    const HANDLE other = CreateFileA((path + ".tmp").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    auto rt = make_runtime();
    bool saved = false;
    try { rt->persist(path); saved = true; } catch (const std::exception& e) { std::printf("  %s\n", e.what()); }
    CHECK(saved);
    CloseHandle(other);
    std::remove(path.c_str());
}

// Control: a state written by version 1 still loads.
void version_1_state_still_loads() {
    protocol::WireWriter p;
    p.u64(3); p.u64(1); p.u64(1);                                                         // epoch, host, policy
    p.u32(1); p.u64(7); p.u64(11); p.u64(2); p.u8(1); p.u64(1); p.u64(0); p.u64(0); p.u64(0); p.u64(0); // worker
    p.u32(1); p.u64(4); p.u64(1); p.u64(kMi); p.u32(1); p.u64(0); p.u8(0); p.u64(5); p.u8(1);           // reservation
    p.u32(0); p.u32(0);
    std::vector<std::uint8_t> file(persist::kContainerMagic, persist::kContainerMagic + 12);
    const auto u32 = [&](std::uint32_t v) { for (int i = 0; i < 4; ++i) file.push_back(static_cast<std::uint8_t>(v >> (8 * i))); };
    u32(1);
    u32(static_cast<std::uint32_t>(p.data().size()));
    auto hashed = file;
    hashed.insert(hashed.end(), p.data().begin(), p.data().end());
    u32(protocol::crc32(hashed));
    file.insert(file.end(), p.data().begin(), p.data().end());
    const auto path = temp_path("v1");
    { std::ofstream os(path, std::ios::binary); os.write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size())); }
    auto rt = make_runtime();
    rt->recover(path);
    CHECK(rt->worker_snapshot(WorkerId::from(7)).has_value());
    CHECK(rt->reserved_bytes() == kMi);
    rt->release_reservation(ReservationId::from(4));
    std::remove(path.c_str());
}

// ---- connections -----------------------------------------------------------
void malformed_frame_ends_only_its_connection() {
    auto c = make_coordinator();
    const auto port = c->bind(0);
    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    CHECK(::connect(s, reinterpret_cast<sockaddr*>(&a), sizeof(a)) == 0);
    const std::string junk(64, 'x');
    CHECK(::send(s, junk.data(), static_cast<int>(junk.size()), 0) == static_cast<int>(junk.size()));
    char byte = 0;
    CHECK(::recv(s, &byte, 1, 0) <= 0); // closed by the coordinator
    ::closesocket(s);
    worker::WorkerSession w;
    CHECK(w.connect("127.0.0.1", port));
    CHECK(w.send_ping());
}

void lost_connection_ends_every_worker_on_it() {
    auto c = make_coordinator();
    const auto port = c->bind(0);
    worker::WorkerSession w;
    CHECK(w.connect("127.0.0.1", port));
    CHECK(w.send_register(WorkerId::from(1), ProcessId::from(1)).boot.is_valid());
    CHECK(w.send_register(WorkerId::from(2), ProcessId::from(1)).boot.is_valid());
    w.close();
    CHECK(eventually([&] { return !c->worker_alive(WorkerId::from(2)); }));
    CHECK(eventually([&] { return !c->worker_alive(WorkerId::from(1)); }));
}

void port_is_exclusive() {
    auto first = make_coordinator();
    const auto port = first->bind(0);
    auto second = make_coordinator();
    CHECK_THROWS(second->bind(port));
}

void refused_registration_is_not_a_boot() {
    auto c = make_coordinator();
    const auto port = c->bind(0);
    worker::WorkerSession w;
    CHECK(w.connect("127.0.0.1", port));
    const auto info = w.send_register(WorkerId::invalid(), ProcessId::from(1));
    CHECK(!info.boot.is_valid());
    CHECK(w.last_was_error());
    CHECK(w.send_ping());
    CHECK(!w.last_was_error()); // the latest request succeeded
    w.close();
    CHECK(!w.send_ping());
}

void trailing_payload_bytes_are_refused() {
    auto c = make_coordinator();
    const auto conn = c->open_controller();
    const auto boot = enroll(*c, conn, 1);
    auto w = reserve_frame(1, boot);
    w.u8(0);
    CHECK(is_type(call(*c, conn, protocol::MsgType::ReserveRequest, w), protocol::MsgType::Error));
    CHECK(c->runtime().reservations_clean());
}

struct Case { const char* name; void (*run)(); };
#define CASE(f) Case{#f, &f}
const Case kCases[] = {
    CASE(reservation_sums_never_wrap),
    CASE(execution_slots_are_limited),
    CASE(unknown_resources_are_refused),
    CASE(memoryless_node_holds_no_memory),
    CASE(impossible_footprint_is_not_placed),
    CASE(placement_counts_allocated_memory),
    CASE(required_node_outweighs_a_preference),
    CASE(accelerator_requirement_is_not_dropped),
    CASE(bound_worker_on_the_best_node_stays),
    CASE(capacity_shortage_defers),
    CASE(locality_is_not_invented),
    CASE(configured_distances_decide),
    CASE(accelerator_is_registered_once),
    CASE(interleaved_memory_is_accounted_per_node),
    CASE(unknown_node_provides_no_memory),
    CASE(memory_without_a_known_node_is_counted),
    CASE(alignment_is_honoured),
    CASE(windows_reports_free_memory_of_each_node),
    CASE(failed_allocation_is_reported),
    CASE(migration_needs_the_current_epoch),
    CASE(superseded_migration_is_not_committed),
    CASE(region_migrates_again_but_only_for_its_worker),
    CASE(bindings_are_distinct_and_honest),
    CASE(remote_bind_leaves_the_server_thread_alone),
    CASE(moved_binding_restores_once),
    CASE(changed_topology_ends_old_decisions),
    CASE(changed_policy_ends_old_decisions),
    CASE(recovery_starts_a_new_epoch),
    CASE(recovery_requires_revalidation),
    CASE(recovery_takes_all_or_nothing),
    CASE(recovered_reservations_keep_owner_and_ids),
    CASE(observations_are_validated_and_persisted),
    CASE(concurrent_saves_do_not_collide),
    CASE(version_1_state_still_loads),
    CASE(malformed_frame_ends_only_its_connection),
    CASE(lost_connection_ends_every_worker_on_it),
    CASE(port_is_exclusive),
    CASE(refused_registration_is_not_a_boot),
    CASE(trailing_payload_bytes_are_refused),
};

} // namespace

int main(int argc, char** argv) {
    // A failure that ends in std::terminate must exit, not wait on an error-reporting dialog.
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
    const std::string only = argc == 3 && std::strcmp(argv[1], "--only") == 0 ? argv[2] : "";
    int run = 0;
    for (const auto& c : kCases) {
        if (!only.empty() && only != c.name) continue;
        ++run;
        std::printf("[test] %s\n", c.name);
        std::fflush(stdout);
        try {
            c.run();
        } catch (const std::exception& e) {
            ++nftest::failures();
            std::printf("  EXCEPTION in %s: %s\n", c.name, e.what());
        }
        std::fflush(stdout);
    }
    std::printf("cases=%d checks=%d failures=%d\n", run, nftest::checks(), nftest::failures());
    return run > 0 && nftest::failures() == 0 ? 0 : 1;
}
