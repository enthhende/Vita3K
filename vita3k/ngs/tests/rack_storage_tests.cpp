// Local experimental fixtures; GPL-2.0-or-later, like Vita3K.
#include <gtest/gtest.h>
#include <kernel/state.h>
#include <mem/state.h>
#include <ngs/state.h>
#include <ngs/system.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <future>
#include <limits>
#include <new>
#include <stdexcept>
#include <thread>

namespace {
thread_local int allocations_until_failure = -1;
}

// Failure injection lives only in the fixture executable. The linked NGS
// library is the same one used by the application, without test-only hooks.
void *operator new(std::size_t size) {
    if (allocations_until_failure == 0) {
        allocations_until_failure = -1;
        throw std::bad_alloc();
    }
    if (allocations_until_failure > 0)
        --allocations_until_failure;
    if (void *pointer = std::malloc(size ? size : 1))
        return pointer;
    throw std::bad_alloc();
}
void *operator new[](std::size_t size) { return ::operator new(size); }
void operator delete(void *pointer) noexcept { std::free(pointer); }
void operator delete[](void *pointer) noexcept { std::free(pointer); }
void operator delete(void *pointer, std::size_t) noexcept {
    std::free(pointer);
}
void operator delete[](void *pointer, std::size_t) noexcept {
    std::free(pointer);
}

namespace {
// A module substitutes only the guest callback's unlocked region. The real
// scheduler, raw-pointer snapshot and reclamation paths still execute.
class CallbackBoundaryModule final : public ngs::Module {
public:
    std::function<void()> callback;
    int calls = 0;
    bool process(KernelState &, const MemState &, SceUID, ngs::ModuleData &,
        std::unique_lock<std::recursive_mutex> &scheduler_lock,
        std::unique_lock<std::mutex> &voice_lock) override {
        ++calls;
        voice_lock.unlock();
        scheduler_lock.unlock();
        callback();
        scheduler_lock.lock();
        voice_lock.lock();
        return false;
    }
    uint32_t get_buffer_parameter_size() const override { return 0; }
};

class RackStorageTest : public testing::Test {
protected:
    MemState mem;
    ngs::State state;
    ngs::System *system = nullptr;
    SceNgsRackDescription description{};
    std::vector<Address> caller_allocations;

    void SetUp() override {
        ASSERT_TRUE(init(mem, false));
        ASSERT_TRUE(ngs::init(state, mem));
        state.private_rack_storage = true;
        SceNgsSystemInitParams params{ 4, 128, 512, 48000, 0 };
        const Address address = caller_memory(sizeof(ngs::System));
        ASSERT_TRUE(ngs::init_system(state, mem, &params, Ptr<void>(address),
            sizeof(ngs::System)));
        system = Ptr<ngs::System>(address).get(mem);
        description.definition = ngs::get_voice_definition(
            state, mem, ngs::BussType::BUSS_SIMPLE_ATRAC9);
        description.voice_count = 32;
        description.channels_per_voice = 1;
        description.patches_per_output = 2;
    }

    void TearDown() override {
        if (!mem.memory)
            return;
        ngs::deinit(state, mem);
        EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
        for (Address address : caller_allocations)
            free(mem, address);
        deinit_mem(mem);
    }

    Address caller_memory(uint32_t size) {
        Address address = alloc(mem, size, "NGS fixture caller");
        EXPECT_NE(address, 0u);
        if (address)
            caller_allocations.push_back(address);
        return address;
    }

    uint32_t native_size() {
        return ngs::Rack::get_required_memspace_size(mem, &description);
    }
    uint32_t required_size() {
        if (!state.private_rack_storage)
            return native_size();
        ngs::RackParameterLayout layout;
        EXPECT_TRUE(ngs::plan_rack_parameters(mem, description, layout));
        return layout.required_size;
    }

    size_t live_racks() {
        return std::count_if(system->racks.begin(), system->racks.end(),
            [](auto *rack) { return rack != nullptr; });
    }

    void release_system_and_storage() {
        auto *owner = system;
        ngs::release_system(state, mem, system);
        system = nullptr;
        ngs::reclaim_rack_storage(state, mem, owner);
    }
};

TEST_F(RackStorageTest, PackedParametersPreserveNativeInitialValuesAndCallerPadding) {
    ASSERT_EQ(sizeof(ngs::Rack), 112u);
    ASSERT_EQ(sizeof(ngs::Voice), 248u);
    ASSERT_EQ(sizeof(ngs::Patch), 36u);
    ASSERT_EQ(sizeof(ngs::System), 280u);
    const uint32_t size = required_size();
    ASSERT_EQ(size, 10496u);
    ASSERT_EQ(native_size(), 33648u);
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size + 32)), size + 32 };
    auto *caller = info.data.cast<uint8_t>().get(mem);
    std::memset(caller, 0xA5, info.size);
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(ngs::init_rack_storage(state, mem, system, info, description, handle));
    auto *rack = handle.get(mem);
    const auto in_backing = [&](Address address, uint32_t bytes) {
        return address >= handle.address() && uint64_t(address) + bytes <= uint64_t(handle.address()) + native_size();
    };
    std::vector<bool> parameter_byte(info.size, false);
    uint32_t native_cursor = sizeof(ngs::Rack);
    for (const auto voice_handle : rack->voices) {
        ASSERT_TRUE(in_backing(voice_handle.address(), sizeof(ngs::Voice)));
        native_cursor += sizeof(ngs::Voice);
        for (auto &data : voice_handle.get(mem)->datas) {
            if (data.info.size) {
                ASSERT_GE(data.info.data.address(), info.data.address());
                const auto offset = data.info.data.address() - info.data.address();
                ASSERT_LE(uint64_t(offset) + data.info.size, size);
                std::fill(parameter_byte.begin() + offset, parameter_byte.begin() + offset + data.info.size, true);
                EXPECT_EQ(std::memcmp(data.info.data.get(mem), Ptr<void>(handle.address() + native_cursor).get(mem), data.info.size), 0);
            } else {
                EXPECT_FALSE(data.info.data);
            }
            native_cursor += ((data.info.size + 3) & ~uint32_t(3)) * 2;
        }
    }
    auto *voice = rack->voices[0].get(mem);
    auto &data = voice->datas[1];
    auto *locked = data.lock_params(mem);
    ASSERT_TRUE(locked);
    locked->data.cast<uint8_t>().get(mem)[4] = 0x5A;
    ASSERT_TRUE(data.unlock_params(mem));
    EXPECT_EQ(data.get_parameters<uint8_t>(mem)[4], 0x5A);
    const auto patch = voice->patch(mem, 0, 0, 0, rack->voices[0], rack->voices[1]);
    ASSERT_TRUE(patch);
    EXPECT_TRUE(in_backing(patch.address(), sizeof(ngs::Patch)));
    for (size_t i = 0; i < info.size; ++i)
        if (!parameter_byte[i])
            EXPECT_EQ(caller[i], 0xA5) << "outside parameter span: " << i;
    EXPECT_EQ(ngs::rack_storage_stats(state).active_bytes, native_size());
}

