// Local experimental fixtures; GPL-2.0-or-later, like Vita3K.
#include <SDL3/SDL.h>
#include <cpu/state.h>
#include <gtest/gtest.h>
#include <kernel/state.h>
#include <kernel/thread/thread_state.h>
#include <mem/state.h>
#include <module/module.h>
#include <ngs/state.h>
#include <ngs/system.h>

#include <chrono>
#include <cstring>
#include <functional>
#include <future>
#include <map>
#include <thread>
#include <vector>

DECL_EXPORT(SceInt32, sceNgsVoiceSetPreset, ngs::Voice *, const SceNgsVoicePreset *);
DECL_EXPORT(SceInt32, sceNgsVoiceGetStateData, ngs::Voice *, SceUInt32, void *, SceUInt32);
DECL_EXPORT(int, sceNgsRackGetRequiredMemorySize, ngs::System *, SceNgsRackDescription *, uint32_t *);
DECL_EXPORT(SceUInt32, sceNgsSystemInit, Ptr<void>, uint32_t, SceNgsSystemInitParams *, Ptr<ngs::System> *);
DECL_EXPORT(SceUInt32, sceNgsRackInit, ngs::System *, SceNgsBufferInfo *, const SceNgsRackDescription *, Ptr<ngs::Rack> *);
DECL_EXPORT(SceInt32, sceNgsRackRelease, ngs::Rack *, Ptr<void>);
DECL_EXPORT(SceUInt32, sceNgsVoicePlay, ngs::Voice *);
DECL_EXPORT(SceInt32, sceNgsVoiceKeyOff, ngs::Voice *);
DECL_EXPORT(SceUInt32, sceNgsSystemUpdate, ngs::System *);
DECL_EXPORT(SceInt32, sceNgsSystemRelease, ngs::System *);
DECL_EXPORT(SceInt32, sceNgsVoiceSetFinishedCallback, ngs::Voice *, Ptr<void>, Ptr<void>);
DECL_EXPORT(int, sceNgsVoiceKill, ngs::Voice *);

namespace {
constexpr uint32_t entry_nid = 0xF0010001;
constexpr uint32_t callback_nid = 0xF0010002;
constexpr SceInt32 ngs_error = static_cast<SceInt32>(0x804A0001);

struct ObservedCallback {
    SceUID thread;
    SceNgsCallbackInfo info;
    Address stack_pointer;
};

class RackApiTest : public testing::Test {
protected:
    EmuEnvState env;
    ngs::System *system = nullptr;
    std::vector<Address> allocations;
    std::vector<ObservedCallback> callbacks;
    std::function<void(SceUID)> entry_body;
    std::function<void(SceUID, const SceNgsCallbackInfo &)> callback_body;
    std::map<uint32_t, std::function<void(SceUID)>> other_entries;
    std::promise<void> completed;
    Address entry = 0, callback = 0;
    bool memory_initialized = false, kernel_initialized = false;

    void SetUp() override {
        ASSERT_TRUE(SDL_Init(0));
        ASSERT_TRUE(init(env.mem, false));
        memory_initialized = true;
        env.cfg.current_config.ngs_enable = true;
        ASSERT_TRUE(ngs::init(env.ngs, env.mem));
        env.ngs.private_rack_storage = true;
        ASSERT_TRUE(env.kernel.init(env.mem, [this](CPUState &cpu, uint32_t nid, SceUID thread) {
            if (nid == entry_nid) {
                entry_body(thread);
                completed.set_value();
            } else if (nid == callback_nid) {
                SceNgsCallbackInfo info{};
                std::memcpy(&info, Ptr<void>(cpu.get_reg(0)).get(env.mem), sizeof(info));
                // These values were loaded from the payload by guest ARM LDR
                // instructions before the import, not supplied by the host.
                EXPECT_EQ(cpu.get_reg(1), info.rack_handle.address());
                EXPECT_EQ(cpu.get_reg(2), info.userdata.address());
                EXPECT_EQ(cpu.get_sp() % 8, 0u) << "NGS callback must enter with AAPCS32 stack alignment";
                callbacks.push_back({ thread, info, cpu.get_sp() });
                if (callback_body)
                    callback_body(thread, info);
            } else if (const auto it = other_entries.find(nid); it != other_entries.end()) {
                it->second(thread);
            } else {
                ADD_FAILURE() << "Unexpected guest import " << nid;
            }
            return call_result(uint32_t(0)); }, true));
        kernel_initialized = true;
        entry = import_stub(entry_nid);
        callback = allocate(20);
        const uint32_t callback_words[]{ 0xE5901004, 0xE5902018, 0xEF000000, 0xE12FFF1E, callback_nid };
        std::memcpy(Ptr<void>(callback).get(env.mem), callback_words, sizeof(callback_words));
        SceNgsSystemInitParams params{ 8, 128, 512, 48000, 0 };
        Ptr<ngs::System> handle;
        ASSERT_EQ(export_sceNgsSystemInit(env, 0, "sceNgsSystemInit", Ptr<void>(allocate(sizeof(ngs::System))), sizeof(ngs::System), &params, &handle), 0u);
        system = handle.get(env.mem);
    }

