// ============================================================================
// Windows NUMA / processor-group backend.
//
// Uses supported operating-system APIs only. Processor-group correctness is
// explicit: membership is derived from GetLogicalProcessorInformationEx with
// RelationNumaNode (which yields per-node, per-group masks) rather than
// assuming a single 64-bit mask represents the machine. Allocation uses
// VirtualAllocExNuma (a preferred-node hint, never claimed to be measured).
// ============================================================================

#include "numafabric/backend/backend.hpp"

#include <windows.h>
#include <malloc.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

namespace numafabric {
namespace backend {
namespace {

// RAII around a logical-processor-information buffer.
struct ProcessorInfoBuffer {
    std::vector<unsigned char> data;
    SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX* begin() const {
        return reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
            const_cast<unsigned char*>(data.data()));
    }
};

bool query_processor_info(LOGICAL_PROCESSOR_RELATIONSHIP rel, ProcessorInfoBuffer& out) {
    DWORD length = 0;
    GetLogicalProcessorInformationEx(rel, nullptr, &length);
    if (length == 0) return false;
    out.data.resize(length);
    return GetLogicalProcessorInformationEx(rel, out.begin(), &length) != FALSE;
}

struct GroupBit { WORD group; WORD bit; };

// Build node -> { (group, bit) } from RelationNumaNode.
void gather_numa_nodes(std::vector<topo::NumaNode>& node_register,
                       std::vector<std::vector<GroupBit>>& node_processors) {
    ProcessorInfoBuffer buf;
    // RelationNumaNode reports only the primary group of a node that spans several groups.
    if (!query_processor_info(RelationNumaNodeEx, buf) && !query_processor_info(RelationNumaNode, buf)) return;

    const unsigned char* p = buf.data.data();
    const unsigned char* end = p + buf.data.size();
    while (p < end) {
        const auto* info = reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(p);
        if (info->Relationship == RelationNumaNode) {
            const auto& numa = info->NumaNode;
            const auto node = NumaNodeId::from(static_cast<std::uint64_t>(numa.NodeNumber) + 1);
            std::vector<GroupBit> bits;
            // Before Windows Server 2022 GroupCount is 0 and only the first mask is present.
            const WORD masks = numa.GroupCount ? numa.GroupCount : static_cast<WORD>(1);
            for (WORD i = 0; i < masks; ++i) {
                const auto ga = numa.GroupMasks[i];
                for (unsigned b = 0; b < 64; ++b) {
                    if ((ga.Mask >> b) & 1ULL) {
                        bits.push_back(GroupBit{ga.Group, static_cast<WORD>(b)});
                    }
                }
            }
            // dedupe by (group,bit)
            std::sort(bits.begin(), bits.end(), [](const GroupBit& a, const GroupBit& b) {
                return a.group < b.group || (a.group == b.group && a.bit < b.bit);
            });
            bits.erase(std::unique(bits.begin(), bits.end(), [](const GroupBit& a, const GroupBit& b) {
                return a.group == b.group && a.bit == b.bit;
            }), bits.end());
            node_processors.push_back(std::move(bits));
            topo::NumaNode n;
            n.id = node;
            n.provenance = Provenance::measured("Win32 RelationNumaNode");
            node_register.push_back(std::move(n));
        }
        p += info->Size ? info->Size : sizeof(SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX);
    }
}

bool numa_available_memory(NumaNodeId node, std::uint64_t& out) {
    ULONGLONG avail = 0;
    // Public node ids are 1-based, OS node numbers are 0-based.
    if (GetNumaAvailableMemoryNodeEx(static_cast<USHORT>(node.value() - 1), &avail)) {
        out = static_cast<std::uint64_t>(avail);
        return true;
    }
    return false;
}

class WindowsBackend final : public Backend {
public:
    BackendKind kind() const noexcept override { return BackendKind::Windows; }
    std::string kind_name() const override { return "windows"; }
    std::string describe() const override {
        return "Windows backend (processor-group-aware, real OS APIs)";
    }
    bool provides_measured_locality() const noexcept override { return false; }