TEST_F(RackStorageTest, BaselinePolicyReproducesSentinelOverwrite) {
    state.private_rack_storage = false;
    const uint32_t size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    auto *caller = info.data.cast<uint8_t>().get(mem);
    const uint32_t sentinel = 0x812627FC;
    std::memcpy(caller + 14796, &sentinel, sizeof(sentinel));
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    EXPECT_EQ(handle.address(), info.data.address());
    uint32_t after;
    std::memcpy(&after, caller + 14796, sizeof(after));
    EXPECT_EQ(after, 0u);
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
}

TEST_F(RackStorageTest, AllDefinitionsAtQueriedCapacity) {
    // 18 definitions x 2 channels x 2 patch counts x 2 capacities x
    // 2 storage policies. One Voice keeps this a game-free boundary fixture.
    state.rack_probe_enabled = false;
    for (uint32_t type = 0; type < uint32_t(ngs::BussType::BUSS_MAX); ++type) {
        for (int channels : { 1, 2 }) {
            for (int patches : { 0, 1 }) {
                for (uint32_t extra : { 0u, 4u }) {
                    for (bool private_storage : { false, true }) {
                        SCOPED_TRACE(testing::Message()
                            << "type=" << type << " channels=" << channels
                            << " patches=" << patches << " extra=" << extra
                            << " private=" << private_storage);
                        description.definition = ngs::get_voice_definition(
                            state, mem, static_cast<ngs::BussType>(type));
                        description.voice_count = 1;
                        description.channels_per_voice = channels;
                        description.max_patches_per_input = 66;
                        description.patches_per_output = patches;
                        state.private_rack_storage = private_storage;
                        const auto size = required_size();
                        uint32_t checked = 0;
                        ASSERT_TRUE(ngs::Rack::get_required_memspace_size_checked(
                            mem, description, checked));
                        ASSERT_EQ(native_size(), checked);
                        SceNgsBufferInfo info{ Ptr<void>(caller_memory(size + extra)),
                            size + extra };
                        auto *caller = info.data.cast<uint8_t>().get(mem);
                        std::memset(caller, 0xA5, info.size);
                        const std::vector<uint8_t> before(caller, caller + info.size);
                        state.private_rack_storage = private_storage;
                        const auto blocks = ngs::rack_storage_stats(state).blocks;
                        Ptr<ngs::Rack> handle;
                        const bool success = ngs::init_rack_storage(
                            state, mem, system, info, description, handle);
                        std::printf("NGS_MATRIX type=%u channels=%d patches=%d extra=%u "
                                    "private=%d required=%u success=%d\n",
                            type, channels, patches, extra, private_storage, size,
                            success);
                        EXPECT_TRUE(success);

                        if (success) {
                            EXPECT_EQ(handle.get(mem)->voices.size(), 1u);
                            EXPECT_EQ(handle.get(mem)->vdef->type,
                                static_cast<ngs::BussType>(type));
                            for (const auto voice : handle.get(mem)->voices) {
                                for (const auto &data : voice.get(mem)->datas) {
                                    if (!data.info.size)
                                        continue;
                                    EXPECT_GE(data.info.data.address(), info.data.address());
                                    EXPECT_LE(uint64_t(data.info.data.address()) + uint64_t(data.info.size) * (private_storage ? 1 : 2),
                                        uint64_t(info.data.address()) + info.size);
                                }
                            }
                            if (private_storage) {
                                std::vector<bool> touched(info.size, false);
                                for (auto h : handle.get(mem)->voices)
                                    for (const auto &data : h.get(mem)->datas)
                                        if (data.info.size) {
                                            const auto offset = data.info.data.address() - info.data.address();
                                            std::fill(touched.begin() + offset, touched.begin() + offset + data.info.size, true);
                                        }
                                for (size_t i = 0; i < info.size; ++i)
                                    if (!touched[i])
                                        EXPECT_EQ(caller[i], before[i]);
                            }
                            ngs::release_rack(state, mem, system, handle.get(mem));
                        } else {
                            EXPECT_FALSE(handle);
                            EXPECT_EQ(ngs::rack_storage_stats(state).blocks, blocks);
                        }
                        EXPECT_EQ(live_racks(), 0u);
                    }
                }
            }
        }
    }
}