    void TearDown() override {
        if (kernel_initialized)
            env.kernel.deinit(env.mem); // Joins all guest host threads first.
        if (memory_initialized) {
            ngs::deinit(env.ngs, env.mem);
            for (Address address : allocations)
                free(env.mem, address);
            deinit_mem(env.mem);
        }
        SDL_Quit();
    }

    Address allocate(uint32_t size) {
        Address address = alloc(env.mem, size, "NGS API fixture");
        EXPECT_NE(address, 0u);
        allocations.push_back(address);
        return address;
    }

    Address import_stub(uint32_t nid) {
        Address address = allocate(12);
        // ARM: svc #0; bx lr; .word NID. Actual Dynarmic import/return path.
        const uint32_t words[]{ 0xEF000000, 0xE12FFF1E, nid };
        std::memcpy(Ptr<void>(address).get(env.mem), words, sizeof(words));
        return address;
    }

    Ptr<ngs::Rack> make_rack(Address user_data = 0) {
        SceNgsRackDescription description{};
        description.definition = ngs::get_voice_definition(env.ngs, env.mem, ngs::BussType::BUSS_SIMPLE_ATRAC9);
        description.voice_count = 1;
        description.channels_per_voice = 1;
        description.patches_per_output = 1;
        description.unk14 = Ptr<void>(user_data);
        uint32_t size = 0;
        EXPECT_EQ(export_sceNgsRackGetRequiredMemorySize(env, 0, "sceNgsRackGetRequiredMemorySize", system, &description, &size), 0);
        SceNgsBufferInfo buffer{ Ptr<void>(allocate(size)), size };
        Ptr<ngs::Rack> handle;
        EXPECT_EQ(export_sceNgsRackInit(env, 0, "sceNgsRackInit", system, &buffer, &description, &handle), 0u);
        return handle;
    }

    void run_entry() {
        auto ready = completed.get_future();
        auto thread = env.kernel.create_thread(env.mem, "NGS API fixture", Ptr<const void>(entry), 0x10000100, 0, 64 * 1024, 0);
        ASSERT_TRUE(thread);
        ASSERT_EQ(thread->start(0, {}), 0);
        ASSERT_EQ(ready.wait_for(std::chrono::seconds(5)), std::future_status::ready);
        // Stop/join before the test reads observations or starts teardown.
        env.kernel.process_exit();
    }
};

TEST_F(RackApiTest, KeyOffDoesNotCompletePendingAsyncReleaseBeforeSystemUpdate) {
    const auto a = make_rack(0x13572468);
    const auto b = make_rack();
    entry_body = [&](SceUID thread) {
        auto *voice = b.get(env.mem)->voices[0].get(env.mem);
        EXPECT_EQ(export_sceNgsVoicePlay(env, thread, "sceNgsVoicePlay", voice), 0u);
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_TRUE(callbacks.empty());
        EXPECT_EQ(export_sceNgsVoiceKeyOff(env, thread, "sceNgsVoiceKeyOff", voice), 0);
        EXPECT_TRUE(callbacks.empty()) << "Async completion ran in KeyOff";
        EXPECT_TRUE(is_valid_addr(env.mem, a.address())) << "Async backing freed before SystemUpdate";
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].thread, thread);
        EXPECT_EQ(callbacks[0].info.rack_handle.address(), a.address());
        EXPECT_EQ(callbacks[0].info.userdata.address(), 0x13572468u);
        EXPECT_FALSE(is_valid_addr(env.mem, a.address()));
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        EXPECT_EQ(callbacks.size(), 1u);
    };
    run_entry();
}

