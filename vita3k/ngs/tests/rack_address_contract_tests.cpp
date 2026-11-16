// Local address-contract investigation, not a proposed hardware conformance
// claim. Reuse the unchanged, production-linked HLE/guest fixture from stages
// 1–3.
#include "rack_api_tests.cpp"

DECL_EXPORT(int, sceNgsRackGetRequiredMemorySize, ngs::System *,
    SceNgsRackDescription *, uint32_t *);
DECL_EXPORT(SceUInt32, sceNgsRackGetVoiceHandle, ngs::Rack *, uint32_t,
    Ptr<ngs::Voice> *);
DECL_EXPORT(SceUInt32, sceNgsVoiceLockParams, ngs::Voice *, SceUInt32,
    SceUInt32, SceNgsBufferInfo *);
DECL_EXPORT(SceInt32, sceNgsVoiceUnlockParams, ngs::Voice *, SceUInt32);
DECL_EXPORT(SceInt32, sceNgsVoiceSetParamsBlock, ngs::Voice *,
    const SceNgsModuleParamHeader *, SceUInt32, SceInt32 *);

namespace {
class RackAddressContractTest : public RackApiTest,
                                public testing::WithParamInterface<bool> {
protected:
    struct Allocation {
        Address caller;
        uint32_t size;
        Ptr<ngs::Rack> handle;
    };
    Allocation make_through_public_api(SceUID thread, int voice_count = 1,
        int patches_per_output = 1) {
        env.ngs.private_rack_storage = GetParam();
        SceNgsRackDescription description{};
        description.definition = ngs::get_voice_definition(
            env.ngs, env.mem, ngs::BussType::BUSS_SIMPLE_ATRAC9);
        description.voice_count = voice_count;
        description.channels_per_voice = 1;
        description.patches_per_output = patches_per_output;
        uint32_t size = 0;
        EXPECT_EQ(export_sceNgsRackGetRequiredMemorySize(
                      env, thread, "sceNgsRackGetRequiredMemorySize", system,
                      &description, &size),
            0);
        const auto caller = allocate(size);
        EXPECT_EQ(caller % 16, 0u);
        std::memset(Ptr<void>(caller).get(env.mem), 0xA5, size);
        SceNgsBufferInfo info{ Ptr<void>(caller), size };
        Ptr<ngs::Rack> handle;
        EXPECT_EQ(export_sceNgsRackInit(env, thread, "sceNgsRackInit", system,
                      &info, &description, &handle),
            0u);
        EXPECT_EQ(info.data.address(), caller);
        EXPECT_EQ(info.size, size);
        return { caller, size, handle };
    }
    ngs::Voice *voice(SceUID thread, const Allocation &rack) {
        Ptr<ngs::Voice> handle;
        EXPECT_EQ(
            export_sceNgsRackGetVoiceHandle(env, thread, "sceNgsRackGetVoiceHandle",
                rack.handle.get(env.mem), 0, &handle),
            0u);
        return handle.get(env.mem);
    }
    void release(SceUID thread, const Allocation &rack) {
        EXPECT_EQ(export_sceNgsRackRelease(env, thread, "sceNgsRackRelease",
                      rack.handle.get(env.mem), {}),
            0);
        // Caller-owned allocation must remain allocated after RackRelease.
        EXPECT_TRUE(is_valid_addr(env.mem, rack.caller));
    }
    static bool inside(Address base, uint32_t capacity,
        const SceNgsBufferInfo &info) {
        return info.data.address() >= base && uint64_t(info.data.address()) + info.size <= uint64_t(base) + capacity;
    }
};

TEST_P(RackAddressContractTest,
    ApiOnlyLockWriteUnlockAndCopyKeepParametersObservable) {
    entry_body = [&](SceUID thread) {
        const auto rack = make_through_public_api(thread);
        const auto *initial_bytes = Ptr<uint8_t>(rack.caller).get(env.mem);
        const std::vector<uint8_t> before_parameter_write(initial_bytes, initial_bytes + rack.size);
        auto *v = voice(thread, rack);
        SceNgsBufferInfo params{};
        EXPECT_EQ(export_sceNgsVoiceLockParams(env, thread, "sceNgsVoiceLockParams",
                      v, 1, SCE_NGS_PARAM_EQ_STRUCT_ID,
                      &params),
            0u);
        ASSERT_GE(params.size, sizeof(SceNgsParamsDescriptor));
        auto *words = params.data.cast<uint32_t>().get(env.mem);
        words[1] = sizeof(SceNgsParamsDescriptor);
        EXPECT_EQ(export_sceNgsVoiceUnlockParams(env, thread,
                      "sceNgsVoiceUnlockParams", v, 1),
            0);
        SceNgsBufferInfo again{};
        EXPECT_EQ(export_sceNgsVoiceLockParams(env, thread, "sceNgsVoiceLockParams",
                      v, 1, SCE_NGS_PARAM_EQ_STRUCT_ID,
                      &again),
            0u);
        EXPECT_EQ(again.data.address(), params.data.address());
        EXPECT_EQ(again.data.cast<uint32_t>().get(env.mem)[1],
            sizeof(SceNgsParamsDescriptor));
        EXPECT_EQ(export_sceNgsVoiceUnlockParams(env, thread,
                      "sceNgsVoiceUnlockParams", v, 1),
            0);
        struct Packet {
            SceNgsModuleParamHeader header;
            SceNgsParamsDescriptor payload;
            uint32_t marker;
        } packet{ { 1, 0 },
            { SCE_NGS_PARAM_EQ_STRUCT_ID,
                sizeof(SceNgsParamsDescriptor) + sizeof(uint32_t) },
            0x13579BDF };
        SceInt32 errors = -1;
        EXPECT_EQ(export_sceNgsVoiceSetParamsBlock(
                      env, thread, "sceNgsVoiceSetParamsBlock", v, &packet.header,
                      sizeof(packet), &errors),
            0);
        EXPECT_EQ(errors, 0);
        EXPECT_EQ(export_sceNgsVoiceLockParams(env, thread, "sceNgsVoiceLockParams",
                      v, 1, SCE_NGS_PARAM_EQ_STRUCT_ID,
                      &again),
            0u);
        EXPECT_EQ(again.data.cast<uint32_t>().get(env.mem)[1],
            sizeof(SceNgsParamsDescriptor) + sizeof(uint32_t));
        EXPECT_EQ(again.data.cast<uint32_t>().get(env.mem)[2], 0x13579BDFu);
        EXPECT_EQ(export_sceNgsVoiceUnlockParams(env, thread,
                      "sceNgsVoiceUnlockParams", v, 1),
            0);
        std::printf("NGS_ADDRESS_OBSERVATION private=%d caller=%u capacity=%u "
                    "rack=%u parameter=%u parameter_size=%u inside_caller=%d\n",
            GetParam(), rack.caller, rack.size, rack.handle.address(),
            params.data.address(), params.size,
            inside(rack.caller, rack.size, params));
        if (GetParam()) {
            const auto *bytes = Ptr<uint8_t>(rack.caller).get(env.mem);
            for (uint32_t i = 0; i < rack.size; ++i) {
                const auto address = rack.caller + i;
                if (address < params.data.address() || address >= params.data.address() + params.size)
                    EXPECT_EQ(bytes[i], before_parameter_write[i]) << "outside caller EQ parameter range: " << i;
            }
        }
        release(thread, rack);
    };
    run_entry();
}

TEST_P(RackAddressContractTest,
    LockedParameterWritesAreHiddenFromDspSnapshotUntilUnlock) {
    entry_body = [&](SceUID thread) {
        const auto rack = make_through_public_api(thread);
        auto *v = voice(thread, rack);
        auto &data = v->datas[1];
        const auto prior = data.get_parameters<uint32_t>(env.mem)[1];
        SceNgsBufferInfo params{};
        EXPECT_EQ(export_sceNgsVoiceLockParams(env, thread, "sceNgsVoiceLockParams",
                      v, 1, SCE_NGS_PARAM_EQ_STRUCT_ID,
                      &params),
            0u);
        params.data.cast<uint32_t>().get(env.mem)[1] = 0x12345678;
        // The DSP's production parameter accessor uses its lock snapshot.
        EXPECT_EQ(data.get_parameters<uint32_t>(env.mem)[1], prior);
        EXPECT_EQ(export_sceNgsVoiceUnlockParams(env, thread,
                      "sceNgsVoiceUnlockParams", v, 1),
            0);
        EXPECT_EQ(data.get_parameters<uint32_t>(env.mem)[1], 0x12345678u);
        release(thread, rack);
    };
    run_entry();
}

TEST_P(RackAddressContractTest,
    DocumentationHypothesisParametersAliasOriginalCallerBuffer) {
    entry_body = [&](SceUID thread) {
        const auto rack = make_through_public_api(thread);
        auto *v = voice(thread, rack);
        SceNgsBufferInfo params{};
        EXPECT_EQ(export_sceNgsVoiceLockParams(env, thread, "sceNgsVoiceLockParams",
                      v, 1, SCE_NGS_PARAM_EQ_STRUCT_ID,
                      &params),
            0u);
        const bool aliases_caller = inside(rack.caller, rack.size, params);
        EXPECT_TRUE(aliases_caller)
            << "Literal caller-buffer alias hypothesis is not preserved; this test "
               "is not a firmware measurement";
        if (aliases_caller) {
            // Derive the offset from the API output, without a firmware-layout
            // constant or an invented private-pointer offset into caller memory.
            const auto offset = params.data.address() - rack.caller;
            auto *alias = Ptr<uint8_t>(rack.caller + offset).get(env.mem);
            params.data.cast<uint8_t>().get(env.mem)[8] = 0x5A;
            EXPECT_EQ(alias[8], 0x5A);
            alias[8] = 0x6B;
            EXPECT_EQ(params.data.cast<uint8_t>().get(env.mem)[8], 0x6B);
        }
        EXPECT_EQ(export_sceNgsVoiceUnlockParams(env, thread,
                      "sceNgsVoiceUnlockParams", v, 1),
            0);
        release(thread, rack);
    };
    run_entry();
}

// Feasibility evidence only: these are current host-layout offsets, not a
// recovered firmware layout or a demonstration on any new game.
TEST_P(RackAddressContractTest, QueryAndParameterFootprintUseTheSelectedStoragePolicy) {
    entry_body = [&](SceUID thread) {
        const auto allocation = make_through_public_api(thread, 32, 2);
        auto *rack = allocation.handle.get(env.mem);
        EXPECT_EQ(allocation.size, GetParam() ? 10496u : 33648u);
        uint32_t bytes = 0;
        for (auto handle : rack->voices)
            for (const auto &data : handle.get(env.mem)->datas) {
                if (!data.info.size) continue;
                EXPECT_TRUE(inside(allocation.caller, allocation.size, data.info));
                bytes += data.info.size;
            }
        EXPECT_EQ(bytes, 10496u);
        release(thread, allocation);
    };
    run_entry();
}

INSTANTIATE_TEST_SUITE_P(StoragePolicy, RackAddressContractTest,
    testing::Values(false, true),
    [](const testing::TestParamInfo<bool> &p) {
        return p.param ? "Private" : "Caller";
    });
} // namespace