TEST_F(RackStorageTest, ReadOnlyProbeBoundsAndEightSampleLimit) {
    description.definition = ngs::get_voice_definition(state, mem, ngs::BussType::BUSS_MASTER);
    description.voice_count = 1;
    state.rack_probe_enabled = true;
    state.rack_probe_offset = 0;
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    auto *caller = info.data.cast<uint8_t>().get(mem);
    std::memset(caller, 0xA5, size);
    const std::vector<uint8_t> before(caller, caller + size);
    for (uint32_t sample = 1; sample <= 10; ++sample) {
        // Last two reads must be skipped by the eight-sample cap.
        if (sample >= 9)
            state.rack_probe_offset = std::numeric_limits<uint32_t>::max();
        Ptr<ngs::Rack> handle;
        ASSERT_TRUE(
            ngs::init_rack_storage(state, mem, system, info, description, handle));
        EXPECT_EQ(state.rack_probe_samples, std::min(sample, 8u));
        EXPECT_EQ(std::memcmp(caller, before.data(), size), 0);
        ngs::release_rack(state, mem, system, handle.get(mem));
    }
    // An opted-in, overflowing offset also safely skips a read before the cap.
    state.rack_probe_samples = 0;
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    EXPECT_EQ(state.rack_probe_samples, 1u);
    EXPECT_EQ(std::memcmp(caller, before.data(), size), 0);
}

TEST_F(RackStorageTest, EmptyParameterMasterInitializesOutputAndZeroVoiceRack) {
    description.definition = ngs::get_voice_definition(state, mem, ngs::BussType::BUSS_MASTER);
    description.voice_count = 1;
    description.channels_per_voice = 2;
    description.max_patches_per_input = 67;
    description.patches_per_output = 0;
    const auto size = required_size();
    ASSERT_EQ(size, 16u);
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    std::memset(info.data.get(mem), 0xA5, size);
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    auto *rack = handle.get(mem);
    ASSERT_EQ(rack->modules.size(), 2u);
    auto *voice = rack->voices[0].get(mem);
    for (auto &data : voice->datas)
        EXPECT_EQ(data.info.size, 0u);
    // Output module must initialize its real host PCM state despite having
    // no guest parameter storage. This does not open an audio device.
    EXPECT_EQ(voice->datas[1].guest_state_data.size(),
        system->granularity * sizeof(uint16_t) * 2);
    EXPECT_TRUE(std::all_of(info.data.cast<uint8_t>().get(mem),
        info.data.cast<uint8_t>().get(mem) + size,
        [](uint8_t byte) { return byte == 0xA5; }));
    ngs::release_rack(state, mem, system, rack);
    description.voice_count = 0;
    info = { Ptr<void>(caller_memory(required_size())), required_size() };
    ASSERT_EQ(info.size, 16u);
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    EXPECT_TRUE(handle.get(mem)->voices.empty());
}

TEST_F(RackStorageTest, TraceIncludesRejectionAndLimitsAllAttemptsToEight) {
    state.rack_trace_enabled = true;
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size - 1 };
    Ptr<ngs::Rack> handle(0x12345678);
    EXPECT_FALSE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    EXPECT_EQ(state.rack_trace_samples, 1u);
    EXPECT_EQ(handle.address(), 0x12345678u);
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
    info.size = size;
    for (uint32_t attempt = 2; attempt <= 10; ++attempt) {
        ASSERT_TRUE(
            ngs::init_rack_storage(state, mem, system, info, description, handle));
        EXPECT_EQ(state.rack_trace_samples, std::min(attempt, 8u));
        ngs::release_rack(state, mem, system, handle.get(mem));
    }
}

TEST_F(RackStorageTest,
    SynchronousReleaseReturnsHandleValueAndReclaimsBacking) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    Address callback_argument;
    {
        const std::lock_guard lock(system->voice_scheduler.mutex);
        callback_argument = ngs::release_rack(state, mem, system, handle.get(mem));
    }
    // Tests the production helper consumed by the async scheduler. Does not
    // execute a guest callback or claim live scheduler-thread coverage.
    EXPECT_EQ(callback_argument, handle.address());
    EXPECT_EQ(live_racks(), 0u);
    auto stats = ngs::rack_storage_stats(state);
    EXPECT_EQ(stats.active_bytes, 0u);
    EXPECT_EQ(stats.retired_bytes, 0u);
    EXPECT_EQ(stats.releasing_bytes, 0u);
    EXPECT_FALSE(is_valid_addr(mem, handle.address()));
    release_system_and_storage();
    EXPECT_FALSE(is_valid_addr(mem, handle.address()));
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
    ngs::reclaim_rack_storage(state, mem); // No double free.
}

TEST_F(RackStorageTest,
    SystemEndReclaimsActiveRacksAfterEarlierBackingWasFreed) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    Ptr<ngs::Rack> retired, active;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, retired));
    {
        const std::lock_guard lock(system->voice_scheduler.mutex);
        ngs::release_rack(state, mem, system, retired.get(mem));
    }
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, active));
    // Reuse is permitted only after unlinking and the last update has ended.
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 1u);
    release_system_and_storage();
    EXPECT_FALSE(is_valid_addr(mem, retired.address()));
    EXPECT_FALSE(is_valid_addr(mem, active.address()));
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
}

TEST_F(RackStorageTest, RepeatedReleaseDoesNotAccumulatePrivateBacking) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    const auto available = mem_available(mem);
    for (size_t iteration = 0; iteration < 1024; ++iteration) {
        SCOPED_TRACE(iteration);
        Ptr<ngs::Rack> handle;
        ASSERT_TRUE(
            ngs::init_rack_storage(state, mem, system, info, description, handle));
        ASSERT_EQ(ngs::release_rack(state, mem, system, handle.get(mem)),
            handle.address());
        EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
        EXPECT_EQ(mem_available(mem), available);
    }
}