TEST_F(RackApiTest, ReleaseCallbackPreservesStackAndAapcsAlignment) {
    const auto a = make_rack(0x12345678);
    entry_body = [&](SceUID id) {
        const auto thread = env.kernel.get_thread(id);
        const auto before = thread->cpu->get_sp();
        EXPECT_EQ(before % 8, 0u);
        EXPECT_EQ(export_sceNgsRackRelease(env, id, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsSystemUpdate(env, id, "sceNgsSystemUpdate", system), 0u);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].stack_pointer % 8, 0u);
        EXPECT_EQ(thread->cpu->get_sp(), before);
        EXPECT_FALSE(callbacks[0].info.voice_handle);
        EXPECT_EQ(callbacks[0].info.module_id, 0u);
        EXPECT_EQ(callbacks[0].info.callback_reason, 0u);
        EXPECT_EQ(callbacks[0].info.callback_reason_2, 0u);
        EXPECT_FALSE(callbacks[0].info.callback_ptr);
    };
    run_entry();
}

TEST_F(RackApiTest, ThumbCallbackInterworksAndRestoresCallerControlState) {
    const auto a = make_rack(0xAABBCCDD);
    const Address wrapper = allocate(8);
    // Thumb: ldr r3, [pc, #0]; bx r3; .word ARM callback address.
    const uint16_t thumb_words[]{ 0x4B00, 0x4718 };
    std::memcpy(Ptr<void>(wrapper).get(env.mem), thumb_words, sizeof(thumb_words));
    std::memcpy(Ptr<void>(wrapper + 4).get(env.mem), &callback, sizeof(callback));
    entry_body = [&](SceUID id) {
        const auto thread = env.kernel.get_thread(id);
        const auto before = thread->cpu->get_context();
        EXPECT_EQ(export_sceNgsRackRelease(env, id, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(wrapper | 1)), 0);
        EXPECT_EQ(export_sceNgsSystemUpdate(env, id, "sceNgsSystemUpdate", system), 0u);
        ASSERT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(callbacks[0].info.userdata.address(), 0xAABBCCDDu);
        EXPECT_EQ(callbacks[0].stack_pointer % 8, 0u);
        const auto after = thread->cpu->get_context();
        EXPECT_EQ(after.get_sp(), before.get_sp());
        EXPECT_EQ(after.get_pc(), before.get_pc());
        EXPECT_EQ(after.get_lr(), before.get_lr());
        EXPECT_EQ(after.cpsr, before.cpsr);
    };
    run_entry();
}

TEST_F(RackApiTest, KeyOffCallbackCanQueueAnotherAsyncReleaseWithoutCompletingEither) {
    const auto a = make_rack(1), b = make_rack(2), c = make_rack(3);
    entry_body = [&](SceUID thread) {
        auto *voice = b.get(env.mem)->voices[0].get(env.mem);
        EXPECT_EQ(export_sceNgsVoiceSetFinishedCallback(env, thread, "sceNgsVoiceSetFinishedCallback", voice, Ptr<void>(callback), Ptr<void>(0xB)), 0);
        callback_body = [&](SceUID tid, const SceNgsCallbackInfo &info) {
            if (!info.voice_handle)
                return;
            EXPECT_EQ(export_sceNgsRackRelease(env, tid, "sceNgsRackRelease", c.get(env.mem), Ptr<void>(callback)), 0);
            EXPECT_TRUE(is_valid_addr(env.mem, c.address()));
        };
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsVoicePlay(env, thread, "sceNgsVoicePlay", voice), 0u);
        EXPECT_EQ(export_sceNgsVoiceKeyOff(env, thread, "sceNgsVoiceKeyOff", voice), 0);
        ASSERT_EQ(callbacks.size(), 1u); // Existing KeyOff finished callback only.
        EXPECT_TRUE(callbacks[0].info.voice_handle);
        EXPECT_TRUE(is_valid_addr(env.mem, a.address()));
        EXPECT_TRUE(is_valid_addr(env.mem, c.address()));
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        ASSERT_EQ(callbacks.size(), 3u);
        EXPECT_FALSE(callbacks[1].info.voice_handle);
        EXPECT_FALSE(callbacks[2].info.voice_handle);
        EXPECT_FALSE(is_valid_addr(env.mem, a.address()));
        EXPECT_FALSE(is_valid_addr(env.mem, c.address()));
    };
    run_entry();
}

