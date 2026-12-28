#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include "ps2_runtime_calls.h"
#include "ps2_stubs.h"
#include "Stubs/Pad.h"
#include "runtime/ee_scheduler.h"
#include "ps2_syscalls.h"
#include "ps2_log.h"
#include "thaw_merged_overrides.inl"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <vector>

namespace
{
    std::mutex &registryMutex()
    {
        static std::mutex mutex;
        return mutex;
    }

    std::vector<ps2_game_overrides::Descriptor> &descriptorRegistry()
    {
        static std::vector<ps2_game_overrides::Descriptor> registry;
        return registry;
    }

    bool equalsIgnoreCaseAscii(std::string_view lhs, std::string_view rhs)
    {
        if (lhs.size() != rhs.size())
        {
            return false;
        }

        for (size_t i = 0; i < lhs.size(); ++i)
        {
            const auto l = static_cast<unsigned char>(lhs[i]);
            const auto r = static_cast<unsigned char>(rhs[i]);
            if (std::tolower(l) != std::tolower(r))
            {
                return false;
            }
        }

        return true;
    }

    std::string basenameFromPath(const std::string &path)
    {
        std::error_code ec;
        const std::filesystem::path fsPath(path);
        const std::filesystem::path leaf = fsPath.filename();
        if (leaf.empty())
        {
            return path;
        }
        return leaf.string();
    }

