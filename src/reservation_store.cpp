// ============================================================================
// Reservation store implementation (atomic check-and-commit under one lock).
// ============================================================================

#include "numafabric/reservation/reservation_store.hpp"

#include <algorithm>

namespace numafabric {
namespace reservation {

namespace {
// Never wraps around, whatever the operands.
bool exceeds(std::uint64_t used, std::uint64_t want, std::uint64_t limit) {
    return want > limit || used > limit - want;
}
template <typename Map>
std::uint64_t used_in(const Map& m, const typename Map::key_type& key) {
    // find(): operator[] would leave a zero entry behind when the request is refused.
    const auto it = m.find(key);
    return it == m.end() ? 0 : it->second;
}
constexpr std::uint64_t kAccelCeiling = 64ULL * 1024 * 1024 * 1024;
} // namespace

std::string ReservationStore::refusal(const Reservation& r) const {
    std::uint64_t capacity = node_capacity_ ? node_capacity_(r.node).value() : 0;
    if (capacity == 0) capacity = UINT64_MAX;
    if (!r.bytes.is_zero() && exceeds(used_in(node_mem_, r.node), r.bytes.value(), capacity))
        return "memory capacity oversubscription on node " + r.node.to_string();
    const auto slots = node_limit_slots_ ? node_limit_slots_(r.node) : std::nullopt;
    if (r.cpu_slots > 0 && exceeds(used_in(node_slots_, r.node), r.cpu_slots, slots.value_or(UINT32_MAX)))
        return "execution slot oversubscription on node " + r.node.to_string();
    if (r.accelerator_capacity) {
        if (!r.accelerator.is_valid()) return "accelerator capacity requires an accelerator";
        if (exceeds(used_in(accel_mem_, r.accelerator), r.bytes.value(), kAccelCeiling))
            return "accelerator-local capacity ceiling exceeded";
    }
    return {};
}

void ReservationStore::claim(const Reservation& r) {
    if (!r.bytes.is_zero()) node_mem_[r.node] += r.bytes.value();
    if (r.cpu_slots > 0) node_slots_[r.node] += r.cpu_slots;
    if (r.accelerator_capacity && !r.bytes.is_zero()) accel_mem_[r.accelerator] += r.bytes.value();
    reservations_[r.id] = r;
}

Reservation ReservationStore::reserve(const ReserveRequest& req) {
    if (!req.node.is_valid()) throw ReservationError("reservation requires a node");
    if (req.bytes.is_zero() && req.cpu_slots == 0 && !req.accelerator_capacity)
        throw ReservationError("empty reservation (nothing requested)");

    std::lock_guard<std::mutex> lk(mutex_);
    const auto id = ReservationId::from(next_id_++);
    const auto gen = watermark_.next();
    watermark_ = gen;

    Reservation r;
    r.id = id;
    r.generation = gen;
    r.node = req.node;
    r.bytes = req.bytes;
    r.cpu_slots = req.cpu_slots;
    r.accelerator = req.accelerator;
    r.accelerator_capacity = req.accelerator_capacity;
    r.owner = req.owner;
    r.worker = req.worker;
    r.active = true;
    r.created_ms = 0;

    if (const auto why = refusal(r); !why.empty()) throw ReservationError(why);
    claim(r);
    return r;
}

void ReservationStore::release(ReservationId id, std::optional<ReservationGeneration> expected) {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = reservations_.find(id);
    if (it == reservations_.end()) throw ReservationError("release of unknown reservation " + id.to_string());
    Reservation& r = it->second;
    if (!r.active) throw ReservationError("duplicate release of reservation " + id.to_string());
    if (expected && *expected != r.generation)
        throw ReservationError("stale release generation for reservation " + id.to_string());

    const auto b = r.bytes.value();
    auto mit = node_mem_.find(r.node);
    if (mit != node_mem_.end()) {
        if (b > mit->second) throw ReservationError("accounting underflow on node " + r.node.to_string());
        mit->second -= b;
        if (mit->second == 0) node_mem_.erase(mit);
    }
    auto sit = node_slots_.find(r.node);
    if (sit != node_slots_.end()) {
        if (r.cpu_slots > sit->second) throw ReservationError("slot accounting underflow");
        sit->second -= r.cpu_slots;
        if (sit->second == 0) node_slots_.erase(sit);
    }
    if (r.accelerator_capacity && r.accelerator.is_valid()) {
        auto ait = accel_mem_.find(r.accelerator);
        if (ait != accel_mem_.end()) {
            if (b > ait->second) throw ReservationError("accelerator accounting underflow");
            ait->second -= b;
            if (ait->second == 0) accel_mem_.erase(ait);
        }
    }
    r.active = false;
}

bool ReservationStore::restore(const Reservation& r) {
    if (!r.id.is_valid()) throw ReservationError("cannot restore invalid reservation id");
    std::lock_guard<std::mutex> lk(mutex_);
    if (reservations_.count(r.id)) throw ReservationError("duplicate reservation id on restore " + r.id.to_string());
    // Ids issued after recovery must not collide with recovered ones.
    if (r.id.value() >= next_id_) next_id_ = r.id.value() + 1;
    if (!r.active) { reservations_[r.id] = r; return true; }
    if (!refusal(r).empty()) return false; // capacity gone
    claim(r);
    if (r.generation.value() > watermark_.value()) watermark_ = r.generation;
    return true;
}

void ReservationStore::restore_all(const std::vector<Reservation>& records, std::uint64_t last_id,
                                   ReservationGeneration generation) {
    std::lock_guard<std::mutex> lk(mutex_);
    const auto reservations = reservations_;
    const auto node_mem = node_mem_;
    const auto node_slots = node_slots_;
    const auto accel_mem = accel_mem_;
    std::string why;
    for (const auto& r : records) {
        if (!r.id.is_valid() || r.id.value() == UINT64_MAX) why = "invalid reservation id";
        else if (reservations_.count(r.id)) why = "duplicate reservation id";
        else why = refusal(r);
        if (!why.empty()) {
            why = "cannot restore reservation " + r.id.to_string() + ": " + why;
            break;
        }
        claim(r);
        last_id = std::max(last_id, r.id.value());
        if (generation < r.generation) generation = r.generation;
    }
    if (!why.empty()) {
        reservations_ = reservations;
        node_mem_ = node_mem;
        node_slots_ = node_slots;
        accel_mem_ = accel_mem;
        throw ReservationError(why);
    }
    if (last_id >= next_id_) next_id_ = last_id + 1;
    if (watermark_ < generation) watermark_ = generation;
}

std::vector<Reservation> ReservationStore::active(std::uint64_t& last_id, ReservationGeneration& generation) const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<Reservation> out;
    for (const auto& [id, r] : reservations_) { if (r.active) out.push_back(r); }
    last_id = next_id_ - 1;
    generation = watermark_;
    return out;
}

std::optional<Reservation> ReservationStore::snapshot(ReservationId id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = reservations_.find(id);
    if (it == reservations_.end()) return std::nullopt;
    return it->second;
}

const Reservation* ReservationStore::get(ReservationId id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = reservations_.find(id);
    return it == reservations_.end() ? nullptr : &it->second;
}

std::vector<Reservation> ReservationStore::all() const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<Reservation> out;
    out.reserve(reservations_.size());
    for (const auto& [id, r] : reservations_) out.push_back(r);
    return out;
}

