// Experimental NGS Rack storage isolation. GPL-2.0-or-later, like Vita3K.
#include <mem/state.h>
#include <ngs/state.h>
#include <ngs/system.h>
#include <util/log.h>

#include <algorithm>
#include <cstring>
#include <exception>
#include <limits>

namespace ngs {

RackStorageStats rack_storage_stats(State &ngs) {
    const std::lock_guard lock(ngs.rack_storage_mutex);
    RackStorageStats stats;
    stats.blocks = ngs.rack_storage.size();
    for (const auto &storage : ngs.rack_storage) {
        switch (storage.status) {
        case RackStorageStatus::Pending:
            stats.pending_bytes += storage.native_size;
            break;
        case RackStorageStatus::Active:
            stats.active_bytes += storage.native_size;
            break;
        case RackStorageStatus::Releasing:
            stats.releasing_bytes += storage.native_size;
            break;
        case RackStorageStatus::Retired:
            stats.retired_bytes += storage.native_size;
            break;
        }
    }
    return stats;
}

void retire_rack_storage(State &ngs, Address address) {
    const std::lock_guard lock(ngs.rack_storage_mutex);
    for (auto &storage : ngs.rack_storage) {
        if (storage.address == address && (storage.status == RackStorageStatus::Active || storage.status == RackStorageStatus::Releasing)) {
            storage.status = RackStorageStatus::Retired;
            return;
        }
    }
}

void begin_system_update(State &ngs, System *system, SceUID thread) {
    const std::lock_guard scheduler_lock(system->voice_scheduler.mutex);
    const std::lock_guard lock(ngs.rack_storage_mutex);
    ngs.update_threads[system].push_back(thread);
    system->voice_scheduler.is_updating = true;
}

void end_system_update(State &ngs, System *system, SceUID thread) {
    const std::lock_guard scheduler_lock(system->voice_scheduler.mutex);
    const std::lock_guard lock(ngs.rack_storage_mutex);
    auto it = ngs.update_threads.find(system);
    if (it != ngs.update_threads.end()) {
        auto &threads = it->second;
        const auto found = std::find(threads.begin(), threads.end(), thread);
        if (found != threads.end())
            threads.erase(found);
        system->voice_scheduler.is_updating = !threads.empty();
        if (threads.empty())
            system->voice_scheduler.condvar.notify_all();
    }
}

bool updating_on_thread(State &ngs, System *system, SceUID thread) {
    const std::lock_guard lock(ngs.rack_storage_mutex);
    const auto it = ngs.update_threads.find(system);
    return it != ngs.update_threads.end() && std::find(it->second.begin(), it->second.end(), thread) != it->second.end();
}

SystemUpdateScope::SystemUpdateScope(State &state, System *system,
    SceUID thread)
    : state(state)
    , system(system)
    , thread(thread) {
    begin_system_update(state, system, thread);
}

SystemUpdateScope::~SystemUpdateScope() { finish(); }

void SystemUpdateScope::finish() {
    if (active) {
        end_system_update(state, system, thread);
        active = false;
    }
}

bool has_active_updates(State &ngs, System *system) {
    return active_system_updates(ngs, system) != 0;
}

size_t active_system_updates(State &ngs, System *system) {
    const std::lock_guard lock(ngs.rack_storage_mutex);
    const auto it = ngs.update_threads.find(system);
    return it == ngs.update_threads.end() ? 0 : it->second.size();
}

bool has_pending_release_callbacks(State &ngs, System *system) {
    const std::lock_guard lock(ngs.rack_storage_mutex);
    return std::any_of(ngs.rack_storage.begin(), ngs.rack_storage.end(),
        [=](const RackStorage &storage) {
            return storage.owner == system && storage.status == RackStorageStatus::Releasing && storage.release_callback;
        });
}

bool request_rack_release(State &ngs, const MemState &mem, System *system,
    Rack *rack, Address callback) {
    // Scheduler -> registry. No destruction while a queue snapshot can use it.
    const std::lock_guard scheduler_lock(system->voice_scheduler.mutex);
    const Address address = Ptr<Rack>(rack, mem).address();
    {
        const std::lock_guard lock(ngs.rack_storage_mutex);
        const auto it = std::find_if(
            ngs.rack_storage.begin(), ngs.rack_storage.end(),
            [=](const RackStorage &storage) {
                return storage.owner == system && storage.address == address;
            });
        if (it == ngs.rack_storage.end() || it->status != RackStorageStatus::Active)
            return false;
        it->status = RackStorageStatus::Releasing;
        it->release_callback = callback;
        // Preserve the original pending queue's release-request order. The
        // registry contains scalar records, not the Rack/Voice objects.
        std::rotate(it, it + 1, ngs.rack_storage.end());
    }
    disconnect_rack(mem, system, rack);
    return true;
}

std::vector<RackReleaseCompletion>
collect_released_racks(State &ngs, MemState &mem, System *system,
    RackReleaseMode mode) {
    const bool include_callbacks = mode == RackReleaseMode::SystemUpdateCompletions;
    const std::lock_guard scheduler_lock(system->voice_scheduler.mutex);
    std::vector<RackReleaseCompletion> completions;
    if (has_active_updates(ngs, system))
        return completions;
    {
        const std::lock_guard lock(ngs.rack_storage_mutex);
        const auto count = std::count_if(ngs.rack_storage.begin(), ngs.rack_storage.end(),
            [=](const RackStorage &storage) {
                return storage.owner == system && storage.status == RackStorageStatus::Releasing && storage.release_callback && include_callbacks;
            });
        // Allocate completion space before destroying anything. The records are
        // values, never pointers into registry/queue or released backing.
        completions.reserve(count);
    }
    while (true) {
        RackStorage storage{};
        {
            const std::lock_guard lock(ngs.rack_storage_mutex);
            const auto it = std::find_if(ngs.rack_storage.begin(), ngs.rack_storage.end(),
                [=](const RackStorage &entry) {
                    return entry.owner == system && entry.status == RackStorageStatus::Releasing && (include_callbacks || !entry.release_callback);
                });
            if (it == ngs.rack_storage.end())
                break;
            storage = *it;
        }
        destroy_released_rack(ngs, mem, system,
            Ptr<Rack>(storage.address).get(mem));
        {
            const std::lock_guard lock(ngs.rack_storage_mutex);
            const auto it = std::find_if(ngs.rack_storage.begin(), ngs.rack_storage.end(),
                [&](const RackStorage &entry) {
                    return entry.address == storage.address;
                });
            if (it != ngs.rack_storage.end())
                ngs.rack_storage.erase(it);
        }
        free(mem, storage.address);
        LOG_INFO("NGS private Rack reclaimed: handle={:#x}, bytes={}, "
                 "remaining_blocks={}",
            storage.address, storage.native_size, rack_storage_stats(ngs).blocks);
        if (storage.release_callback)
            completions.push_back(
                { storage.release_callback, storage.address, storage.user_data });
    }
    return completions;
}

Address release_rack(State &ngs, MemState &mem, System *system, Rack *rack) {
    if (!rack)
        return 0;
    const std::lock_guard scheduler_lock(system->voice_scheduler.mutex);
    const Address address = Ptr<Rack>(rack, mem).address();
    bool owned = false;
    {
        const std::lock_guard lock(ngs.rack_storage_mutex);
        owned = std::any_of(ngs.rack_storage.begin(), ngs.rack_storage.end(),
            [=](const RackStorage &storage) {
                return storage.owner == system && storage.address == address;
            });
    }
    if (!owned)
        return destroy_released_rack(ngs, mem, system, rack);
    if (!request_rack_release(ngs, mem, system, rack))
        return 0;
    collect_released_racks(ngs, mem, system, RackReleaseMode::SynchronousOnly);
    return address;
}

void reclaim_rack_storage(State &ngs, MemState &mem, System *owner) {
    // No allocator calls while holding the registry lock. The owner must
    // already be destroyed, with its updates and pending releases drained.
    uint64_t bytes = 0;
    size_t blocks = 0;
    while (true) {
        Address address = 0;
        {
            const std::lock_guard lock(ngs.rack_storage_mutex);
            auto it = std::find_if(ngs.rack_storage.begin(), ngs.rack_storage.end(),
                [owner](const RackStorage &storage) {
                    return !owner || storage.owner == owner;
                });
            if (it == ngs.rack_storage.end())
                break;
            address = it->address;
            bytes += it->native_size;
            ++blocks;
            ngs.rack_storage.erase(it);
        }
        free(mem, address);
    }
    if (blocks)
        LOG_INFO("NGS private racks reclaimed: blocks={}, bytes={}", blocks, bytes);
}

namespace {
// Diagnostic records never determine success and never hold the registry
// mutex while formatting logs, allocating, or constructing objects.
struct RackInitTrace {
    uint32_t sample = 0;
    uint32_t required = 0;
    Address handle = 0;
    const char *stage = "entry";
    bool success = false;