    std::optional<PS2Runtime::RecompiledFunction> resolveHandlerByName(std::string_view handlerName)
    {
        const std::string_view resolvedSyscall = ps2_runtime_calls::resolveSyscallName(handlerName);
        if (!resolvedSyscall.empty())
        {
#define PS2_RESOLVE_SYSCALL(name)                   \
    if (resolvedSyscall == std::string_view{#name}) \
    {                                               \
        return &ps2_syscalls::name;                 \
    }
            PS2_SYSCALL_LIST(PS2_RESOLVE_SYSCALL)
#undef PS2_RESOLVE_SYSCALL
        }

        const std::string_view resolvedStub = ps2_runtime_calls::resolveStubName(handlerName);
        if (!resolvedStub.empty())
        {
#define PS2_RESOLVE_STUB(name)                   \
    if (resolvedStub == std::string_view{#name}) \
    {                                            \
        return &ps2_stubs::name;                 \
    }
            PS2_STUB_LIST(PS2_RESOLVE_STUB)
#undef PS2_RESOLVE_STUB
        }

        return std::nullopt;
    }
}
namespace ps2_game_overrides
{
    AutoRegister::AutoRegister(const Descriptor &descriptor)
    {
        registerDescriptor(descriptor);
    }

    void registerDescriptor(const Descriptor &descriptor)
    {
        if (!descriptor.apply)
        {
            std::cerr << "[game_overrides] ignoring descriptor with null apply callback." << std::endl;
            return;
        }

        std::lock_guard<std::mutex> lock(registryMutex());
        descriptorRegistry().push_back(descriptor);
    }

    bool bindAddressHandler(PS2Runtime &runtime, uint32_t address, std::string_view handlerName)
    {
        const auto resolved = resolveHandlerByName(handlerName);
        if (!resolved.has_value())
        {
            std::cerr << "[game_overrides] unresolved handler '" << handlerName
                      << "' for address 0x" << std::hex << address << std::dec << std::endl;
            return false;
        }

        return runtime.replaceFunction(address, resolved.value());
    }

    void applyMatching(PS2Runtime &runtime,
                       const std::string &elfPath,
                       uint32_t entry,
                       uint32_t fileCrc32,
                       bool fileCrcValid)
    {

        std::vector<Descriptor> descriptors;
        {
            std::lock_guard<std::mutex> lock(registryMutex());
            descriptors = descriptorRegistry();
        }

        if (descriptors.empty())
        {
            return;
        }

        const std::string elfName = basenameFromPath(elfPath);
        size_t appliedCount = 0;
        for (const Descriptor &descriptor : descriptors)
        {
            if (!descriptor.apply)
            {
                continue;
            }

            if (descriptor.elfName && descriptor.elfName[0] != '\0')
            {
                if (!equalsIgnoreCaseAscii(descriptor.elfName, elfName))
                {
                    continue;
                }
            }

            if (descriptor.entry != 0u && descriptor.entry != entry)
            {
                continue;
            }

            if (descriptor.crc32 != 0u)
            {
                if (!fileCrcValid || fileCrc32 != descriptor.crc32)
                {
                    continue;
                }
            }

            const char *name = (descriptor.name && descriptor.name[0] != '\0')
                                   ? descriptor.name
                                   : "unnamed";
            RUNTIME_LOG("[game_overrides] applying '" << name << "'");
            descriptor.apply(runtime);
            ++appliedCount;
        }

        if (appliedCount > 0)
        {
            RUNTIME_LOG("[game_overrides] applied " << appliedCount << " matching override(s).");
        }
    }

    namespace
    {
        void thawM2vRingAdvanceWrite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            (void)runtime;
            const uint32_t ringAddr = getRegU32(ctx, 4);
            const uint32_t bytes = getRegU32(ctx, 5);
            if (uint8_t *ring = getMemPtr(rdram, ringAddr))
            {
                // Host FFmpeg in MPEG.cpp immediately consumes M2V elementary stream packets
                // during sceMpegDemuxPssRing without invoking the guest IPU DMA callback.
                // Keep buffered block/byte counts at 0 so the guest M2V ring buffer never fills up
                // and EOF checks (sub_002C14F0 / sub_002C15C8) see the buffer as drained.
                *reinterpret_cast<uint32_t *>(ring + 16) = 0u;
                *reinterpret_cast<uint32_t *>(ring + 20) = 0u;
                *reinterpret_cast<uint64_t *>(ring + 72) += static_cast<uint64_t>(bytes);
            }
            ctx->pc = getRegU32(ctx, 31);
        }

        void thawM2vRingAlignWrite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            (void)runtime;
            const uint32_t ringAddr = getRegU32(ctx, 4);
            if (uint8_t *ring = getMemPtr(rdram, ringAddr))
            {
                *reinterpret_cast<uint32_t *>(ring + 16) = 0u;
                *reinterpret_cast<uint32_t *>(ring + 20) = 0u;
            }
            ctx->pc = getRegU32(ctx, 31);
        }

        void thawDs2uPadOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // sub_00450F88(a0 = params_ptr, a1 = dma_buf)
            // params_ptr[1] = port, params_ptr[2] = slot. Returns handle = port (0 or 1).
            const uint32_t paramsAddr = getRegU32(ctx, 4);
            const uint32_t dmaBuf = getRegU32(ctx, 5);
            uint32_t port = 0u;
            uint32_t slot = 0u;
            if (const uint8_t *params = getMemPtr(rdram, paramsAddr))
            {
                port = *reinterpret_cast<const uint32_t *>(params + 4);
                slot = *reinterpret_cast<const uint32_t *>(params + 8);
            }
            R5900Context padCtx = *ctx;
            SET_GPR_U32(&padCtx, 4, port);
            SET_GPR_U32(&padCtx, 5, slot);
            SET_GPR_U32(&padCtx, 6, dmaBuf);
            ps2_stubs::scePadPortOpen(rdram, &padCtx, runtime);
            // Enable DualShock2 analog and button pressure modes on this port
            SET_GPR_U32(&padCtx, 4, port);
            SET_GPR_U32(&padCtx, 5, slot);
            SET_GPR_U32(&padCtx, 6, 1u);
            ps2_stubs::scePadSetMainMode(rdram, &padCtx, runtime);
            SET_GPR_U32(&padCtx, 4, port);
            SET_GPR_U32(&padCtx, 5, slot);
            ps2_stubs::scePadEnterPressMode(rdram, &padCtx, runtime);
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
            static uint32_t s_openLogCount = 0;
            if (s_openLogCount < 8u)
            {
                std::printf("[ds2u:open] port=%u slot=%u dmaBuf=0x%08x\n", port, slot, dmaBuf);
                ++s_openLogCount;
            }
#endif
            setReturnS32(ctx, static_cast<int32_t>(port));
            ctx->pc = getRegU32(ctx, 31);
        }

        void thawDs2uPadClose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            (void)rdram;
            (void)runtime;
            setReturnS32(ctx, 1);
            ctx->pc = getRegU32(ctx, 31);
        }

        void thawDs2uPadGetState(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // sub_00451290(a0 = handle)
            // Must return -1 when handle < 0 so sub_0011B580 calls sub_0011B7B0 (thawDs2uPadOpen),
            // 1 when port 0 is ready/connected, and 0 for unconnected port 1.
            (void)rdram;
            (void)runtime;
            const int32_t handle = static_cast<int32_t>(getRegU32(ctx, 4));
            const int32_t ret = (handle < 0) ? -1 : ((handle == 0) ? 1 : 0);
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
            static uint32_t s_stateLogCount = 0;
            if (s_stateLogCount < 8u)
            {
                std::printf("[ds2u:getState] handle=%d -> %d (ra=0x%08x)\n", handle, ret, getRegU32(ctx, 31));
                ++s_stateLogCount;
            }
#endif
            setReturnS32(ctx, ret);
            ctx->pc = getRegU32(ctx, 31);
        }

        void thawDs2uPadInfoMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // sub_004511C0(a0 = handle, a1 = out_ptr)
            // Writes 0xFFFFFFFF to *out_ptr so both low-16-bit (0xFFFF) and high-16-bit (0xFFFF0000)
            // DualShock 2 checks in sub_0011B440 and sub_0011B318 succeed.
            (void)runtime;
            const uint32_t outAddr = getRegU32(ctx, 5);
            if (uint8_t *outPtr = getMemPtr(rdram, outAddr))
            {
                *reinterpret_cast<uint32_t *>(outPtr) = 0xFFFFFFFFu;
            }
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
            static uint32_t s_infoLogCount = 0;
            if (s_infoLogCount < 8u)
            {
                std::printf("[ds2u:infoMode] handle=%d outAddr=0x%08x\n",
                            static_cast<int32_t>(getRegU32(ctx, 4)), outAddr);
                ++s_infoLogCount;
            }
#endif
            setReturnS32(ctx, 7);
            ctx->pc = getRegU32(ctx, 31);
        }

