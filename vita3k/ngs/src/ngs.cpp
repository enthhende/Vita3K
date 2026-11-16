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

#include <cpu/state.h>
#include <kernel/state.h>

#include <ngs/modules/atrac9.h>
#include <ngs/state.h>
#include <ngs/system.h>
#include <util/lock_and_find.h>
#include <util/log.h>

#include <util/vector_utils.h>

#include <charconv>
#include <cstdlib>
#include <exception>
#include <limits>
#include <string_view>

namespace ngs {
Rack::Rack(System *mama, const Ptr<void> memspace, const uint32_t memspace_size)
    : MempoolObject(memspace, memspace_size)
    , system(mama) {}

System::System(const Ptr<void> memspace, const uint32_t memspace_size)
    : MempoolObject(memspace, memspace_size)
    , max_voices(0)
    , granularity(0)
    , sample_rate(0) {}

bool Patch::is_active() const { return output_sub_index != -1; }

void VoiceInputManager::init(const uint32_t granularity,
    const uint16_t total_input) {
    inputs.resize(total_input);

    for (auto &input : inputs) {
        // FLTP and maximum channel count
        input.resize(granularity * 8);
    }

    reset_inputs();
}

void VoiceInputManager::reset_inputs() {
    for (auto &input : inputs) {
        std::ranges::fill(input, 0);
    }
}

VoiceInputManager::PCMInput *
VoiceInputManager::get_input_buffer_queue(const int32_t index) {
    if (index >= inputs.size()) {
        return nullptr;
    }

    return &inputs[index];
}

int32_t VoiceInputManager::receive(const MemState &mem, ngs::Patch *patch,
    const VoiceProduct &product) {
    Voice *source = patch->source.get(mem);
    Voice *dest = patch->dest.get(mem);
    if (!source || !dest) {
        return -1;
    }

    PCMInput *input = get_input_buffer_queue(patch->dest_index);

    if (!input) {
        return -1;
    }

    float *dest_buffer = reinterpret_cast<float *>(input->data());
    const float *data_to_mix_in = reinterpret_cast<const float *>(product.data);

    float volume_matrix[2][2];
    memcpy(volume_matrix, patch->volume_matrix, sizeof(volume_matrix));

    // we always use stereo internally, so make sure not to add too many channels
    if (source->rack->channels_per_voice == 1) {
        volume_matrix[1][0] = 0.0f;
        volume_matrix[1][1] = 0.0f;
    }

    if (dest->rack->channels_per_voice == 1) {
        volume_matrix[0][1] = 0.0f;
        volume_matrix[1][1] = 0.0f;
    }

    // Try mixing, also with the use of this volume matrix
    // Dest is our voice to receive this data.
    for (int32_t k = 0; k < dest->rack->system->granularity; k++) {
        dest_buffer[k * 2] = std::clamp(
            dest_buffer[k * 2] + data_to_mix_in[k * 2] * volume_matrix[0][0] + data_to_mix_in[k * 2 + 1] * volume_matrix[1][0],
            -1.0f, 1.0f);
        dest_buffer[k * 2 + 1] = std::clamp(
            dest_buffer[k * 2 + 1] + data_to_mix_in[k * 2] * volume_matrix[0][1] + data_to_mix_in[k * 2 + 1] * volume_matrix[1][1],
            -1.0f, 1.0f);
    }

    return 0;
}

ModuleData::ModuleData()
    : callback(0)
    , user_data(0)
    , is_bypassed(false)
    , flags(0) {}

SceNgsBufferInfo *ModuleData::lock_params(const MemState &mem) {
    const std::lock_guard<std::mutex> guard(*parent->voice_mutex);

    // Save a copy of previous set of data
    if (flags & PARAMS_LOCK) {
        return nullptr;
    }

    const uint8_t *current_data = info.data.cast<const uint8_t>().get(mem);
    last_info.resize(info.size);
    memcpy(last_info.data(), current_data, info.size);

    flags |= PARAMS_LOCK;

    return &info;
}

bool ModuleData::unlock_params(const MemState &mem) {
    const std::lock_guard<std::mutex> guard(*parent->voice_mutex);

    parent->rack->modules[index]->on_param_change(mem, *this);

    if (flags & PARAMS_LOCK) {
        flags &= ~PARAMS_LOCK;
        return true;
    }

    return false;
}

void ModuleData::invoke_callback(KernelState &kernel, const MemState &mem,
    const SceUID thread_id, const uint32_t reason1,
    const uint32_t reason2, Address reason_ptr) {
    return parent->invoke_callback(kernel, mem, thread_id, callback, user_data,
        parent->rack->modules[index]->module_id(),
        reason1, reason2, reason_ptr);
}

void Voice::init(Rack *mama) {
    rack = mama;
    state = VoiceState::VOICE_STATE_AVAILABLE;
    is_pending = false;
    is_paused = false;
    is_keyed_off = false;

    datas.resize(mama->modules.size());

    for (uint32_t i = 0; i < MAX_OUTPUT_PORT; i++)
        patches[i].resize(mama->patches_per_output);

    inputs.init(rack->system->granularity, 1);
    voice_mutex = std::make_unique<std::mutex>();
}

Ptr<Patch> Voice::patch(const MemState &mem, const int32_t index,
    int32_t subindex, int32_t dest_index, Ptr<Voice> source,
    Ptr<Voice> dest) {
    const std::lock_guard<std::mutex> guard(*voice_mutex);
    if (!dest || state == VOICE_STATE_UNLOADING || dest.get(mem)->state == VOICE_STATE_UNLOADING || dest.get(mem)->rack->system != rack->system)
        return {};

    if (index >= MAX_OUTPUT_PORT) {
        // We don't have enough port for you!
        return {};
    }

    // Look if another patch has already been there
    if (subindex == -1) {
        for (int32_t i = 0; i < patches[index].size(); i++) {
            if (!patches[index][i] || (patches[index])[i].get(mem)->output_sub_index == -1) {
                subindex = i;
                break;
            }
        }
    }

    if (subindex >= patches[index].size()) {
        return {};
    }

    if (patches[index][subindex] && patches[index][subindex].get(mem)->output_sub_index != -1) {
        // You just hit an occupied subindex! You won't get to eat, stay in
        // detention.
        return {};
    }

    if (!patches[index][subindex]) {
        // Create the patch incase it's not yet existed
        patches[index][subindex] = rack->alloc_and_init<Patch>(mem);
    }

    Patch *patch = patches[index][subindex].get(mem);

    patch->output_sub_index = subindex;
    patch->output_index = index;
    patch->dest_index = dest_index;
    patch->dest = dest;
    patch->source = source;

    // Initialize the matrix
    memset(patch->volume_matrix, 0, sizeof(patch->volume_matrix));

    return patches[index][subindex];
}

bool Voice::remove_patch(const MemState &mem, const Ptr<Patch> patch) {
    if (!patch || !voice_mutex) {
        return false;
    }
    const std::lock_guard<std::mutex> guard(*voice_mutex);
    bool found = false;
    for (auto &patches_1 : patches) {
        if (std::ranges::contains(patches_1, patch)) {
            found = true;
            break;
        }
    }
    if (!found)
        return false;

    // Try to unroute. Free the destination index
    patch.get(mem)->output_sub_index = -1;

    return true;
}

ModuleData *Voice::module_storage(const uint32_t index) {
    if (index >= datas.size()) {
        return nullptr;
    }

    return &datas[index];
}

void Voice::transition(const MemState &mem, const VoiceState new_state) {
    const VoiceState old = state;
    state = new_state;

    for (size_t i = 0; i < datas.size(); i++) {
        rack->modules[i]->on_state_change(mem, datas[i], old);
    }
}

bool Voice::parse_params(const MemState &mem,
    const SceNgsModuleParamHeader *header) {
    ModuleData *storage = module_storage(header->module_id);

    if (!storage)
        return false;

    if (storage->flags & ModuleData::PARAMS_LOCK)
        return false;

    const auto *descr = reinterpret_cast<const SceNgsParamsDescriptor *>(header + 1);
    if (descr->size > storage->info.size)
        return false;

    memcpy(storage->info.data.get(mem), descr, descr->size);

    return true;
}

SceInt32 Voice::parse_params_block(const MemState &mem,
    const SceNgsModuleParamHeader *header,
    const SceUInt32 size) {
    const SceUInt8 *data = reinterpret_cast<const SceUInt8 *>(header);
    const SceUInt8 *data_end = data + size;

    SceInt32 num_error = 0;

    // after first loop, check if other module exist
    while (data < data_end) {
        if (!parse_params(mem, header))
            num_error++;

        // increment by the size of the header alone + the descriptor size
        data += sizeof(SceNgsModuleParamHeader) + reinterpret_cast<const SceNgsParamsDescriptor *>(header + 1)->size;

        // set new header for next module
        header = reinterpret_cast<const SceNgsModuleParamHeader *>(data);
    }

    return num_error;
}

bool Voice::set_preset(const MemState &mem, const SceNgsVoicePreset *preset) {
    // we ignore the name for now
    const uint8_t *data_origin = reinterpret_cast<const uint8_t *>(preset);

    if (preset->preset_data_offset) {
        const auto *preset_data = reinterpret_cast<const SceNgsModuleParamHeader *>(
            data_origin + preset->preset_data_offset);
        auto nb_errors = parse_params_block(mem, preset_data, preset->preset_data_size);
        if (nb_errors > 0)
            return false;
    }

    if (preset->bypass_flags_offset) {
        const auto *bypass_flags = reinterpret_cast<const SceUInt32 *>(
            data_origin + preset->bypass_flags_offset);
        // should we disable bypass on all modules first?
        for (SceUInt32 i = 0; i < preset->bypass_flags_nb; i++) {
            ModuleData *module_data = module_storage(*bypass_flags);
            if (!module_data)
                return false;
            module_data->is_bypassed = true;

            bypass_flags++;
        }
    }

    return true;
}

void Voice::invoke_callback(KernelState &kernel, const MemState &mem,
    const SceUID thread_id, Ptr<void> callback,
    Ptr<void> user_data, const uint32_t module_id,
    const uint32_t reason1, const uint32_t reason2,
    Address reason_ptr) {
    if (!callback) {
        return;
    }

    const ThreadStateRef thread = kernel.get_thread(thread_id);
    const Address saved_sp = thread->cpu->get_sp();
    const Address callback_info_addr = (saved_sp - sizeof(SceNgsCallbackInfo)) & ~Address(7);
    thread->cpu->set_sp(callback_info_addr);

    SceNgsCallbackInfo *info = Ptr<SceNgsCallbackInfo>(callback_info_addr).get(mem);
    info->rack_handle = Ptr<void>(rack, mem);
    info->voice_handle = Ptr<void>(this, mem);
    info->module_id = module_id;
    info->callback_reason = reason1;
    info->callback_reason_2 = reason2;
    info->callback_ptr = Ptr<void>(reason_ptr);
    info->userdata = user_data;

    try {
        thread->call_guest(callback.address(), { callback_info_addr });
    } catch (...) {
        thread->cpu->set_sp(saved_sp);
        throw;
    }
    thread->cpu->set_sp(saved_sp);
}

void invoke_rack_release_callback(KernelState &kernel, const MemState &mem,
    SceUID thread_id,
    const RackReleaseCompletion &completion) {
    const ThreadStateRef thread = kernel.get_thread(thread_id);
    if (!thread || !completion.callback)
        return;
    const Address saved_sp = thread->cpu->get_sp();
    // This is a public AAPCS32 call boundary (SP % 8 == 0). Reserving the
    // 28-byte payload alone misaligns an otherwise aligned caller stack.
    const Address address = (saved_sp - sizeof(SceNgsCallbackInfo)) & ~Address(7);
    thread->cpu->set_sp(address);
    const SceNgsCallbackInfo info{
        Ptr<void>(), Ptr<void>(completion.handle), 0, 0, 0,
        Ptr<void>(), Ptr<void>(completion.user_data)
    };
    std::memcpy(Ptr<uint8_t>(address).get(mem), &info, sizeof(info));
    try {
        thread->call_guest(completion.callback, { address });
    } catch (...) {
        thread->cpu->set_sp(saved_sp);
        throw;
    }
    thread->cpu->set_sp(saved_sp);
}

uint32_t
System::get_required_memspace_size(SceNgsSystemInitParams *parameters) {
    return sizeof(System);
}

uint32_t Rack::get_required_memspace_size(MemState &mem,
    SceNgsRackDescription *description) {
    uint32_t buffer_size = 0;
    if (description->definition)
        // multiply by 2 because there are 2 copies of each buffer
        buffer_size = 2 * get_voice_definition_size(description->definition.get(mem));

    return sizeof(ngs::Rack) + description->voice_count * (sizeof(ngs::Voice) + buffer_size + description->patches_per_output * description->definition.get(mem)->output_count * sizeof(ngs::Patch));
}

bool Rack::get_required_memspace_size_checked(
    const MemState &mem, const SceNgsRackDescription &description,
    uint32_t &size) {
    if (!description.definition || description.voice_count < 0 || description.patches_per_output < 0 || description.max_patches_per_input < 0 || description.channels_per_voice <= 0)
        return false;
    const Address definition_address = description.definition.address();
    if (uint64_t(definition_address) + sizeof(VoiceDefinition) + KiB(4) > std::numeric_limits<uint32_t>::max() || !is_valid_addr_range(mem, definition_address, definition_address + sizeof(VoiceDefinition)))
        return false;
    auto *definition = description.definition.get(mem);
    if (definition->type >= BussType::BUSS_MAX || definition->output_count > MAX_VOICE_OUTPUT)
        return false;
    const uint64_t parameters = uint64_t(get_voice_definition_size(definition)) * 2;
    const uint64_t patches = uint64_t(description.patches_per_output) * definition->output_count * sizeof(Patch);
    const uint64_t per_voice = sizeof(Voice) + parameters + patches;
    if (per_voice > std::numeric_limits<uint32_t>::max())
        return false;
    const uint64_t total = sizeof(Rack) + uint64_t(description.voice_count) * per_voice;
    if (total > std::numeric_limits<uint32_t>::max())
        return false;
    size = static_cast<uint32_t>(total);
    return true;
}

bool plan_rack_parameters(const MemState &mem,
    const SceNgsRackDescription &description, RackParameterLayout &layout) {
    uint32_t native_required = 0;
    if (!Rack::get_required_memspace_size_checked(mem, description, native_required))
        return false;
    const uint64_t stride = get_voice_definition_parameter_stride(description.definition.get(mem));
    if (stride > std::numeric_limits<uint32_t>::max())
        return false;
    const uint64_t total = stride * uint64_t(description.voice_count);
    if (total > uint64_t(std::numeric_limits<uint32_t>::max()) - 15)
        return false;
    layout = { static_cast<uint32_t>(std::max(uint64_t(16), (total + 15) & ~uint64_t(15))), static_cast<uint32_t>(stride) };
    return true;
}

bool init(State &ngs, MemState &mem) {
    const char *experimental = std::getenv("VITA3K_PRIVATE_NGS_RACKS");
    ngs.private_rack_storage = experimental && std::string_view(experimental) == "1";
    ngs.rack_probe_enabled = false;
    ngs.rack_probe_samples = 0;
    const char *rack_trace = std::getenv("VITA3K_NGS_RACK_TRACE");
    ngs.rack_trace_enabled = ngs.private_rack_storage && rack_trace && std::string_view(rack_trace) == "1";
    ngs.rack_trace_samples = 0;
    if (ngs.rack_trace_enabled)
        LOG_INFO("NGS RackInit trace enabled: limit=8, includes_failures=true");
    const char *probe = std::getenv("VITA3K_NGS_PROBE_OFFSET");
    if (ngs.private_rack_storage && probe) {
        const std::string_view value(probe);
        uint32_t offset = 0;
        const auto parsed = std::from_chars(value.data(), value.data() + value.size(), offset, 10);
        if (parsed.ec == std::errc{} && parsed.ptr == value.data() + value.size()) {
            ngs.rack_probe_enabled = true;
            ngs.rack_probe_offset = offset;
            LOG_INFO(
                "NGS caller word probe enabled: offset={}, limit=8, read_only=true",
                offset);
        } else {
            LOG_WARN(
                "Ignoring invalid VITA3K_NGS_PROBE_OFFSET; decimal uint32 required");
        }
    }
    if (ngs.private_rack_storage)
        LOG_INFO("Experimental NGS private Rack storage enabled; backing reclaimed "
                 "after active NGS calls finish");
    voice_definition_init(ngs, mem);

    return true;
}

void deinit(State &ngs, MemState &mem) {
    while (!ngs.systems.empty()) {
        System *system = ngs.systems.back();
        release_system(ngs, mem, system);
        reclaim_rack_storage(ngs, mem, system);
    }

    reclaim_rack_storage(ngs, mem);
    if (ngs.private_rack_storage)
        LOG_INFO("NGS private Rack shutdown: owned_blocks={}",
            rack_storage_stats(ngs).blocks);

    Atrac9Module::free_swr_contexts();

    ngs.definitions = Ptr<VoiceDefinition>(0);
}

bool init_system(State &ngs, const MemState &mem,
    SceNgsSystemInitParams *parameters, Ptr<void> memspace,
    const uint32_t memspace_size) {
    // This registry lock also protects System ranges used by private Rack init.
    const std::lock_guard registry_lock(ngs.rack_storage_mutex);
    if (ngs.private_rack_storage) {
        if (!memspace || memspace_size < sizeof(System))
            return false;
        const uint64_t begin = memspace.address();
        const uint64_t end = begin + memspace_size;
        if (end > (uint64_t(1) << 32))
            return false;
        for (const auto &entry : ngs.rack_storage) {
            if (begin < uint64_t(entry.address) + entry.native_size && uint64_t(entry.address) < end)
                return false;
            if (entry.status != RackStorageStatus::Retired && begin < uint64_t(entry.caller_address) + entry.caller_capacity && uint64_t(entry.caller_address) < end)
                return false;
        }
        for (const auto *existing : ngs.systems) {
            if (begin < uint64_t(existing->memspace.address()) + sizeof(System) && uint64_t(existing->memspace.address()) < end)
                return false;
        }
    }
    // Reserve first memory allocation for our System struct
    System *sys = memspace.cast<System>().get(mem);
    sys = new (sys) System(memspace, memspace_size);

    sys->racks.resize(parameters->max_racks);

    sys->max_voices = parameters->max_voices;
    sys->granularity = parameters->granularity;
    sys->sample_rate = parameters->sample_rate;

    // Alloc first block for System struct
    if (!sys->alloc_raw(sizeof(System))) {
        return false;
    }

    ngs.systems.push_back(sys);
    return true;
}

namespace {
void cleanup_voice_modules(Rack *rack, Voice *voice, size_t entered_modules) {
    for (size_t i = std::min(
             { entered_modules, rack->modules.size(), voice->datas.size() });
        i > 0; --i)
        rack->modules[i - 1]->cleanup_voice_state(voice->datas[i - 1]);
}

struct RackConstruction {
    const MemState &mem;
    Rack *rack = nullptr;
    size_t constructed_voices = 0;
    size_t entered_modules = 0;
    bool committed = false;