    topo::HostTopology discover_host() override {
        topo::HostTopology host;
        host.host_id = HostId::from(1);
        host.generation = HostGeneration::from(1);
        host.provenance = Provenance::measured("Win32 system topology");

        // System-wide facts.
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        host.system_page_size = PageSize::from(si.dwPageSize);
        host.allocation_granularity = Alignment::from(si.dwAllocationGranularity);

        // NUMA nodes (with per-group processor membership).
        std::vector<std::vector<GroupBit>> node_processors;
        gather_numa_nodes(host.nodes, node_processors);

        // Highest node number -> certainty about node count.
        ULONG highest = 0;
        GetNumaHighestNodeNumber(&highest);
        host.numa_node_count_certain = true;
        // If RelationNumaNode reported fewer nodes than the highest numbers, the
        // extra numbers are gaps / unavailable nodes. Keep only enumerated nodes.

        // Active processor groups.
        const WORD group_count = static_cast<WORD>(GetActiveProcessorGroupCount());

        // Build group info.
        for (WORD g = 0; g < group_count; ++g) {
            topo::ProcessorGroupInfo gi;
            gi.index = ProcessorGroupIndex::from(static_cast<std::uint16_t>(g + 1));
            gi.id = ProcessorGroupId::from(static_cast<std::uint64_t>(g) + 1);
            host.groups.push_back(std::move(gi));
        }

        // Build the flat processor register: for each group, for each active bit,
        // find which node owns it.
        for (std::size_t gi = 0; gi < host.groups.size(); ++gi) {
            const auto gid = host.groups[gi].id;
            const auto active = static_cast<std::uint32_t>(GetActiveProcessorCount(static_cast<WORD>(gi)));
            for (std::uint32_t bit = 0; bit < active; ++bit) {
                // find node owning (group=gi, bit)
                NumaNodeId owner = NumaNodeId::invalid();
                for (std::size_t ni = 0; ni < host.nodes.size(); ++ni) {
                    const auto& bits = node_processors[ni];
                    const auto it = std::lower_bound(bits.begin(), bits.end(), GroupBit{static_cast<WORD>(gi), static_cast<WORD>(bit)},
                        [](const GroupBit& a, const GroupBit& b) {
                            return a.group < b.group || (a.group == b.group && a.bit < b.bit);
                        });
                    if (it != bits.end() && it->group == gi && it->bit == static_cast<WORD>(bit)) {
                        owner = host.nodes[ni].id;
                        break;
                    }
                }
                topo::Processor p;
                p.id = ProcessorId::from((static_cast<std::uint64_t>(gi + 1) << 32) | (static_cast<std::uint64_t>(bit) + 1));
                p.group = gid;
                p.index_in_group = LogicalProcessorIndex::from(bit);
                p.node = owner;
                p.online = true;
                p.id_certain = true;
                host.processors_.push_back(std::move(p));
            }
        }

        // Recompute node processor lists from register via sort_canonical.
        host.sort_canonical();

        // Per-node memory (available memory is reliable on Windows).
        for (auto& n : host.nodes) {
            std::uint64_t avail = 0;
            if (numa_available_memory(n.id, avail)) {
                n.free_memory = AvailableMemory::from(avail);
                n.memory_info_available = true;
            }
        }

        // Total physical memory (for the common single-node case).
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) {
            if (host.nodes.size() == 1) {
                auto& n = host.nodes.front();
                n.memory_capacity = Capacity::from(static_cast<std::uint64_t>(ms.ullTotalPhys));
            }
        }

        host.validate();
        return host;
    }

    AllocationResult allocate(const AllocationSpec& spec) override {
        spec.validate();
        AllocationResult r;
        r.region_id = MemoryRegionId::from(0); // runtime assigns real region id
        r.requested_mode = spec.mode;
        r.kind = spec.kind;

        if (spec.kind == AllocationKind::Pinned) {
            throw BackendError("pinned page-locked host allocation requires the CUDA backend on this platform");
        }
        if (spec.mode == PlacementMode::Interleaved) {
            throw BackendError("interleaved placement is not available from the Windows backend");
        }
        const std::uint64_t align = spec.alignment.value();
        if ((align & (align - 1)) != 0 && align != 0) throw BackendError("alignment is not a power of two");

        const std::uint64_t raw = spec.bytes.value();

        // Choose a preferred node. NUMA node ids are 1-based in the public model;
        // the OS API wants the 0-based node number.
        ULONG node = 0;
        NumaNodeId observed = NumaNodeId::invalid();
        if (spec.mode == PlacementMode::RequiredNode || spec.mode == PlacementMode::PreferredNode) {
            const auto nid = (spec.mode == PlacementMode::RequiredNode) ? spec.required_node : spec.preferred_node;
            if (nid.is_valid()) { node = static_cast<ULONG>(nid.value() - 1); observed = nid; }
        } else if (spec.mode == PlacementMode::Local) {
            node = node_of_current_thread();
            observed = NumaNodeId::from(static_cast<std::uint64_t>(node) + 1);
        }

        // NUMA-aware commit: VirtualAllocExNuma with a preferred node (a hint, not a
        // guarantee). Represent actual locality honestly.
        const bool numa = (spec.mode == PlacementMode::PreferredNode ||
                           spec.mode == PlacementMode::RequiredNode ||
                           spec.mode == PlacementMode::Local);
        const auto map = [&](void* at, std::uint64_t size, DWORD type) -> void* {
            return numa ? VirtualAllocExNuma(GetCurrentProcess(), at, static_cast<SIZE_T>(size), type, PAGE_READWRITE, node)
                        : VirtualAlloc(at, static_cast<SIZE_T>(size), type, PAGE_READWRITE);
        };
        SYSTEM_INFO si{};
        GetSystemInfo(&si);
        void* p = nullptr;
        if (align <= si.dwAllocationGranularity) {
            p = map(nullptr, raw, MEM_RESERVE | MEM_COMMIT);
            if (!p) throw BackendError("VirtualAlloc failed: " + last_error());
        } else {
            // Reserve enough to contain an aligned range and commit only that range; free()
            // releases the whole reservation.
            if (raw > UINT64_MAX - align) throw BackendError("allocation size and alignment overflow");
            void* base = map(nullptr, raw + align, MEM_RESERVE);
            if (!base) throw BackendError("VirtualAlloc failed: " + last_error());
            const auto aligned = (reinterpret_cast<std::uintptr_t>(base) + (align - 1)) & ~static_cast<std::uintptr_t>(align - 1);
            p = map(reinterpret_cast<void*>(aligned), raw, MEM_COMMIT);
            if (!p) {
                const auto error = last_error();
                VirtualFree(base, 0, MEM_RELEASE);
                throw BackendError("VirtualAlloc failed: " + error);
            }
        }

        // Touch pages to force commit (increment local access count).
        if (spec.touch) {
            auto* base = static_cast<unsigned char*>(p);
            for (std::uint64_t off = 0; off < raw; off += 4096) {
                base[off] = 0x5A;
            }
            r.touched = true;
        }

        r.ptr = p;
        r.granted_bytes = Bytes::from(raw);
        r.ptr_valid = true;
        r.locality_known = false; // the OS honoured a hint; we cannot measure pages
        r.observed_node = numa ? observed : NumaNodeId::invalid();
        return r;
    }