TEST_F(RackStorageTest, LastUpdateOwnsReclamationAcrossNestedAndOtherThreads) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    auto *rack = handle.get(mem);
    auto *voice = rack->voices[0].get(mem);
    ngs::begin_system_update(state, system, 11);
    ngs::begin_system_update(state, system, 11);
    ngs::begin_system_update(state, system, 22);
    ASSERT_TRUE(ngs::updating_on_thread(state, system, 11));
    ASSERT_EQ(ngs::active_system_updates(state, system), 3u);
    ASSERT_EQ(ngs::release_rack(state, mem, system, rack), handle.address());
    EXPECT_EQ(voice->state, ngs::VOICE_STATE_UNLOADING);
    EXPECT_FALSE(system->voice_scheduler.play(mem, voice));
    EXPECT_FALSE(system->voice_scheduler.resume(mem, voice));
    EXPECT_EQ(ngs::rack_storage_stats(state).releasing_bytes, native_size());
    EXPECT_TRUE(
        ngs::collect_released_racks(state, mem, system,
            ngs::RackReleaseMode::SystemUpdateCompletions)
            .empty());
    EXPECT_TRUE(is_valid_addr(mem, handle.address()));
    ngs::end_system_update(state, system, 11);
    ngs::end_system_update(state, system, 22);
    EXPECT_TRUE(system->voice_scheduler.is_updating);
    EXPECT_TRUE(
        ngs::collect_released_racks(state, mem, system,
            ngs::RackReleaseMode::SystemUpdateCompletions)
            .empty());
    EXPECT_TRUE(is_valid_addr(mem, handle.address()));
    ngs::end_system_update(state, system, 11);
    EXPECT_FALSE(system->voice_scheduler.is_updating);
    EXPECT_TRUE(
        ngs::collect_released_racks(state, mem, system,
            ngs::RackReleaseMode::SystemUpdateCompletions)
            .empty());
    EXPECT_FALSE(is_valid_addr(mem, handle.address()));
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
}

TEST_F(RackStorageTest,
    RealSchedulerDefersDestructionAcrossReleaseAndNestedUpdate) {
    description.voice_count = 2;
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    auto *rack = handle.get(mem);
    KernelState kernel;
    int calls = 0;
    auto module = std::make_unique<CallbackBoundaryModule>();
    module->callback = [&] {
        ++calls;
        EXPECT_EQ(ngs::release_rack(state, mem, system, rack), handle.address());
        EXPECT_TRUE(is_valid_addr(mem, handle.address()));
        // The inner production update sees an empty queue but must not free
        // the outer update's active Voice/Module/lock objects.
        system->voice_scheduler.update(state, kernel, mem, system, 11);
        EXPECT_TRUE(is_valid_addr(mem, handle.address()));
        EXPECT_EQ(ngs::active_system_updates(state, system), 1u);
    };
    rack->modules[0] = std::move(module);
    for (const auto voice : rack->voices)
        ASSERT_TRUE(system->voice_scheduler.play(mem, voice.get(mem)));
    system->voice_scheduler.update(state, kernel, mem, system, 11);
    EXPECT_EQ(calls, 1); // The second raw Voice in queue_copy was skipped.
    EXPECT_TRUE(system->voice_scheduler.queue.empty());
    EXPECT_FALSE(system->voice_scheduler.is_updating);
    EXPECT_EQ(ngs::active_system_updates(state, system), 0u);
    EXPECT_FALSE(is_valid_addr(mem, handle.address()));
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
}

TEST_F(RackStorageTest,
    UpdateScopeUnwindsAfterProcessingExceptionAndCanReclaimLater) {
    description.voice_count = 1;
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    auto *rack = handle.get(mem);
    KernelState kernel;
    auto module = std::make_unique<CallbackBoundaryModule>();
    module->callback = [&] {
        ngs::release_rack(state, mem, system, rack);
        throw std::runtime_error("fixture callback failure");
    };
    rack->modules[0] = std::move(module);
    ASSERT_TRUE(system->voice_scheduler.play(mem, rack->voices[0].get(mem)));
    EXPECT_THROW(system->voice_scheduler.update(state, kernel, mem, system, 11),
        std::runtime_error);
    EXPECT_FALSE(system->voice_scheduler.is_updating);
    EXPECT_EQ(ngs::active_system_updates(state, system), 0u);
    EXPECT_TRUE(is_valid_addr(mem, handle.address()));
    ngs::collect_released_racks(state, mem, system,
        ngs::RackReleaseMode::SystemUpdateCompletions);
    EXPECT_FALSE(is_valid_addr(mem, handle.address()));
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
}

TEST_F(RackStorageTest, OtherHostThreadPinsObjectsUntilItsScopeReturns) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    std::promise<void> entered, resume;
    auto resume_future = resume.get_future();
    std::thread worker([&] {
        ngs::SystemUpdateScope scope{ state, system, 22 };
        entered.set_value();
        resume_future.wait();
    });
    entered.get_future().wait();
    EXPECT_EQ(ngs::release_rack(state, mem, system, handle.get(mem)),
        handle.address());
    EXPECT_TRUE(is_valid_addr(mem, handle.address()));
    EXPECT_EQ(ngs::rack_storage_stats(state).releasing_bytes, native_size());
    EXPECT_TRUE(
        ngs::collect_released_racks(state, mem, system,
            ngs::RackReleaseMode::SystemUpdateCompletions)
            .empty());
    EXPECT_TRUE(is_valid_addr(mem, handle.address()));
    resume.set_value();
    worker.join();
    EXPECT_EQ(ngs::active_system_updates(state, system), 0u);
    ngs::collect_released_racks(state, mem, system,
        ngs::RackReleaseMode::SystemUpdateCompletions);
    EXPECT_FALSE(is_valid_addr(mem, handle.address()));
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
}