TEST_F(RackApiTest, AsyncCompletionKeepsQueuedReleaseOrderRatherThanCreationOrder) {
    const auto a = make_rack(1), b = make_rack(2);
    entry_body = [&](SceUID thread) {
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", b.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        ASSERT_EQ(callbacks.size(), 2u);
        // Preserve the original scheduler's queued ReleaseRack FIFO behavior.
        EXPECT_EQ(callbacks[0].info.rack_handle.address(), b.address());
        EXPECT_EQ(callbacks[1].info.rack_handle.address(), a.address());
    };
    run_entry();
}

TEST_F(RackApiTest, SynchronousReleaseCompletesBeforeReturningAndRejectsDuplicateAsyncRequest) {
    const auto a = make_rack(1), b = make_rack(2);
    entry_body = [&](SceUID thread) {
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), {}), 0);
        EXPECT_FALSE(is_valid_addr(env.mem, a.address()));
        EXPECT_TRUE(callbacks.empty());
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", b.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_NE(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", b.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_TRUE(is_valid_addr(env.mem, b.address()));
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        EXPECT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(ngs::rack_storage_stats(env.ngs).blocks, 0u);
    };
    run_entry();
}

TEST_F(RackApiTest, SelfSynchronousReleaseFailsWithoutMutationAndCanBeRetriedAfterKeyOff) {
    const auto a = make_rack(1);
    entry_body = [&](SceUID thread) {
        auto *voice = a.get(env.mem)->voices[0].get(env.mem);
        callback_body = [&](SceUID tid, const SceNgsCallbackInfo &) {
            EXPECT_EQ(export_sceNgsRackRelease(env, tid, "sceNgsRackRelease", a.get(env.mem), {}), ngs_error);
            EXPECT_EQ(export_sceNgsSystemRelease(env, tid, "sceNgsSystemRelease", system), ngs_error);
            EXPECT_TRUE(is_valid_addr(env.mem, a.address()));
            EXPECT_EQ(ngs::rack_storage_stats(env.ngs).releasing_bytes, 0u);
        };
        EXPECT_EQ(export_sceNgsVoiceSetFinishedCallback(env, thread, "sceNgsVoiceSetFinishedCallback", voice, Ptr<void>(callback), {}), 0);
        EXPECT_EQ(export_sceNgsVoicePlay(env, thread, "sceNgsVoicePlay", voice), 0u);
        EXPECT_EQ(export_sceNgsVoiceKeyOff(env, thread, "sceNgsVoiceKeyOff", voice), 0);
        EXPECT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), {}), 0);
        EXPECT_FALSE(is_valid_addr(env.mem, a.address()));
    };
    run_entry();
}

TEST_F(RackApiTest, PendingReleaseBlocksSystemReleaseUntilUpdateAndRetry) {
    const auto a = make_rack(1);
    entry_body = [&](SceUID thread) {
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsSystemRelease(env, thread, "sceNgsSystemRelease", system), ngs_error);
        EXPECT_TRUE(is_valid_addr(env.mem, a.address()));
        EXPECT_TRUE(callbacks.empty());
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        EXPECT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(export_sceNgsSystemRelease(env, thread, "sceNgsSystemRelease", system), 0);
        EXPECT_TRUE(env.ngs.systems.empty());
        system = nullptr;
    };
    run_entry();
}