    RackInitTrace(State &ngs, const MemState &mem, const SceNgsBufferInfo &info,
        const SceNgsRackDescription &description) {
        if (!ngs.rack_trace_enabled)
            return;
        {
            const std::lock_guard lock(ngs.rack_storage_mutex);
            if (ngs.rack_trace_samples < 8)
                sample = ++ngs.rack_trace_samples;
        }
        if (!sample)
            return;
        const Address definition_address = description.definition.address();
        const uint64_t end = uint64_t(definition_address) + sizeof(VoiceDefinition);
        const bool valid = definition_address && end <= uint64_t(std::numeric_limits<Address>::max()) - KiB(4) && is_valid_addr_range(mem, definition_address, static_cast<Address>(end));
        const uint32_t type = valid
            ? uint32_t(description.definition.get(mem)->type)
            : std::numeric_limits<uint32_t>::max();
        try {
            LOG_INFO(
                "NGS RackInit begin: sample={}, caller={:#x}, capacity={}, "
                "definition={:#x}, definition_valid={}, type={}, voices={}, "
                "channels={}, input_patches={}, output_patches={}",
                sample, info.data.address(), info.size, definition_address, valid,
                type, description.voice_count, description.channels_per_voice,
                description.max_patches_per_input, description.patches_per_output);
        } catch (const std::exception &) {
            // Missing diagnostics leave the call's semantics unchanged.
        }
    }