TEST_F(RackStorageTest, AsyncCompletionValuesSurviveFreedBackingAndDrainOnce) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    description.unk14 = Ptr<void>(0x13572468);
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    ngs::begin_system_update(state, system, 11);
    ASSERT_TRUE(ngs::request_rack_release(state, mem, system, handle.get(mem),
        0x81001235));
    EXPECT_FALSE(ngs::request_rack_release(state, mem, system, handle.get(mem),
        0x81001239));
    EXPECT_TRUE(
        ngs::collect_released_racks(state, mem, system,
            ngs::RackReleaseMode::SystemUpdateCompletions)
            .empty());
    ngs::end_system_update(state, system, 11);
    EXPECT_TRUE(ngs::collect_released_racks(state, mem, system,
        ngs::RackReleaseMode::SynchronousOnly)
            .empty());
    EXPECT_TRUE(is_valid_addr(mem, handle.address()));
    auto completions = ngs::collect_released_racks(
        state, mem, system, ngs::RackReleaseMode::SystemUpdateCompletions);
    ASSERT_EQ(completions.size(), 1u);
    EXPECT_EQ(completions[0].handle, handle.address());
    EXPECT_EQ(completions[0].callback, 0x81001235u);
    EXPECT_EQ(completions[0].user_data, 0x13572468u);
    EXPECT_FALSE(is_valid_addr(mem, handle.address()));
    EXPECT_TRUE(
        ngs::collect_released_racks(state, mem, system,
            ngs::RackReleaseMode::SystemUpdateCompletions)
            .empty());
    // Values are independent even after System teardown. This is not a guest
    // CPU callback execution test.
    release_system_and_storage();
    EXPECT_EQ(completions[0].user_data, 0x13572468u);
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
}

TEST_F(RackStorageTest, CompletionAllocationFailureLeavesLiveObjectsForRetry) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    ASSERT_TRUE(ngs::request_rack_release(state, mem, system, handle.get(mem),
        0x81001235));
    allocations_until_failure = 0;
    EXPECT_THROW(
        ngs::collect_released_racks(
            state, mem, system, ngs::RackReleaseMode::SystemUpdateCompletions),
        std::bad_alloc);
    allocations_until_failure = -1;
    EXPECT_TRUE(is_valid_addr(mem, handle.address()));
    EXPECT_EQ(handle.get(mem)->voices[0].get(mem)->state,
        ngs::VOICE_STATE_UNLOADING);
    EXPECT_EQ(ngs::rack_storage_stats(state).releasing_bytes, native_size());
    EXPECT_EQ(
        ngs::collect_released_racks(state, mem, system,
            ngs::RackReleaseMode::SystemUpdateCompletions)
            .size(),
        1u);
    EXPECT_FALSE(is_valid_addr(mem, handle.address()));
}

TEST_F(RackStorageTest,
    CrossRackRoutingDoesNotReviveWhenDestinationAddressIsReused) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    Ptr<ngs::Rack> source_rack, destination_rack, replacement;
    ASSERT_TRUE(ngs::init_rack_storage(state, mem, system, info, description,
        source_rack));
    SceNgsBufferInfo destination_info{ Ptr<void>(caller_memory(size)), size };
    ASSERT_TRUE(ngs::init_rack_storage(state, mem, system, destination_info,
        description, destination_rack));
    const auto source_handle = source_rack.get(mem)->voices[0];
    const auto old_destination_handle = destination_rack.get(mem)->voices[0];
    auto *source = source_handle.get(mem);
    const auto patch_handle = source->patch(mem, 0, 0, 0, source_handle, old_destination_handle);
    ASSERT_TRUE(patch_handle);
    auto *patch = patch_handle.get(mem);
    patch->volume_matrix[0][0] = 1;
    ASSERT_NE(ngs::release_rack(state, mem, system, destination_rack.get(mem)),
        0u);
    EXPECT_FALSE(patch->is_active());
    EXPECT_FALSE(patch->dest);
    ASSERT_TRUE(ngs::init_rack_storage(state, mem, system, destination_info,
        description, replacement));
    const auto replacement_handle = replacement.get(mem)->voices[0];
    // The production allocator actually reuses the address in this fixture.
    ASSERT_EQ(replacement_handle.address(), old_destination_handle.address());
    auto *dest = replacement_handle.get(mem);
    ASSERT_TRUE(system->voice_scheduler.play(mem, source));
    ASSERT_TRUE(system->voice_scheduler.play(mem, dest));
    std::vector<float> samples(system->granularity * 2, 0.25f);
    ngs::VoiceProduct product{};
    product.data = reinterpret_cast<uint8_t *>(samples.data());
    ASSERT_TRUE(ngs::deliver_data(mem, system->voice_scheduler.queue, source, 0,
        product));
    EXPECT_TRUE(std::all_of(dest->inputs.inputs[0].begin(),
        dest->inputs.inputs[0].end(),
        [](uint8_t value) { return value == 0; }));
    // Positive control: only an explicit new route can reach the new voice.
    ASSERT_TRUE(source->patch(mem, 0, 0, 0, source_handle, replacement_handle));
    patch->volume_matrix[0][0] = 1;
    ASSERT_TRUE(ngs::deliver_data(mem, system->voice_scheduler.queue, source, 0,
        product));
    EXPECT_FALSE(std::all_of(dest->inputs.inputs[0].begin(),
        dest->inputs.inputs[0].end(),
        [](uint8_t value) { return value == 0; }));
}