    ~RackConstruction() {
        if (!rack || committed)
            return;
        // Includes a partially initialized last Voice, but never an
        // unconstructed entry from the resized handles vector.
        for (size_t j = constructed_voices; j > 0; --j) {
            Voice *voice = rack->voices[j - 1].get(mem);
            cleanup_voice_modules(rack, voice,
                j == constructed_voices ? entered_modules
                                        : rack->modules.size());
            voice->~Voice();
        }
        rack->~Rack();
    }
};

void destroy_rack_objects(const MemState &mem, System *system, Rack *rack) {
    for (const auto &handle : rack->voices) {
        Voice *voice = handle.get(mem);
        system->voice_scheduler.deque_voice(voice);
        cleanup_voice_modules(rack, voice, rack->modules.size());
        voice->~Voice();
    }
    rack->~Rack();
}
} // namespace

void release_system(State &ngs, const MemState &mem, System *system) {
    // No live updates/callbacks; caller's existing System lifetime contract.
    // Pop before destroying, rather than erasing a vector while iterating it.
    while (!system->racks.empty()) {
        Rack *rack = system->racks.back();
        system->racks.pop_back();
        if (!rack)
            continue;
        const Address address = rack->memspace.address();
        destroy_rack_objects(mem, system, rack);
        retire_rack_storage(ngs, address);
    }
    {
        const std::lock_guard lock(ngs.rack_storage_mutex);
        vector_utils::erase_first(ngs.systems, system);
        ngs.update_threads.erase(system);
    }
    system->~System();
}

bool init_rack(State &ngs, const MemState &mem, System *system,
    SceNgsBufferInfo *init_info,
    const SceNgsRackDescription *description,
    const char **failure_stage, Ptr<void> parameter_memspace,
    const RackParameterLayout *parameter_layout) {
    const auto fail = [failure_stage](const char *stage) {
        if (failure_stage)
            *failure_stage = stage;
        return false;
    };
    if (failure_stage)
        *failure_stage = nullptr;
    if (!system || !init_info || !init_info->data || !description || description->voice_count < 0 || description->patches_per_output < 0 || init_info->size < sizeof(Rack))
        return fail("invalid_core_input");
    RackConstruction construction{ mem };
    try {
        Rack *rack = new (init_info->data.cast<Rack>().get(mem))
            Rack(system, init_info->data, init_info->size);
        construction.rack = rack;
        if (!rack->alloc<Rack>())
            return fail("rack_allocation");
        if (description->definition)
            apply_voice_definition(description->definition.get(mem), rack->modules);
        rack->channels_per_voice = description->channels_per_voice;
        rack->max_patches_per_input = description->max_patches_per_input;
        rack->patches_per_output = description->patches_per_output;
        rack->voices.resize(description->voice_count);
        rack->vdef = description->definition.get(mem);
        for (auto &handle : rack->voices) {
            const auto allocation = rack->alloc<Voice>();
            if (!allocation)
                return fail("voice_allocation");
            Voice *voice = new (allocation.get(mem)) Voice();
            handle = allocation;
            ++construction.constructed_voices;
            construction.entered_modules = 0;
            voice->init(rack);
            for (size_t i = 0; i < rack->modules.size(); ++i) {
                auto &data = voice->datas[i];
                data.info.size = rack->modules[i]->get_buffer_parameter_size();
                data.info.data = rack->alloc_raw(data.info.size);
                const auto second = rack->alloc_raw(data.info.size);
                // Empty parameter modules need no storage. At exact pool
                // capacity alloc_raw(0) may return null, as upstream permits.
                // Keep rejecting failed allocations for non-empty buffers.
                if (data.info.size && (!data.info.data || !second))
                    return fail("parameter_allocation");
                data.parent = voice;
                data.index = static_cast<uint32_t>(i);
                // Cleanup also covers a factory that throws partway through.
                construction.entered_modules = i + 1;
                rack->modules[i]->initialize_voice_data(data);
            }
        }
        if (parameter_memspace) {
            if (!parameter_layout || uint64_t(parameter_memspace.address()) + parameter_layout->required_size > (uint64_t(1) << 32))
                return fail("parameter_binding_range");
            uint64_t cursor = 0;
            const uint64_t native_base = init_info->data.address();
            for (const auto handle : rack->voices) {
                const uint64_t voice_begin = cursor;
                for (const auto &data : handle.get(mem)->datas) {
                    if (data.info.size) {
                        const uint64_t source = data.info.data.address();
                        if (!data.info.data || source < native_base || source - native_base + data.info.size > init_info->size || cursor + data.info.size > parameter_layout->required_size)
                            return fail("parameter_binding_range");
                    }
                    cursor += (uint64_t(data.info.size) + 3) & ~uint64_t(3);
                }
                if (cursor - voice_begin != parameter_layout->voice_stride)
                    return fail("parameter_plan_mismatch");
            }
            // Reserve publication capacity before the first caller write. All
            // factories/allocations and span checks precede this commit.
            system->racks.reserve(system->racks.size() + 1);
            cursor = 0;
            for (const auto handle : rack->voices) {
                for (auto &data : handle.get(mem)->datas) {
                    if (data.info.size) {
                        const Ptr<void> destination(parameter_memspace.address() + static_cast<uint32_t>(cursor));
                        std::memcpy(destination.get(mem), data.info.data.get(mem), data.info.size);
                        data.info.data = destination;
                    } else {
                        data.info.data = Ptr<void>();
                    }
                    cursor += (uint64_t(data.info.size) + 3) & ~uint64_t(3);
                }
            }
        }
        system->racks.push_back(rack);
        construction.committed = true;
        return true;
    } catch (const std::exception &error) {
        LOG_ERROR("NGS Rack construction failed: {}", error.what());
        return fail("host_exception");
    }
}

void disconnect_rack(const MemState &mem, System *system, Rack *rack) {
    // Scheduler mutex is held. Invalidate incoming patches while all involved
    // objects are alive; queue membership alone cannot reject a reused address.
    for (Rack *source_rack : system->racks) {
        if (!source_rack)
            continue;
        for (const auto handle : source_rack->voices) {
            Voice *voice = handle.get(mem);
            const std::lock_guard voice_lock(*voice->voice_mutex);
            for (auto &port : voice->patches) {
                for (const auto patch_handle : port) {
                    if (!patch_handle)
                        continue;
                    Patch *patch = patch_handle.get(mem);
                    if (source_rack == rack || std::find(rack->voices.begin(), rack->voices.end(), patch->dest) != rack->voices.end()) {
                        patch->output_sub_index = -1;
                        patch->source = Ptr<Voice>();
                        patch->dest = Ptr<Voice>();
                    }
                }
            }
        }
    }
    for (const auto handle : rack->voices) {
        Voice *voice = handle.get(mem);
        const std::lock_guard voice_lock(*voice->voice_mutex);
        voice->state = VOICE_STATE_UNLOADING;
        system->voice_scheduler.deque_voice(voice);
    }
}

Address destroy_released_rack(State &ngs, const MemState &mem, System *system,
    Rack *rack) {
    // this function should only be called outside of ngs update and with the
    // scheduler mutex acquired (except when releasing the system)
    if (!rack)
        return 0;

    const Address address = rack->memspace.address();
    // remove from system
    vector_utils::erase_first(system->racks, rack);

    destroy_rack_objects(mem, system, rack);
    retire_rack_storage(ngs, address);
    return address;
}

Ptr<VoiceDefinition> get_voice_definition(State &ngs, MemState &mem,
    ngs::BussType type) {
    return ngs.definitions + static_cast<int>(type);
}
} // namespace ngs