        void thawDs2uPadInfoAct(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // sub_00451688(a0 = handle, a1 = out_ptr) -> writes 0 to *out_ptr, returns 1
            (void)runtime;
            const uint32_t outAddr = getRegU32(ctx, 5);
            if (uint8_t *outPtr = getMemPtr(rdram, outAddr))
            {
                *reinterpret_cast<uint32_t *>(outPtr) = 0u;
            }
            setReturnS32(ctx, 1);
            ctx->pc = getRegU32(ctx, 31);
        }

        void thawDs2uPadRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // sub_004510E8(a0 = handle, a1 = out_data_32bytes)
            // Note: SLUS_212.08 passes a1 = s0 + 0x26, expecting buttons at out_data[0..1],
            // sticks at out_data[2..5], pressures at out_data[6..17] (i.e. raw DS2 payload + 2).
            const int32_t handle = static_cast<int32_t>(getRegU32(ctx, 4));
            const uint32_t outAddr = getRegU32(ctx, 5);
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
            static uint32_t s_readLogCount = 0;
            if (s_readLogCount < 8u)
            {
                std::printf("[ds2u:read] handle=%d outAddr=0x%08x ra=0x%08x\n",
                            handle, outAddr, getRegU32(ctx, 31));
                ++s_readLogCount;
            }
#endif
            if (handle != 0 || outAddr < 2u)
            {
                setReturnS32(ctx, 0);
                ctx->pc = getRegU32(ctx, 31);
                return;
            }

            // Ensure port 0 is open in ps2_stubs::Pad
            static bool s_portOpened = false;
            if (!s_portOpened)
            {
                R5900Context openCtx = *ctx;
                SET_GPR_U32(&openCtx, 4, 0u);
                SET_GPR_U32(&openCtx, 5, 0u);
                SET_GPR_U32(&openCtx, 6, 0u);
                ps2_stubs::scePadPortOpen(rdram, &openCtx, runtime);
                SET_GPR_U32(&openCtx, 4, 0u);
                SET_GPR_U32(&openCtx, 5, 0u);
                SET_GPR_U32(&openCtx, 6, 1u);
                ps2_stubs::scePadSetMainMode(rdram, &openCtx, runtime);
                SET_GPR_U32(&openCtx, 4, 0u);
                SET_GPR_U32(&openCtx, 5, 0u);
                ps2_stubs::scePadEnterPressMode(rdram, &openCtx, runtime);
                s_portOpened = true;
            }

            // Optional automated Start/Cross pulse for autonomous progression testing
            if (const char *autoInput = std::getenv("PS2X_AUTO_INPUT"))
            {
                if (autoInput[0] != '\0' && autoInput[0] != '0')
                {
                    static uint32_t s_autoPadCount = 0;
                    ++s_autoPadCount;
                    // Pulse Cross every 8 reads starting at 28 to dismiss Warning dialog cleanly
                    if (s_autoPadCount >= 28u && s_autoPadCount < 31u)
                    {
                        const uint16_t btn = static_cast<uint16_t>(0xFFFFu & ~(1u << 14)); // Cross
                        ps2_stubs::setPadOverrideState(btn, 0x80, 0x80, 0x80, 0x80);
                    }
                    else
                    {
                        ps2_stubs::clearPadOverrideState();
                    }
                }
            }

