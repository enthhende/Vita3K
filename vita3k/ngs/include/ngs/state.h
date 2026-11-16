// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#pragma once

#include <mem/ptr.h>
#include <util/types.h>

#include <map>
#include <mutex>
#include <vector>

struct MemState;

namespace ngs {
struct VoiceDefinition;
struct System;

enum class RackStorageStatus { Pending,
    Active,
    Releasing,
    Retired };

struct RackStorage {
    System *owner;
    Address address;
    uint32_t native_size;
    Address caller_address;
    uint32_t caller_capacity;
    RackStorageStatus status;
    Address release_callback = 0;
    Address user_data = 0;
};

// Independent of the backing and placement objects; safe to deliver after free.
struct RackReleaseCompletion {
    Address callback;
    Address handle;
    Address user_data;
};

struct RackStorageStats {
    uint64_t pending_bytes = 0;
    uint64_t active_bytes = 0;
    uint64_t retired_bytes = 0;
    uint64_t releasing_bytes = 0;
    size_t blocks = 0;
};

struct State {
    Ptr<VoiceDefinition> definitions;
    std::vector<System *> systems;

    // Experimental ownership stays outside guest-placement objects: their
    // sizeof values are used by the game's unchanged memory-size queries.
    bool private_rack_storage = false;
    // Optional read-only caller-relative word samples, at most eight RackInit
    // pairs per NGS session. Counter is guarded by rack_storage_mutex.
    bool rack_probe_enabled = false;
    uint32_t rack_probe_offset = 0;
    uint32_t rack_probe_samples = 0;
    // Independent, opt-in begin/end records cover rejected calls too.
    bool rack_trace_enabled = false;
    uint32_t rack_trace_samples = 0;
    std::mutex rack_storage_mutex;
    std::vector<RackStorage> rack_storage;
    // Kept outside System: sizeof(System) is visible to guest size queries.
    std::map<System *, std::vector<SceUID>> update_threads;
};

bool init(State &ngs, MemState &mem);
void deinit(State &ngs, MemState &mem);
RackStorageStats rack_storage_stats(State &ngs);
void retire_rack_storage(State &ngs, Address address);
void reclaim_rack_storage(State &ngs, MemState &mem, System *owner = nullptr);
void begin_system_update(State &ngs, System *system, SceUID thread);
void end_system_update(State &ngs, System *system, SceUID thread);
// Pins all Rack objects used by one NGS call, including guest callbacks that
// return to code which still uses a Voice. Does not change placement sizeof.
class SystemUpdateScope {
    State &state;
    System *system;
    SceUID thread;
    bool active = true;

public:
    SystemUpdateScope(State &state, System *system, SceUID thread);
    ~SystemUpdateScope();
    SystemUpdateScope(const SystemUpdateScope &) = delete;
    SystemUpdateScope &operator=(const SystemUpdateScope &) = delete;
    void finish();
};
bool updating_on_thread(State &ngs, System *system, SceUID thread);
bool has_active_updates(State &ngs, System *system);
size_t active_system_updates(State &ngs, System *system);
bool has_pending_release_callbacks(State &ngs, System *system);
bool request_rack_release(State &ngs, const MemState &mem, System *system, struct Rack *rack, Address callback = 0);
enum class RackReleaseMode { SynchronousOnly,
    SystemUpdateCompletions };
std::vector<RackReleaseCompletion> collect_released_racks(State &ngs, MemState &mem, System *system, RackReleaseMode mode);
} // namespace ngs