TEST_F(RackApiTest, CompletionCanReleaseSystemWhileLaterCompletionValuesRemainValid) {
    const auto a = make_rack(1), b = make_rack(2);
    entry_body = [&](SceUID thread) {
        callback_body = [&](SceUID tid, const SceNgsCallbackInfo &) {
            if (callbacks.size() == 1) {
                EXPECT_EQ(export_sceNgsSystemRelease(env, tid, "sceNgsSystemRelease", system), 0);
                system = nullptr;
            }
        };
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", b.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        ASSERT_EQ(callbacks.size(), 2u);
        EXPECT_EQ(callbacks[1].info.rack_handle.address(), b.address());
        EXPECT_EQ(callbacks[1].info.userdata.address(), 2u);
        EXPECT_TRUE(env.ngs.systems.empty());
    };
    run_entry();
}

TEST_F(RackApiTest, CompletionCanQueueReleaseAndReenterSystemUpdate) {
    const auto a = make_rack(1), b = make_rack(2);
    entry_body = [&](SceUID thread) {
        callback_body = [&](SceUID tid, const SceNgsCallbackInfo &info) {
            if (info.rack_handle.address() != a.address())
                return;
            EXPECT_EQ(export_sceNgsRackRelease(env, tid, "sceNgsRackRelease", b.get(env.mem), Ptr<void>(callback)), 0);
            EXPECT_EQ(export_sceNgsSystemUpdate(env, tid, "sceNgsSystemUpdate", system), 0u);
        };
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        EXPECT_EQ(callbacks.size(), 2u);
        EXPECT_EQ(ngs::rack_storage_stats(env.ngs).blocks, 0u);
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        EXPECT_EQ(callbacks.size(), 2u);
    };
    run_entry();
}

TEST_F(RackApiTest, KeyOffCallbackNestedUpdateCannotFreeItsActiveObjects) {
    const auto a = make_rack(1), b = make_rack(2);
    entry_body = [&](SceUID thread) {
        auto *voice = b.get(env.mem)->voices[0].get(env.mem);
        callback_body = [&](SceUID tid, const SceNgsCallbackInfo &info) {
            if (!info.voice_handle)
                return;
            EXPECT_EQ(export_sceNgsRackRelease(env, tid, "sceNgsRackRelease", b.get(env.mem), Ptr<void>(callback)), 0);
            EXPECT_EQ(export_sceNgsSystemUpdate(env, tid, "sceNgsSystemUpdate", system), 0u);
            EXPECT_TRUE(is_valid_addr(env.mem, a.address()));
            EXPECT_TRUE(is_valid_addr(env.mem, b.address()));
            EXPECT_EQ(callbacks.size(), 1u);
        };
        EXPECT_EQ(export_sceNgsVoiceSetFinishedCallback(env, thread, "sceNgsVoiceSetFinishedCallback", voice, Ptr<void>(callback), {}), 0);
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsVoicePlay(env, thread, "sceNgsVoicePlay", voice), 0u);
        EXPECT_EQ(export_sceNgsVoiceKeyOff(env, thread, "sceNgsVoiceKeyOff", voice), 0);
        EXPECT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        EXPECT_EQ(callbacks.size(), 3u);
        EXPECT_EQ(ngs::rack_storage_stats(env.ngs).blocks, 0u);
    };
    run_entry();
}

TEST_F(RackApiTest, SelfSynchronousReleaseInRealSchedulerCallbackCanBeRetried) {
    const auto a = make_rack(1);
    entry_body = [&](SceUID thread) {
        auto *voice = a.get(env.mem)->voices[0].get(env.mem);
        callback_body = [&](SceUID tid, const SceNgsCallbackInfo &) {
            EXPECT_EQ(export_sceNgsRackRelease(env, tid, "sceNgsRackRelease", a.get(env.mem), {}), ngs_error);
            EXPECT_EQ(export_sceNgsSystemRelease(env, tid, "sceNgsSystemRelease", system), ngs_error);
            EXPECT_TRUE(is_valid_addr(env.mem, a.address()));
        };
        EXPECT_EQ(export_sceNgsVoiceSetFinishedCallback(env, thread, "sceNgsVoiceSetFinishedCallback", voice, Ptr<void>(callback), {}), 0);
        EXPECT_EQ(export_sceNgsVoicePlay(env, thread, "sceNgsVoicePlay", voice), 0u);
        // The real default ATRAC9 module finishes with no input buffer, so
        // this uses the production scheduler's finished callback, not a spy.
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        EXPECT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), {}), 0);
        EXPECT_EQ(ngs::rack_storage_stats(env.ngs).blocks, 0u);
    };
    run_entry();
}