    ~RackInitTrace() {
        if (!sample)
            return;
        try {
            LOG_INFO("NGS RackInit end: sample={}, success={}, stage={}, "
                     "required={}, handle={:#x}",
                sample, success, stage ? stage : "unknown", required, handle);
        } catch (const std::exception &) {
        }
    }

    bool fail(const char *reason) {
        stage = reason;
        return false;
    }
    void complete(Address result) {
        handle = result;
        success = true;
        stage = "complete";
    }
};

// Takes ownership immediately after alloc; failure before or during registry
// insertion/initialization cannot leak the guest allocation.
struct PendingStorage {
    State &ngs;
    MemState &mem;
    Address address;
    bool committed = false;

    ~PendingStorage() {
        if (committed)
            return;
        {
            const std::lock_guard lock(ngs.rack_storage_mutex);
            auto it = std::find_if(ngs.rack_storage.begin(), ngs.rack_storage.end(),
                [this](const RackStorage &storage) {
                    return storage.address == address;
                });
            if (it != ngs.rack_storage.end())
                ngs.rack_storage.erase(it);
        }
        free(mem, address);
    }
};

// Numeric observations only; the offset never selects the storage policy.
// Leave enough room for is_valid_addr_range's 32-bit page-rounding arithmetic.
bool read_caller_word(const State &ngs, const MemState &mem,
    const SceNgsBufferInfo &info, Address &address,
    uint32_t &word) {
    const uint64_t start = uint64_t(info.data.address()) + ngs.rack_probe_offset;
    const uint64_t end = start + sizeof(word);
    if (uint64_t(ngs.rack_probe_offset) + sizeof(word) > info.size || end > uint64_t(std::numeric_limits<Address>::max()) - KiB(4))
        return false;
    address = static_cast<Address>(start);
    if (!is_valid_addr_range(mem, address, static_cast<Address>(end)))
        return false;
    std::memcpy(&word, Ptr<uint8_t>(address).get(mem), sizeof(word));
    return true;
}
} // namespace

bool init_rack_storage(State &ngs, MemState &mem, System *system,
    const SceNgsBufferInfo &init_info,
    const SceNgsRackDescription &description,
    Ptr<Rack> &handle) {
    RackInitTrace trace(ngs, mem, init_info, description);
    if (!ngs.private_rack_storage) {
        SceNgsBufferInfo effective = init_info;
        if (!init_rack(ngs, mem, system, &effective, &description, &trace.stage))
            return false;
        handle = effective.data.cast<Rack>();
        trace.complete(handle.address());
        return true;
    }

    uint32_t native_required = 0;
    RackParameterLayout layout;
    if (!system || !init_info.data)
        return trace.fail("missing_system_or_caller");
    if (!Rack::get_required_memspace_size_checked(mem, description, native_required) || !plan_rack_parameters(mem, description, layout))
        return trace.fail("description_or_size_validation");
    const uint32_t required = layout.required_size;
    trace.required = required;
    if (init_info.size < required)
        return trace.fail("caller_capacity");
    // Native objects have their own alignment. Guest parameters use 32-bit
    // descriptors; preserve observed 4-byte callers instead of imposing a new
    // 16-byte rejection (the query sizes are intentionally unchanged here).
    if (init_info.data.address() % alignof(SceNgsParamsDescriptor) != 0)
        return trace.fail("caller_alignment");
    if (init_info.data.address() < mem.host_page_size || !is_valid_addr_len(mem, init_info.data.address(), init_info.size))
        return trace.fail("caller_range");

    const unsigned alignment = std::max({ alignof(Rack), alignof(Voice), alignof(Patch) });
    // alloc_aligned adds alignment and rounds to pages using 32-bit math.
    // Reject capacities that cannot fit the allocator's guest main region.
    if (uint64_t(native_required) + alignment + KiB(4) >= (uint64_t(1) << 32) - user_main_memory_start)
        return trace.fail("allocator_capacity");
    const Address address = alloc_aligned(mem, native_required, "NGS private Rack", alignment);
    if (!address)
        return trace.fail("guest_allocation");
    PendingStorage pending{ ngs, mem, address };
    try {
        // Lock order, where both are needed, is scheduler -> registry.
        const std::lock_guard scheduler_lock(system->voice_scheduler.mutex);
        uint32_t sample = 0;
        {
            const std::lock_guard lock(ngs.rack_storage_mutex);
            if (ngs.rack_probe_enabled && ngs.rack_probe_samples < 8)
                sample = ++ngs.rack_probe_samples;
        }
        Address probe_address = 0;
        uint32_t before = 0;
        const bool before_valid = sample && read_caller_word(ngs, mem, init_info, probe_address, before);
        {
            const std::lock_guard lock(ngs.rack_storage_mutex);
            const uint64_t caller_begin = init_info.data.address();
            const uint64_t caller_end = caller_begin + init_info.size;
            const auto overlaps = [&](const RackStorage &entry) {
                return (entry.status != RackStorageStatus::Retired && caller_begin < uint64_t(entry.caller_address) + entry.caller_capacity && uint64_t(entry.caller_address) < caller_end)
                    || (caller_begin < uint64_t(entry.address) + entry.native_size && uint64_t(entry.address) < caller_end);
            };
            // Reserve the caller range atomically with registry insertion,
            // including against initialization on another System.
            if (std::any_of(ngs.rack_storage.begin(), ngs.rack_storage.end(),
                    overlaps))
                return trace.fail("caller_in_use");
            for (const auto *live_system : ngs.systems) {
                const uint64_t system_begin = live_system->memspace.address();
                if (caller_begin < system_begin + sizeof(System) && system_begin < caller_end)
                    return trace.fail("caller_overlaps_system");
            }
            ngs.rack_storage.push_back(
                { system, address, native_required, init_info.data.address(), init_info.size,
                    RackStorageStatus::Pending, 0, description.unk14.address() });
        }
        SceNgsBufferInfo effective = init_info;
        effective.data = Ptr<void>(address);
        effective.size = native_required;
        if (!init_rack(ngs, mem, system, &effective, &description, &trace.stage,
                init_info.data, &layout))
            return false;
        {
            const std::lock_guard lock(ngs.rack_storage_mutex);
            auto it = std::find_if(ngs.rack_storage.begin(), ngs.rack_storage.end(),
                [address](const RackStorage &storage) {
                    return storage.address == address;
                });
            it->status = RackStorageStatus::Active;
        }
        pending.committed = true;
        handle = Ptr<Rack>(address);
        trace.complete(address);
        if (sample) {
            Address after_address = 0;
            uint32_t after = 0;
            const bool after_valid = read_caller_word(ngs, mem, init_info, after_address, after);
            // Failure to format a diagnostic must not change an already
            // committed successful RackInit into an error or reclaim it.
            try {
                LOG_INFO("NGS caller word probe: sample={}, caller={:#x}, capacity={}, "
                         "required={}, voices={}, offset={}, address={:#x}, "
                         "before_valid={}, before={:#x}, after_valid={}, after={:#x}, "
                         "unchanged={}",
                    sample, init_info.data.address(), init_info.size, required,
                    description.voice_count, ngs.rack_probe_offset, probe_address,
                    before_valid, before, after_valid, after,
                    before_valid && after_valid && probe_address == after_address && before == after);
            } catch (const std::exception &) {
                // Missing samples are reported as unobserved by the launcher.
            }
        }
    } catch (const std::exception &error) {
        LOG_ERROR("NGS private Rack initialization failed: {}", error.what());
        return trace.fail("host_exception");
    }
    try {
        const auto stats = rack_storage_stats(ngs);
        LOG_INFO("NGS private Rack with packed caller parameters: caller={:#x}, handle={:#x}, caller_capacity={}, guest_required={}, native_required={}, voices={}, active_bytes={}",
            init_info.data.address(), address, init_info.size, required, native_required,
            description.voice_count, stats.active_bytes);
    } catch (const std::exception &) {
        // Diagnostics cannot change the already committed result.
    }
    return true;
}
} // namespace ngs