std::uint64_t ReservationStore::node_reserved_memory(NumaNodeId id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = node_mem_.find(id);
    return it == node_mem_.end() ? 0 : it->second;
}

std::uint64_t ReservationStore::total_reserved_memory() const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::uint64_t t = 0;
    for (const auto& [n, b] : node_mem_) t += b;
    return t;
}

std::uint64_t ReservationStore::accelerator_reserved(AcceleratorId id) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = accel_mem_.find(id);
    return it == accel_mem_.end() ? 0 : it->second;
}

bool ReservationStore::accounting_clean() const {
    std::lock_guard<std::mutex> lk(mutex_);
    for (const auto& [id, r] : reservations_) { if (r.active) return false; }
    return node_mem_.empty() && node_slots_.empty() && accel_mem_.empty();
}

bool ReservationStore::has_capacity(NumaNodeId node, Bytes want) const {
    std::lock_guard<std::mutex> lk(mutex_);
    auto it = node_mem_.find(node);
    const auto used = it == node_mem_.end() ? 0 : it->second;
    std::uint64_t cap = 0;
    if (node_capacity_) cap = node_capacity_(node).value();
    return !exceeds(used, want.value(), cap != 0 ? cap : UINT64_MAX);
}

} // namespace reservation
} // namespace numafabric