    void free(const AllocationResult& alloc) override {
        if (alloc.ptr && alloc.ptr_valid) {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(alloc.ptr, &info, sizeof(info)) != 0 && info.AllocationBase != nullptr)
                VirtualFree(info.AllocationBase, 0, MEM_RELEASE);
        }
    }

    std::optional<NumaNodeId> probe_allocation_node(const AllocationResult&) override {
        // Windows does not expose a portable per-page NUMA index for arbitrary
        // virtual allocations.
        return std::nullopt;
    }

    affinity::AffinitySet current_thread_affinity() override {
        GROUP_AFFINITY ga{};
        if (GetThreadGroupAffinity(GetCurrentThread(), &ga)) {
            affinity::AffinitySet s;
            s.set_mask(ProcessorGroupId::from(static_cast<std::uint64_t>(ga.Group) + 1),
                       static_cast<std::uint64_t>(ga.Mask));
            return s;
        }
        return affinity::AffinitySet{};
    }

    bool apply_thread_affinity(const affinity::AffinitySet& set) override {
        if (set.empty()) return true; // unrestricted
        // Identify the thread's current group.
        GROUP_AFFINITY cur{};
        GetThreadGroupAffinity(GetCurrentThread(), &cur);
        // Prefer a mask for the thread's current group.
        const auto mask = set.mask_for(ProcessorGroupId::from(static_cast<std::uint64_t>(cur.Group) + 1));
        GROUP_AFFINITY target{};
        if (mask != 0) {
            target.Group = cur.Group;
            target.Mask = static_cast<KAFFINITY>(mask);
        } else {
            // Otherwise move to the first group in the set.
            const auto& masks = set.masks();
            if (masks.empty()) return true;
            const auto first = masks.front();
            target.Group = static_cast<WORD>(first.group.value() - 1);
            target.Mask = static_cast<KAFFINITY>(first.mask);
        }
        return SetThreadGroupAffinity(GetCurrentThread(), &target, nullptr) != FALSE;
    }

    std::vector<accel::AcceleratorInfo> enumerate_accelerators() override {
        // Accelerator enumeration (CUDA / PCI) is handled by the CUDA integration
        // backend; the generic Windows backend does not fabricate devices.
        return {};
    }

private:
    static std::string last_error() {
        const DWORD err = GetLastError();
        char buf[128];
        std::snprintf(buf, sizeof(buf), "error %lu", static_cast<unsigned long>(err));
        return buf;
    }

    // Node of the processor the current thread runs on.
    ULONG node_of_current_thread() {
        PROCESSOR_NUMBER processor{};
        GetCurrentProcessorNumberEx(&processor);
        USHORT node = 0;
        if (!GetNumaProcessorNodeEx(&processor, &node) || node == 0xFFFF)
            throw BackendError("the node of the current thread is unknown");
        return node;
    }
};

} // namespace

std::unique_ptr<Backend> make_windows_backend() {
    return std::make_unique<WindowsBackend>();
}

} // namespace backend
} // namespace numafabric