TEST_F(RackStorageTest, RoutingRejectsAnotherSystemAsRequiredByApiContract) {
    SceNgsSystemInitParams params{ 4, 128, 512, 48000, 0 };
    const auto system_address = caller_memory(sizeof(ngs::System));
    ASSERT_TRUE(ngs::init_system(state, mem, &params, Ptr<void>(system_address),
        sizeof(ngs::System)));
    auto *other = Ptr<ngs::System>(system_address).get(mem);
    description.voice_count = 1;
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    Ptr<ngs::Rack> source_rack, dest_rack;
    ASSERT_TRUE(ngs::init_rack_storage(state, mem, system, info, description,
        source_rack));
    SceNgsBufferInfo other_info{ Ptr<void>(caller_memory(size)), size };
    ASSERT_TRUE(ngs::init_rack_storage(state, mem, other, other_info, description,
        dest_rack));
    const auto source = source_rack.get(mem)->voices[0];
    const auto dest = dest_rack.get(mem)->voices[0];
    EXPECT_FALSE(source.get(mem)->patch(mem, 0, 0, 0, source, dest));
    SceNgsPatchSetupInfo setup{ source, 0, 0, dest, 0 };
    EXPECT_FALSE(system->voice_scheduler.patch(mem, &setup));
    EXPECT_FALSE(source.get(mem)->patch(mem, 0, 0, 0, source, {}));
}

TEST_F(RackStorageTest,
    CallerAlignmentMappingAndOverflowFailBeforePublication) {
    const auto size = required_size();
    const auto caller_address = caller_memory(size + 16);
    const auto available = mem_available(mem);
    for (const Address address : { caller_address + 1, Address(0x10),
             Address(0x40000000), Address(0xFFFFFFF0) }) {
        SCOPED_TRACE(address);
        SceNgsBufferInfo info{ Ptr<void>(address), size };
        Ptr<ngs::Rack> handle(0x12345678);
        EXPECT_FALSE(
            ngs::init_rack_storage(state, mem, system, info, description, handle));
        EXPECT_EQ(handle.address(), 0x12345678u);
        EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
        EXPECT_EQ(live_racks(), 0u);
        EXPECT_EQ(mem_available(mem), available);
    }
}

TEST_F(RackStorageTest, FourByteCallerRemainsSupportedWithNativeObjectsSeparatelyAligned) {
    const auto size = required_size();
    const auto allocation = caller_memory(size + 16);
    SceNgsBufferInfo info{ Ptr<void>(allocation + 4), size };
    ASSERT_EQ(info.data.address() % 16, 4u);
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(ngs::init_rack_storage(state, mem, system, info, description, handle));
    EXPECT_EQ(handle.address() % alignof(ngs::Rack), 0u);
    auto *voice = handle.get(mem)->voices[0].get(mem);
    EXPECT_EQ(Ptr<ngs::Voice>(voice, mem).address() % alignof(ngs::Voice), 0u);
    auto &data = voice->datas[1];
    auto *locked = data.lock_params(mem);
    ASSERT_TRUE(locked);
    EXPECT_EQ(locked->data.address() % alignof(SceNgsParamsDescriptor), 0u);
    EXPECT_GE(locked->data.address(), info.data.address());
    EXPECT_LE(uint64_t(locked->data.address()) + locked->size, uint64_t(info.data.address()) + size);
    locked->data.cast<uint32_t>().get(mem)[1] = sizeof(SceNgsParamsDescriptor);
    EXPECT_TRUE(data.unlock_params(mem));
    EXPECT_EQ(data.get_parameters<uint32_t>(mem)[1], sizeof(SceNgsParamsDescriptor));
    ngs::release_rack(state, mem, system, handle.get(mem));
    EXPECT_TRUE(is_valid_addr(mem, info.data.address()));
}

TEST_F(RackStorageTest, LiveAndReleasingCallerRangesCannotAliasAnotherRack) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    Ptr<ngs::Rack> a;
    ASSERT_TRUE(ngs::init_rack_storage(state, mem, system, info, description, a));
    const auto available = mem_available(mem);
    Ptr<ngs::Rack> rejected(0x12345678);
    EXPECT_FALSE(
        ngs::init_rack_storage(state, mem, system, info, description, rejected));
    EXPECT_EQ(rejected.address(), 0x12345678u);
    EXPECT_EQ(mem_available(mem), available);
    ASSERT_TRUE(
        ngs::request_rack_release(state, mem, system, a.get(mem), 0x81000001));
    EXPECT_FALSE(
        ngs::init_rack_storage(state, mem, system, info, description, rejected));
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 1u);
    EXPECT_EQ(
        ngs::collect_released_racks(state, mem, system,
            ngs::RackReleaseMode::SystemUpdateCompletions)
            .size(),
        1u);
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, rejected));
    EXPECT_NE(ngs::release_rack(state, mem, system, rejected.get(mem)), 0u);
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
    EXPECT_TRUE(is_valid_addr(mem, info.data.address()));
}