TEST_F(RackApiTest, RealSchedulerFinishedCallbackCanRequestItsOwnAsyncRelease) {
    const auto a = make_rack(0xC0FFEE);
    entry_body = [&](SceUID thread) {
        auto *voice = a.get(env.mem)->voices[0].get(env.mem);
        callback_body = [&](SceUID tid, const SceNgsCallbackInfo &info) {
            if (info.voice_handle) {
                EXPECT_EQ(export_sceNgsRackRelease(env, tid, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(callback)), 0);
                EXPECT_TRUE(is_valid_addr(env.mem, a.address()));
            }
        };
        EXPECT_EQ(export_sceNgsVoiceSetFinishedCallback(env, thread, "sceNgsVoiceSetFinishedCallback", voice, Ptr<void>(callback), {}), 0);
        EXPECT_EQ(export_sceNgsVoicePlay(env, thread, "sceNgsVoicePlay", voice), 0u);
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        ASSERT_EQ(callbacks.size(), 2u);
        EXPECT_TRUE(callbacks[0].info.voice_handle);
        EXPECT_FALSE(callbacks[1].info.voice_handle);
        EXPECT_EQ(callbacks[1].info.userdata.address(), 0xC0FFEEu);
        EXPECT_FALSE(is_valid_addr(env.mem, a.address()));
        EXPECT_EQ(ngs::rack_storage_stats(env.ngs).blocks, 0u);
    };
    run_entry();
}

TEST_F(RackApiTest, ReleaseRequestedByCompletionWaitsForNextUpdateUnlessExplicitlyReentered) {
    const auto a = make_rack(1), b = make_rack(2);
    entry_body = [&](SceUID thread) {
        callback_body = [&](SceUID tid, const SceNgsCallbackInfo &info) {
            if (info.rack_handle.address() == a.address())
                EXPECT_EQ(export_sceNgsRackRelease(env, tid, "sceNgsRackRelease", b.get(env.mem), Ptr<void>(callback)), 0);
        };
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        EXPECT_EQ(callbacks.size(), 1u);
        EXPECT_TRUE(is_valid_addr(env.mem, b.address()));
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        EXPECT_EQ(callbacks.size(), 2u);
        EXPECT_FALSE(is_valid_addr(env.mem, b.address()));
    };
    run_entry();
}

TEST_F(RackApiTest, GuestThreadExitDuringCompletionAbandonsLaterCallbacksWithoutBackingLeak) {
    const auto a = make_rack(1), b = make_rack(2);
    entry_body = [&](SceUID thread) {
        callback_body = [&](SceUID tid, const SceNgsCallbackInfo &) {
            if (callbacks.size() == 1)
                env.kernel.get_thread(tid)->exit_delete(0);
        };
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", a.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", b.get(env.mem), Ptr<void>(callback)), 0);
        EXPECT_EQ(export_sceNgsSystemUpdate(env, thread, "sceNgsSystemUpdate", system), 0u);
        EXPECT_EQ(callbacks.size(), 1u);
        EXPECT_EQ(ngs::rack_storage_stats(env.ngs).blocks, 0u);
    };
    run_entry();
}