            // Call scePadRead(0, 0, outAddr - 2) so data[2..3] lands at outAddr[0..1]!
            R5900Context readCtx = *ctx;
            SET_GPR_U32(&readCtx, 4, 0u);
            SET_GPR_U32(&readCtx, 5, 0u);
            SET_GPR_U32(&readCtx, 6, outAddr - 2u);
            ps2_stubs::scePadRead(rdram, &readCtx, runtime);
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
            if (const char *tracePad = std::getenv("PS2X_TRACE_PAD"); tracePad && tracePad[0] != '\0' && tracePad[0] != '0')
            {
                static uint32_t s_padTraceCount = 0;
                const uint32_t n = s_padTraceCount++;
                if (n < 30u || ((n % 10u) == 0u && n <= 300u))
                {
                    const uint8_t *raw = getMemPtr(rdram, outAddr - 2u);
                    if (raw)
                    {
                        std::printf("[trace:pad] n=%u out=0x%08x bytes=%02x %02x %02x %02x %02x %02x\n",
                                    n, outAddr,
                                    raw[0], raw[1], raw[2], raw[3], raw[4], raw[5]);
                    }
                }
            }
#endif
            setReturnS32(ctx, 7);
            ctx->pc = getRegU32(ctx, 31);
        }

        void thawMpegShouldSkip(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // sub_002C1468(a0 = mpegPlayerStruct) -> returns *(a0 + 0xA8)
            const uint32_t a0 = getRegU32(ctx, 4) & 0x01FFFFFFu;
            uint32_t *statusPtr = reinterpret_cast<uint32_t *>(rdram + a0 + 0xA8u);
            uint32_t *frameCountPtr = reinterpret_cast<uint32_t *>(rdram + a0 + 0x08u);
            uint32_t status = *statusPtr;

            if (status == 0u)
            {
                ++(*frameCountPtr);
            }
            const uint32_t frameCount = *frameCountPtr;

            if (status == 1u)
            {
                // Guest sub_002A5E78 already requested skip via sub_002C1458 (status = 1).
                // Transition directly to 3 (stopped) since host FFmpeg replaces guest Thread 3 decoding.
                *statusPtr = 3u;
                status = 3u;
                std::printf("[mpeg:skip] Guest requested FMV skip at frame=%u -> status=3\n", frameCount);
            }
            else if (status == 0u && frameCount >= 11u)
            {
                bool skip = false;
                if (const char *autoInput = std::getenv("PS2X_AUTO_INPUT"))
                {
                    if (autoInput[0] != '\0' && autoInput[0] != '0' && frameCount >= 15u)
                    {
                        skip = true;
                    }
                }
                if (!skip && runtime != nullptr)
                {
                    const uint32_t scratchAddr = 0x00010000u;
                    uint8_t savedScratch[32];
                    std::memcpy(savedScratch, rdram + scratchAddr, 32);
                    R5900Context padCtx = *ctx;
                    SET_GPR_U32(&padCtx, 4, 0u);
                    SET_GPR_U32(&padCtx, 5, 0u);
                    SET_GPR_U32(&padCtx, 6, scratchAddr);
                    ps2_stubs::scePadRead(rdram, &padCtx, runtime);
                    const uint8_t b0 = rdram[scratchAddr + 2];
                    const uint8_t b1 = rdram[scratchAddr + 3];
                    std::memcpy(rdram + scratchAddr, savedScratch, 32);
                    if ((b0 & (1u << 3)) == 0u || (b1 & (1u << 6)) == 0u)
                    {
                        skip = true;
                    }
                }
                if (skip)
                {
                    *statusPtr = 3u;
                    status = 3u;
                    std::printf("[mpeg:skip] Skipping FMV at frame=%u -> status=3\n", frameCount);
                }
            }

            setReturnS32(ctx, static_cast<int32_t>(status));
            ctx->pc = getRegU32(ctx, 31);
        }

        void thawCheckFlipStatus(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            (void)runtime;
            int32_t val = *reinterpret_cast<const int32_t *>(rdram + 0x0049c4c0u);
            static uint32_t s_spinCount = 0;
            if (val >= 0)
            {
                ++s_spinCount;
                if (s_spinCount > 10u)
                {
                    *reinterpret_cast<int32_t *>(rdram + 0x0049c4c0u) = -1;
                    s_spinCount = 0;
                    setReturnS32(ctx, 0);
                    ctx->pc = getRegU32(ctx, 31);
                    return;
                }
            }
            else
            {
                s_spinCount = 0;
            }
            const uint32_t uval = static_cast<uint32_t>(val);
            const uint32_t norVal = ~uval;
            const uint32_t ret = norVal >> 31u;
            setReturnS32(ctx, static_cast<int32_t>(ret));
            ctx->pc = getRegU32(ctx, 31);
        }

        void thawGetDmaBusyStatus(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            if (runtime)
            {
                runtime->memory().processPendingTransfers();
            }
            static uint32_t s_dmaSpinCount = 0;
            uint32_t busy = *reinterpret_cast<const uint32_t *>(rdram + 0x005ad650u);
            if (busy != 0u)
            {
                if (++s_dmaSpinCount >= 32u)
                {
                    *reinterpret_cast<uint32_t *>(rdram + 0x005ad650u) = 0u;
                    *reinterpret_cast<uint32_t *>(rdram + 0x005ad64cu) = 0u;
                    *reinterpret_cast<uint32_t *>(rdram + 0x0054a578u) = 0u;
                    *reinterpret_cast<uint32_t *>(rdram + 0x0054a57cu) = 0u;
                    *reinterpret_cast<uint32_t *>(rdram + 0x004997b4u) = 0u;
                    busy = 0u;
                    s_dmaSpinCount = 0u;
                }
            }
            else
            {
                s_dmaSpinCount = 0u;
            }
            setReturnS32(ctx, static_cast<int32_t>(busy));
            ctx->pc = getRegU32(ctx, 31);
        }

        PS2Runtime::RecompiledFunction s_origSub00201D88 = nullptr;
        PS2Runtime::RecompiledFunction s_origSub001230A0 = nullptr;

        void thawSub001230A0Fix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // sub_001230A0 spins waiting for INTC 2 VBlankStart ISR (0x122CB8) to advance
            // *(u64*)0x4986D0 past *(u64*)0x53B800, optionally calling idle callback *(u32*)0x498888.
            // When no idle callback is installed and the tick hasn't advanced yet, yield cleanly
            // via eeWaitVSyncTicks(1, 0x001230A0u) instead of busy-waiting 4.9M EE cycles.
            static const bool s_vsyncWaitEnabled = []()
            {
                const char *e = std::getenv("PS2X_VSYNC_WAIT");
                if (!e || e[0] == '\0')
                    return true;
                return !(e[0] == '0' && e[1] == '\0');
            }();

            if (s_vsyncWaitEnabled && runtime != nullptr &&
                READ32(0x00498888u) == 0u &&
                READ64(0x0053B800u) == READ64(0x004986D0u))
            {
                runtime->eeWaitVSyncTicks(1u, 0x001230A0u);
            }

            s_origSub001230A0(rdram, ctx, runtime);
        }

        void thawSub00201D88Fix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // sub_00201D88's final jr $ra (0x201FFC) lost its delay slot (0x202000: addiu $sp, $sp, +0x70)
            // when the recompiler split the function at 0x202000. Restore $sp on normal return.
            const uint32_t origSp = GPR_U32(ctx, 29);
            const uint32_t origRa = GPR_U32(ctx, 31);
            s_origSub00201D88(rdram, ctx, runtime);
            if (ctx->pc == origRa && GPR_U32(ctx, 29) == static_cast<uint32_t>(origSp - 0x70u))
            {
                SET_GPR_S32(ctx, 29, static_cast<int32_t>(origSp));
            }
        }

        void thawSub0024F828Fix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // Combined 0x24F828..0x24F84C (fixes split delay slot at 0x24F840 for jalr at 0x24F83C)
            switch (ctx->pc)
            {
                case 0x24F828u: goto label_24f828;
                case 0x24F82Cu: goto label_24f82c;
                case 0x24F830u: goto label_24f830;
                case 0x24F834u: goto label_24f834;
                case 0x24F838u: goto label_24f838;
                case 0x24F83Cu: goto label_24f83c;
                case 0x24F844u: goto label_24f844;
                default: break;
            }

            ctx->pc = 0x24F828u;

        label_24f828:
            // 0x24f828: 0x27bdfff0  addiu       $sp, $sp, -0x10
            ctx->pc = 0x24F828u;
            SET_GPR_S32(ctx, 29, static_cast<int32_t>(ADD32(GPR_U32(ctx, 29), 4294967280u)));
        label_24f82c:
            // 0x24f82c: 0xffbf0000  sd          $ra, 0x0($sp)
            ctx->pc = 0x24F82Cu;
            WRITE64(ADD32(GPR_U32(ctx, 29), 0u), GPR_U64(ctx, 31));
        label_24f830:
            // 0x24f830: 0x8c820018  lw          $v0, 0x18($a0)
            ctx->pc = 0x24F830u;
            SET_GPR_S32(ctx, 2, static_cast<int32_t>(READ32(ADD32(GPR_U32(ctx, 4), 24u))));
        label_24f834:
            // 0x24f834: 0x84430018  lh          $v1, 0x18($v0)
            ctx->pc = 0x24F834u;
            SET_GPR_S32(ctx, 3, static_cast<int16_t>(READ16(ADD32(GPR_U32(ctx, 2), 24u))));
        label_24f838:
            // 0x24f838: 0x8c46001c  lw          $a2, 0x1C($v0)
            ctx->pc = 0x24F838u;
            SET_GPR_S32(ctx, 6, static_cast<int32_t>(READ32(ADD32(GPR_U32(ctx, 2), 28u))));
        label_24f83c:
            // 0x24f83c: 0x00c0f809  jalr        $a2
            ctx->pc = 0x24F83Cu;
            {
                const uint32_t jumpTarget = GPR_U32(ctx, 6);
                SET_GPR_U32(ctx, 31, 0x24F844u);
                ctx->pc = 0x24F840u;
                ctx->in_delay_slot = true;
                ctx->branch_pc = 0x24F83Cu;
                // 0x24f840: 0x00832021  addu        $a0, $a0, $v1 (Delay Slot)
                SET_GPR_S32(ctx, 4, static_cast<int32_t>(ADD32(GPR_U32(ctx, 4), GPR_U32(ctx, 3))));
                ctx->in_delay_slot = false;
                ctx->pc = jumpTarget;
                if (!runtime->dispatchGuestBranch(rdram, ctx, jumpTarget, 0x24F83Cu, 0x24F844u,
                                                  PS2Runtime::GuestBranchKind::IndirectCall, "JALR"))
                {
                    return;
                }
            }
            ctx->pc = 0x24F844u;
        label_24f844:
            // 0x24f844: 0xdfbf0000  ld          $ra, 0x0($sp)
            ctx->pc = 0x24F844u;
            SET_GPR_U64(ctx, 31, READ64(ADD32(GPR_U32(ctx, 29), 0u)));
            // 0x24f848: 0x03e00008  jr          $ra
            ctx->pc = 0x24F848u;
            {
                const uint32_t jumpTarget = GPR_U32(ctx, 31);
                ctx->pc = 0x24F84Cu;
                ctx->in_delay_slot = true;
                ctx->branch_pc = 0x24F848u;
                // 0x24f84c: 0x27bd0010  addiu       $sp, $sp, 0x10 (Delay Slot)
                SET_GPR_S32(ctx, 29, static_cast<int32_t>(ADD32(GPR_U32(ctx, 29), 16u)));
                ctx->in_delay_slot = false;
                ctx->pc = jumpTarget;
#if defined(PS2X_STRICT_RETURN_DIAGNOSTICS) && PS2X_STRICT_RETURN_DIAGNOSTICS
                (void)runtime->dispatchGuestBranch(rdram, ctx, jumpTarget, 0x24F848u, 0u,
                                                   PS2Runtime::GuestBranchKind::Return, "JR $ra");
                return;
#else
                ctx->pc = jumpTarget;
                return;
#endif
            }
        }

        void thawSub0043F808Fix(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
        {
            // Combined 0x43F808..0x43F850 (fixes split delay slot at 0x43F840 for jal at 0x43F83C)
            switch (ctx->pc)
            {
                case 0x43F834u: goto label_43f834;
                case 0x43F83Cu: goto label_43f83c;
                case 0x43F844u: goto label_43f844;
                default: break;
            }

            ctx->pc = 0x43F808u;

            // 0x43f808: 0x27bdfff0  addiu       $sp, $sp, -0x10
            ctx->pc = 0x43F808u;
            SET_GPR_S32(ctx, 29, static_cast<int32_t>(ADD32(GPR_U32(ctx, 29), 4294967280u)));
            // 0x43f80c: 0xffb00000  sd          $s0, 0x0($sp)
            ctx->pc = 0x43F80Cu;
            WRITE64(ADD32(GPR_U32(ctx, 29), 0u), GPR_U64(ctx, 16));
            // 0x43f810: 0x0080802d  daddu       $s0, $a0, $zero
            ctx->pc = 0x43F810u;
            SET_GPR_U64(ctx, 16, static_cast<uint64_t>(GPR_U64(ctx, 4)) + static_cast<uint64_t>(GPR_U64(ctx, 0)));
            // 0x43f814: 0x16000007  bnez        $s0, . + 4 + (0x7 << 2)
            ctx->pc = 0x43F814u;
            {
                const bool branchTaken = (GPR_U64(ctx, 16) != GPR_U64(ctx, 0));
                ctx->pc = 0x43F818u;
                ctx->in_delay_slot = true;
                ctx->branch_pc = 0x43F814u;
                // 0x43f818: 0xffbf0008  sd          $ra, 0x8($sp) (Delay Slot)
                WRITE64(ADD32(GPR_U32(ctx, 29), 8u), GPR_U64(ctx, 31));
                ctx->in_delay_slot = false;
                if (branchTaken)
                {
                    ctx->pc = 0x43F834u;
                    goto label_43f834;
                }
            }
            ctx->pc = 0x43F81Cu;
            // 0x43f81c: 0x3c040053  lui         $a0, 0x53
            ctx->pc = 0x43F81Cu;
            SET_GPR_S32(ctx, 4, static_cast<int32_t>(static_cast<uint32_t>(83u) << 16));
            // 0x43f820: 0x3c060053  lui         $a2, 0x53
            ctx->pc = 0x43F820u;
            SET_GPR_S32(ctx, 6, static_cast<int32_t>(static_cast<uint32_t>(83u) << 16));
            // 0x43f824: 0x248430b0  addiu       $a0, $a0, 0x30B0
            ctx->pc = 0x43F824u;
            SET_GPR_S32(ctx, 4, static_cast<int32_t>(ADD32(GPR_U32(ctx, 4), 12464u)));
            // 0x43f828: 0x24c63108  addiu       $a2, $a2, 0x3108
            ctx->pc = 0x43F828u;
            SET_GPR_S32(ctx, 6, static_cast<int32_t>(ADD32(GPR_U32(ctx, 6), 12552u)));
            // 0x43f82c: 0x0c11d71e  jal         func_475C78
            ctx->pc = 0x43F82Cu;
            SET_GPR_U32(ctx, 31, 0x43F834u);
            ctx->pc = 0x43F830u;
            ctx->in_delay_slot = true;
            ctx->branch_pc = 0x43F82Cu;
            // 0x43f830: 0x240504cc  addiu       $a1, $zero, 0x4CC (Delay Slot)
            SET_GPR_S32(ctx, 5, static_cast<int32_t>(ADD32(GPR_U32(ctx, 0), 1228u)));
            ctx->in_delay_slot = false;
            ctx->pc = 0x475C78u;
            if (!runtime->dispatchGuestBranch(rdram, ctx, 0x475C78u, 0x43F82Cu, 0x43F834u,
                                              PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
            {
                return;
            }
            ctx->pc = 0x43F834u;
        label_43f834:
            // 0x43f834: 0x0c047786  jal         func_11DE18
            ctx->pc = 0x43F834u;
            SET_GPR_U32(ctx, 31, 0x43F83Cu);
            ctx->pc = 0x43F838u;
            ctx->in_delay_slot = true;
            ctx->branch_pc = 0x43F834u;
            // 0x43f838: 0x8e040000  lw          $a0, 0x0($s0) (Delay Slot)
            SET_GPR_S32(ctx, 4, static_cast<int32_t>(READ32(ADD32(GPR_U32(ctx, 16), 0u))));
            ctx->in_delay_slot = false;
            ctx->pc = 0x11DE18u;
            if (!runtime->dispatchGuestBranch(rdram, ctx, 0x11DE18u, 0x43F834u, 0x43F83Cu,
                                              PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
            {
                return;
            }
            ctx->pc = 0x43F83Cu;
        label_43f83c:
            // 0x43f83c: 0x0c047786  jal         func_11DE18
            ctx->pc = 0x43F83Cu;
            SET_GPR_U32(ctx, 31, 0x43F844u);
            ctx->pc = 0x43F840u;
            ctx->in_delay_slot = true;
            ctx->branch_pc = 0x43F83Cu;
            // 0x43f840: 0x8e040004  lw          $a0, 0x4($s0) (Delay Slot)
            SET_GPR_S32(ctx, 4, static_cast<int32_t>(READ32(ADD32(GPR_U32(ctx, 16), 4u))));
            ctx->in_delay_slot = false;
            ctx->pc = 0x11DE18u;
            if (!runtime->dispatchGuestBranch(rdram, ctx, 0x11DE18u, 0x43F83Cu, 0x43F844u,
                                              PS2Runtime::GuestBranchKind::DirectCall, "JAL"))
            {
                return;
            }
            ctx->pc = 0x43F844u;
        label_43f844:
            // 0x43f844: 0xdfb00000  ld          $s0, 0x0($sp)
            ctx->pc = 0x43F844u;
            SET_GPR_U64(ctx, 16, READ64(ADD32(GPR_U32(ctx, 29), 0u)));
            // 0x43f848: 0xdfbf0008  ld          $ra, 0x8($sp)
            ctx->pc = 0x43F848u;
            SET_GPR_U64(ctx, 31, READ64(ADD32(GPR_U32(ctx, 29), 8u)));
            // 0x43f84c: 0x03e00008  jr          $ra
            ctx->pc = 0x43F84Cu;
            {
                const uint32_t jumpTarget = GPR_U32(ctx, 31);
                ctx->pc = 0x43F850u;
                ctx->in_delay_slot = true;
                ctx->branch_pc = 0x43F84Cu;
                // 0x43f850: 0x27bd0010  addiu       $sp, $sp, 0x10 (Delay Slot)
                SET_GPR_S32(ctx, 29, static_cast<int32_t>(ADD32(GPR_U32(ctx, 29), 16u)));
                ctx->in_delay_slot = false;
                ctx->pc = jumpTarget;
#if defined(PS2X_STRICT_RETURN_DIAGNOSTICS) && PS2X_STRICT_RETURN_DIAGNOSTICS
                (void)runtime->dispatchGuestBranch(rdram, ctx, jumpTarget, 0x43F84Cu, 0u,
                                                   PS2Runtime::GuestBranchKind::Return, "JR $ra");
                return;
#else
                ctx->pc = jumpTarget;
                return;
#endif
            }
        }

        void applyThawOverrides(PS2Runtime &runtime)
        {
            // Unstubbed libcdvd functions in SLUS_212.08
            bindAddressHandler(runtime, 0x00467BA0u, "sceCdSearchFile");
            bindAddressHandler(runtime, 0x004678A0u, "sceCdSearchFile"); // sceCdLayerSearchFile
            bindAddressHandler(runtime, 0x00468300u, "sceCdDiskReady");  // sceCdDiskReady_old
            bindAddressHandler(runtime, 0x004689C8u, "sceCdGetDiskType"); // sceCdGetDiskType2

            // Guest M2V ring buffer drain hooks (host FFmpeg decodes M2V directly)
            runtime.replaceFunction(0x002C1EF8u, &thawM2vRingAdvanceWrite);
            runtime.replaceFunction(0x002C2808u, &thawM2vRingAlignWrite);
            runtime.replaceFunction(0x002C1468u, &thawMpegShouldSkip);

            // DS2U_D.IRX custom pad library overrides -> route to ps2_stubs::scePad*
            runtime.replaceFunction(0x00450F88u, &thawDs2uPadOpen);
            runtime.replaceFunction(0x00451090u, &thawDs2uPadClose);
            runtime.replaceFunction(0x00451290u, &thawDs2uPadGetState);
            runtime.replaceFunction(0x004511C0u, &thawDs2uPadInfoMode);
            runtime.replaceFunction(0x00451688u, &thawDs2uPadInfoAct);
            runtime.replaceFunction(0x004510E8u, &thawDs2uPadRead);

            // Stream / flip completion auto-resolve to avoid post-movie deadlock
            runtime.replaceFunction(0x0029ABF8u, &thawCheckFlipStatus);

            // DMA completion auto-resolve for Neversoft frame sync
            runtime.replaceFunction(0x001C40B8u, &thawGetDmaBusyStatus);

            // Split-delay-slot recompiler bug fixes (exhaustive SLUS_212.08 audit)
            s_origSub00201D88 = runtime.lookupFunction(0x00201D88u);
            if (s_origSub00201D88 != nullptr)
            {
                runtime.replaceFunction(0x00201D88u, &thawSub00201D88Fix);
            }
            s_origSub001230A0 = runtime.lookupFunction(0x001230A0u);
            if (s_origSub001230A0 != nullptr)
            {
                runtime.replaceFunction(0x001230A0u, &thawSub001230A0Fix);
            }
            runtime.replaceFunction(0x0024F828u, &thawSub0024F828Fix);
            runtime.replaceFunction(0x0043F808u, &thawSub0043F808Fix);

            // Register all 73 merged function entry points
            thaw_merged_overrides::registerAll(runtime);
        }
    }

    PS2_REGISTER_GAME_OVERRIDE("Tony Hawk's American Wasteland (SLUS_212.08)", "SLUS_212.08", 0u, 0u, applyThawOverrides)
}