TEST_F(RackStorageTest,
    FailureSweepPreservesCallerUntilCommitAndNeverLeaksBacking) {
    description.voice_count = 1;
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    auto *caller = info.data.cast<uint8_t>().get(mem);
    std::memset(caller, 0xA5, size);
    const auto available = mem_available(mem);
    bool reached_success = false;
    int failures = 0;
    for (int point = 0; point < 256 && !reached_success; ++point) {
        Ptr<ngs::Rack> handle(0x12345678);
        allocations_until_failure = point;
        const bool success = ngs::init_rack_storage(state, mem, system, info, description, handle);
        allocations_until_failure = -1;
        if (!success)
            EXPECT_TRUE(std::all_of(caller, caller + size,
                [](uint8_t value) { return value == 0xA5; }));
        if (success) {
            reached_success = true;
            ngs::release_rack(state, mem, system, handle.get(mem));
        } else {
            ++failures;
            EXPECT_EQ(handle.address(), 0x12345678u);
        }
        EXPECT_EQ(live_racks(), 0u);
        EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
        EXPECT_EQ(mem_available(mem), available);
    }
    EXPECT_TRUE(reached_success);
    EXPECT_GT(failures, 0);
}

TEST_F(RackStorageTest, InvalidCapacityAndOverflowDoNotPublishOrAllocate) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size - 1 };
    const auto free_before = mem_available(mem);
    Ptr<ngs::Rack> handle(0x12345678);
    EXPECT_FALSE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    EXPECT_EQ(handle.address(), 0x12345678u);
    info.size = std::numeric_limits<uint32_t>::max();
    EXPECT_FALSE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    auto invalid = description;
    invalid.voice_count = std::numeric_limits<int32_t>::max();
    invalid.patches_per_output = std::numeric_limits<int32_t>::max();
    uint32_t checked = 0;
    EXPECT_FALSE(
        ngs::Rack::get_required_memspace_size_checked(mem, invalid, checked));
    invalid = description;
    invalid.voice_count = -1;
    EXPECT_FALSE(
        ngs::Rack::get_required_memspace_size_checked(mem, invalid, checked));
    EXPECT_EQ(mem_available(mem), free_before);
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
    EXPECT_EQ(live_racks(), 0u);
}

TEST_F(RackStorageTest, PartialModuleConstructionRollsBackBeforePublication) {
    // Room for Rack, one Voice and Atrac9's two parameter buffers, then
    // deliberately insufficient room for the next module's buffers.
    const uint32_t tiny = sizeof(ngs::Rack) + sizeof(ngs::Voice) + 96 * 2 + 4;
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(tiny)), tiny };
    const auto free_before = mem_available(mem);
    const char *stage = nullptr;
    EXPECT_FALSE(ngs::init_rack(state, mem, system, &info, &description, &stage));
    EXPECT_STREQ(stage, "parameter_allocation");
    EXPECT_EQ(live_racks(), 0u);
    EXPECT_EQ(mem_available(mem), free_before);
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
}

TEST_F(RackStorageTest, GuestAllocationFailureLeavesNoPendingOwner) {
    const auto size = required_size();
    constexpr uint32_t capacity = 1024 * 1024;
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(capacity)), capacity };
    // Reserve address-space bits, not physical pages, to force the real
    // allocator to fail without committing/zeroing gigabytes of RAM.
    const uint32_t first = uint32_t((uint64_t(info.data.address()) + capacity + KiB(4) - 1) / KiB(4));
    const uint32_t count = uint32_t(((uint64_t(1) << 32) - uint64_t(first) * KiB(4)) / KiB(4));
    ASSERT_GE(mem.allocator.allocate_at(first, count), 0);
    struct Reservation {
        MemState &mem;
        uint32_t first, count;
        ~Reservation() { mem.allocator.free(first, count); }
    } reservation{ mem, first, count };
    Ptr<ngs::Rack> handle(0x12345678);
    EXPECT_FALSE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    EXPECT_EQ(handle.address(), 0x12345678u);
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
    EXPECT_EQ(live_racks(), 0u);
}

TEST_F(RackStorageTest, HostConstructionFailuresReturnOwnedBacking) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    auto *caller = info.data.cast<uint8_t>().get(mem);
    std::memset(caller, 0xA5, size);
    const auto free_before = mem_available(mem);
    // Covers registry insertion, pool metadata, module factories and partial
    // Voice construction. Fail once, so rollback/logging can allocate normally.
    for (int point = 0; point < 40; ++point) {
        Ptr<ngs::Rack> handle(0x12345678);
        allocations_until_failure = point;
        bool success = ngs::init_rack_storage(state, mem, system, info, description, handle);
        allocations_until_failure = -1;
        ASSERT_FALSE(success) << "failure point " << point;
        EXPECT_EQ(handle.address(), 0x12345678u);
        EXPECT_EQ(mem_available(mem), free_before);
        EXPECT_EQ(live_racks(), 0u);
        EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
        EXPECT_TRUE(std::all_of(caller, caller + size,
            [](uint8_t value) { return value == 0xA5; }));
    }
}