TEST_F(RackApiTest, OtherGuestThreadSynchronousReleaseWaitsForKeyOffCallbackToReturn) {
    const auto a = make_rack(1);
    auto *voice = a.get(env.mem)->voices[0].get(env.mem);
    std::promise<void> entered, resume, worker_done;
    auto entered_future = entered.get_future();
    auto resume_future = resume.get_future();
    auto worker_future = worker_done.get_future();
    constexpr uint32_t worker_nid = 0xF0010003;
    const auto worker_entry = import_stub(worker_nid);
    callback_body = [&](SceUID, const SceNgsCallbackInfo &) {
        entered.set_value();
        resume_future.wait();
    };
    entry_body = [&](SceUID tid) {
        EXPECT_EQ(export_sceNgsVoiceSetFinishedCallback(env, tid, "sceNgsVoiceSetFinishedCallback", voice, Ptr<void>(callback), {}), 0);
        EXPECT_EQ(export_sceNgsVoicePlay(env, tid, "sceNgsVoicePlay", voice), 0u);
        EXPECT_EQ(export_sceNgsVoiceKeyOff(env, tid, "sceNgsVoiceKeyOff", voice), 0);
    };
    other_entries[worker_nid] = [&](SceUID tid) {
        entered_future.wait();
        EXPECT_EQ(export_sceNgsRackRelease(env, tid, "sceNgsRackRelease", a.get(env.mem), {}), 0);
        worker_done.set_value();
    };
    auto main_done = completed.get_future();
    auto first = env.kernel.create_thread(env.mem, "NGS callback holder", Ptr<const void>(entry), 0x10000100, 0, 64 * 1024, 0);
    auto second = env.kernel.create_thread(env.mem, "NGS release waiter", Ptr<const void>(worker_entry), 0x10000100, 0, 64 * 1024, 0);
    ASSERT_TRUE(first);
    ASSERT_TRUE(second);
    ASSERT_EQ(first->start(0, {}), 0);
    ASSERT_EQ(second->start(0, {}), 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (ngs::rack_storage_stats(env.ngs).releasing_bytes == 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::yield();
    EXPECT_NE(ngs::rack_storage_stats(env.ngs).releasing_bytes, 0u);
    EXPECT_TRUE(is_valid_addr(env.mem, a.address()));
    EXPECT_EQ(worker_future.wait_for(std::chrono::milliseconds(0)), std::future_status::timeout);
    resume.set_value(); // Always unblock before any potentially fatal assertion.
    EXPECT_EQ(main_done.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    EXPECT_EQ(worker_future.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    env.kernel.process_exit();
    EXPECT_FALSE(is_valid_addr(env.mem, a.address()));
    EXPECT_EQ(ngs::rack_storage_stats(env.ngs).blocks, 0u);
}
TEST_F(RackApiTest, PublicQueryAndInitAgreeAcrossDefinitionsAndStorageModes) {
    entry_body = [&](SceUID thread) {
        for (bool private_mode : { false, true }) {
            env.ngs.private_rack_storage = private_mode;
            for (uint32_t type = 0; type < uint32_t(ngs::BussType::BUSS_MAX); ++type) {
                for (int channels : { 1, 2 }) {
                    for (uint32_t extra : { 0u, 4u }) {
                        SCOPED_TRACE(testing::Message() << private_mode << ':' << type << ':' << channels << ':' << extra);
                        SceNgsRackDescription description{};
                        description.definition = ngs::get_voice_definition(env.ngs, env.mem, static_cast<ngs::BussType>(type));
                        description.voice_count = 1;
                        description.channels_per_voice = channels;
                        description.max_patches_per_input = 66;
                        description.patches_per_output = 1;
                        uint32_t size = 0;
                        ASSERT_EQ(export_sceNgsRackGetRequiredMemorySize(env, thread, "sceNgsRackGetRequiredMemorySize", system, &description, &size), 0);
                        if (private_mode) {
                            EXPECT_GE(size, 16u);
                            EXPECT_EQ(size % 16, 0u);
                        } else {
                            EXPECT_EQ(size, ngs::Rack::get_required_memspace_size(env.mem, &description));
                        }
                        SceNgsBufferInfo info{ Ptr<void>(allocate(size + extra)), size + extra };
                        Ptr<ngs::Rack> handle;
                        ASSERT_EQ(export_sceNgsRackInit(env, thread, "sceNgsRackInit", system, &info, &description, &handle), 0u);
                        ASSERT_TRUE(handle);
                        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", handle.get(env.mem), {}), 0);
                        EXPECT_EQ(ngs::rack_storage_stats(env.ngs).blocks, 0u);
                    }
                }
            }
        }
        env.ngs.private_rack_storage = true;
    };
    run_entry();
}

TEST_F(RackApiTest, PresetAndStateCopyRemainObservableWithPackedParameters) {
    const auto rack = make_rack();
    entry_body = [&](SceUID thread) {
        auto *voice = rack.get(env.mem)->voices[0].get(env.mem);
        struct Preset {
            SceNgsVoicePreset preset;
            SceNgsModuleParamHeader header;
            SceNgsParamsDescriptor payload;
            uint32_t marker;
        } packet{};
        packet.preset.preset_data_offset = offsetof(Preset, header);
        packet.preset.preset_data_size = sizeof(packet.header) + sizeof(packet.payload) + sizeof(packet.marker);
        packet.header.module_id = 1;
        packet.payload.size = sizeof(packet.payload) + sizeof(packet.marker);
        packet.marker = 0x1234abcd;
        ASSERT_EQ(export_sceNgsVoiceSetPreset(env, thread, "sceNgsVoiceSetPreset", voice, &packet.preset), 0);
        EXPECT_EQ(voice->datas[1].info.data.cast<uint32_t>().get(env.mem)[2], packet.marker);
        voice->datas[1].guest_state_data = { 0x31, 0x72, 0xa0 };
        uint8_t output[8]{ 0xf1, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xcc, 0xf2 };
        ASSERT_EQ(export_sceNgsVoiceGetStateData(env, thread, "sceNgsVoiceGetStateData", voice, 1, output + 1, 6), 0);
        const uint8_t expected[]{ 0xf1, 0x31, 0x72, 0xa0, 0, 0, 0, 0xf2 };
        EXPECT_EQ(std::memcmp(output, expected, sizeof(output)), 0);
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", rack.get(env.mem), {}), 0);
    };
    run_entry();
}

TEST_F(RackApiTest, QueryAndCapacityFailuresLeaveOutputAndCallerForRetry) {
    entry_body = [&](SceUID thread) {
        SceNgsRackDescription description{};
        description.definition = ngs::get_voice_definition(env.ngs, env.mem, ngs::BussType::BUSS_SIMPLE_ATRAC9);
        description.voice_count = 32;
        description.channels_per_voice = 1;
        description.patches_per_output = 2;
        uint32_t size = 0;
        ASSERT_EQ(export_sceNgsRackGetRequiredMemorySize(env, thread, "sceNgsRackGetRequiredMemorySize", system, &description, &size), 0);
        ASSERT_EQ(size, 10496u);
        const Address caller = allocate(size);
        std::memset(Ptr<void>(caller).get(env.mem), 0xa5, size);
        const std::vector<uint8_t> before(Ptr<uint8_t>(caller).get(env.mem), Ptr<uint8_t>(caller).get(env.mem) + size);
        SceNgsBufferInfo info{ Ptr<void>(caller), size - 1 };
        Ptr<ngs::Rack> handle(0x12345678);
        EXPECT_NE(export_sceNgsRackInit(env, thread, "sceNgsRackInit", system, &info, &description, &handle), 0u);
        EXPECT_EQ(handle.address(), 0x12345678u);
        EXPECT_EQ(std::memcmp(before.data(), info.data.get(env.mem), size), 0);
        EXPECT_EQ(ngs::rack_storage_stats(env.ngs).blocks, 0u);
        auto invalid = description;
        invalid.voice_count = -1;
        uint32_t untouched = 0x55aa55aa;
        EXPECT_NE(export_sceNgsRackGetRequiredMemorySize(env, thread, "sceNgsRackGetRequiredMemorySize", system, &invalid, &untouched), 0);
        EXPECT_EQ(untouched, 0x55aa55aau);
        info.size = size;
        ASSERT_EQ(export_sceNgsRackInit(env, thread, "sceNgsRackInit", system, &info, &description, &handle), 0u);
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease", handle.get(env.mem), {}), 0);
        EXPECT_EQ(ngs::rack_storage_stats(env.ngs).blocks, 0u);
    };
    run_entry();
}

} // namespace