TEST_F(RackStorageTest, NgsDeinitDrainsLiveOwnershipBeforeMemoryTeardown) {
    const auto size = required_size();
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(size)), size };
    Ptr<ngs::Rack> handle;
    ASSERT_TRUE(
        ngs::init_rack_storage(state, mem, system, info, description, handle));
    ngs::deinit(state, mem);
    system = nullptr;
    EXPECT_TRUE(state.systems.empty());
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
    EXPECT_FALSE(is_valid_addr(mem, handle.address()));
}
TEST_F(RackStorageTest, FiveQueriedRacksInFixedArenaPreserveSystemAndGuestObject) {
    release_system_and_storage();
    const Address arena = caller_memory(0x14000);
    auto *bytes = Ptr<uint8_t>(arena).get(mem);
    std::memset(bytes, 0xA5, 0x14000);
    constexpr uint32_t system_offset = 0xd440;
    constexpr uint32_t wrapper_offset = 0xd420;
    constexpr uint32_t object_offset = 0xdd5c;
    const uint32_t sentinel = 0x812627fc;
    std::memcpy(bytes + object_offset, &sentinel, sizeof(sentinel));
    SceNgsSystemInitParams params{ 5, 69, 512, 48000, 0 };
    ASSERT_TRUE(ngs::init_system(state, mem, &params, Ptr<void>(arena + system_offset), sizeof(ngs::System)));
    system = Ptr<ngs::System>(arena + system_offset).get(mem);
    const auto wrapper_before = std::vector<uint8_t>(bytes + wrapper_offset, bytes + wrapper_offset + 32);
    const ngs::BussType types[]{ ngs::BussType::BUSS_SIMPLE, ngs::BussType::BUSS_SIMPLE_ATRAC9, ngs::BussType::BUSS_SIMPLE, ngs::BussType::BUSS_REVERB, ngs::BussType::BUSS_MASTER };
    const int counts[]{ 32, 32, 2, 1, 1 };
    const int patches[]{ 2, 2, 2, 1, 0 };
    const uint32_t expected[]{ 10112, 10496, 640, 80, 16 };
    Ptr<ngs::Rack> racks[5];
    Address cursor = arena + 0x2320;
    for (unsigned i = 0; i < 5; ++i) {
        description.definition = ngs::get_voice_definition(state, mem, types[i]);
        description.voice_count = counts[i];
        description.channels_per_voice = i < 2 ? 1 : 2;
        description.patches_per_output = patches[i];
        const uint32_t queried = required_size();
        ASSERT_EQ(queried, expected[i]);
        ASSERT_LE(uint64_t(cursor) + queried, arena + wrapper_offset);
        ASSERT_TRUE(ngs::init_rack_storage(state, mem, system, { Ptr<void>(cursor), queried }, description, racks[i]));
        cursor += queried;
    }
    EXPECT_EQ(cursor - (arena + 0x2320), 21344u);
    EXPECT_EQ(ngs::rack_storage_stats(state).active_bytes, 69596u);
    const std::vector<uint8_t> system_before(bytes + system_offset, bytes + system_offset + sizeof(*system));
    for (auto rack_handle : racks) {
        auto *rack = rack_handle.get(mem);
        for (auto voice_handle : rack->voices) {
            auto *voice = voice_handle.get(mem);
            for (uint32_t i = 0; i < voice->datas.size(); ++i) {
                const auto size = voice->datas[i].info.size;
                if (!size)
                    continue;
                std::vector<uint32_t> block((sizeof(SceNgsModuleParamHeader) + size + 3) / 4, 0);
                auto *header = reinterpret_cast<SceNgsModuleParamHeader *>(block.data());
                header->module_id = i;
                auto *desc = reinterpret_cast<SceNgsParamsDescriptor *>(header + 1);
                desc->size = size;
                ASSERT_TRUE(voice->parse_params(mem, header));
                auto *locked = voice->datas[i].lock_params(mem);
                ASSERT_TRUE(locked);
                EXPECT_EQ(locked->data.address(), voice->datas[i].info.data.address());
                ASSERT_TRUE(voice->datas[i].unlock_params(mem));
            }
        }
    }
    EXPECT_EQ(std::memcmp(system_before.data(), bytes + system_offset, sizeof(*system)), 0);
    EXPECT_EQ(std::memcmp(wrapper_before.data(), bytes + wrapper_offset, 32), 0);
    uint32_t after;
    std::memcpy(&after, bytes + object_offset, sizeof(after));
    EXPECT_EQ(after, sentinel);
    // Exercise the previously crashing queue scan with actual native objects.
    auto *source = racks[1].get(mem)->voices[13].get(mem);
    auto *dest = racks[3].get(mem)->voices[0].get(mem);
    system->voice_scheduler.queue = { source, dest };
    SceNgsPatchSetupInfo routing{};
    routing.source = racks[1].get(mem)->voices[13];
    routing.dest = racks[3].get(mem)->voices[0];
    routing.source_output_subindex = -1;
    EXPECT_TRUE(system->voice_scheduler.patch(mem, &routing));
    release_system_and_storage();
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 0u);
}

TEST_F(RackStorageTest, CallerCannotAliasSystemOrPrivateNativeBacking) {
    description.definition = ngs::get_voice_definition(state, mem, ngs::BussType::BUSS_MASTER);
    description.voice_count = 1;
    const auto size = required_size();
    const std::vector<uint8_t> sys_before(reinterpret_cast<uint8_t *>(system), reinterpret_cast<uint8_t *>(system) + sizeof(*system));
    Ptr<ngs::Rack> handle(0x12345678);
    EXPECT_FALSE(ngs::init_rack_storage(state, mem, system, { system->memspace, size }, description, handle));
    EXPECT_EQ(handle.address(), 0x12345678u);
    EXPECT_EQ(std::memcmp(sys_before.data(), system, sizeof(*system)), 0);
    SceNgsBufferInfo info{ Ptr<void>(caller_memory(65536)), 65536 };
    ASSERT_TRUE(ngs::init_rack_storage(state, mem, system, info, description, handle));
    EXPECT_EQ(ngs::rack_storage_stats(state).active_bytes, native_size());
    Ptr<ngs::Rack> rejected;
    EXPECT_FALSE(ngs::init_rack_storage(state, mem, system, { handle.cast<void>(), size }, description, rejected));
    EXPECT_FALSE(rejected);
    SceNgsSystemInitParams params{ 4, 128, 512, 48000, 0 };
    EXPECT_FALSE(ngs::init_system(state, mem, &params, info.data, sizeof(ngs::System)));
    EXPECT_EQ(ngs::rack_storage_stats(state).blocks, 1u);
}

} // namespace
