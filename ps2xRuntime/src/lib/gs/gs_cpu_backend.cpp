#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "ps2_log.h"
#include <atomic>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <deque>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <unordered_map>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <emmintrin.h>
#define PS2_CPU_RELAX() _mm_pause()
#elif defined(__x86_64__) || defined(__i386__)
#define PS2_CPU_RELAX() __builtin_ia32_pause()
#elif defined(__aarch64__)
#define PS2_CPU_RELAX() asm volatile("yield" ::: "memory")
#else
#define PS2_CPU_RELAX() std::this_thread::yield()
#endif

namespace GSMem
{
    extern PixelStorageTraits<C32>::PageLookupTableT PageTableC32;
    extern PixelStorageTraits<Z32>::PageLookupTableT PageTableZ32;
    extern PixelStorageTraits<C16>::PageLookupTableT PageTableC16;
    extern PixelStorageTraits<C16S>::PageLookupTableT PageTableC16S;
    extern PixelStorageTraits<Z16>::PageLookupTableT PageTableZ16;
    extern PixelStorageTraits<Z16S>::PageLookupTableT PageTableZ16S;
    extern PixelStorageTraits<P8>::PageLookupTableT PageTableP8;
    extern PixelStorageTraits<P4>::PageLookupTableT PageTableP4;
}

using namespace GSInternal;

namespace
{
    float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
    }

    u16 Rgba8888ToRgba5551(u32 c)
    {
        uint32_t r = ((c >> 0) & 0xFF) >> 3;
        uint32_t g = ((c >> 8) & 0xFF) >> 3;
        uint32_t b = ((c >> 16) & 0xFF) >> 3;
        uint32_t a = ((c >> 24) & 0xFF) >> 7;

        return (r | (g << 5) | (b << 10) | (a << 15));
    }

    u32 Rgba5551ToRgba8888(u16 c)
    {
        u32 r = ((c >> 0) & 0x1F) << 3;
        u32 g = ((c >> 5) & 0x1F) << 3;
        u32 b = ((c >> 10) & 0x1F) << 3;
        u32 a = ((c >> 15) & 0x01) << 7;

        return (r | (g << 8) | (b << 16) | (a << 24));
    }

    u32 pack32(u8 r, u8 g, u8 b, u8 a)
    {
        return static_cast<u32>(r) | (g << 8) | (b << 16) | (a << 24);
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);

        switch (psm)
        {
        case GS_PSM_CT24:
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        default:
            break;
        }

        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    uint32_t addrPSMCT16Family(uint32_t basePtr, uint32_t width, uint8_t psm, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
            return GSPSMCT16::addrPSMCT16(basePtr, width, x, y);
        case GS_PSM_CT16S:
            return GSPSMCT16::addrPSMCT16S(basePtr, width, x, y);
        case GS_PSM_Z16:
            return GSPSMCT16::addrPSMZ16(basePtr, width, x, y);
        case GS_PSM_Z16S:
            return GSPSMCT16::addrPSMZ16S(basePtr, width, x, y);
        default:
            return 0u;
        }
    }

    std::atomic<uint32_t> s_debugPrimitiveCount{0};
    std::atomic<uint32_t> s_debugPixelCount{0};
    std::atomic<uint32_t> s_debugContext1PrimitiveCount{0};
    std::atomic<uint32_t> s_debugFbp150PixelCount{0};

    int wrapTextureCoordinate(int coordinate,
                              int textureSize,
                              uint8_t mode,
                              uint16_t regionMin,
                              uint16_t regionMax)
    {
        switch (mode & 0x3u)
        {
        case 0: // REPEAT
            return static_cast<int>(static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(textureSize - 1));
        case 1: // CLAMP
            return clampInt(coordinate, 0, textureSize - 1);
        case 2: // REGION_CLAMP
            return std::min(std::max(coordinate, static_cast<int>(regionMin)), static_cast<int>(regionMax));
        case 3: // REGION_REPEAT
            return static_cast<int>((static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(regionMin)) | static_cast<uint32_t>(regionMax));
        default:
            return coordinate;
        }
    }

    bool passesAlphaTest(uint64_t testReg, uint8_t alpha)
    {
        if ((testReg & 0x1u) == 0u)
            return true;

        const uint8_t atst = static_cast<uint8_t>((testReg >> 1) & 0x7u);
        const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);

        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha < aref;
        case 3:
            return alpha <= aref;
        case 4:
            return alpha == aref;
        case 5:
            return alpha >= aref;
        case 6:
            return alpha > aref;
        case 7:
            return alpha != aref;
        default:
            return true;
        }
    }

    struct PixelWriteMask
    {
        bool writeRgb = true;
        bool writeAlpha = true;
        bool writeDepth = true;

        bool writesFramebuffer() const
        {
            return writeRgb || writeAlpha;
        }

        bool writesAnything() const
        {
            return writesFramebuffer() || writeDepth;
        }
    };

    PixelWriteMask classifyAlphaTest(uint64_t testReg, uint8_t alpha, uint8_t framePsm)
    {
        const bool pass = passesAlphaTest(testReg, alpha);
        if (pass)
            return {};

        // TEST.AFAIL controls what happens when the alpha comparison fails.
        switch (static_cast<uint8_t>((testReg >> 12) & 0x3u))
        {
        case 1: // FB_ONLY
            return {true, true, false};
        case 2: // ZB_ONLY
            return {false, false, true};
        case 3: // RGB_ONLY
            // RGB_ONLY is only distinct for RGBA32. The GS treats it as
            // FB_ONLY for RGB24 and RGBA16 framebuffers.
            if (framePsm == GS_PSM_CT32)
                return {true, false, false};
            return {true, true, false};
        case 0: // KEEP
        default:
            return {false, false, false};
        }
    }

    bool passesDestinationAlphaTest(uint64_t testReg, uint8_t framePsm, uint32_t rawFramebufferPixel)
    {
        const bool date = ((testReg >> 14) & 0x1u) != 0u;
        if (!date)
            return true;

        const bool datm = ((testReg >> 15) & 0x1u) != 0u;
        switch (framePsm)
        {
        case GS_PSM_CT32:
            return (((rawFramebufferPixel >> 31) & 0x1u) != 0u) == datm;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return (((rawFramebufferPixel >> 15) & 0x1u) != 0u) == datm;
        case GS_PSM_CT24:
            // RGB24 has no destination alpha, so DATE always passes.
            return true;
        default:
            return true;
        }
    }

    struct TextureCombineResult
    {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
    };

    TextureCombineResult combineTexture(const GSTex0Reg &tex,
                                        uint8_t vr,
                                        uint8_t vg,
                                        uint8_t vb,
                                        uint8_t va,
                                        uint8_t tr,
                                        uint8_t tg,
                                        uint8_t tb,
                                        uint8_t ta)
    {
        const bool textureHasAlpha = tex.tcc != 0u;
        TextureCombineResult out{tr, tg, tb, textureHasAlpha ? ta : va};

        switch (tex.tfx)
        {
        case 0: // MODULATE
            out.r = clampU8((tr * vr) >> 7);
            out.g = clampU8((tg * vg) >> 7);
            out.b = clampU8((tb * vb) >> 7);
            out.a = textureHasAlpha ? clampU8((ta * va) >> 7) : va;
            break;
        case 1: // DECAL
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        case 2: // HIGHLIGHT
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? clampU8(ta + va) : va;
            break;
        case 3: // HIGHLIGHT2
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? ta : va;
            break;
        default:
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        }

        return out;
    }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 swaps address bits 3 and 4. Preserve the remaining bits:
        // 16-bit CLUTs expose a ninth address bit through CSA[4].
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    uint8_t lerpChannel(uint8_t c00, uint8_t c10, uint8_t c01, uint8_t c11, float fx, float fy)
    {
        const float top = static_cast<float>(c00) + (static_cast<float>(c10) - static_cast<float>(c00)) * fx;
        const float bottom = static_cast<float>(c01) + (static_cast<float>(c11) - static_cast<float>(c01)) * fx;
        return clampU8(static_cast<int>(std::lround(top + (bottom - top) * fy)));
    }

    inline uint32_t bilinearLerp8888(uint32_t c00, uint32_t c10, uint32_t c01, uint32_t c11, uint32_t ifx, uint32_t ify)
    {
        const uint32_t invX = 256u - ifx;
        const uint32_t invY = 256u - ify;
        const uint32_t rb0 = (((c00 & 0x00FF00FFu) * invX + (c10 & 0x00FF00FFu) * ifx + 0x00800080u) >> 8u) & 0x00FF00FFu;
        const uint32_t rb1 = (((c01 & 0x00FF00FFu) * invX + (c11 & 0x00FF00FFu) * ifx + 0x00800080u) >> 8u) & 0x00FF00FFu;
        const uint32_t rb = ((rb0 * invY + rb1 * ify + 0x00800080u) >> 8u) & 0x00FF00FFu;

        const uint32_t ga0 = ((((c00 >> 8u) & 0x00FF00FFu) * invX + ((c10 >> 8u) & 0x00FF00FFu) * ifx + 0x00800080u) >> 8u) & 0x00FF00FFu;
        const uint32_t ga1 = ((((c01 >> 8u) & 0x00FF00FFu) * invX + ((c11 >> 8u) & 0x00FF00FFu) * ifx + 0x00800080u) >> 8u) & 0x00FF00FFu;
        const uint32_t ga = ((ga0 * invY + ga1 * ify + 0x00800080u) >> 8u) & 0x00FF00FFu;
        return rb | (ga << 8u);
    }

    inline uint32_t readVramFast(uint32_t psm, const uint8_t *vram, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        switch (psm & 0x3Fu)
        {
        case GS_PSM_CT32:
            return GSMem::PixelStorageTraits<GSMem::C32>::Read(GSMem::PageTableC32, vram, bp, bw, x, y);
        case GS_PSM_Z32:
            return GSMem::PixelStorageTraits<GSMem::Z32>::Read(GSMem::PageTableZ32, vram, bp, bw, x, y);
        case GS_PSM_CT24:
            return GSMem::PixelStorageTraits<GSMem::C24>::Read(GSMem::PageTableC32, vram, bp, bw, x, y);
        case GS_PSM_Z24:
            return GSMem::PixelStorageTraits<GSMem::Z24>::Read(GSMem::PageTableZ32, vram, bp, bw, x, y);
        case GS_PSM_CT16:
            return GSMem::PixelStorageTraits<GSMem::C16>::Read(GSMem::PageTableC16, vram, bp, bw, x, y);
        case GS_PSM_CT16S:
            return GSMem::PixelStorageTraits<GSMem::C16S>::Read(GSMem::PageTableC16S, vram, bp, bw, x, y);
        case GS_PSM_Z16:
            return GSMem::PixelStorageTraits<GSMem::Z16>::Read(GSMem::PageTableZ16, vram, bp, bw, x, y);
        case GS_PSM_Z16S:
            return GSMem::PixelStorageTraits<GSMem::Z16S>::Read(GSMem::PageTableZ16S, vram, bp, bw, x, y);
        case GS_PSM_T8:
            return GSMem::PixelStorageTraits<GSMem::P8>::Read(GSMem::PageTableP8, vram, bp, bw, x, y);
        case GS_PSM_T8H:
            return GSMem::PixelStorageTraits<GSMem::P8H>::Read(GSMem::PageTableC32, vram, bp, bw, x, y);
        case GS_PSM_T4:
            return GSMem::PixelStorageTraits<GSMem::P4>::Read(GSMem::PageTableP4, vram, bp, bw, x, y);
        case GS_PSM_T4HL:
            return GSMem::PixelStorageTraits<GSMem::P4HL>::Read(GSMem::PageTableC32, vram, bp, bw, x, y);
        case GS_PSM_T4HH:
            return GSMem::PixelStorageTraits<GSMem::P4HH>::Read(GSMem::PageTableC32, vram, bp, bw, x, y);
        default:
            return 0u;
        }
    }

    inline void writeVramFast(uint32_t psm, uint8_t *vram, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
    {
        switch (psm & 0x3Fu)
        {
        case GS_PSM_CT32:
            GSMem::PixelStorageTraits<GSMem::C32>::Write(GSMem::PageTableC32, vram, bp, bw, x, y, value);
            break;
        case GS_PSM_Z32:
            GSMem::PixelStorageTraits<GSMem::Z32>::Write(GSMem::PageTableZ32, vram, bp, bw, x, y, value);
            break;
        case GS_PSM_CT24:
            GSMem::PixelStorageTraits<GSMem::C24>::Write(GSMem::PageTableC32, vram, bp, bw, x, y, value);
            break;
        case GS_PSM_Z24:
            GSMem::PixelStorageTraits<GSMem::Z24>::Write(GSMem::PageTableZ32, vram, bp, bw, x, y, value);
            break;
        case GS_PSM_CT16:
            GSMem::PixelStorageTraits<GSMem::C16>::Write(GSMem::PageTableC16, vram, bp, bw, x, y, static_cast<uint16_t>(value));
            break;
        case GS_PSM_CT16S:
            GSMem::PixelStorageTraits<GSMem::C16S>::Write(GSMem::PageTableC16S, vram, bp, bw, x, y, static_cast<uint16_t>(value));
            break;
        case GS_PSM_Z16:
            GSMem::PixelStorageTraits<GSMem::Z16>::Write(GSMem::PageTableZ16, vram, bp, bw, x, y, static_cast<uint16_t>(value));
            break;
        case GS_PSM_Z16S:
            GSMem::PixelStorageTraits<GSMem::Z16S>::Write(GSMem::PageTableZ16S, vram, bp, bw, x, y, static_cast<uint16_t>(value));
            break;
        case GS_PSM_T8:
            GSMem::PixelStorageTraits<GSMem::P8>::Write(GSMem::PageTableP8, vram, bp, bw, x, y, static_cast<uint8_t>(value));
            break;
        case GS_PSM_T8H:
            GSMem::PixelStorageTraits<GSMem::P8H>::Write(GSMem::PageTableC32, vram, bp, bw, x, y, static_cast<uint8_t>(value));
            break;
        case GS_PSM_T4:
            GSMem::PixelStorageTraits<GSMem::P4>::Write(GSMem::PageTableP4, vram, bp, bw, x, y, static_cast<uint8_t>(value));
            break;
        case GS_PSM_T4HL:
            GSMem::PixelStorageTraits<GSMem::P4HL>::Write(GSMem::PageTableC32, vram, bp, bw, x, y, static_cast<uint8_t>(value));
            break;
        case GS_PSM_T4HH:
            GSMem::PixelStorageTraits<GSMem::P4HH>::Write(GSMem::PageTableC32, vram, bp, bw, x, y, static_cast<uint8_t>(value));
            break;
        default:
            break;
        }
    }

    inline uint32_t resolveFbByteAddr(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_CT24:
            return (GSMem::PixelStorageTraits<GSMem::C32>::Address(GSMem::PageTableC32, bp, bw, x, y) * 4u) & (GSMem::MEMORY_SIZE - 4u);
        case GS_PSM_CT16:
            return (GSMem::PixelStorageTraits<GSMem::C16>::Address(GSMem::PageTableC16, bp, bw, x, y) * 2u) & (GSMem::MEMORY_SIZE - 2u);
        case GS_PSM_CT16S:
            return (GSMem::PixelStorageTraits<GSMem::C16S>::Address(GSMem::PageTableC16S, bp, bw, x, y) * 2u) & (GSMem::MEMORY_SIZE - 2u);
        default:
            return 0xFFFFFFFFu;
        }
    }

    struct FastFbContext
    {
        uint8_t *vram = nullptr;
        uint32_t fbp = 0;
        uint32_t fbw = 1;
        uint32_t fpsm = 0;
        uint32_t zbp = 0;
        uint32_t zpsm = 0;
        uint64_t testReg = 0;
        uint32_t ztestMethod = 0;
        bool ateEnabled = false;
        bool dateEnabled = false;
        bool fge = false;
        uint8_t fogR = 0, fogG = 0, fogB = 0;
        bool abe = false;
        bool pabe = false;
        uint8_t alphaAsel = 0, alphaBsel = 0, alphaCsel = 0, alphaDsel = 0, alphaFix = 0;
        uint32_t fbmsk = 0;
        bool fbaSet = false;
        bool zwriteAllowed = false;
        bool is16BitFb = false;
        bool is24BitFb = false;
        bool is32BitFb = false;

        inline bool checkEarlyZ(int x, int y, uint32_t z) const
        {
            if (ztestMethod == 1u)
                return true;
            if (ztestMethod == 0u)
                return false;
            const uint32_t storedZ = readVramFast(zpsm, vram, zbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
            return (ztestMethod == 2u) ? (z >= storedZ) : (z > storedZ);
        }

        inline void writePixelAfterZ(int x, int y, uint32_t z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog) const
        {
            if (fge)
            {
                const uint32_t inverseFog = 255u - fog;
                r = static_cast<uint8_t>(((static_cast<uint32_t>(fog) * r) >> 8) + ((inverseFog * fogR) >> 8));
                g = static_cast<uint8_t>(((static_cast<uint32_t>(fog) * g) >> 8) + ((inverseFog * fogG) >> 8));
                b = static_cast<uint8_t>(((static_cast<uint32_t>(fog) * b) >> 8) + ((inverseFog * fogB) >> 8));
            }

            const PixelWriteMask writeMask = ateEnabled
                                                 ? classifyAlphaTest(testReg, a, static_cast<uint8_t>(fpsm))
                                                 : PixelWriteMask{true, true, true};
            if (!writeMask.writesAnything())
                return;

            const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && is32BitFb;
            const bool frmw = dateEnabled || (writeMask.writesFramebuffer() && (fbmsk != 0u || abe || preserveDestinationAlpha));

            const uint32_t fbByteAddr = resolveFbByteAddr(fpsm, fbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
            uint32_t rawFb = 0u;
            uint32_t fbrgba = 0u;
            uint32_t origRaw32 = 0u;
            bool haveOrigRaw32 = false;
            if (frmw)
            {
                if (fbByteAddr != 0xFFFFFFFFu)
                {
                    if (is16BitFb)
                    {
                        uint16_t raw16 = 0u;
                        std::memcpy(&raw16, vram + fbByteAddr, sizeof(raw16));
                        rawFb = raw16;
                    }
                    else
                    {
                        std::memcpy(&origRaw32, vram + fbByteAddr, sizeof(origRaw32));
                        haveOrigRaw32 = true;
                        rawFb = is24BitFb ? (origRaw32 & 0x00FFFFFFu) : origRaw32;
                    }
                }
                else
                {
                    rawFb = readVramFast(fpsm, vram, fbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y));
                }
                fbrgba = rawFb;
                if (is16BitFb)
                    fbrgba = Rgba5551ToRgba8888(fbrgba);
                else if (is24BitFb)
                    fbrgba |= 0x80000000u;
            }

            if (dateEnabled && !passesDestinationAlphaTest(testReg, static_cast<uint8_t>(fpsm), rawFb))
                return;

            if (writeMask.writesFramebuffer())
            {
                if (abe && !(pabe && (a & 0x80u) == 0u))
                {
                    const uint8_t dr = static_cast<uint8_t>(fbrgba & 0xFFu);
                    const uint8_t dg = static_cast<uint8_t>((fbrgba >> 8) & 0xFFu);
                    const uint8_t db = static_cast<uint8_t>((fbrgba >> 16) & 0xFFu);
                    const uint8_t da = static_cast<uint8_t>((fbrgba >> 24) & 0xFFu);
                    const int cAlpha = (alphaCsel == 0u) ? a : ((alphaCsel == 1u) ? da : alphaFix);

                    auto pick = [](uint8_t sel, int cs, int cd) -> int
                    {
                        return (sel == 0u) ? cs : ((sel == 1u) ? cd : 0);
                    };
                    r = clampU8(((pick(alphaAsel, r, dr) - pick(alphaBsel, r, dr)) * cAlpha >> 7) + pick(alphaDsel, r, dr));
                    g = clampU8(((pick(alphaAsel, g, dg) - pick(alphaBsel, g, dg)) * cAlpha >> 7) + pick(alphaDsel, g, dg));
                    b = clampU8(((pick(alphaAsel, b, db) - pick(alphaBsel, b, db)) * cAlpha >> 7) + pick(alphaDsel, b, db));
                }

                if (writeMask.writeAlpha && fbaSet)
                    a = static_cast<uint8_t>(a | 0x80u);

                uint32_t pixel = pack32(r, g, b, a);
                if (fbmsk != 0u)
                    pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
                if (preserveDestinationAlpha)
                    pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
                if (is16BitFb)
                    pixel = Rgba8888ToRgba5551(pixel);

                if (fbByteAddr != 0xFFFFFFFFu)
                {
                    if (is16BitFb)
                    {
                        const uint16_t p16 = static_cast<uint16_t>(pixel);
                        std::memcpy(vram + fbByteAddr, &p16, sizeof(p16));
                    }
                    else if (is24BitFb)
                    {
                        uint32_t cur = origRaw32;
                        if (!haveOrigRaw32)
                            std::memcpy(&cur, vram + fbByteAddr, sizeof(cur));
                        cur = (cur & 0xFF000000u) | (pixel & 0x00FFFFFFu);
                        std::memcpy(vram + fbByteAddr, &cur, sizeof(cur));
                    }
                    else
                    {
                        std::memcpy(vram + fbByteAddr, &pixel, sizeof(pixel));
                    }
                }
                else
                {
                    writeVramFast(fpsm, vram, fbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), pixel);
                }
            }

            if (writeMask.writeDepth && zwriteAllowed)
                writeVramFast(zpsm, vram, zbp, fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), z);
        }
    };

    struct FastTexContext
    {
        const uint8_t *vram = nullptr;
        const std::array<uint16_t, 512> *rawClut = nullptr;
        uint32_t tbp0 = 0;
        uint32_t tbw = 1;
        uint8_t psm = 0;
        uint8_t cpsm = 0;
        uint8_t csm = 0;
        uint8_t csa = 0;
        int texW = 1;
        int texH = 1;
        uint8_t wrapU = 0;
        uint8_t wrapV = 0;
        uint16_t minU = 0;
        uint16_t maxU = 0;
        uint16_t minV = 0;
        uint16_t maxV = 0;
        GSTexaReg texa{};
        bool isIndexed = false;
        bool is16Bit = false;
        bool clutPredecoded = false;
        const uint32_t *predecodedClut = nullptr;
        const uint32_t *linearPixels = nullptr;
        int linX0 = 0;
        int linY0 = 0;
        int linW = 0;
        int linH = 0;
        bool linearCoversAll = false;
        std::shared_ptr<const std::vector<uint32_t>> linearOwner;

        inline uint32_t lookupClutFast(uint8_t index) const
        {
            const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
            const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
            const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
            const uint32_t sourceIndex = isFourBitIndexedPsm(psm)
                                             ? (static_cast<uint32_t>(index) & 0x0Fu)
                                             : static_cast<uint32_t>(index);
            uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
            if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(psm))
            {
                const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
                clutIndex = block + (sourceIndex & 0x0Fu);
            }
            const auto &c = *rawClut;
            switch (cpsm)
            {
            case GS_PSM_CT32:
                return applyTexa(texa, cpsm, static_cast<uint32_t>(c[clutIndex]) | (static_cast<uint32_t>(c[clutIndex + 256u]) << 16u));
            case GS_PSM_CT24:
                return applyTexa(texa, cpsm, (static_cast<uint32_t>(c[clutIndex]) | (static_cast<uint32_t>(c[clutIndex + 256u]) << 16u)) & 0x00FFFFFFu);
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
                return applyTexa(texa, cpsm, Rgba5551ToRgba8888(c[clutIndex]));
            default:
                return 0xFFFF00FFu;
            }
        }

        inline uint32_t sampleWrapped(int su, int sv) const
        {
            if (linearPixels)
            {
                const int cx = std::clamp(su, 0, texW - 1) - linX0;
                const int cy = std::clamp(sv, 0, texH - 1) - linY0;
                if (static_cast<unsigned>(cx) < static_cast<unsigned>(linW) &&
                    static_cast<unsigned>(cy) < static_cast<unsigned>(linH))
                    return linearPixels[static_cast<size_t>(cy) * static_cast<size_t>(linW) + static_cast<size_t>(cx)];
            }
            const uint32_t out = readVramFast(psm, vram, tbp0, tbw, static_cast<uint32_t>(su), static_cast<uint32_t>(sv));
            if (isIndexed)
                return (clutPredecoded && predecodedClut) ? predecodedClut[static_cast<uint8_t>(out)] : lookupClutFast(static_cast<uint8_t>(out));
            if (is16Bit)
                return applyTexa(texa, psm, Rgba5551ToRgba8888(static_cast<uint16_t>(out)));
            return applyTexa(texa, psm, out);
        }

        inline uint32_t samplePoint(int u, int v) const
        {
            const int su = wrapTextureCoordinate(u, texW, wrapU, minU, maxU);
            const int sv = wrapTextureCoordinate(v, texH, wrapV, minV, maxV);
            return sampleWrapped(su, sv);
        }

        inline uint32_t sampleBilinear(float texUf, float texVf) const
        {
            const float sampleU = texUf - 0.5f;
            const float sampleV = texVf - 0.5f;
            const int u0 = static_cast<int>(std::floor(sampleU));
            const int v0 = static_cast<int>(std::floor(sampleV));
            const uint32_t ifx = static_cast<uint32_t>((sampleU - static_cast<float>(u0)) * 256.0f + 0.5f);
            const uint32_t ify = static_cast<uint32_t>((sampleV - static_cast<float>(v0)) * 256.0f + 0.5f);

            if (linearPixels)
            {
                const int cx0 = u0 - linX0;
                const int cy0 = v0 - linY0;
                if ((wrapU & 3u) <= 1u && (wrapV & 3u) <= 1u &&
                    static_cast<unsigned>(u0) < static_cast<unsigned>(texW - 1) &&
                    static_cast<unsigned>(v0) < static_cast<unsigned>(texH - 1) &&
                    static_cast<unsigned>(cx0) < static_cast<unsigned>(linW - 1) &&
                    static_cast<unsigned>(cy0) < static_cast<unsigned>(linH - 1))
                {
                    const uint32_t *row0 = linearPixels + static_cast<size_t>(cy0) * static_cast<size_t>(linW) + cx0;
                    const uint32_t *row1 = row0 + linW;
                    return bilinearLerp8888(row0[0], row0[1], row1[0], row1[1], ifx, ify);
                }
            }

            const int wu0 = wrapTextureCoordinate(u0, texW, wrapU, minU, maxU);
            const int wu1 = wrapTextureCoordinate(u0 + 1, texW, wrapU, minU, maxU);
            const int wv0 = wrapTextureCoordinate(v0, texH, wrapV, minV, maxV);
            const int wv1 = wrapTextureCoordinate(v0 + 1, texH, wrapV, minV, maxV);

            if (linearPixels)
            {
                const int cx0 = std::clamp(wu0, 0, texW - 1) - linX0;
                const int cx1 = std::clamp(wu1, 0, texW - 1) - linX0;
                const int cy0 = std::clamp(wv0, 0, texH - 1) - linY0;
                const int cy1 = std::clamp(wv1, 0, texH - 1) - linY0;
                const unsigned uW = static_cast<unsigned>(linW);
                const unsigned uH = static_cast<unsigned>(linH);
                if (static_cast<unsigned>(cx0) < uW && static_cast<unsigned>(cx1) < uW &&
                    static_cast<unsigned>(cy0) < uH && static_cast<unsigned>(cy1) < uH)
                {
                    const size_t stride = static_cast<size_t>(linW);
                    const uint32_t *row0 = linearPixels + static_cast<size_t>(cy0) * stride;
                    const uint32_t *row1 = linearPixels + static_cast<size_t>(cy1) * stride;
                    return bilinearLerp8888(row0[cx0], row0[cx1], row1[cx0], row1[cx1], ifx, ify);
                }
            }
            const uint32_t c00 = sampleWrapped(wu0, wv0);
            const uint32_t c10 = sampleWrapped(wu1, wv0);
            const uint32_t c01 = sampleWrapped(wu0, wv1);
            const uint32_t c11 = sampleWrapped(wu1, wv1);
            return bilinearLerp8888(c00, c10, c01, c11, ifx, ify);
        }
    };

    class SpriteWorkerPool
    {
    public:
        SpriteWorkerPool()
        {
#if defined(PLATFORM_SWITCH) || defined(__SWITCH__)
            const uint32_t count = 2u;
#else
            const uint32_t hw = std::thread::hardware_concurrency();
            const uint32_t count = (hw > 2u) ? std::min<uint32_t>(7u, hw - 1u) : 0u;
#endif
            m_workerCount = static_cast<int>(count);
            for (uint32_t i = 0u; i < count; ++i)
            {
                const int sliceId = static_cast<int>(i) + 1;
                m_threads.emplace_back([this, sliceId]()
                {
                    uint64_t seenGen = 0u;
                    for (;;)
                    {
                        uint64_t curGen = m_gen.load(std::memory_order_acquire);
                        if (curGen == seenGen && !m_stop.load(std::memory_order_acquire))
                        {
#if defined(PLATFORM_SWITCH) || defined(__SWITCH__)
                            constexpr int kWorkerSpinIters = 2048;
#else
                            constexpr int kWorkerSpinIters = 24576;
#endif
                            for (int spin = 0; spin < kWorkerSpinIters; ++spin)
                            {
                                PS2_CPU_RELAX();
                                curGen = m_gen.load(std::memory_order_acquire);
                                if (curGen != seenGen || m_stop.load(std::memory_order_acquire))
                                    break;
                            }
                            if (curGen == seenGen && !m_stop.load(std::memory_order_acquire))
                            {
                                std::unique_lock<std::mutex> lock(m_mutex);
                                m_workersSleeping.fetch_add(1, std::memory_order_seq_cst);
                                m_cvWork.wait(lock, [&]() { return m_stop.load(std::memory_order_seq_cst) || m_gen.load(std::memory_order_seq_cst) != seenGen; });
                                m_workersSleeping.fetch_sub(1, std::memory_order_seq_cst);
                                curGen = m_gen.load(std::memory_order_acquire);
                            }
                        }
                        if (m_stop.load(std::memory_order_acquire))
                            return;
                        seenGen = curGen;
                        const bool modeBand = m_modeBand;
                        const int yBegin = m_yBegin;
                        const int yEnd = m_yEnd;
                        const int workers = m_activeWorkers;
                        const auto fn = m_fn;
                        const auto bandFn = m_bandFn;
                        const void *ctx = m_ctx;

                        if (modeBand)
                        {
                            for (int b = sliceId; b < yBegin; b += workers)
                                bandFn(ctx, b);
                        }
                        else if (sliceId < workers)
                        {
                            const int total = yEnd - yBegin + 1;
                            const int sy0 = yBegin + (sliceId * total) / workers;
                            const int sy1 = yBegin + ((sliceId + 1) * total) / workers - 1;
                            if (sy0 <= sy1)
                                fn(ctx, sy0, sy1);
                        }

                        if (m_remaining.fetch_sub(1, std::memory_order_seq_cst) == 1)
                        {
                            if (m_waiterAsleep.load(std::memory_order_seq_cst))
                            {
                                std::lock_guard<std::mutex> doneLock(m_doneMutex);
                                m_cvDone.notify_one();
                            }
                        }
                    }
                });
            }
        }

        ~SpriteWorkerPool()
        {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stop.store(true, std::memory_order_seq_cst);
                m_cvWork.notify_all();
            }
            for (auto &t : m_threads)
            {
                if (t.joinable())
                    t.join();
            }
        }

        void run(int yBegin, int yEnd, void (*fn)(const void *, int, int), const void *ctx)
        {
            const int total = yEnd - yBegin + 1;
            const int workers = std::min(m_workerCount + 1, std::max(1, total / 16));
            if (m_threads.empty() || workers <= 1)
            {
                fn(ctx, yBegin, yEnd);
                return;
            }
            m_modeBand = false;
            m_yBegin = yBegin;
            m_yEnd = yEnd;
            m_activeWorkers = workers;
            m_fn = fn;
            m_ctx = ctx;
            m_remaining.store(m_workerCount, std::memory_order_release);
            m_gen.fetch_add(1u, std::memory_order_seq_cst);
            if (m_workersSleeping.load(std::memory_order_seq_cst) > 0)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_cvWork.notify_all();
            }

            const int sy0 = yBegin;
            const int sy1 = yBegin + total / workers - 1;
            if (sy0 <= sy1)
                fn(ctx, sy0, sy1);

            waitDone();
        }

        void runBands(int bandCount, void (*bandFn)(const void *, int), const void *ctx)
        {
            if (m_threads.empty() || bandCount <= 1)
            {
                for (int b = 0; b < bandCount; ++b)
                    bandFn(ctx, b);
                return;
            }
            const int workers = m_workerCount + 1;
            m_modeBand = true;
            m_yBegin = bandCount;
            m_yEnd = 0;
            m_activeWorkers = workers;
            m_bandFn = bandFn;
            m_ctx = ctx;
            m_remaining.store(m_workerCount, std::memory_order_release);
            m_gen.fetch_add(1u, std::memory_order_seq_cst);
            if (m_workersSleeping.load(std::memory_order_seq_cst) > 0)
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_cvWork.notify_all();
            }

            for (int b = 0; b < bandCount; b += workers)
                bandFn(ctx, b);

            waitDone();
        }

    private:
        void waitDone()
        {
            if (m_remaining.load(std::memory_order_acquire) != 0)
            {
#if defined(PLATFORM_SWITCH) || defined(__SWITCH__)
                constexpr int kWaitDoneSpinIters = 4096;
#else
                constexpr int kWaitDoneSpinIters = 49152;
#endif
                for (int spin = 0; spin < kWaitDoneSpinIters; ++spin)
                {
                    PS2_CPU_RELAX();
#if defined(PLATFORM_SWITCH) || defined(__SWITCH__)
                    if ((spin & 255) == 255)
                        std::this_thread::yield();
#endif
                    if (m_remaining.load(std::memory_order_acquire) == 0)
                        return;
                }
                std::unique_lock<std::mutex> doneLock(m_doneMutex);
                m_waiterAsleep.store(true, std::memory_order_seq_cst);
                m_cvDone.wait(doneLock, [&]() { return m_remaining.load(std::memory_order_seq_cst) == 0; });
                m_waiterAsleep.store(false, std::memory_order_seq_cst);
            }
        }

        std::vector<std::thread> m_threads;
        std::mutex m_mutex;
        std::mutex m_doneMutex;
        std::condition_variable m_cvWork;
        std::condition_variable m_cvDone;
        std::atomic<uint64_t> m_gen{0u};
        std::atomic<bool> m_stop{false};
        std::atomic<int> m_workersSleeping{0};
        std::atomic<bool> m_waiterAsleep{false};
        bool m_modeBand = false;
        int m_workerCount = 0;
        int m_activeWorkers = 1;
        int m_yBegin = 0;
        int m_yEnd = 0;
        void (*m_fn)(const void *, int, int) = nullptr;
        void (*m_bandFn)(const void *, int) = nullptr;
        const void *m_ctx = nullptr;
        std::atomic<int> m_remaining{0};
    };

    SpriteWorkerPool &spriteWorkerPool()
    {
        static SpriteWorkerPool pool;
        return pool;
    }

    inline void getPageExtentForPsm(uint32_t psm, uint32_t &pageW, uint32_t &pageH)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            pageW = 64u;
            pageH = 64u;
            break;
        case GS_PSM_T8:
            pageW = 128u;
            pageH = 64u;
            break;
        case GS_PSM_T4:
            pageW = 128u;
            pageH = 128u;
            break;
        default:
            pageW = 64u;
            pageH = 32u;
            break;
        }
    }

    struct PageMask512
    {
        std::array<uint64_t, 8> w{};

        inline void setPage(uint32_t page)
        {
            page &= 511u;
            w[page >> 6] |= (1ull << (page & 63u));
        }

        inline bool overlaps(const PageMask512 &o) const
        {
            return ((w[0] & o.w[0]) | (w[1] & o.w[1]) | (w[2] & o.w[2]) | (w[3] & o.w[3]) |
                    (w[4] & o.w[4]) | (w[5] & o.w[5]) | (w[6] & o.w[6]) | (w[7] & o.w[7])) != 0ull;
        }

        inline void merge(const PageMask512 &o)
        {
            for (size_t i = 0; i < 8; ++i)
                w[i] |= o.w[i];
        }

        static PageMask512 fromRect(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
        {
            PageMask512 m{};
            if (x1 < x0 || y1 < y0)
                return m;
            uint32_t pageW = 64u, pageH = 32u;
            getPageExtentForPsm(psm, pageW, pageH);
            const uint32_t basePage = bp >> 5;
            const bool subPageOffset = (bp & 31u) != 0u;
            const uint32_t rowStride = std::max<uint32_t>(1u, (bw * 64u) / pageW);
            const uint32_t c0 = x0 / pageW;
            const uint32_t c1 = x1 / pageW;
            const uint32_t r0 = y0 / pageH;
            const uint32_t r1 = y1 / pageH;
            const uint32_t pageCols = (c1 - c0 + 1u) + (subPageOffset ? 1u : 0u);
            if ((r1 - r0 + 1u) * pageCols >= 512u)
            {
                m.w.fill(~0ull);
                return m;
            }
            for (uint32_t r = r0; r <= r1; ++r)
            {
                const uint32_t rowBase = basePage + r * rowStride;
                for (uint32_t c = c0; c <= c1; ++c)
                {
                    m.setPage(rowBase + c);
                    if (subPageOffset)
                        m.setPage(rowBase + c + 1u);
                }
            }
            return m;
        }
    };

    struct TexSampleRect
    {
        uint32_t x0 = 0u;
        uint32_t y0 = 0u;
        uint32_t x1 = 0u;
        uint32_t y1 = 0u;
    };

    TexSampleRect computeTexSampleBounds(uint64_t clamp, int texW, int texH,
                                         float uMin, float uMax, float vMin, float vMax,
                                         bool linearFilter, float extraPad,
                                         bool allowRepeatInteriorClamp = false)
    {
        const int tw = std::max(1, texW);
        const int th = std::max(1, texH);
        auto axis = [linearFilter, extraPad, allowRepeatInteriorClamp](uint32_t mode, uint32_t rmin, uint32_t rmax,
                                                                       float lo, float hi, int size,
                                                                       uint32_t &outLo, uint32_t &outHi)
        {
            const uint32_t last = static_cast<uint32_t>(size - 1);
            outLo = 0u;
            outHi = last;
            if (mode == 3u)
            {
                // REGION_REPEAT: coord = (c & rmin) | rmax  ->  always within [rmax, rmin | rmax].
                outLo = std::min(rmax, last);
                outHi = std::min(rmin | rmax, last);
                return;
            }
            if (!(lo == lo) || !(hi == hi))
                return;
            const float flo = (linearFilter ? std::floor(lo - 0.5f) : std::floor(lo)) - extraPad;
            const float fhi = (linearFilter ? (std::floor(hi - 0.5f + 1.0e-3f) + 1.0f) : std::floor(hi + 1.0e-3f)) + extraPad;
            if (mode == 0u && !allowRepeatInteriorClamp && (flo < 0.0f || fhi > static_cast<float>(last)))
                return;
            float bLo = 0.0f, bHi = static_cast<float>(last);
            if (mode == 2u)
            {
                bLo = static_cast<float>(std::min(rmin, last));
                bHi = static_cast<float>(std::min(std::max(rmin, rmax), last));
            }
            outLo = static_cast<uint32_t>(std::clamp(flo, bLo, bHi));
            outHi = static_cast<uint32_t>(std::clamp(fhi, bLo, bHi));
        };
        TexSampleRect rect{};
        axis(static_cast<uint32_t>(clamp & 0x3u),
             static_cast<uint32_t>((clamp >> 4) & 0x3FFu), static_cast<uint32_t>((clamp >> 14) & 0x3FFu),
             uMin, uMax, tw, rect.x0, rect.x1);
        axis(static_cast<uint32_t>((clamp >> 2) & 0x3u),
             static_cast<uint32_t>((clamp >> 24) & 0x3FFu), static_cast<uint32_t>((clamp >> 34) & 0x3FFu),
             vMin, vMax, th, rect.y0, rect.y1);
        return rect;
    }

    template <GSMem::PixelStorageMode Mode, typename PageTableT>
    void decodeLinearDirect(const PageTableT &pt,
                            const uint8_t *vram,
                            uint32_t tbp0,
                            uint32_t tbw,
                            uint32_t x0,
                            uint32_t y0,
                            int decW,
                            int decH,
                            const GSTexaReg &texa,
                            uint8_t psm,
                            uint32_t *dst)
    {
        for (int y = 0; y < decH; ++y)
        {
            uint32_t *row = dst + static_cast<size_t>(y) * static_cast<size_t>(decW);
            const uint32_t vy = y0 + static_cast<uint32_t>(y);
            for (int x = 0; x < decW; ++x)
            {
                const uint32_t out = GSMem::PixelStorageTraits<Mode>::Read(pt, vram, tbp0, tbw, x0 + static_cast<uint32_t>(x), vy);
                if constexpr (Mode == GSMem::C16 || Mode == GSMem::C16S || Mode == GSMem::Z16 || Mode == GSMem::Z16S)
                    row[x] = applyTexa(texa, psm, Rgba5551ToRgba8888(static_cast<uint16_t>(out)));
                else
                    row[x] = applyTexa(texa, psm, out);
            }
        }
    }

    template <GSMem::PixelStorageMode Mode, typename PageTableT>
    void decodeLinearIndexed(const PageTableT &pt,
                             const uint8_t *vram,
                             uint32_t tbp0,
                             uint32_t tbw,
                             uint32_t x0,
                             uint32_t y0,
                             int decW,
                             int decH,
                             const uint32_t *clut,
                             uint32_t *dst)
    {
        for (int y = 0; y < decH; ++y)
        {
            uint32_t *row = dst + static_cast<size_t>(y) * static_cast<size_t>(decW);
            const uint32_t vy = y0 + static_cast<uint32_t>(y);
            for (int x = 0; x < decW; ++x)
            {
                const uint32_t idx = GSMem::PixelStorageTraits<Mode>::Read(pt, vram, tbp0, tbw, x0 + static_cast<uint32_t>(x), vy);
                row[x] = clut[static_cast<uint8_t>(idx)];
            }
        }
    }

    struct PerfStats
    {
        std::atomic<uint64_t> sprPx{0}, sprParCnt{0}, sprParPx{0}, sprNonParOverlap{0}, sprSmallPx{0}, sprLinPx{0}, sprSolidPx{0};
        std::atomic<uint64_t> triBboxPx{0}, triInPx{0}, triZpassPx{0}, triLinPx{0};
        std::atomic<int> gsPhase{0};
        std::atomic<uint32_t> gsPrim{0};
        std::atomic<uint64_t> ltcHits{0}, ltcDecodes{0}, ltcDecodePx{0}, ltcInvals{0}, ltcClutInvals{0}, ltcBigSkip{0}, ltcWarmSkip{0};
        std::atomic<uint64_t> bbFlushes{0}, bbCmds{0}, bbNoAtomic{0}, bbZOverlap{0}, bbSelf{0};
        std::atomic<int> traceMenuState{0}; // 0=idle, 1=active, 2=done
        std::atomic<uint64_t> trTotal{0}, trScisRej{0}, trScisL{0}, trScisR{0}, trScisT{0}, trScisB{0}, trDenomRej{0}, trZeroZ{0}, trHugeCoord{0}, trZtest0{0}, trLarge{0};
        void reset()
        {
            sprPx = 0; sprParCnt = 0; sprParPx = 0; sprNonParOverlap = 0; sprSmallPx = 0; sprLinPx = 0; sprSolidPx = 0;
            triBboxPx = 0; triInPx = 0; triZpassPx = 0; triLinPx = 0;
            ltcHits = 0; ltcDecodes = 0; ltcDecodePx = 0; ltcInvals = 0; ltcClutInvals = 0; ltcBigSkip = 0; ltcWarmSkip = 0;
            bbFlushes = 0; bbCmds = 0; bbNoAtomic = 0; bbZOverlap = 0; bbSelf = 0;
        }
    };
    PerfStats g_perfStats;

    class LinearTexCache
    {
    public:
        LinearTexCache() { m_clutSliceGen.fill(1u); }
        struct Key
        {
            uint32_t tbp0 = 0;
            uint32_t tbw = 0;
            uint32_t psm = 0;
            uint32_t subX0 = 0;
            uint32_t subY0 = 0;
            uint32_t subW = 0;
            uint32_t subH = 0;
            uint32_t texaPacked = 0;
            uint32_t cpsm = 0;
            uint32_t csm = 0;
            uint32_t csa = 0;
            uint32_t clutGen = 0;
            bool operator==(const Key &o) const
            {
                return tbp0 == o.tbp0 && tbw == o.tbw && psm == o.psm &&
                       subX0 == o.subX0 && subY0 == o.subY0 &&
                       subW == o.subW && subH == o.subH && texaPacked == o.texaPacked &&
                       cpsm == o.cpsm && csm == o.csm && csa == o.csa && clutGen == o.clutGen;
            }
        };

        struct KeyHash
        {
            size_t operator()(const Key &k) const noexcept
            {
                uint64_t h = 14695981039346656037ull;
                auto mix = [&](uint32_t v)
                {
                    h ^= v;
                    h *= 1099511628211ull;
                };
                mix(k.tbp0);
                mix(k.tbw);
                mix(k.psm);
                mix((k.subX0 << 16) | k.subY0);
                mix((k.subW << 16) | k.subH);
                mix(k.texaPacked);
                mix(k.cpsm ^ (k.csm << 8) ^ (k.csa << 16));
                mix(k.clutGen);
                return static_cast<size_t>(h);
            }
        };

        struct AcquireResult
        {
            std::shared_ptr<const std::vector<uint32_t>> pixels;
            int x0 = 0;
            int y0 = 0;
            int w = 0;
            int h = 0;
        };

        struct Entry
        {
            PageMask512 pages{};
            uint32_t clutSliceMask = 0u;
            uint64_t lastUse = 0u;
            std::shared_ptr<const std::vector<uint32_t>> pixels;
        };

        struct WarmEntry
        {
            Key key{};
            PageMask512 pages{};
            uint32_t clutSliceMask = 0u;
            uint32_t hits = 0u;
            uint64_t accumArea = 0u;
        };

        void bindVram(const uint8_t *vram)
        {
            if (m_vram != vram)
            {
                m_vram = vram;
                clear();
            }
        }

        void clear()
        {
            m_entries.clear();
            m_activePages.w.fill(0ull);
            m_warm.clear();
            m_totalPixels = 0u;
            m_clutSliceGen.fill(1u);
            m_lastFbKeyValid = false;
        }

        void bumpClutSlices(uint32_t changedMask)
        {
            if (changedMask == 0u)
                return;
            for (uint32_t s = 0u; s < 32u; ++s)
            {
                if ((changedMask & (1u << s)) != 0u)
                    ++m_clutSliceGen[s];
            }
            for (auto it = m_warm.begin(); it != m_warm.end();)
            {
                if ((it->clutSliceMask & changedMask) != 0u)
                    it = m_warm.erase(it);
                else
                    ++it;
            }
            bool removed = false;
            for (auto it = m_entries.begin(); it != m_entries.end();)
            {
                if ((it->second.clutSliceMask & changedMask) != 0u)
                {
                    m_totalPixels -= it->second.pixels->size();
                    it = m_entries.erase(it);
                    removed = true;
                }
                else
                {
                    ++it;
                }
            }
            if (removed)
            {
                g_perfStats.ltcClutInvals.fetch_add(1u, std::memory_order_relaxed);
                rebuildActiveMask();
            }
        }

        void invalidateMask(const PageMask512 &mask)
        {
            if (!m_warm.empty())
            {
                for (auto it = m_warm.begin(); it != m_warm.end();)
                {
                    if (it->pages.overlaps(mask))
                        it = m_warm.erase(it);
                    else
                        ++it;
                }
            }
            if (!m_activePages.overlaps(mask))
                return;
            bool removed = false;
            for (auto it = m_entries.begin(); it != m_entries.end();)
            {
                if (it->second.pages.overlaps(mask))
                {
                    m_totalPixels -= it->second.pixels->size();
                    it = m_entries.erase(it);
                    removed = true;
                }
                else
                {
                    ++it;
                }
            }
            if (removed)
            {
                g_perfStats.ltcInvals.fetch_add(1u, std::memory_order_relaxed);
                rebuildActiveMask();
            }
        }

        void invalidateRect(uint32_t psm, uint32_t bp, uint32_t bw, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1)
        {
            if (m_entries.empty() && m_warm.empty())
                return;
            const PageMask512 mask = PageMask512::fromRect(psm, bp, bw, x0, y0, x1, y1);
            invalidateMask(mask);
        }

        void invalidateDrawRegion(uint32_t fpsm, uint32_t fbp, uint32_t fbw,
                                  uint32_t zpsm, uint32_t zbp, bool zwrite,
                                  uint32_t sx0, uint32_t sy0, uint32_t sx1, uint32_t sy1)
        {
            if (m_entries.empty() && m_warm.empty())
                return;
            if (!m_lastFbKeyValid ||
                m_lastFpsm != fpsm || m_lastFbp != fbp || m_lastFbw != fbw ||
                m_lastZpsm != zpsm || m_lastZbp != zbp || m_lastZwrite != zwrite ||
                m_lastSx0 != sx0 || m_lastSy0 != sy0 || m_lastSx1 != sx1 || m_lastSy1 != sy1)
            {
                m_lastFbKeyValid = true;
                m_lastFpsm = fpsm;
                m_lastFbp = fbp;
                m_lastFbw = fbw;
                m_lastZpsm = zpsm;
                m_lastZbp = zbp;
                m_lastZwrite = zwrite;
                m_lastSx0 = sx0;
                m_lastSy0 = sy0;
                m_lastSx1 = sx1;
                m_lastSy1 = sy1;
                m_lastFbMask = PageMask512::fromRect(fpsm, fbp, fbw, sx0, sy0, sx1, sy1);
                if (zwrite)
                    m_lastFbMask.merge(PageMask512::fromRect(zpsm, zbp, fbw, sx0, sy0, sx1, sy1));
            }
            invalidateMask(m_lastFbMask);
        }

        AcquireResult acquire(const uint8_t *vram,
                              const GSTex0Reg &tex,
                              const GSTexaReg &texa,
                              int texW,
                              int texH,
                              bool isIndexed,
                              const std::array<uint16_t, 512> &rawClut,
                              uint64_t primArea,
                              const TexSampleRect *sampleRect = nullptr,
                              bool selfOverlap = false)
        {
            if (!vram || texW <= 0 || texH <= 0)
                return {};
            const uint32_t lastX = static_cast<uint32_t>(texW - 1);
            const uint32_t lastY = static_cast<uint32_t>(texH - 1);
            uint32_t rx0 = 0u, ry0 = 0u, rx1 = lastX, ry1 = lastY;
            const size_t fullArea = static_cast<size_t>(texW) * static_cast<size_t>(texH);
            bool isSubRect = false;

            if (fullArea > 524288u)
            {
                if (!sampleRect)
                {
                    g_perfStats.ltcBigSkip.fetch_add(1u, std::memory_order_relaxed);
                    return {};
                }
                const uint32_t ex0 = std::min(sampleRect->x0, lastX);
                const uint32_t ey0 = std::min(sampleRect->y0, lastY);
                const uint32_t ex1 = std::min(sampleRect->x1, lastX);
                const uint32_t ey1 = std::min(sampleRect->y1, lastY);
                if (ex1 < ex0 || ey1 < ey0)
                    return {};
                const size_t exactArea = static_cast<size_t>(ex1 - ex0 + 1u) * static_cast<size_t>(ey1 - ey0 + 1u);
                if (exactArea > 524288u)
                {
                    g_perfStats.ltcBigSkip.fetch_add(1u, std::memory_order_relaxed);
                    static uint32_t s_bigDbg = 0;
                    if (g_perfStats.gsPrim.load(std::memory_order_relaxed) >= 200000u && s_bigDbg < 8u)
                    {
                        ++s_bigDbg;
                        std::cout << "[ltc:big] tbp0=" << tex.tbp0 << " tbw=" << static_cast<uint32_t>(tex.tbw)
                                  << " psm=0x" << std::hex << static_cast<uint32_t>(tex.psm) << std::dec
                                  << " size=" << texW << "x" << texH << " primArea=" << primArea << std::endl;
                    }
                    return {};
                }
                if (selfOverlap)
                {
                    rx0 = ex0;
                    ry0 = ey0;
                    rx1 = ex1;
                    ry1 = ey1;
                }
                else
                {
                    const uint32_t ax0 = ex0 & ~63u;
                    const uint32_t ay0 = ey0 & ~63u;
                    const uint32_t ax1 = std::min(lastX, ex1 | 63u);
                    const uint32_t ay1 = std::min(lastY, ey1 | 63u);
                    const size_t alignedArea = static_cast<size_t>(ax1 - ax0 + 1u) * static_cast<size_t>(ay1 - ay0 + 1u);
                    if (alignedArea <= 524288u && alignedArea <= std::max<size_t>(exactArea * 2u, 4096u))
                    {
                        rx0 = ax0;
                        ry0 = ay0;
                        rx1 = ax1;
                        ry1 = ay1;
                    }
                    else
                    {
                        rx0 = ex0;
                        ry0 = ey0;
                        rx1 = ex1;
                        ry1 = ey1;
                    }
                }
                isSubRect = !(rx0 == 0u && ry0 == 0u && rx1 == lastX && ry1 == lastY);
            }
            else if (selfOverlap && sampleRect)
            {
                const uint32_t ex0 = std::min(sampleRect->x0, lastX);
                const uint32_t ey0 = std::min(sampleRect->y0, lastY);
                const uint32_t ex1 = std::min(sampleRect->x1, lastX);
                const uint32_t ey1 = std::min(sampleRect->y1, lastY);
                if (ex1 >= ex0 && ey1 >= ey0)
                {
                    const size_t exactArea = static_cast<size_t>(ex1 - ex0 + 1u) * static_cast<size_t>(ey1 - ey0 + 1u);
                    if (exactArea * 2u < fullArea)
                    {
                        rx0 = ex0;
                        ry0 = ey0;
                        rx1 = ex1;
                        ry1 = ey1;
                        isSubRect = true;
                    }
                }
            }

            const int decW = static_cast<int>(rx1 - rx0 + 1u);
            const int decH = static_cast<int>(ry1 - ry0 + 1u);
            const size_t area = static_cast<size_t>(decW) * static_cast<size_t>(decH);

            Key key{};
            key.tbp0 = tex.tbp0;
            key.tbw = tex.tbw;
            key.psm = tex.psm;
            key.subX0 = rx0;
            key.subY0 = ry0;
            key.subW = static_cast<uint32_t>(decW);
            key.subH = static_cast<uint32_t>(decH);
            key.texaPacked = static_cast<uint32_t>(texa.ta0) |
                             (static_cast<uint32_t>(texa.aem & 1u) << 8u) |
                             (static_cast<uint32_t>(texa.ta1) << 16u);
            uint32_t clutSliceMask = 0u;
            if (isIndexed)
            {
                const bool sixteenBit = tex.cpsm == GS_PSM_CT16 || tex.cpsm == GS_PSM_CT16S;
                const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
                const uint32_t baseSlice = static_cast<uint32_t>(tex.csa) & csaMask;
                if (isFourBitIndexedPsm(tex.psm))
                {
                    clutSliceMask = (1u << baseSlice);
                }
                else if (!sixteenBit && tex.csm == 0u)
                {
                    clutSliceMask = 0xFFFFu;
                }
                else
                {
                    const uint32_t sliceMod = sixteenBit ? 32u : 16u;
                    for (uint32_t i = 0u; i < 16u; ++i)
                        clutSliceMask |= (1u << ((baseSlice + i) % sliceMod));
                }
                uint32_t genHash = 2166136261u;
                for (uint32_t s = 0u; s < 32u; ++s)
                {
                    if ((clutSliceMask & (1u << s)) != 0u)
                    {
                        genHash ^= m_clutSliceGen[s] + s * 2654435761u;
                        genHash *= 16777619u;
                    }
                }
                key.cpsm = tex.cpsm;
                key.csm = tex.csm;
                key.csa = tex.csa;
                key.clutGen = genHash ? genHash : 1u;
            }

            auto it = m_entries.find(key);
            if (it != m_entries.end())
            {
                it->second.lastUse = ++m_useClock;
                g_perfStats.ltcHits.fetch_add(1u, std::memory_order_relaxed);
                return AcquireResult{it->second.pixels, static_cast<int>(rx0), static_cast<int>(ry0), decW, decH};
            }

            const PageMask512 pages = PageMask512::fromRect(tex.psm, tex.tbp0, tex.tbw, rx0, ry0, rx1, ry1);
            const bool immediateDecode = selfOverlap || (isSubRect && primArea >= (area / 2u));
            if (!immediateDecode)
            {
                const uint32_t minHits = (area > 65536u) ? 3u : 2u;
                const uint64_t minArea = (area <= 16384u) ? (area / 4u) : ((area <= 65536u) ? (area / 2u) : static_cast<uint64_t>(area));
                auto wit = m_warm.end();
                for (auto p = m_warm.begin(); p != m_warm.end(); ++p)
                {
                    if (p->key == key)
                    {
                        wit = p;
                        break;
                    }
                }
                if (wit == m_warm.end())
                {
                    if (m_warm.size() >= 32u)
                        m_warm.erase(m_warm.begin());
                    m_warm.push_back(WarmEntry{key, pages, clutSliceMask, 1u, primArea});
                    g_perfStats.ltcWarmSkip.fetch_add(1u, std::memory_order_relaxed);
                    return {};
                }
                ++wit->hits;
                wit->accumArea += primArea;
                if (wit->hits < minHits || wit->accumArea < minArea)
                {
                    g_perfStats.ltcWarmSkip.fetch_add(1u, std::memory_order_relaxed);
                    return {};
                }
                m_warm.erase(wit);
            }

            std::array<uint32_t, 256> localClut{};
            if (isIndexed)
            {
                const bool sixteenBit = tex.cpsm == GS_PSM_CT16 || tex.cpsm == GS_PSM_CT16S;
                const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
                const uint32_t clutBase = (static_cast<uint32_t>(tex.csa) & csaMask) << 4u;
                const bool fourBit = isFourBitIndexedPsm(tex.psm);
                const bool eightBit = isEightBitIndexedPsm(tex.psm);
                const uint32_t count = fourBit ? 16u : 256u;
                for (uint32_t ci = 0u; ci < count; ++ci)
                {
                    uint32_t clutIndex = (clutBase + ci) & (sixteenBit ? 0x1FFu : 0x0FFu);
                    if (!sixteenBit && tex.csm == 0u && eightBit)
                    {
                        const uint32_t block = std::min((ci & 0xF0u) + clutBase, 240u);
                        clutIndex = block + (ci & 0x0Fu);
                    }
                    switch (tex.cpsm)
                    {
                    case GS_PSM_CT32:
                        localClut[ci] = applyTexa(texa, tex.cpsm, static_cast<uint32_t>(rawClut[clutIndex]) | (static_cast<uint32_t>(rawClut[clutIndex + 256u]) << 16u));
                        break;
                    case GS_PSM_CT24:
                        localClut[ci] = applyTexa(texa, tex.cpsm, (static_cast<uint32_t>(rawClut[clutIndex]) | (static_cast<uint32_t>(rawClut[clutIndex + 256u]) << 16u)) & 0x00FFFFFFu);
                        break;
                    case GS_PSM_CT16:
                    case GS_PSM_CT16S:
                        localClut[ci] = applyTexa(texa, tex.cpsm, Rgba5551ToRgba8888(rawClut[clutIndex]));
                        break;
                    default:
                        localClut[ci] = 0xFFFF00FFu;
                        break;
                    }
                }
            }
            const uint32_t *predecodedClut = localClut.data();

            while (m_entries.size() >= 128u || (m_totalPixels + area) > 4194304u)
            {
                if (!evictOldest())
                    break;
            }

            auto pixelVec = std::make_shared<std::vector<uint32_t>>(area);
            uint32_t *dst = pixelVec->data();
            switch (tex.psm)
            {
            case GS_PSM_CT32:
                decodeLinearDirect<GSMem::C32>(GSMem::PageTableC32, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, texa, tex.psm, dst);
                break;
            case GS_PSM_CT24:
                decodeLinearDirect<GSMem::C24>(GSMem::PageTableC32, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, texa, tex.psm, dst);
                break;
            case GS_PSM_CT16:
                decodeLinearDirect<GSMem::C16>(GSMem::PageTableC16, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, texa, tex.psm, dst);
                break;
            case GS_PSM_CT16S:
                decodeLinearDirect<GSMem::C16S>(GSMem::PageTableC16S, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, texa, tex.psm, dst);
                break;
            case GS_PSM_Z32:
                decodeLinearDirect<GSMem::Z32>(GSMem::PageTableZ32, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, texa, tex.psm, dst);
                break;
            case GS_PSM_Z24:
                decodeLinearDirect<GSMem::Z24>(GSMem::PageTableZ32, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, texa, tex.psm, dst);
                break;
            case GS_PSM_Z16:
                decodeLinearDirect<GSMem::Z16>(GSMem::PageTableZ16, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, texa, tex.psm, dst);
                break;
            case GS_PSM_Z16S:
                decodeLinearDirect<GSMem::Z16S>(GSMem::PageTableZ16S, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, texa, tex.psm, dst);
                break;
            case GS_PSM_T8:
                decodeLinearIndexed<GSMem::P8>(GSMem::PageTableP8, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, predecodedClut, dst);
                break;
            case GS_PSM_T8H:
                decodeLinearIndexed<GSMem::P8H>(GSMem::PageTableC32, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, predecodedClut, dst);
                break;
            case GS_PSM_T4:
                decodeLinearIndexed<GSMem::P4>(GSMem::PageTableP4, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, predecodedClut, dst);
                break;
            case GS_PSM_T4HL:
                decodeLinearIndexed<GSMem::P4HL>(GSMem::PageTableC32, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, predecodedClut, dst);
                break;
            case GS_PSM_T4HH:
                decodeLinearIndexed<GSMem::P4HH>(GSMem::PageTableC32, vram, tex.tbp0, tex.tbw, rx0, ry0, decW, decH, predecodedClut, dst);
                break;
            default:
                return {};
            }

            Entry entry{};
            entry.lastUse = ++m_useClock;
            entry.pages = pages;
            entry.clutSliceMask = clutSliceMask;
            entry.pixels = std::move(pixelVec);
            m_totalPixels += area;
            m_activePages.merge(entry.pages);
            auto [ins, ok] = m_entries.emplace(key, std::move(entry));
            g_perfStats.ltcDecodes.fetch_add(1u, std::memory_order_relaxed);
            g_perfStats.ltcDecodePx.fetch_add(area, std::memory_order_relaxed);
            return AcquireResult{ins->second.pixels, static_cast<int>(rx0), static_cast<int>(ry0), decW, decH};
        }

    private:
        void rebuildActiveMask()
        {
            m_activePages.w.fill(0ull);
            for (const auto &kv : m_entries)
                m_activePages.merge(kv.second.pages);
        }

        bool evictOldest()
        {
            if (m_entries.empty())
                return false;
            auto oldest = m_entries.begin();
            for (auto it = m_entries.begin(); it != m_entries.end(); ++it)
            {
                if (it->second.lastUse < oldest->second.lastUse)
                    oldest = it;
            }
            m_totalPixels -= oldest->second.pixels->size();
            m_entries.erase(oldest);
            rebuildActiveMask();
            return true;
        }

        const uint8_t *m_vram = nullptr;
        std::unordered_map<Key, Entry, KeyHash> m_entries;
        std::vector<WarmEntry> m_warm;
        PageMask512 m_activePages{};
        size_t m_totalPixels = 0u;
        uint64_t m_useClock = 0u;
        std::array<uint32_t, 32> m_clutSliceGen{};
        bool m_lastFbKeyValid = false;
        uint32_t m_lastFpsm = 0u, m_lastFbp = 0u, m_lastFbw = 0u;
        uint32_t m_lastZpsm = 0u, m_lastZbp = 0u;
        bool m_lastZwrite = false;
        uint32_t m_lastSx0 = 0u, m_lastSy0 = 0u, m_lastSx1 = 0u, m_lastSy1 = 0u;
        PageMask512 m_lastFbMask{};
    };

    LinearTexCache &linearTexCacheFor(const void *owner)
    {
        static std::atomic<const void *> s_primaryOwner{nullptr};
        static LinearTexCache s_primaryCache;
        const void *primary = s_primaryOwner.load(std::memory_order_acquire);
        if (primary == owner)
            return s_primaryCache;

        static std::mutex s_cacheMapMutex;
        static std::unordered_map<const void *, LinearTexCache> s_otherCaches;
        std::lock_guard<std::mutex> lock(s_cacheMapMutex);
        if (s_primaryOwner.load(std::memory_order_relaxed) == nullptr)
        {
            s_primaryOwner.store(owner, std::memory_order_release);
            return s_primaryCache;
        }
        if (s_primaryOwner.load(std::memory_order_relaxed) == owner)
            return s_primaryCache;
        return s_otherCaches[owner];
    }

    void bandBatcherReset(const void *owner);
    void bandBatcherOnClutChanged(const void *owner);
    void bandBatcherFlush(const void *owner, LinearTexCache &ltc);
    void bandBatcherFlushIfOverlaps(const void *owner, const PageMask512 &mask, LinearTexCache &ltc);

    void registerCrashTrace();
    void ensureWatchdog()
    {
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
        static bool started = []()
        {
            registerCrashTrace();
            const char *wdEnv = std::getenv("PS2X_GS_WATCHDOG");
            if (!wdEnv || wdEnv[0] == '\0' || wdEnv[0] == '0')
                return true;
            std::thread([]()
            {
                for (;;)
                {
                    std::this_thread::sleep_for(std::chrono::seconds(2));
                    std::cerr << "[watchdog] prim=" << g_perfStats.gsPrim.load(std::memory_order_relaxed)
                              << " phase=" << g_perfStats.gsPhase.load(std::memory_order_relaxed)
                              << " ltc[h=" << g_perfStats.ltcHits.load(std::memory_order_relaxed)
                              << " dec=" << g_perfStats.ltcDecodes.load(std::memory_order_relaxed)
                              << " decPx=" << g_perfStats.ltcDecodePx.load(std::memory_order_relaxed)
                              << " inv=" << g_perfStats.ltcInvals.load(std::memory_order_relaxed) << "]"
                              << std::endl;
                }
            }).detach();
            return true;
        }();
        (void)started;
#endif
    }
}

namespace
{
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    uint16_t encodeFramePixelPSMCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                     (((g >> 3) & 0x1Fu) << 5) |
                                     (((b >> 3) & 0x1Fu) << 10) |
                                     ((a >= 0x40u) ? 0x8000u : 0u));
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    struct GSSmode2State
    {
        bool interlaced = false;
        bool frameMode = true;
    };

    GSSmode2State decodeSMode2(uint64_t smode2)
    {
        if (smode2 == 0ull)
            return {true, false}; // PS2 BIOS boot default: INT=1, FFMD=0
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    void applyFieldPresentation(std::vector<uint8_t> &pixels, uint32_t width, uint32_t vramLines, uint32_t targetHeight, bool oddField)
    {
        (void)oddField;
        if (pixels.empty() || width == 0u || vramLines == 0u || targetHeight < 2u)
            return;
        const std::vector<uint8_t> source = pixels;
        for (uint32_t y = 0; y < targetHeight; ++y)
        {
            uint32_t sourceY = (y * vramLines) / targetHeight;
            if (sourceY >= vramLines)
                sourceY = vramLines - 1u;
            std::memcpy(pixels.data() + y * kHostFrameWidth * 4u,
                        source.data() + sourceY * kHostFrameWidth * 4u,
                        width * 4u);
        }
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        return GSInternal::clampU8(static_cast<int>(dst) + ((delta * static_cast<int>(factor)) / 255));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }
}

GSCpuBackend::GSCpuBackend()
{
    using namespace GSMem;
    static std::once_flag lookupTablesOnce;
    std::call_once(lookupTablesOnce, []()
                   { InitLookupTables(); });
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
    {
        switch (i)
        {
        case GS_PSM_CT32:
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        case GS_PSM_CT24:
            m_readVramFuncs[i] = ReadCT24;
            m_writeVramFuncs[i] = WriteCT24;
            break;
        case GS_PSM_CT16:
            m_readVramFuncs[i] = ReadCT16;
            m_writeVramFuncs[i] = WriteCT16;
            break;
        case GS_PSM_CT16S:
            m_readVramFuncs[i] = ReadCT16S;
            m_writeVramFuncs[i] = WriteCT16S;
            break;
        case GS_PSM_T8:
            m_readVramFuncs[i] = ReadP8;
            m_writeVramFuncs[i] = WriteP8;
            break;
        case GS_PSM_T8H:
            m_readVramFuncs[i] = ReadP8H;
            m_writeVramFuncs[i] = WriteP8H;
            break;
        case GS_PSM_T4:
            m_readVramFuncs[i] = ReadP4;
            m_writeVramFuncs[i] = WriteP4;
            break;
        case GS_PSM_T4HH:
            m_readVramFuncs[i] = ReadP4HH;
            m_writeVramFuncs[i] = WriteP4HH;
            break;
        case GS_PSM_T4HL:
            m_readVramFuncs[i] = ReadP4HL;
            m_writeVramFuncs[i] = WriteP4HL;
            break;
        case GS_PSM_Z32:
            m_readVramFuncs[i] = ReadZ32;
            m_writeVramFuncs[i] = WriteZ32;
            break;
        case GS_PSM_Z24:
            m_readVramFuncs[i] = ReadZ24;
            m_writeVramFuncs[i] = WriteZ24;
            break;
        case GS_PSM_Z16:
            m_readVramFuncs[i] = ReadZ16;
            m_writeVramFuncs[i] = WriteZ16;
            break;
        case GS_PSM_Z16S:
            m_readVramFuncs[i] = ReadZ16S;
            m_writeVramFuncs[i] = WriteZ16S;
            break;
        default:
            m_readVramFuncs[i] = ReadNull;
            m_writeVramFuncs[i] = WriteNull;
            break;
        }
    }
    Reset();
}

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS CPU backend requires at least 4 MiB of VRAM");

    std::lock_guard<std::mutex> lock(m_mutex);
    m_vram = vram;
    m_vramSize = vramSize;
    ResetUnlocked();
}

void GSCpuBackend::Reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ResetUnlocked();
}

void GSCpuBackend::ResetUnlocked()
{
    m_clut.fill(0u);
    m_clutCbp.fill(0u);
    m_texturePageCache.Invalidate();
    bandBatcherReset(this);
    LinearTexCache &ltc = linearTexCacheFor(this);
    ltc.bindVram(m_vram);
    ltc.clear();
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || batch.vertexCount == 0u)
        return;
    DrawPrimitive(batch);
}

void GSCpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
        return;

    switch (tex0.cld)
    {
    case 0u:
    case 6u:
    case 7u:
        return;
    case 1u:
        break;
    case 2u:
        m_clutCbp[0] = tex0.cbp;
        break;
    case 3u:
        m_clutCbp[1] = tex0.cbp;
        break;
    case 4u:
        if (m_clutCbp[0] == tex0.cbp)
            return;
        m_clutCbp[0] = tex0.cbp;
        break;
    case 5u:
        if (m_clutCbp[1] == tex0.cbp)
            return;
        m_clutCbp[1] = tex0.cbp;
        break;
    default:
        return;
    }

    LoadClutUnlocked(tex0, texclut);
}

void GSCpuBackend::LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    static const bool s_clProf = []() {
        const char *e = std::getenv("PS2X_PROFILE");
        return e && e[0] == '1';
    }();
    static uint64_t s_clNs = 0, s_clCalls = 0, s_clChanged = 0;
    static auto s_clLast = std::chrono::steady_clock::now();
    const auto ct0 = s_clProf ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct ClGuard {
        bool en; std::chrono::steady_clock::time_point t0; uint64_t &ns, &calls; std::chrono::steady_clock::time_point &last; uint64_t &chg;
        ~ClGuard() {
            if (!en) return;
            const auto t1 = std::chrono::steady_clock::now();
            ns += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            ++calls;
            if (std::chrono::duration_cast<std::chrono::milliseconds>(t1 - last).count() >= 1000) {
                std::cout << "[prof:clut] ms=" << (ns / 1e6) << " calls=" << calls << " changed=" << chg << std::endl;
                ns = 0; calls = 0; chg = 0; last = t1;
            }
        }
    } clGuard{s_clProf, ct0, s_clNs, s_clCalls, s_clLast, s_clChanged};
    m_texturePageCache.Invalidate();
    const bool fourBit = isFourBitIndexedPsm(tex0.psm);
    const bool sixteenBit = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
    const bool thirtyTwoBit = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (!sixteenBit && !thirtyTwoBit)
        return;

    const uint32_t entryCount = fourBit ? 16u : 256u;
    PageMask512 clutMask{};
    if (tex0.csm == 0u)
    {
        clutMask = PageMask512::fromRect(tex0.cpsm, tex0.cbp, 1u, 0u, 0u, 15u, fourBit ? 1u : 15u);
    }
    else
    {
        const uint32_t cbw = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
        const uint32_t cx0 = static_cast<uint32_t>(texclut.cou) << 4u;
        const uint32_t cy0 = static_cast<uint32_t>(texclut.cov);
        clutMask = PageMask512::fromRect(tex0.cpsm, tex0.cbp, cbw, cx0, cy0, cx0 + entryCount - 1u, cy0);
    }
    bandBatcherFlushIfOverlaps(this, clutMask, linearTexCacheFor(this));

    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t destinationBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;

    const bool loadCsm1Suffix = tex0.csm == 0u && thirtyTwoBit && !fourBit;
    const uint32_t firstEntry = loadCsm1Suffix ? destinationBase : 0u;

    uint32_t changedSliceMask = 0u;
    for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
    {
        uint32_t sourceX = 0u;
        uint32_t sourceY = 0u;
        uint32_t sourceWidth = 1u;

        if (tex0.csm == 0u)
        {
            const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
            sourceX = sourceIndex & 0x0Fu;
            sourceY = sourceIndex >> 4u;
        }
        else
        {
            sourceWidth = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
            sourceX = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
            sourceY = static_cast<uint32_t>(texclut.cov);
        }

        const uint32_t raw = ReadTextureVramUnlocked(tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY);
        const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (sixteenBit)
        {
            const uint16_t val = static_cast<uint16_t>(raw);
            if (m_clut[destination] != val)
            {
                m_clut[destination] = val;
                changedSliceMask |= (1u << (destination >> 4u));
            }
        }
        else
        {
            const uint16_t lo = static_cast<uint16_t>(raw & 0xFFFFu);
            const uint16_t hi = static_cast<uint16_t>(raw >> 16u);
            if (m_clut[destination] != lo || m_clut[destination + 256u] != hi)
            {
                m_clut[destination] = lo;
                m_clut[destination + 256u] = hi;
                changedSliceMask |= (1u << (destination >> 4u));
            }
        }
    }
    if (changedSliceMask != 0u)
    {
        if (s_clProf) ++s_clChanged;
        bandBatcherOnClutChanged(this);
        linearTexCacheFor(this).bumpClutSlices(changedSliceMask);
    }
}

void GSCpuBackend::Flush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    bandBatcherFlush(this, linearTexCacheFor(this));
}

void GSCpuBackend::TextureFlush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // DrawSprite, DrawTriangle, UploadImage, LoadClut, and ClearFramebuffer already
    // flush BandBatcher on exact PageMask512 overlap with dirtyPages, so flushing
    // all bands unconditionally on every TEXFLUSH destroys batching and serializes
    // the 7-worker pool ~87-114x per frame.
    m_texturePageCache.Invalidate();
}

void GSCpuBackend::Sync(GSSyncReason)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    bandBatcherFlush(this, linearTexCacheFor(this));
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    bandBatcherFlush(this, linearTexCacheFor(this));
    return ReadVramUnlocked(psm, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (!m_vram)
        return 0u;
    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
{
    if (!m_vram)
        return 0u;

    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    bandBatcherFlush(this, linearTexCacheFor(this));
    WriteVramUnlocked(psm, base, bw, x, y, value);
    linearTexCacheFor(this).invalidateRect(psm, base, std::max<uint32_t>(bw, 1u), x, y, x, y);
}

void GSCpuBackend::WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_vram)
        return;
    m_writeVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y, value);
}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    bandBatcherFlush(this, linearTexCacheFor(this));
    if (!m_vram || m_vramSize == 0u)
    {
        out.clear();
        return;
    }
    out.resize(m_vramSize);
    std::memcpy(out.data(), m_vram, m_vramSize);
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GSTransferSnapshot result = m_transferState;
    result.localToHostPendingBytes = m_localToHostReadPos < m_localToHostBuffer.size()
                                         ? m_localToHostBuffer.size() - m_localToHostReadPos
                                         : 0u;
    return result;
}

void GSCpuBackend::DrawPrimitive(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    const uint32_t primitiveIndex = s_debugPrimitiveCount.fetch_add(1u, std::memory_order_relaxed);
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
    static uint32_t s_lastFbp = 0xFFFFFFFFu;
    static uint64_t s_spriteNs = 0u, s_triNs = 0u, s_otherNs = 0u;
    static uint32_t s_spriteCnt = 0u, s_triCnt = 0u;
    if (s_lastFbp != 140u && ctx.frame.fbp == 140u)
    {
        const auto tf0 = std::chrono::steady_clock::now();
        bandBatcherFlush(this, linearTexCacheFor(this));
        const uint64_t flushNs = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - tf0).count());
        std::cout << "[enter-140] prim=" << primitiveIndex
                  << " alpha=0x" << std::hex << ctx.alpha << std::dec
                  << " spriteMs=" << (s_spriteNs / 1000000.0) << "(" << s_spriteCnt << ")"
                  << " triMs=" << (s_triNs / 1000000.0) << "(" << s_triCnt << ")"
                  << " otherMs=" << (s_otherNs / 1000000.0)
                  << " tailFlushMs=" << (flushNs / 1000000.0)
                  << " spr[px=" << g_perfStats.sprPx.load()
                  << " parCnt=" << g_perfStats.sprParCnt.load()
                  << " parPx=" << g_perfStats.sprParPx.load()
                  << " overlap=" << g_perfStats.sprNonParOverlap.load()
                  << " smallPx=" << g_perfStats.sprSmallPx.load()
                  << " linPx=" << g_perfStats.sprLinPx.load()
                  << " solidPx=" << g_perfStats.sprSolidPx.load() << "]"
                  << " tri[bbox=" << g_perfStats.triBboxPx.load()
                  << " in=" << g_perfStats.triInPx.load()
                  << " zpass=" << g_perfStats.triZpassPx.load()
                  << " lin=" << g_perfStats.triLinPx.load() << "]"
                  << " ltc[h=" << g_perfStats.ltcHits.load()
                  << " dec=" << g_perfStats.ltcDecodes.load()
                  << " inv=" << g_perfStats.ltcInvals.load()
                  << " clInv=" << g_perfStats.ltcClutInvals.load()
                  << " big=" << g_perfStats.ltcBigSkip.load()
                  << " warm=" << g_perfStats.ltcWarmSkip.load() << "]"
                  << " bb[flush=" << g_perfStats.bbFlushes.load() << " cmds=" << g_perfStats.bbCmds.load()
                  << " noAtom=" << g_perfStats.bbNoAtomic.load() << " zOv=" << g_perfStats.bbZOverlap.load()
                  << " self=" << g_perfStats.bbSelf.load() << "]"
                  << std::endl;
        g_perfStats.reset();
        s_spriteNs = 0u;
        s_triNs = 0u;
        s_otherNs = 0u;
        s_spriteCnt = 0u;
        s_triCnt = 0u;
        if (primitiveIndex >= 470000u && g_perfStats.traceMenuState.load() == 0)
            g_perfStats.traceMenuState.store(1);
        else if (g_perfStats.traceMenuState.load() == 1)
        {
            g_perfStats.traceMenuState.store(2);
            std::cout << "[tri-diag] total=" << g_perfStats.trTotal.load()
                      << " scisRej=" << g_perfStats.trScisRej.load()
                      << "(L=" << g_perfStats.trScisL.load()
                      << ",R=" << g_perfStats.trScisR.load()
                      << ",T=" << g_perfStats.trScisT.load()
                      << ",B=" << g_perfStats.trScisB.load() << ")"
                      << " denomRej=" << g_perfStats.trDenomRej.load()
                      << " ztest0=" << g_perfStats.trZtest0.load()
                      << " zeroZ=" << g_perfStats.trZeroZ.load()
                      << " hugeCoord=" << g_perfStats.trHugeCoord.load()
                      << " large=" << g_perfStats.trLarge.load() << std::endl;
        }
    }
    s_lastFbp = ctx.frame.fbp;

    if (g_perfStats.traceMenuState.load(std::memory_order_relaxed) == 1)
    {
        static uint32_t s_lastFbpT = 0xFFFFFFFFu, s_lastZbpT = 0xFFFFFFFFu, s_lastTbpT = 0xFFFFFFFFu;
        static uint64_t s_lastTestT = ~0ull, s_lastAlphaT = ~0ull;
        static uint8_t s_lastTypeT = 0xFFu, s_lastTmeT = 0xFFu;
        static uint32_t s_passCount = 0u;
        const uint32_t curTbp = state.prim.tme ? ctx.tex0.tbp0 : 0xFFFFFFFFu;
        if (ctx.frame.fbp != s_lastFbpT || ctx.zbuf.zbp != s_lastZbpT || curTbp != s_lastTbpT ||
            ctx.test != s_lastTestT || ctx.alpha != s_lastAlphaT ||
            state.prim.type != s_lastTypeT || state.prim.tme != s_lastTmeT)
        {
            if (s_passCount < 160u)
            {
                ++s_passCount;
                std::cout << "[menu-trace] prim=" << primitiveIndex
                          << " type=" << static_cast<uint32_t>(state.prim.type)
                          << " tme=" << static_cast<uint32_t>(state.prim.tme)
                          << " abe=" << static_cast<uint32_t>(state.prim.abe)
                          << " fbp=" << ctx.frame.fbp << "(psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << ",fbmsk=0x" << ctx.frame.fbmsk << ")"
                          << " zbp=" << std::dec << ctx.zbuf.zbp << "(zmsk=" << static_cast<uint32_t>(ctx.zbuf.zmask) << ")"
                          << " test=0x" << std::hex << ctx.test
                          << " alpha=0x" << ctx.alpha
                          << " fog=" << std::dec << static_cast<uint32_t>(state.prim.fge)
                          << " tex=(tbp0=" << curTbp << ",psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm)
                          << ",tfx=" << std::dec << static_cast<uint32_t>(ctx.tex0.tfx)
                          << ",tcc=" << static_cast<uint32_t>(ctx.tex0.tcc) << ")"
                          << " scis=(" << ctx.scissor.x0 << "," << ctx.scissor.y0 << ")-(" << ctx.scissor.x1 << "," << ctx.scissor.y1 << ")"
                          << " v0=(" << (batch.vertices[0].x - (ctx.xyoffset.ofx >> 4)) << "," << (batch.vertices[0].y - (ctx.xyoffset.ofy >> 4)) << ",z=" << batch.vertices[0].z << ",a=" << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                          << std::endl;
            }
            s_lastFbpT = ctx.frame.fbp;
            s_lastZbpT = ctx.zbuf.zbp;
            s_lastTbpT = curTbp;
            s_lastTestT = ctx.test;
            s_lastAlphaT = ctx.alpha;
            s_lastTypeT = state.prim.type;
            s_lastTmeT = state.prim.tme;
        }
    }
#endif

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t primitiveIndex = s_debugPrimitiveCount.load(std::memory_order_relaxed);
        if (primitiveIndex < 64u)
        {
            std::cout << "[gs:prim] idx=" << primitiveIndex
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tw=" << static_cast<uint32_t>(ctx.tex0.tw)
                      << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec
                      << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                      << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                      << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                      << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                      << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                      << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                      << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                      << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                      << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                      << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << ","
                      << static_cast<uint32_t>(batch.vertices[0].g) << ","
                      << static_cast<uint32_t>(batch.vertices[0].b) << ","
                      << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                      << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << ","
                      << static_cast<uint32_t>(batch.vertices[1].g) << ","
                      << static_cast<uint32_t>(batch.vertices[1].b) << ","
                      << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                      << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << ","
                      << static_cast<uint32_t>(batch.vertices[2].g) << ","
                      << static_cast<uint32_t>(batch.vertices[2].b) << ","
                      << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                      << std::endl;
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        if ((state.prim.ctxt != 0u || ctx.frame.fbp == 150u) &&
            s_debugContext1PrimitiveCount.fetch_add(1u, std::memory_order_relaxed) < 32u)
        {
            std::cout << "[gs:copy-prim]"
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec << std::endl;
        }
    });



    ensureWatchdog();
    g_perfStats.gsPrim.store(primitiveIndex, std::memory_order_relaxed);
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
    const auto t0 = std::chrono::steady_clock::now();
#endif
    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
        g_perfStats.gsPhase.store(1, std::memory_order_relaxed);
        DrawSprite(batch);
        g_perfStats.gsPhase.store(0, std::memory_order_relaxed);
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
        ++s_spriteCnt;
        s_spriteNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
#endif
        break;
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        g_perfStats.gsPhase.store(4, std::memory_order_relaxed);
        DrawTriangle(batch);
        g_perfStats.gsPhase.store(0, std::memory_order_relaxed);
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
        ++s_triCnt;
        s_triNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
#endif
        break;
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
        bandBatcherFlush(this, linearTexCacheFor(this));
        DrawLine(batch);
        linearTexCacheFor(this).invalidateDrawRegion(ctx.frame.psm,
                                              GSInternal::framePageBaseToBlock(ctx.frame.fbp),
                                              std::max<uint32_t>(ctx.frame.fbw, 1u),
                                              ctx.zbuf.psm,
                                              GSInternal::framePageBaseToBlock(ctx.zbuf.zbp),
                                              !ctx.zbuf.zmask,
                                              ctx.scissor.x0, ctx.scissor.y0, ctx.scissor.x1, ctx.scissor.y1);
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
        s_otherNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
#endif
        break;
    case GS_PRIM_POINT:
    {
        bandBatcherFlush(this, linearTexCacheFor(this));
        const GSVertex &v = batch.vertices[0];
        const auto &ctx = state.context;
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        WritePixel(state, px, py, static_cast<u32>(v.z), v.r, v.g, v.b, v.a, v.fog);
        if (px >= ctx.scissor.x0 && px <= ctx.scissor.x1 && py >= ctx.scissor.y0 && py <= ctx.scissor.y1)
        {
            linearTexCacheFor(this).invalidateDrawRegion(ctx.frame.psm,
                                                  GSInternal::framePageBaseToBlock(ctx.frame.fbp),
                                                  std::max<uint32_t>(ctx.frame.fbw, 1u),
                                                  ctx.zbuf.psm,
                                                  GSInternal::framePageBaseToBlock(ctx.zbuf.zbp),
                                                  !ctx.zbuf.zmask,
                                                  ctx.scissor.x0, ctx.scissor.y0, ctx.scissor.x1, ctx.scissor.y1);
        }
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
        s_otherNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
#endif
        break;
    }
    default:
        break;
    }
}

void GSCpuBackend::WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    const auto &ctx = state.context;
    if (x < ctx.scissor.x0 || x > ctx.scissor.x1 || y < ctx.scissor.y0 || y > ctx.scissor.y1)
        return;

    if (state.prim.fge)
    {
        const uint32_t inverseFog = 255u - fog;
        auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
        {
            return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8));
        };

        r = applyFog(r, state.fogR);
        g = applyFog(g, state.fogG);
        b = applyFog(b, state.fogB);
    }

    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 fpsm = ctx.frame.psm;
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;

    const PixelWriteMask writeMask = classifyAlphaTest(ctx.test, a, static_cast<uint8_t>(fpsm));
    if (!writeMask.writesAnything())
    {
        return;
    }

    const uint32_t ztestMethod = static_cast<uint32_t>((ctx.test >> 17) & 3u);
    const bool alphaBlendEnabled = state.prim.abe;
    const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
    const bool destinationAlphaTestNeedsRead = ((ctx.test >> 14) & 0x1u) != 0u && (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);

    // small optimization, avoid reading the framebuffer for simple draws
    // TODO: only one address lookup for rmw
    const bool frmw = destinationAlphaTestNeedsRead || (writeMask.writesFramebuffer() && ((ctx.frame.fbmsk != 0) || alphaBlendEnabled || preserveDestinationAlpha));

    u32 rawFramebufferPixel = 0;
    u32 fbrgba = 0;
    if (frmw)
    {
        rawFramebufferPixel = ReadVramUnlocked(fpsm, fbp, fbw, x, y);
        fbrgba = rawFramebufferPixel;

        if (bitsPerPixel(fpsm) == 16)
        {
            fbrgba = Rgba5551ToRgba8888(fbrgba);
        }
        else if (fpsm == GS_PSM_CT24)
        {
            // The GS supplies 0x80 as destination alpha for RGB24 blending.
            fbrgba |= 0x80000000u;
        }
    }

    if (!passesDestinationAlphaTest(ctx.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
    {
        return;
    }

    bool zpass = false;
    uint32_t storedZ = 0u;
    switch (ztestMethod)
    {
    case 0:
        zpass = false;
        break;
    case 1:
        zpass = true;
        break;
    case 2:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) >= storedZ;
        break;
    case 3:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) > storedZ;
        break;
    }



    if (!zpass)
    {
        return;
    }

    if (writeMask.writesFramebuffer())
    {
        const u8 srcR = r;
        const u8 srcG = g;
        const u8 srcB = b;

        if (state.prim.abe)
        {
            uint8_t dr = fbrgba & 0xFF;
            uint8_t dg = (fbrgba >> 8) & 0xFF;
            uint8_t db = (fbrgba >> 16) & 0xFF;
            uint8_t da = (fbrgba >> 24) & 0xFF;

            // PABE disables alpha blending when the source alpha MSB is clear.
            if (!(state.pabe && (a & 0x80u) == 0u))
            {
                uint64_t alphaReg = ctx.alpha;
                uint8_t asel = alphaReg & 3;
                uint8_t bsel = (alphaReg >> 2) & 3;
                uint8_t csel = (alphaReg >> 4) & 3;
                uint8_t dsel = (alphaReg >> 6) & 3;
                uint8_t fix = static_cast<uint8_t>((alphaReg >> 32) & 0xFF);

                auto pickRGB = [&](uint8_t sel, int cs, int cd) -> int
                {
                    if (sel == 0)
                        return cs;
                    if (sel == 1)
                        return cd;
                    return 0;
                };
                int cAlpha = (csel == 0) ? a : (csel == 1) ? da
                                                           : fix;

                r = clampU8(((pickRGB(asel, r, dr) - pickRGB(bsel, r, dr)) * cAlpha >> 7) + pickRGB(dsel, r, dr));
                g = clampU8(((pickRGB(asel, g, dg) - pickRGB(bsel, g, dg)) * cAlpha >> 7) + pickRGB(dsel, g, dg));
                b = clampU8(((pickRGB(asel, b, db) - pickRGB(bsel, b, db)) * cAlpha >> 7) + pickRGB(dsel, b, db));
            }
            else
            {
                r = srcR;
                g = srcG;
                b = srcB;
            }
        }

        if (writeMask.writeAlpha && (ctx.fba & 0x1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24)
        {
            a = static_cast<uint8_t>(a | 0x80u);
        }

        u32 pixel = pack32(r, g, b, a);

        if (ctx.frame.fbmsk != 0)
        {
            pixel = (pixel & ~ctx.frame.fbmsk) | (fbrgba & ctx.frame.fbmsk);
        }

        if (preserveDestinationAlpha)
        {
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        }

        // format conversion
        if (bitsPerPixel(fpsm) == 16)
        {
            pixel = Rgba8888ToRgba5551(pixel);
        }



        WriteVramUnlocked(fpsm, fbp, fbw, x, y, pixel);
    }

    if (writeMask.writeDepth && !ctx.zbuf.zmask)
    {
        WriteVramUnlocked(zpsm, zbp, fbw, x, y, z);
    }
}

uint32_t GSCpuBackend::LookupCLUT(const GSDrawState &state,
                                  uint8_t index,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
    const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm)
                                     ? (static_cast<uint32_t>(index) & 0x0Fu)
                                     : static_cast<uint32_t>(index);

    uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
    if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
    {
        const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
        clutIndex = block + (sourceIndex & 0x0Fu);
    }

    switch (cpsm)
    {
    case GS_PSM_CT32:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw);
    }
    case GS_PSM_CT24:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw & 0x00FFFFFFu);
    }
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(m_clut[clutIndex]));
    default:
        break;
    }

    return 0xFFFF00FFu;
}

uint32_t GSCpuBackend::SampleTexture(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v)
{
    const auto &ctx = state.context;
    const auto &tex = ctx.tex0;

    const int texW = state.textureWidth;
    const int texH = state.textureHeight;
    const uint64_t clamp = ctx.clamp;
    const uint8_t wrapU = static_cast<uint8_t>(clamp & 0x3u);
    const uint8_t wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
    const uint16_t minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
    const uint16_t maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
    const uint16_t minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
    const uint16_t maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);

    float texUf, texVf;
    if (state.prim.fst)
    {
        texUf = static_cast<float>(u) / 16.0f;
        texVf = static_cast<float>(v) / 16.0f;
    }
    else
    {
        const float invQ = 1.0f / fabsQ(q);
        texUf = s * invQ * static_cast<float>(texW);
        texVf = t * invQ * static_cast<float>(texH);
    }

    auto samplePoint = [&](int sampleU, int sampleV) -> uint32_t
    {
        sampleU = wrapTextureCoordinate(sampleU, texW, wrapU, minU, maxU);
        sampleV = wrapTextureCoordinate(sampleV, texH, wrapV, minV, maxV);

        u32 out = ReadTextureVramUnlocked(tex.psm, tex.tbp0, tex.tbw, sampleU, sampleV);


        switch (tex.psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return applyTexa(state.texa, tex.psm, out);
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return applyTexa(state.texa, tex.psm, Rgba5551ToRgba8888(out));
        case GS_PSM_T8:
        case GS_PSM_T8H:
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return LookupCLUT(state, static_cast<u8>(out), tex.cpsm, tex.csm, tex.csa, tex.psm);
        }

        return 0xFFFF00FFu;
    };

    if (!state.linearFilter)
    {
        return samplePoint(static_cast<int>(std::floor(texUf)), static_cast<int>(std::floor(texVf)));
    }

    const float sampleU = texUf - 0.5f;
    const float sampleV = texVf - 0.5f;
    const int u0 = static_cast<int>(std::floor(sampleU));
    const int v0 = static_cast<int>(std::floor(sampleV));
    const int u1 = u0 + 1;
    const int v1 = v0 + 1;
    const float fx = sampleU - static_cast<float>(u0);
    const float fy = sampleV - static_cast<float>(v0);

    const uint32_t c00 = samplePoint(u0, v0);
    const uint32_t c10 = samplePoint(u1, v0);
    const uint32_t c01 = samplePoint(u0, v1);
    const uint32_t c11 = samplePoint(u1, v1);

    const uint8_t r = lerpChannel(static_cast<uint8_t>(c00 & 0xFFu),
                                  static_cast<uint8_t>(c10 & 0xFFu),
                                  static_cast<uint8_t>(c01 & 0xFFu),
                                  static_cast<uint8_t>(c11 & 0xFFu),
                                  fx, fy);
    const uint8_t g = lerpChannel(static_cast<uint8_t>((c00 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 8) & 0xFFu),
                                  fx, fy);
    const uint8_t b = lerpChannel(static_cast<uint8_t>((c00 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 16) & 0xFFu),
                                  fx, fy);
    const uint8_t a = lerpChannel(static_cast<uint8_t>((c00 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 24) & 0xFFu),
                                  fx, fy);

    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

namespace
{
    FastFbContext makeFastFb(const GSDrawState &state, uint8_t *vram)
    {
        FastFbContext fb;
        const auto &ctx = state.context;
        fb.vram = vram;
        fb.fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
        fb.fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
        fb.fpsm = ctx.frame.psm;
        fb.zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
        fb.zpsm = ctx.zbuf.psm;
        fb.testReg = ctx.test;
        fb.ztestMethod = static_cast<uint32_t>((ctx.test >> 17) & 3u);
        fb.ateEnabled = (ctx.test & 0x1ull) != 0ull;
        fb.is16BitFb = (fb.fpsm == GS_PSM_CT16 || fb.fpsm == GS_PSM_CT16S);
        fb.is24BitFb = (fb.fpsm == GS_PSM_CT24);
        fb.is32BitFb = (fb.fpsm == GS_PSM_CT32);
        fb.dateEnabled = ((ctx.test >> 14) & 0x1u) != 0u && (fb.is32BitFb || fb.is16BitFb);
        fb.fge = state.prim.fge;
        fb.fogR = state.fogR;
        fb.fogG = state.fogG;
        fb.fogB = state.fogB;
        fb.abe = state.prim.abe;
        fb.pabe = state.pabe;
        fb.alphaAsel = static_cast<uint8_t>(ctx.alpha & 3u);
        fb.alphaBsel = static_cast<uint8_t>((ctx.alpha >> 2) & 3u);
        fb.alphaCsel = static_cast<uint8_t>((ctx.alpha >> 4) & 3u);
        fb.alphaDsel = static_cast<uint8_t>((ctx.alpha >> 6) & 3u);
        fb.alphaFix = static_cast<uint8_t>((ctx.alpha >> 32) & 0xFFu);
        fb.fbmsk = ctx.frame.fbmsk;
        fb.fbaSet = (ctx.fba & 0x1ull) != 0ull && !fb.is24BitFb;
        fb.zwriteAllowed = !ctx.zbuf.zmask;
        return fb;
    }

    uint32_t decodeClutEntry(const std::array<uint16_t, 512> &clut,
                             const GSTexaReg &texa,
                             uint8_t index,
                             uint8_t cpsm,
                             uint8_t csm,
                             uint8_t csa,
                             uint8_t sourcePsm)
    {
        const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
        const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
        const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
        const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm)
                                         ? (static_cast<uint32_t>(index) & 0x0Fu)
                                         : static_cast<uint32_t>(index);
        uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
        {
            const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
            clutIndex = block + (sourceIndex & 0x0Fu);
        }
        switch (cpsm)
        {
        case GS_PSM_CT32:
            return applyTexa(texa, cpsm, static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u));
        case GS_PSM_CT24:
            return applyTexa(texa, cpsm, (static_cast<uint32_t>(clut[clutIndex]) | (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u)) & 0x00FFFFFFu);
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return applyTexa(texa, cpsm, Rgba5551ToRgba8888(clut[clutIndex]));
        default:
            return 0xFFFF00FFu;
        }
    }

    FastTexContext makeFastTex(const GSDrawState &state,
                               const uint8_t *vram,
                               const std::array<uint16_t, 512> &clut,
                               bool allowEightBitPredecode,
                               uint64_t primArea,
                               LinearTexCache &ltc,
                               std::array<uint32_t, 256> *syncClutStorage,
                               const TexSampleRect *sampleRect = nullptr,
                               bool selfOverlap = false,
                               const TexSampleRect *requiredCoverRect = nullptr)
    {
        FastTexContext tc;
        const auto &tex = state.context.tex0;
        const uint64_t clamp = state.context.clamp;
        tc.vram = vram;
        tc.rawClut = &clut;
        tc.tbp0 = tex.tbp0;
        tc.tbw = tex.tbw;
        tc.psm = tex.psm;
        tc.cpsm = tex.cpsm;
        tc.csm = tex.csm;
        tc.csa = tex.csa;
        tc.texW = state.textureWidth;
        tc.texH = state.textureHeight;
        tc.wrapU = static_cast<uint8_t>(clamp & 0x3u);
        tc.wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
        tc.minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
        tc.maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
        tc.minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
        tc.maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);
        tc.texa = state.texa;
        tc.is16Bit = (tex.psm == GS_PSM_CT16 || tex.psm == GS_PSM_CT16S || tex.psm == GS_PSM_Z16 || tex.psm == GS_PSM_Z16S);
        const bool fourBit = isFourBitIndexedPsm(tex.psm);
        const bool eightBit = isEightBitIndexedPsm(tex.psm);
        tc.isIndexed = fourBit || eightBit;
        LinearTexCache::AcquireResult acq = ltc.acquire(vram, tex, state.texa, tc.texW, tc.texH, tc.isIndexed, clut, primArea, sampleRect, selfOverlap);
        tc.linearOwner = std::move(acq.pixels);
        tc.linearPixels = tc.linearOwner ? tc.linearOwner->data() : nullptr;
        tc.linX0 = acq.x0;
        tc.linY0 = acq.y0;
        tc.linW = acq.w;
        tc.linH = acq.h;
        tc.linearCoversAll = (tc.linearPixels != nullptr) &&
                             (!requiredCoverRect ||
                              (tc.linX0 <= static_cast<int>(requiredCoverRect->x0) &&
                               tc.linX0 + tc.linW > static_cast<int>(requiredCoverRect->x1) &&
                               tc.linY0 <= static_cast<int>(requiredCoverRect->y0) &&
                               tc.linY0 + tc.linH > static_cast<int>(requiredCoverRect->y1)));
        if ((!tc.linearPixels || !tc.linearCoversAll) && tc.isIndexed && syncClutStorage && (fourBit || allowEightBitPredecode))
        {
            tc.clutPredecoded = true;
            const uint32_t count = fourBit ? 16u : 256u;
            for (uint32_t ci = 0u; ci < count; ++ci)
                (*syncClutStorage)[ci] = decodeClutEntry(clut, state.texa, static_cast<uint8_t>(ci), tex.cpsm, tex.csm, tex.csa, tex.psm);
            tc.predecodedClut = syncClutStorage->data();
        }
        return tc;
    }

    struct SpriteExec
    {
        FastFbContext fb{};
        FastTexContext tc{};
        GSTex0Reg tex{};
        bool tme = false;
        bool fst = false;
        bool linearFilter = false;
        bool solidFastClear = false;
        bool solidWriteFb = false;
        bool solidWriteZ = false;
        int drawX0 = 0, drawX1 = 0, drawY0 = 0, drawY1 = 0, unclippedY0 = 0;
        float invSpriteH = 1.0f, v0f = 0.0f, dv = 0.0f, uRowStart = 0.0f, duDx = 0.0f;
        u32 z1 = 0u, clearPixel = 0u;
        uint8_t r = 0u, g = 0u, b = 0u, a = 0u, fog = 0u;
    };

    struct TriExec
    {
        FastFbContext fb{};
        FastTexContext tc{};
        GSTex0Reg tex{};
        GSVertex v0{}, v1{}, v2{};
        bool tme = false;
        bool fst = false;
        bool linearFilter = false;
        bool iip = false;
        bool constZ = false;
        int minX = 0, maxX = 0, minY = 0, maxY = 0;
        uint32_t constZVal = 0u;
        double dz10 = 0.0, dz20 = 0.0;
        double dw0dx = 0.0, dw1dx = 0.0, dw2dx = 0.0;
        double dw0dy = 0.0, dw1dy = 0.0;
        double w0AtMin = 0.0, w1AtMin = 0.0;
    };

    void rasterizeSpriteRange(const SpriteExec &s, int yStart, int yEnd)
    {
        const int ys = std::max(s.drawY0, yStart);
        const int ye = std::min(s.drawY1, yEnd);
        if (ys > ye)
            return;

        if (s.tme)
        {
            for (int y = ys; y <= ye; ++y)
            {
                const float ty = static_cast<float>(y - s.unclippedY0) * s.invSpriteH;
                float rowVf = s.v0f + s.dv * ty;
                if (s.fst)
                {
                    const int fixedV = clampInt(static_cast<int>((rowVf * 16.0f) + 0.5f), 0, 0xFFFF);
                    rowVf = static_cast<float>(fixedV) * (1.0f / 16.0f);
                }

                float texUf = s.uRowStart;
                if (!s.linearFilter)
                {
                    const int sv = wrapTextureCoordinate(static_cast<int>(std::floor(rowVf)), s.tc.texH, s.tc.wrapV, s.tc.minV, s.tc.maxV);
                    for (int x = s.drawX0; x <= s.drawX1; ++x, texUf += s.duDx)
                    {
                        if (!s.fb.checkEarlyZ(x, y, s.z1))
                            continue;
                        float sampleU = texUf;
                        if (s.fst)
                        {
                            const int fixedU = clampInt(static_cast<int>((sampleU * 16.0f) + 0.5f), 0, 0xFFFF);
                            sampleU = static_cast<float>(fixedU) * (1.0f / 16.0f);
                        }
                        const int su = wrapTextureCoordinate(static_cast<int>(std::floor(sampleU)), s.tc.texW, s.tc.wrapU, s.tc.minU, s.tc.maxU);
                        const uint32_t texel = s.tc.sampleWrapped(su, sv);
                        const TextureCombineResult color = combineTexture(s.tex, s.r, s.g, s.b, s.a,
                                                                          static_cast<uint8_t>(texel & 0xFFu),
                                                                          static_cast<uint8_t>((texel >> 8) & 0xFFu),
                                                                          static_cast<uint8_t>((texel >> 16) & 0xFFu),
                                                                          static_cast<uint8_t>((texel >> 24) & 0xFFu));
                        s.fb.writePixelAfterZ(x, y, s.z1, color.r, color.g, color.b, color.a, s.fog);
                    }
                }
                else
                {
                    const float sampleVf = rowVf - 0.5f;
                    const int tv0 = static_cast<int>(std::floor(sampleVf));
                    const uint32_t ify = static_cast<uint32_t>((sampleVf - static_cast<float>(tv0)) * 256.0f + 0.5f);
                    const int wv0 = wrapTextureCoordinate(tv0, s.tc.texH, s.tc.wrapV, s.tc.minV, s.tc.maxV);
                    const int wv1 = wrapTextureCoordinate(tv0 + 1, s.tc.texH, s.tc.wrapV, s.tc.minV, s.tc.maxV);
                    const int cy0 = std::clamp(wv0, 0, s.tc.texH - 1) - s.tc.linY0;
                    const int cy1 = std::clamp(wv1, 0, s.tc.texH - 1) - s.tc.linY0;
                    const unsigned linW = static_cast<unsigned>(s.tc.linW);
                    const unsigned linH = static_cast<unsigned>(s.tc.linH);
                    const uint32_t *linRow0 = (s.tc.linearPixels && static_cast<unsigned>(cy0) < linH)
                                                  ? (s.tc.linearPixels + static_cast<size_t>(cy0) * static_cast<size_t>(s.tc.linW))
                                                  : nullptr;
                    const uint32_t *linRow1 = (s.tc.linearPixels && static_cast<unsigned>(cy1) < linH)
                                                  ? (s.tc.linearPixels + static_cast<size_t>(cy1) * static_cast<size_t>(s.tc.linW))
                                                  : nullptr;

                    const bool simpleWrapU = (s.tc.wrapU & 3u) <= 1u;
                    const bool simpleWrapV = (s.tc.wrapV & 3u) <= 1u;
                    const bool noEarlyZ = (s.fb.ztestMethod == 1u);
                    const bool fastLinRowOk = s.tc.linearPixels && simpleWrapU &&
                                              static_cast<unsigned>(cy0) < linH && static_cast<unsigned>(cy1) < linH &&
                                              linW >= 2u;
                    const int linX0 = s.tc.linX0;
                    const int texWm1 = s.tc.texW - 1;
                    const uint32_t linWm1 = (linW > 0u) ? (linW - 1u) : 0u;
                    for (int x = s.drawX0; x <= s.drawX1; ++x, texUf += s.duDx)
                    {
                        if (!noEarlyZ && !s.fb.checkEarlyZ(x, y, s.z1))
                            continue;
                        float sampleUf = texUf;
                        if (s.fst)
                        {
                            const int fixedU = clampInt(static_cast<int>((sampleUf * 16.0f) + 0.5f), 0, 0xFFFF);
                            sampleUf = static_cast<float>(fixedU) * (1.0f / 16.0f);
                        }
                        const float suBase = sampleUf - 0.5f;
                        const int tu0 = static_cast<int>(std::floor(suBase));
                        const uint32_t ifx = static_cast<uint32_t>((suBase - static_cast<float>(tu0)) * 256.0f + 0.5f);
                        uint32_t c00, c10, c01, c11;
                        if (fastLinRowOk &&
                            static_cast<unsigned>(tu0) < static_cast<unsigned>(texWm1) &&
                            static_cast<unsigned>(tu0 - linX0) < linWm1)
                        {
                            const int cx0 = tu0 - linX0;
                            c00 = linRow0[cx0];
                            c10 = linRow0[cx0 + 1];
                            c01 = linRow1[cx0];
                            c11 = linRow1[cx0 + 1];
                        }
                        else
                        {
                            const int wu0 = wrapTextureCoordinate(tu0, s.tc.texW, s.tc.wrapU, s.tc.minU, s.tc.maxU);
                            const int wu1 = wrapTextureCoordinate(tu0 + 1, s.tc.texW, s.tc.wrapU, s.tc.minU, s.tc.maxU);
                            const int cx0 = std::clamp(wu0, 0, texWm1) - linX0;
                            const int cx1 = std::clamp(wu1, 0, texWm1) - linX0;
                            const bool linOk = (linRow0 != nullptr) && (linRow1 != nullptr) &&
                                               static_cast<unsigned>(cx0) < linW && static_cast<unsigned>(cx1) < linW;
                            c00 = linOk ? linRow0[cx0] : s.tc.sampleWrapped(wu0, wv0);
                            c10 = linOk ? linRow0[cx1] : s.tc.sampleWrapped(wu1, wv0);
                            c01 = linOk ? linRow1[cx0] : s.tc.sampleWrapped(wu0, wv1);
                            c11 = linOk ? linRow1[cx1] : s.tc.sampleWrapped(wu1, wv1);
                        }
                        const uint32_t texel = bilinearLerp8888(c00, c10, c01, c11, ifx, ify);
                        const TextureCombineResult color = combineTexture(s.tex, s.r, s.g, s.b, s.a,
                                                                          static_cast<uint8_t>(texel & 0xFFu),
                                                                          static_cast<uint8_t>((texel >> 8) & 0xFFu),
                                                                          static_cast<uint8_t>((texel >> 16) & 0xFFu),
                                                                          static_cast<uint8_t>((texel >> 24) & 0xFFu));
                        s.fb.writePixelAfterZ(x, y, s.z1, color.r, color.g, color.b, color.a, s.fog);
                    }
                    (void)simpleWrapV;
                }
            }
        }
        else if (s.solidFastClear)
        {
            for (int y = ys; y <= ye; ++y)
            {
                for (int x = s.drawX0; x <= s.drawX1; ++x)
                {
                    if (s.solidWriteFb)
                        writeVramFast(s.fb.fpsm, s.fb.vram, s.fb.fbp, s.fb.fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), s.clearPixel);
                    if (s.solidWriteZ)
                        writeVramFast(s.fb.zpsm, s.fb.vram, s.fb.zbp, s.fb.fbw, static_cast<uint32_t>(x), static_cast<uint32_t>(y), s.z1);
                }
            }
        }
        else
        {
            for (int y = ys; y <= ye; ++y)
                for (int x = s.drawX0; x <= s.drawX1; ++x)
                    if (s.fb.checkEarlyZ(x, y, s.z1))
                        s.fb.writePixelAfterZ(x, y, s.z1, s.r, s.g, s.b, s.a, s.fog);
        }
    }

    void rasterizeTriangleBand(const TriExec &t, int bandY0, int bandY1)
    {
        const int yStart = std::max(t.minY, bandY0);
        const int yEnd = std::min(t.maxY, bandY1);
        if (yStart > yEnd)
            return;

        constexpr double kEdgeEpsilon = 1.0e-4;
        constexpr double kBoundEps = 2.0 * kEdgeEpsilon;
        const int spanW = t.maxX - t.minX;
        double w0Row = t.w0AtMin + static_cast<double>(yStart - t.minY) * t.dw0dy;
        double w1Row = t.w1AtMin + static_cast<double>(yStart - t.minY) * t.dw1dy;
        const double dzdx = t.dz10 * t.dw1dx + t.dz20 * t.dw2dx;
        const float fdw0dx = static_cast<float>(t.dw0dx);
        const float fdw1dx = static_cast<float>(t.dw1dx);
        const float fdw2dx = static_cast<float>(t.dw2dx);
        const float drdx = t.v0.r * fdw0dx + t.v1.r * fdw1dx + t.v2.r * fdw2dx;
        const float dgdx = t.v0.g * fdw0dx + t.v1.g * fdw1dx + t.v2.g * fdw2dx;
        const float dbdx = t.v0.b * fdw0dx + t.v1.b * fdw1dx + t.v2.b * fdw2dx;
        const float dadx = t.v0.a * fdw0dx + t.v1.a * fdw1dx + t.v2.a * fdw2dx;
        const float dfogdx = t.v0.fog * fdw0dx + t.v1.fog * fdw1dx + t.v2.fog * fdw2dx;
        const float texWf = static_cast<float>(t.tc.texW);
        const float texHf = static_cast<float>(t.tc.texH);
        const float dudxFst = t.v0.u * fdw0dx + t.v1.u * fdw1dx + t.v2.u * fdw2dx;
        const float dvdxFst = t.v0.v * fdw0dx + t.v1.v * fdw1dx + t.v2.v * fdw2dx;
        const float dsdx = t.v0.s * fdw0dx + t.v1.s * fdw1dx + t.v2.s * fdw2dx;
        const float dtdx = t.v0.t * fdw0dx + t.v1.t * fdw1dx + t.v2.t * fdw2dx;
        const float dqdx = t.v0.q * fdw0dx + t.v1.q * fdw1dx + t.v2.q * fdw2dx;
        const bool noEarlyZ = (t.fb.ztestMethod == 1u);

        for (int y = yStart; y <= yEnd; ++y, w0Row += t.dw0dy, w1Row += t.dw1dy)
        {
            const double w2Row = 1.0 - w0Row - w1Row;
            int kMin = 0;
            int kMax = spanW;
            auto clipEdge = [&](double a, double d)
            {
                if (d > 1.0e-12)
                    kMin = std::max(kMin, static_cast<int>(std::floor((-kBoundEps - a) / d)));
                else if (d < -1.0e-12)
                    kMax = std::min(kMax, static_cast<int>(std::ceil((-kBoundEps - a) / d)));
                else if (a < -kBoundEps)
                    kMin = kMax + 1;
            };
            clipEdge(w0Row, t.dw0dx);
            clipEdge(w1Row, t.dw1dx);
            clipEdge(w2Row, t.dw2dx);
            if (kMin > kMax)
                continue;

            double w0 = w0Row + static_cast<double>(kMin) * t.dw0dx;
            double w1 = w1Row + static_cast<double>(kMin) * t.dw1dx;
            double w2 = 1.0 - w0 - w1;
            double zCur = t.v0.z + t.dz10 * w1 + t.dz20 * w2 + 0.5;
            const float fw0Init = static_cast<float>(w0);
            const float fw1Init = static_cast<float>(w1);
            const float fw2Init = static_cast<float>(w2);
            float rCur = t.v0.r * fw0Init + t.v1.r * fw1Init + t.v2.r * fw2Init;
            float gCur = t.v0.g * fw0Init + t.v1.g * fw1Init + t.v2.g * fw2Init;
            float bCur = t.v0.b * fw0Init + t.v1.b * fw1Init + t.v2.b * fw2Init;
            float aCur = t.v0.a * fw0Init + t.v1.a * fw1Init + t.v2.a * fw2Init;
            float fogCur = t.v0.fog * fw0Init + t.v1.fog * fw1Init + t.v2.fog * fw2Init;
            float uCur = t.v0.u * fw0Init + t.v1.u * fw1Init + t.v2.u * fw2Init;
            float vCur = t.v0.v * fw0Init + t.v1.v * fw1Init + t.v2.v * fw2Init;
            float sCur = t.v0.s * fw0Init + t.v1.s * fw1Init + t.v2.s * fw2Init;
            float tCur = t.v0.t * fw0Init + t.v1.t * fw1Init + t.v2.t * fw2Init;
            float qCur = t.v0.q * fw0Init + t.v1.q * fw1Init + t.v2.q * fw2Init;
            const int xStart = t.minX + kMin;
            const int xEnd = t.minX + kMax;
            for (int x = xStart; x <= xEnd;
                 ++x, w0 += t.dw0dx, w1 += t.dw1dx, w2 += t.dw2dx, zCur += dzdx,
                 rCur += drdx, gCur += dgdx, bCur += dbdx, aCur += dadx, fogCur += dfogdx,
                 uCur += dudxFst, vCur += dvdxFst, sCur += dsdx, tCur += dtdx, qCur += dqdx)
            {
                if (w0 < -kEdgeEpsilon || w1 < -kEdgeEpsilon || w2 < -kEdgeEpsilon)
                    continue;

                const uint32_t z = t.constZ ? t.constZVal : static_cast<uint32_t>(zCur);
                if (!noEarlyZ && !t.fb.checkEarlyZ(x, y, z))
                    continue;

                uint8_t r, g, b, a;
                if (t.iip)
                {
                    r = clampU8(static_cast<int>(rCur));
                    g = clampU8(static_cast<int>(gCur));
                    b = clampU8(static_cast<int>(bCur));
                    a = clampU8(static_cast<int>(aCur));
                }
                else
                {
                    r = t.v2.r;
                    g = t.v2.g;
                    b = t.v2.b;
                    a = t.v2.a;
                }

                if (t.tme)
                {
                    float texUf, texVf;
                    if (t.fst)
                    {
                        const uint16_t iu = static_cast<uint16_t>(std::clamp(uCur, 0.0f, 65535.0f));
                        const uint16_t iv = static_cast<uint16_t>(std::clamp(vCur, 0.0f, 65535.0f));
                        texUf = static_cast<float>(iu) * (1.0f / 16.0f);
                        texVf = static_cast<float>(iv) * (1.0f / 16.0f);
                    }
                    else
                    {
                        const float invQ = 1.0f / fabsQ(qCur);
                        texUf = sCur * invQ * texWf;
                        texVf = tCur * invQ * texHf;
                    }

                    const uint32_t texel = t.linearFilter
                                               ? t.tc.sampleBilinear(texUf, texVf)
                                               : t.tc.samplePoint(static_cast<int>(std::floor(texUf)), static_cast<int>(std::floor(texVf)));

                    const TextureCombineResult color = combineTexture(t.tex, r, g, b, a,
                                                                      static_cast<uint8_t>(texel & 0xFFu),
                                                                      static_cast<uint8_t>((texel >> 8) & 0xFFu),
                                                                      static_cast<uint8_t>((texel >> 16) & 0xFFu),
                                                                      static_cast<uint8_t>((texel >> 24) & 0xFFu));
                    r = color.r;
                    g = color.g;
                    b = color.b;
                    a = color.a;
                }

                const uint8_t fog = t.fb.fge ? clampU8(static_cast<int>(fogCur)) : 0u;
                t.fb.writePixelAfterZ(x, y, z, r, g, b, a, fog);
            }
        }
    }

    inline bool gsProfileEnabled()
    {
        static const bool s_enabled = []() {
            const char *e = std::getenv("PS2X_PROFILE");
            return e && e[0] == '1';
        }();
        return s_enabled;
    }

    enum BbFlushReason : int
    {
        kBbOther = 0,
        kBbTargetChanged,
        kBbCapacity,
        kBbSprTexRead,
        kBbSprNoBatch,
        kBbTriTexRead,
        kBbTriNoBatch,
        kBbExternal,
        kBbOverlapExternal,
        kBbReasonCount
    };
    int g_bbFlushReason = 0;
    uint64_t g_bbProfNs = 0u;
    uint64_t g_bbProfPoolNs = 0u;
    uint64_t g_bbProfInvNs = 0u;
    uint64_t g_bbProfInlineNs = 0u;
    uint64_t g_bbProfCmds = 0u;
    uint64_t g_bbProfCount[kBbReasonCount] = {};
    void bbProfMaybePrint(std::chrono::steady_clock::time_point now)
    {
        static auto s_last = now;
        if (std::chrono::duration_cast<std::chrono::milliseconds>(now - s_last).count() < 1000)
            return;
        s_last = now;
        static const char *kNames[kBbReasonCount] = {"other", "target", "cap", "sprTex", "sprNoBatch", "triTex", "triNoBatch", "external", "ovlExt"};
        uint64_t total = 0u;
        for (int i = 0; i < kBbReasonCount; ++i)
            total += g_bbProfCount[i];
        std::cout << "[prof:bb] flushes=" << total << " ms=" << (g_bbProfNs / 1e6)
                  << " pool=" << (g_bbProfPoolNs / 1e6) << " inl=" << (g_bbProfInlineNs / 1e6)
                  << " inv=" << (g_bbProfInvNs / 1e6)
                  << " cmds=" << g_bbProfCmds;
        for (int i = 0; i < kBbReasonCount; ++i)
            if (g_bbProfCount[i] != 0u)
                std::cout << " " << kNames[i] << "=" << g_bbProfCount[i];
        std::cout << std::endl;
        g_bbProfNs = 0u; g_bbProfPoolNs = 0u; g_bbProfInvNs = 0u; g_bbProfInlineNs = 0u;
        g_bbProfCmds = 0u;
        for (int i = 0; i < kBbReasonCount; ++i)
            g_bbProfCount[i] = 0u;
    }

    class BandBatcher
    {
    public:
        static constexpr int kNumBands = 8;

        struct QueuedCmd
        {
            bool isSprite = false;
            SpriteExec spr{};
            TriExec tri{};
        };

        void reset()
        {
            cmds.clear();
            for (auto &bin : bandBins)
                bin.clear();
            dirtyPages.w.fill(0ull);
            dirtyX0 = INT32_MAX;
            dirtyY0 = INT32_MAX;
            dirtyX1 = INT32_MIN;
            dirtyY1 = INT32_MIN;
            clutSnapshots.clear();
            clutTables.clear();
            clutTableKeys.clear();
            clutDirty = true;
            lastClutSnapIdx = 0u;
            hasTarget = false;
            batchHasZ = false;
        }

        void flushIfTargetChanged(const FastFbContext &fb, LinearTexCache &ltc)
        {
            if (cmds.empty() || !hasTarget)
                return;
            const bool usesZ = (fb.ztestMethod != 1u) || fb.zwriteAllowed;
            if (fb.fbp != batchFbp || fb.fbw != batchFbw || fb.fpsm != batchFpsm ||
                (usesZ && batchHasZ && (fb.zbp != batchZbp || fb.zpsm != batchZpsm)))
            {
                g_bbFlushReason = kBbTargetChanged;
                flush(ltc);
            }
        }

        void recordTarget(const FastFbContext &fb)
        {
            const bool usesZ = (fb.ztestMethod != 1u) || fb.zwriteAllowed;
            if (!hasTarget)
            {
                hasTarget = true;
                batchFbp = fb.fbp;
                batchFbw = fb.fbw;
                batchFpsm = fb.fpsm;
                batchHasZ = usesZ;
                batchZbp = fb.zbp;
                batchZpsm = fb.zpsm;
            }
            else if (usesZ && !batchHasZ)
            {
                batchHasZ = true;
                batchZbp = fb.zbp;
                batchZpsm = fb.zpsm;
            }
        }

        void onClutChanged()
        {
            clutDirty = true;
        }

        bool empty() const
        {
            return cmds.empty();
        }

        void bindClut(FastTexContext &tc,
                      const GSTex0Reg &tex,
                      const GSTexaReg &texa,
                      const std::array<uint16_t, 512> &clut,
                      bool allowEightBitPredecode)
        {
            if ((tc.linearPixels && tc.linearCoversAll) || !tc.isIndexed)
                return;
            if (clutSnapshots.empty() || clutDirty)
            {
                clutSnapshots.push_back(clut);
                lastClutSnapIdx = static_cast<uint32_t>(clutSnapshots.size() - 1u);
                clutDirty = false;
            }
            tc.rawClut = &clutSnapshots[lastClutSnapIdx];
            const bool fourBit = isFourBitIndexedPsm(tex.psm);
            if (!(fourBit || allowEightBitPredecode))
                return;

            const uint64_t tkey = (static_cast<uint64_t>(lastClutSnapIdx) << 32) |
                                  (static_cast<uint64_t>(tex.cpsm & 0x3Fu) << 24) |
                                  (static_cast<uint64_t>(tex.csm & 1u) << 23) |
                                  (static_cast<uint64_t>(fourBit ? 1u : 0u) << 22) |
                                  (static_cast<uint64_t>(tex.csa & 0x1Fu) << 17) |
                                  (static_cast<uint64_t>(texa.aem & 1u) << 16) |
                                  (static_cast<uint64_t>(texa.ta1) << 8) |
                                  static_cast<uint64_t>(texa.ta0);
            auto it = clutTableKeys.find(tkey);
            if (it != clutTableKeys.end())
            {
                tc.predecodedClut = clutTables[it->second].data();
                tc.clutPredecoded = true;
                return;
            }
            clutTables.emplace_back();
            auto &tbl = clutTables.back();
            const uint32_t count = fourBit ? 16u : 256u;
            for (uint32_t ci = 0u; ci < count; ++ci)
                tbl[ci] = decodeClutEntry(*tc.rawClut, texa, static_cast<uint8_t>(ci), tex.cpsm, tex.csm, tex.csa, tex.psm);
            const size_t idx = clutTables.size() - 1u;
            clutTableKeys.emplace(tkey, idx);
            tc.predecodedClut = tbl.data();
            tc.clutPredecoded = true;
        }

        static PageMask512 makeDstMask(const FastFbContext &fb, int x0, int y0, int x1, int y1)
        {
            PageMask512 m = PageMask512::fromRect(fb.fpsm, fb.fbp, fb.fbw,
                                                  static_cast<uint32_t>(x0), static_cast<uint32_t>(y0),
                                                  static_cast<uint32_t>(x1), static_cast<uint32_t>(y1));
            if (fb.zwriteAllowed)
                m.merge(PageMask512::fromRect(fb.zpsm, fb.zbp, fb.fbw,
                                              static_cast<uint32_t>(x0), static_cast<uint32_t>(y0),
                                              static_cast<uint32_t>(x1), static_cast<uint32_t>(y1)));
            return m;
        }

        void pushSprite(const SpriteExec &s, const PageMask512 &dstMask, LinearTexCache &ltc)
        {
            flushIfTargetChanged(s.fb, ltc);
            recordTarget(s.fb);
            const uint32_t idx = static_cast<uint32_t>(cmds.size());
            QueuedCmd cmd;
            cmd.isSprite = true;
            cmd.spr = s;
            cmds.push_back(std::move(cmd));
            dirtyPages.merge(dstMask);
            if (s.drawX0 < dirtyX0) dirtyX0 = s.drawX0;
            if (s.drawY0 < dirtyY0) dirtyY0 = s.drawY0;
            if (s.drawX1 > dirtyX1) dirtyX1 = s.drawX1;
            if (s.drawY1 > dirtyY1) dirtyY1 = s.drawY1;
            const int b0 = clampInt(s.drawY0 >> 6, 0, kNumBands - 1);
            const int b1 = clampInt(s.drawY1 >> 6, 0, kNumBands - 1);
            for (int b = b0; b <= b1; ++b)
                bandBins[b].push_back(idx);
            if (cmds.size() >= 4096u)
            {
                g_bbFlushReason = kBbCapacity;
                flush(ltc);
            }
        }

        void pushTri(const TriExec &t, const PageMask512 &dstMask, LinearTexCache &ltc)
        {
            flushIfTargetChanged(t.fb, ltc);
            recordTarget(t.fb);
            const uint32_t idx = static_cast<uint32_t>(cmds.size());
            QueuedCmd cmd;
            cmd.isSprite = false;
            cmd.tri = t;
            cmds.push_back(std::move(cmd));
            dirtyPages.merge(dstMask);
            if (t.minX < dirtyX0) dirtyX0 = t.minX;
            if (t.minY < dirtyY0) dirtyY0 = t.minY;
            if (t.maxX > dirtyX1) dirtyX1 = t.maxX;
            if (t.maxY > dirtyY1) dirtyY1 = t.maxY;
            const int b0 = clampInt(t.minY >> 6, 0, kNumBands - 1);
            const int b1 = clampInt(t.maxY >> 6, 0, kNumBands - 1);
            for (int b = b0; b <= b1; ++b)
                bandBins[b].push_back(idx);
            if (cmds.size() >= 4096u)
            {
                g_bbFlushReason = kBbCapacity;
                flush(ltc);
            }
        }

        static void runBandWorker(const void *raw, int bandId)
        {
            const BandBatcher *self = static_cast<const BandBatcher *>(raw);
            const int bandY0 = bandId * 64;
            const int bandY1 = (bandId == kNumBands - 1) ? 4095 : (bandY0 + 63);
            const auto &bin = self->bandBins[bandId];
            if (bin.empty())
                return;
            for (const uint32_t idx : bin)
            {
                const QueuedCmd &c = self->cmds[idx];
                if (c.isSprite)
                    rasterizeSpriteRange(c.spr, bandY0, bandY1);
                else
                    rasterizeTriangleBand(c.tri, bandY0, bandY1);
            }
        }

        void flush(LinearTexCache &ltc)
        {
            const int reason = g_bbFlushReason;
            g_bbFlushReason = 0;
            if (cmds.empty())
                return;
            g_perfStats.bbFlushes.fetch_add(1u, std::memory_order_relaxed);
            g_perfStats.bbCmds.fetch_add(cmds.size(), std::memory_order_relaxed);
            const bool prof = gsProfileEnabled();
            const auto ft0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            int nonEmptyBands = 0;
            int lastNonEmpty = 0;
            for (int b = 0; b < kNumBands; ++b)
            {
                if (!bandBins[b].empty())
                {
                    ++nonEmptyBands;
                    lastNonEmpty = b;
                }
            }
            if (cmds.size() == 1u && cmds[0].isSprite &&
                (cmds[0].spr.drawX1 - cmds[0].spr.drawX0 + 1) * (cmds[0].spr.drawY1 - cmds[0].spr.drawY0 + 1) >= 8192 &&
                (cmds[0].spr.drawY1 - cmds[0].spr.drawY0 + 1) >= 16)
            {
                auto runSpr = [](const void *ctx, int y0, int y1) {
                    rasterizeSpriteRange(*static_cast<const SpriteExec *>(ctx), y0, y1);
                };
                spriteWorkerPool().run(cmds[0].spr.drawY0, cmds[0].spr.drawY1, runSpr, &cmds[0].spr);
                if (prof) g_bbProfPoolNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - ft0).count());
            }
            else if (nonEmptyBands <= 1)
            {
                if (nonEmptyBands == 1)
                    runBandWorker(this, lastNonEmpty);
                if (prof) g_bbProfInlineNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - ft0).count());
            }
            else if (cmds.size() <= 4u)
            {
                for (int b = 0; b < kNumBands; ++b)
                    if (!bandBins[b].empty())
                        runBandWorker(this, b);
                if (prof) g_bbProfInlineNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - ft0).count());
            }
            else
            {
                spriteWorkerPool().runBands(kNumBands, runBandWorker, this);
                if (prof) g_bbProfPoolNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - ft0).count());
            }
            const auto it0 = prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            ltc.invalidateMask(dirtyPages);
            if (prof)
            {
                const auto ft1 = std::chrono::steady_clock::now();
                g_bbProfInvNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ft1 - it0).count());
                g_bbProfNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ft1 - ft0).count());
                g_bbProfCmds += cmds.size();
                ++g_bbProfCount[(reason >= 0 && reason < kBbReasonCount) ? reason : 0];
                bbProfMaybePrint(ft1);
            }
            reset();
        }

        std::vector<QueuedCmd> cmds;
        std::array<std::vector<uint32_t>, kNumBands> bandBins;
        PageMask512 dirtyPages{};
        std::deque<std::array<uint16_t, 512>> clutSnapshots;
        std::deque<std::array<uint32_t, 256>> clutTables;
        std::unordered_map<uint64_t, size_t> clutTableKeys;
        bool clutDirty = true;
        uint32_t lastClutSnapIdx = 0u;
        bool hasTarget = false;
        bool batchHasZ = false;
        uint32_t batchFbp = 0u, batchFbw = 0u, batchFpsm = 0u;
        uint32_t batchZbp = 0u, batchZpsm = 0u;
        int32_t dirtyX0 = INT32_MAX, dirtyY0 = INT32_MAX;
        int32_t dirtyX1 = INT32_MIN, dirtyY1 = INT32_MIN;
    };

    BandBatcher &bandBatcherFor(const void *owner)
    {
        static std::atomic<const void *> s_primaryOwner{nullptr};
        static BandBatcher s_primaryBatcher;
        const void *primary = s_primaryOwner.load(std::memory_order_acquire);
        if (primary == owner)
            return s_primaryBatcher;

        static std::mutex s_mapMutex;
        static std::unordered_map<const void *, BandBatcher> s_others;
        std::lock_guard<std::mutex> lock(s_mapMutex);
        if (s_primaryOwner.load(std::memory_order_relaxed) == nullptr)
        {
            s_primaryOwner.store(owner, std::memory_order_release);
            return s_primaryBatcher;
        }
        if (s_primaryOwner.load(std::memory_order_relaxed) == owner)
            return s_primaryBatcher;
        return s_others[owner];
    }

    void bandBatcherReset(const void *owner)
    {
        bandBatcherFor(owner).reset();
    }

    void bandBatcherOnClutChanged(const void *owner)
    {
        bandBatcherFor(owner).onClutChanged();
    }

    void bandBatcherFlush(const void *owner, LinearTexCache &ltc)
    {
        if (g_bbFlushReason == 0)
            g_bbFlushReason = kBbExternal;
        bandBatcherFor(owner).flush(ltc);
    }

    void bandBatcherFlushIfOverlaps(const void *owner, const PageMask512 &mask, LinearTexCache &ltc)
    {
        BandBatcher &batcher = bandBatcherFor(owner);
        if (!batcher.empty() && batcher.dirtyPages.overlaps(mask))
        {
            if (g_bbFlushReason == 0)
                g_bbFlushReason = kBbOverlapExternal;
            batcher.flush(ltc);
        }
    }

    // Conservative page mask of the texels a primitive can sample, given its UV range.
    // Falls back to the full texture when wrap/region modes make the range non-trivial.
    PageMask512 texSampleMask(const GSTex0Reg &tex, const TexSampleRect &rect)
    {
        return PageMask512::fromRect(tex.psm, tex.tbp0, tex.tbw, rect.x0, rect.y0, rect.x1, rect.y1);
    }
} // namespace

void GSCpuBackend::DrawSprite(const GSPrimitiveBatch &batch)
{
    if (!m_vram)
        return;

    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    const int ofx = ctx.xyoffset.ofx >> 4;
    const int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;
    const u32 z1 = static_cast<u32>(v1.z);

    if (x0 > x1)
        std::swap(x0, x1);
    if (y0 > y1)
        std::swap(y0, y1);

    const int unclippedX0 = x0;
    const int unclippedY0 = y0;
    const int spanX = std::max(1, x1 - x0);
    const int spanY = std::max(1, y1 - y0);
    const int unclippedX1 = unclippedX0 + spanX - 1;
    const int unclippedY1 = unclippedY0 + spanY - 1;

    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const FastFbContext fb = makeFastFb(state, m_vram);
    if (fb.ztestMethod == 0u)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY0 = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY1 = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);

    const int drawW = drawX1 - drawX0 + 1;
    const int drawH = drawY1 - drawY0 + 1;
    const uint64_t areaPx = static_cast<uint64_t>(drawW) * static_cast<uint64_t>(drawH);
    g_perfStats.sprPx.fetch_add(areaPx, std::memory_order_relaxed);
    if (!state.prim.tme)
        g_perfStats.sprSolidPx.fetch_add(areaPx, std::memory_order_relaxed);
    else if (state.linearFilter)
        g_perfStats.sprLinPx.fetch_add(areaPx, std::memory_order_relaxed);

    const uint8_t r = v1.r, g = v1.g, b = v1.b, a = v1.a;
    LinearTexCache &ltc = linearTexCacheFor(this);
    BandBatcher &batcher = bandBatcherFor(this);
    batcher.flushIfTargetChanged(fb, ltc);

    const PageMask512 dstMask = BandBatcher::makeDstMask(fb, drawX0, drawY0, drawX1, drawY1);
    const bool pixelAtomicFb = fb.is32BitFb || fb.is24BitFb || fb.is16BitFb || fb.fpsm == GS_PSM_T8;
    const bool zNonOverlapping = !fb.zwriteAllowed || (fb.fbp != fb.zbp);
    bool canBatch = pixelAtomicFb && zNonOverlapping;
    if (!pixelAtomicFb)
        g_perfStats.bbNoAtomic.fetch_add(1u, std::memory_order_relaxed);
    else if (!zNonOverlapping)
        g_perfStats.bbZOverlap.fetch_add(1u, std::memory_order_relaxed);

    SpriteExec s{};
    s.fb = fb;
    s.tex = ctx.tex0;
    s.tme = state.prim.tme;
    s.fst = state.prim.fst;
    s.linearFilter = state.linearFilter;
    s.drawX0 = drawX0;
    s.drawX1 = drawX1;
    s.drawY0 = drawY0;
    s.drawY1 = drawY1;
    s.unclippedY0 = unclippedY0;
    s.z1 = z1;
    s.r = r;
    s.g = g;
    s.b = b;
    s.a = a;
    s.fog = v1.fog;

    std::array<uint32_t, 256> syncClut{};
    if (s.tme)
    {
        float u0f, v0f, u1f, v1f;
        if (s.fst)
        {
            u0f = static_cast<float>(v0.u) / 16.0f;
            v0f = static_cast<float>(v0.v) / 16.0f;
            u1f = static_cast<float>(v1.u) / 16.0f;
            v1f = static_cast<float>(v1.v) / 16.0f;
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(state.textureWidth);
            v0f = (v0.t / q0) * static_cast<float>(state.textureHeight);
            u1f = (v1.s / q1) * static_cast<float>(state.textureWidth);
            v1f = (v1.t / q1) * static_cast<float>(state.textureHeight);
        }

        const float uMin = std::min(u0f, u1f);
        const float uMax = std::max(u0f, u1f);
        const float vMin = std::min(v0f, v1f);
        const float vMax = std::max(v0f, v1f);
        const TexSampleRect texRect = computeTexSampleBounds(ctx.clamp, state.textureWidth, state.textureHeight,
                                                             uMin, uMax, vMin, vMax, s.linearFilter, 0.0f, false);
        const PageMask512 texMask = texSampleMask(s.tex, texRect);
        if (!batcher.empty() && texMask.overlaps(batcher.dirtyPages))
        {
            const bool sameColorTarget =
                batcher.hasTarget &&
                s.tex.tbp0 == batcher.batchFbp &&
                s.tex.tbw == batcher.batchFbw &&
                s.tex.psm == batcher.batchFpsm &&
                (!batcher.batchHasZ || s.tex.tbp0 != batcher.batchZbp);
            const bool pixelDisjoint =
                sameColorTarget &&
                (static_cast<int32_t>(texRect.x1) < batcher.dirtyX0 ||
                 static_cast<int32_t>(texRect.x0) > batcher.dirtyX1 ||
                 static_cast<int32_t>(texRect.y1) < batcher.dirtyY0 ||
                 static_cast<int32_t>(texRect.y0) > batcher.dirtyY1);
            if (!pixelDisjoint)
            {
                g_bbFlushReason = kBbSprTexRead;
                batcher.flush(ltc);
            }
        }

        const bool selfOverlap = dstMask.overlaps(texMask);
        TexSampleRect cacheRect = texRect;
        const size_t rectArea = (texRect.x1 >= texRect.x0 && texRect.y1 >= texRect.y0)
                                    ? (static_cast<size_t>(texRect.x1 - texRect.x0 + 1u) * static_cast<size_t>(texRect.y1 - texRect.y0 + 1u))
                                    : 0u;
        if (!selfOverlap && rectArea > 524288u)
        {
            cacheRect = computeTexSampleBounds(ctx.clamp, state.textureWidth, state.textureHeight,
                                               uMin, uMax, vMin, vMax, s.linearFilter, 0.0f, true);
        }
        s.tc = makeFastTex(state, m_vram, m_clut, true, areaPx, ltc, &syncClut, &cacheRect, selfOverlap, &texRect);
        // A linear (decoded) snapshot covering the full sampled range is immune to self-feedback; raw VRAM sampling is not.
        if (!(s.tc.linearPixels && s.tc.linearCoversAll) && selfOverlap)
        {
            if (canBatch)
            {
                g_perfStats.bbSelf.fetch_add(1u, std::memory_order_relaxed);
                static int s_selfLog = 0;
                if (s_selfLog < 12)
                {
                    ++s_selfLog;
                    std::cout << "[bb:self-spr] fbp=" << fb.fbp << " fpsm=0x" << std::hex << fb.fpsm << std::dec
                              << " zbp=" << fb.zbp << " zw=" << fb.zwriteAllowed
                              << " tbp0=" << s.tex.tbp0 << " tbw=" << static_cast<uint32_t>(s.tex.tbw)
                              << " tpsm=0x" << std::hex << static_cast<uint32_t>(s.tex.psm) << std::dec
                              << " tex=" << state.textureWidth << "x" << state.textureHeight
                              << " uv=(" << u0f << "," << v0f << ")-(" << u1f << "," << v1f << ")"
                              << " draw=(" << drawX0 << "," << drawY0 << ")-(" << drawX1 << "," << drawY1 << ")"
                              << " clamp=0x" << std::hex << ctx.clamp << std::dec
                              << std::endl;
                }
            }
            canBatch = false;
        }
        if (canBatch)
        {
            if (s.tc.predecodedClut == syncClut.data())
            {
                s.tc.predecodedClut = nullptr;
                s.tc.clutPredecoded = false;
            }
            batcher.bindClut(s.tc, s.tex, state.texa, m_clut, true);
        }
        else if (!batcher.empty())
        {
            g_bbFlushReason = kBbSprNoBatch;
            batcher.flush(ltc);
        }

        if (canBatch && drawW * drawH >= 8192 && drawH >= 16)
        {
            g_perfStats.sprParCnt.fetch_add(1u, std::memory_order_relaxed);
            g_perfStats.sprParPx.fetch_add(areaPx, std::memory_order_relaxed);
        }
        else if (!canBatch)
        {
            g_perfStats.sprNonParOverlap.fetch_add(1u, std::memory_order_relaxed);
        }
        else
        {
            g_perfStats.sprSmallPx.fetch_add(areaPx, std::memory_order_relaxed);
        }

        const float invSpriteW = 1.0f / static_cast<float>(std::max(1, spanX));
        s.invSpriteH = 1.0f / static_cast<float>(std::max(1, spanY));
        s.duDx = (u1f - u0f) * invSpriteW;
        s.v0f = v0f;
        s.dv = v1f - v0f;
        s.uRowStart = u0f + static_cast<float>(drawX0 - unclippedX0) * s.duDx;
    }
    else
    {
        const PixelWriteMask constMask = classifyAlphaTest(ctx.test, a, static_cast<uint8_t>(fb.fpsm));
        if (!fb.fge && !constMask.writesAnything())
            return;
        if (!canBatch && !batcher.empty())
        {
            g_bbFlushReason = kBbSprNoBatch;
            batcher.flush(ltc);
        }

        const bool preserveDestAlpha = constMask.writeRgb && !constMask.writeAlpha && fb.is32BitFb;
        s.solidFastClear = !fb.fge && fb.ztestMethod == 1u && !fb.dateEnabled && !fb.abe &&
                           fb.fbmsk == 0u && !preserveDestAlpha;
        s.solidWriteFb = constMask.writesFramebuffer();
        s.solidWriteZ = constMask.writeDepth && fb.zwriteAllowed;
        const uint8_t outA = (constMask.writeAlpha && fb.fbaSet) ? static_cast<uint8_t>(a | 0x80u) : a;
        uint32_t clearPixel = pack32(r, g, b, outA);
        if (fb.is16BitFb)
            clearPixel = Rgba8888ToRgba5551(clearPixel);
        s.clearPixel = clearPixel;

        if (canBatch && drawW * drawH >= 8192 && drawH >= 16)
        {
            g_perfStats.sprParCnt.fetch_add(1u, std::memory_order_relaxed);
            g_perfStats.sprParPx.fetch_add(areaPx, std::memory_order_relaxed);
        }
        else if (!canBatch)
        {
            g_perfStats.sprNonParOverlap.fetch_add(1u, std::memory_order_relaxed);
        }
        else
        {
            g_perfStats.sprSmallPx.fetch_add(areaPx, std::memory_order_relaxed);
        }
    }

    if (canBatch)
    {
        batcher.pushSprite(s, dstMask, ltc);
    }
    else
    {
        g_perfStats.gsPhase.store(2, std::memory_order_relaxed);
        rasterizeSpriteRange(s, drawY0, drawY1);
        g_perfStats.gsPhase.store(3, std::memory_order_relaxed);
        ltc.invalidateMask(dstMask);
    }
}

void GSCpuBackend::DrawTriangle(const GSPrimitiveBatch &batch)
{
    if (!m_vram)
        return;

    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const GSVertex &v2 = batch.vertices[2];
    const auto &ctx = state.context;

    const int ofx = ctx.xyoffset.ofx >> 4;
    const int ofy = ctx.xyoffset.ofy >> 4;

    const double fx0 = static_cast<double>(v0.x) - static_cast<double>(ofx);
    const double fy0 = static_cast<double>(v0.y) - static_cast<double>(ofy);
    const double fx1 = static_cast<double>(v1.x) - static_cast<double>(ofx);
    const double fy1 = static_cast<double>(v1.y) - static_cast<double>(ofy);
    const double fx2 = static_cast<double>(v2.x) - static_cast<double>(ofx);
    const double fy2 = static_cast<double>(v2.y) - static_cast<double>(ofy);

    const bool trDiag = (g_perfStats.traceMenuState.load(std::memory_order_relaxed) == 1 && ctx.frame.fbp == 0u);
    if (trDiag)
    {
        g_perfStats.trTotal.fetch_add(1u, std::memory_order_relaxed);
        if (v0.z == 0.0 && v1.z == 0.0 && v2.z == 0.0)
            g_perfStats.trZeroZ.fetch_add(1u, std::memory_order_relaxed);
        if (std::fabs(fx0) > 2048.0 || std::fabs(fy0) > 2048.0 ||
            std::fabs(fx1) > 2048.0 || std::fabs(fy1) > 2048.0 ||
            std::fabs(fx2) > 2048.0 || std::fabs(fy2) > 2048.0)
            g_perfStats.trHugeCoord.fetch_add(1u, std::memory_order_relaxed);
    }

    int minX = static_cast<int>(std::floor(std::min({fx0, fx1, fx2})));
    int maxX = static_cast<int>(std::ceil(std::max({fx0, fx1, fx2})));
    int minY = static_cast<int>(std::floor(std::min({fy0, fy1, fy2})));
    int maxY = static_cast<int>(std::ceil(std::max({fy0, fy1, fy2})));

    minX = std::max(minX, static_cast<int>(ctx.scissor.x0));
    maxX = std::min(maxX, static_cast<int>(ctx.scissor.x1));
    minY = std::max(minY, static_cast<int>(ctx.scissor.y0));
    maxY = std::min(maxY, static_cast<int>(ctx.scissor.y1));
    if (minX > maxX || minY > maxY)
    {
        if (trDiag)
        {
            g_perfStats.trScisRej.fetch_add(1u, std::memory_order_relaxed);
            if (maxX < static_cast<int>(ctx.scissor.x0)) g_perfStats.trScisL.fetch_add(1u, std::memory_order_relaxed);
            if (minX > static_cast<int>(ctx.scissor.x1))
            {
                const uint64_t rr = g_perfStats.trScisR.fetch_add(1u, std::memory_order_relaxed);
                if (rr < 5u)
                    std::cout << "[scisR] v0x=" << v0.x << " ofx=" << ofx << " v0y=" << v0.y << " ofy=" << ofy
                              << " (" << fx0 << "," << fy0 << " z=" << v0.z << ")\n";
            }
            if (maxY < static_cast<int>(ctx.scissor.y0)) g_perfStats.trScisT.fetch_add(1u, std::memory_order_relaxed);
            if (minY > static_cast<int>(ctx.scissor.y1)) g_perfStats.trScisB.fetch_add(1u, std::memory_order_relaxed);
        }
        return;
    }

    const double denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    if (std::fabs(denom) < 0.001)
    {
        if (trDiag) g_perfStats.trDenomRej.fetch_add(1u, std::memory_order_relaxed);
        return;
    }

    const FastFbContext fb = makeFastFb(state, m_vram);
    if (fb.ztestMethod == 0u)
    {
        if (trDiag) g_perfStats.trZtest0.fetch_add(1u, std::memory_order_relaxed);
        return;
    }

    const bool tme = state.prim.tme;
    const int bboxArea = (maxX - minX + 1) * (maxY - minY + 1);
    if (trDiag && bboxArea >= 10000)
    {
        const uint64_t l = g_perfStats.trLarge.fetch_add(1u, std::memory_order_relaxed);
        if (l < 25u)
            std::cout << "[tri-large] area=" << bboxArea
                      << " (" << fx0 << "," << fy0 << " z=" << v0.z << " a=" << (int)v0.a << ")"
                      << " (" << fx1 << "," << fy1 << " z=" << v1.z << " a=" << (int)v1.a << ")"
                      << " (" << fx2 << "," << fy2 << " z=" << v2.z << " a=" << (int)v2.a << ")"
                      << " test=0x" << std::hex << ctx.test << " alpha=0x" << ctx.alpha
                      << " tbp=" << std::dec << ctx.tex0.tbp0 << " tpsm=0x" << std::hex << (int)ctx.tex0.psm
                      << " tfx=" << std::dec << (int)ctx.tex0.tfx << " tcc=" << (int)ctx.tex0.tcc << "\n";
    }
    g_perfStats.triBboxPx.fetch_add(static_cast<uint64_t>(bboxArea), std::memory_order_relaxed);

    LinearTexCache &ltc = linearTexCacheFor(this);
    BandBatcher &batcher = bandBatcherFor(this);
    batcher.flushIfTargetChanged(fb, ltc);

    const PageMask512 dstMask = BandBatcher::makeDstMask(fb, minX, minY, maxX, maxY);
    const bool pixelAtomicFb = fb.is32BitFb || fb.is24BitFb || fb.is16BitFb || fb.fpsm == GS_PSM_T8;
    const bool zNonOverlapping = !fb.zwriteAllowed || (fb.fbp != fb.zbp);
    bool canBatch = pixelAtomicFb && zNonOverlapping;
    if (!pixelAtomicFb)
        g_perfStats.bbNoAtomic.fetch_add(1u, std::memory_order_relaxed);
    else if (!zNonOverlapping)
        g_perfStats.bbZOverlap.fetch_add(1u, std::memory_order_relaxed);

    TriExec t{};
    t.fb = fb;
    t.tex = ctx.tex0;
    t.v0 = v0;
    t.v1 = v1;
    t.v2 = v2;
    t.tme = tme;
    t.fst = state.prim.fst;
    t.linearFilter = state.linearFilter;
    t.iip = state.prim.iip;
    t.constZ = (v0.z == v1.z && v1.z == v2.z);
    t.minX = minX;
    t.maxX = maxX;
    t.minY = minY;
    t.maxY = maxY;
    t.constZVal = static_cast<uint32_t>(v0.z + 0.5);
    t.dz10 = v1.z - v0.z;
    t.dz20 = v2.z - v0.z;

    const double winding = (denom < 0.0) ? -1.0 : 1.0;
    const double scale = winding / std::fabs(denom);
    t.dw0dx = (fy1 - fy2) * scale;
    t.dw1dx = (fy2 - fy0) * scale;
    t.dw2dx = -(t.dw0dx + t.dw1dx);
    t.dw0dy = (fx2 - fx1) * scale;
    t.dw1dy = (fx0 - fx2) * scale;
    const double startPx = static_cast<double>(minX) + 0.5;
    const double startPy = static_cast<double>(minY) + 0.5;
    t.w0AtMin = ((fy1 - fy2) * (startPx - fx2) + (fx2 - fx1) * (startPy - fy2)) * scale;
    t.w1AtMin = ((fy2 - fy0) * (startPx - fx2) + (fx0 - fx2) * (startPy - fy2)) * scale;

    std::array<uint32_t, 256> syncClut{};
    if (tme)
    {
        float uMin, uMax, vMin, vMax;
        if (t.fst)
        {
            uMin = std::min({v0.u, v1.u, v2.u}) / 16.0f;
            uMax = std::max({v0.u, v1.u, v2.u}) / 16.0f;
            vMin = std::min({v0.v, v1.v, v2.v}) / 16.0f;
            vMax = std::max({v0.v, v1.v, v2.v}) / 16.0f;
        }
        else
        {
            const bool allPos = v0.q > 0.0f && v1.q > 0.0f && v2.q > 0.0f;
            const bool allNeg = v0.q < 0.0f && v1.q < 0.0f && v2.q < 0.0f;
            if (allPos || allNeg)
            {
                const float tw = static_cast<float>(state.textureWidth);
                const float th = static_cast<float>(state.textureHeight);
                const float u0 = v0.s / std::fabs(v0.q) * tw, u1 = v1.s / std::fabs(v1.q) * tw, u2 = v2.s / std::fabs(v2.q) * tw;
                const float w0 = v0.t / std::fabs(v0.q) * th, w1 = v1.t / std::fabs(v1.q) * th, w2 = v2.t / std::fabs(v2.q) * th;
                uMin = std::min({u0, u1, u2});
                uMax = std::max({u0, u1, u2});
                vMin = std::min({w0, w1, w2});
                vMax = std::max({w0, w1, w2});
            }
            else
            {
                uMin = uMax = vMin = vMax = std::numeric_limits<float>::quiet_NaN();
            }
        }
        const TexSampleRect texRect = computeTexSampleBounds(ctx.clamp, state.textureWidth, state.textureHeight,
                                                             uMin, uMax, vMin, vMax, t.linearFilter, 1.0f, false);
        const PageMask512 texMask = texSampleMask(t.tex, texRect);
        if (!batcher.empty() && texMask.overlaps(batcher.dirtyPages))
        {
            g_bbFlushReason = kBbTriTexRead;
            batcher.flush(ltc);
        }

        const bool selfOverlap = dstMask.overlaps(texMask);
        t.tc = makeFastTex(state, m_vram, m_clut, bboxArea >= 128, static_cast<uint64_t>(bboxArea), ltc, &syncClut, &texRect, selfOverlap, &texRect);
        if (!(t.tc.linearPixels && t.tc.linearCoversAll) && selfOverlap)
        {
            if (canBatch)
                g_perfStats.bbSelf.fetch_add(1u, std::memory_order_relaxed);
            canBatch = false;
        }
        if (canBatch)
        {
            if (t.tc.predecodedClut == syncClut.data())
            {
                t.tc.predecodedClut = nullptr;
                t.tc.clutPredecoded = false;
            }
            batcher.bindClut(t.tc, t.tex, state.texa, m_clut, bboxArea >= 128);
        }
        else if (!batcher.empty())
        {
            g_bbFlushReason = kBbTriNoBatch;
            batcher.flush(ltc);
        }
    }
    else if (!canBatch && !batcher.empty())
    {
        g_bbFlushReason = kBbTriNoBatch;
        batcher.flush(ltc);
    }

    if (canBatch)
    {
        batcher.pushTri(t, dstMask, ltc);
    }
    else
    {
        rasterizeTriangleBand(t, minY, maxY);
        ltc.invalidateMask(dstMask);
    }
}

void GSCpuBackend::DrawLine(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;

    int dx = std::abs(x1 - x0);
    int dy = -std::abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        float t = static_cast<float>(step) / static_cast<float>(totalSteps);
        uint8_t r, g, b, a;
        if (state.prim.iip)
        {
            r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
            g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
            b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
            a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
        }
        else
        {
            r = v1.r;
            g = v1.g;
            b = v1.b;
            a = v1.a;
        }

        double z = (v0.z + (v1.z - v0.z) * t);
        const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
        WritePixel(state, x0, y0, static_cast<u32>(z), r, g, b, a, fog);

        if (x0 == x1 && y0 == y1)
            break;

        int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }
}

void GSCpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    bandBatcherFor(this).flush(linearTexCacheFor(this));

    m_transfer = command;
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;

    if (command.direction == 0u &&
        (command.bitbltbuf.dbp == 12930u || command.bitbltbuf.dbp == 12931u ||
         command.bitbltbuf.dbp == 12862u || command.bitbltbuf.dbp == 12926u))
    {
        static uint32_t s_uploadTraceCount = 0;
        if (s_uploadTraceCount < 25u)
        {
            ++s_uploadTraceCount;
            std::cout << "[trace:upload] dbp=" << command.bitbltbuf.dbp
                      << " dbw=" << static_cast<uint32_t>(command.bitbltbuf.dbw)
                      << " dpsm=0x" << std::hex << static_cast<uint32_t>(command.bitbltbuf.dpsm) << std::dec
                      << " dsax=" << command.trxpos.dsax
                      << " dsay=" << command.trxpos.dsay
                      << " rrw=" << command.trxreg.rrw
                      << " rrh=" << command.trxreg.rrh
                      << std::endl;
        }
    }

    if (command.direction == 2u)
        PerformLocalToLocalTransfer();
    else if (command.direction == 1u)
        PerformLocalToHostTransfer();
}

void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    static const bool s_upProf = []() {
        const char *e = std::getenv("PS2X_PROFILE");
        return e && e[0] == '1';
    }();
    static uint64_t s_upNs = 0, s_upCalls = 0, s_upBytes = 0;
    static auto s_upLast = std::chrono::steady_clock::now();
    const auto ut0 = s_upProf ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    std::lock_guard<std::mutex> lock(m_mutex);
    if (!data || sizeBytes == 0u || !m_vram || m_transferState.direction != 0u)
        return;
    if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
        return;

    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t dsax = m_transfer.trxpos.dsax;
    const uint32_t dsay = m_transfer.trxpos.dsay;

    const PageMask512 dstMask = PageMask512::fromRect(dpsm, dbp, dbw, dsax, dsay, dsax + rrw - 1u, dsay + rrh - 1u);
    bandBatcherFlushIfOverlaps(this, dstMask, linearTexCacheFor(this));
    linearTexCacheFor(this).invalidateRect(dpsm, dbp, dbw, dsax, dsay, dsax + rrw - 1u, dsay + rrh - 1u);

    uint32_t offset = 0u;
    uint32_t copied = m_transferState.copiedPixels;
    const uint32_t totalPixels = m_transferState.totalPixels;
    uint32_t x = m_transferState.x;
    uint32_t y = m_transferState.y;
    const uint32_t maxX = dsax + rrw;

    auto commitState = [&]() {
        m_transferState.copiedPixels = std::min<uint32_t>(totalPixels, copied);
        if (m_transferState.copiedPixels >= totalPixels)
        {
            m_transferState.direction = 3u;
            m_transferState.totalPixels = 0u;
            m_transferState.x = dsax;
            m_transferState.y = dsay;
        }
        else
        {
            m_transferState.x = x;
            m_transferState.y = y;
        }
    };

    switch (dpsm)
    {
    case GS_PSM_CT32:
        while (offset + 4u <= sizeBytes && copied < totalPixels)
        {
            const uint32_t remRow = maxX - x;
            const uint32_t remTot = totalPixels - copied;
            const uint32_t remBytes = (sizeBytes - offset) >> 2u;
            const uint32_t span = std::min(remRow, std::min(remTot, remBytes));
            for (uint32_t i = 0u; i < span; ++i)
            {
                uint32_t value = 0u;
                std::memcpy(&value, data + offset + (i << 2u), 4u);
                GSMem::PixelStorageTraits<GSMem::C32>::Write(GSMem::PageTableC32, m_vram, dbp, dbw, x + i, y, value);
            }
            offset += span << 2u;
            copied += span;
            x += span;
            if (x >= maxX) { x = dsax; ++y; }
        }
        break;
    case GS_PSM_Z32:
        while (offset + 4u <= sizeBytes && copied < totalPixels)
        {
            const uint32_t span = std::min(maxX - x, std::min(totalPixels - copied, (sizeBytes - offset) >> 2u));
            for (uint32_t i = 0u; i < span; ++i)
            {
                uint32_t value = 0u;
                std::memcpy(&value, data + offset + (i << 2u), 4u);
                GSMem::PixelStorageTraits<GSMem::Z32>::Write(GSMem::PageTableZ32, m_vram, dbp, dbw, x + i, y, value);
            }
            offset += span << 2u;
            copied += span;
            x += span;
            if (x >= maxX) { x = dsax; ++y; }
        }
        break;
    case GS_PSM_CT24:
        while (offset + 3u <= sizeBytes && copied < totalPixels)
        {
            const uint32_t span = std::min(maxX - x, std::min(totalPixels - copied, (sizeBytes - offset) / 3u));
            for (uint32_t i = 0u; i < span; ++i)
            {
                const uint32_t o = offset + i * 3u;
                const uint32_t value = static_cast<uint32_t>(data[o]) |
                                       (static_cast<uint32_t>(data[o + 1u]) << 8u) |
                                       (static_cast<uint32_t>(data[o + 2u]) << 16u);
                GSMem::PixelStorageTraits<GSMem::C24>::Write(GSMem::PageTableC32, m_vram, dbp, dbw, x + i, y, value);
            }
            offset += span * 3u;
            copied += span;
            x += span;
            if (x >= maxX) { x = dsax; ++y; }
        }
        break;
    case GS_PSM_Z24:
        while (offset + 3u <= sizeBytes && copied < totalPixels)
        {
            const uint32_t span = std::min(maxX - x, std::min(totalPixels - copied, (sizeBytes - offset) / 3u));
            for (uint32_t i = 0u; i < span; ++i)
            {
                const uint32_t o = offset + i * 3u;
                const uint32_t value = static_cast<uint32_t>(data[o]) |
                                       (static_cast<uint32_t>(data[o + 1u]) << 8u) |
                                       (static_cast<uint32_t>(data[o + 2u]) << 16u);
                GSMem::PixelStorageTraits<GSMem::Z24>::Write(GSMem::PageTableZ32, m_vram, dbp, dbw, x + i, y, value);
            }
            offset += span * 3u;
            copied += span;
            x += span;
            if (x >= maxX) { x = dsax; ++y; }
        }
        break;
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        while (offset + 2u <= sizeBytes && copied < totalPixels)
        {
            const uint32_t span = std::min(maxX - x, std::min(totalPixels - copied, (sizeBytes - offset) >> 1u));
            if (dpsm == GS_PSM_CT16)
            {
                for (uint32_t i = 0u; i < span; ++i) { uint16_t v; std::memcpy(&v, data + offset + (i << 1u), 2u); GSMem::PixelStorageTraits<GSMem::C16>::Write(GSMem::PageTableC16, m_vram, dbp, dbw, x + i, y, v); }
            }
            else if (dpsm == GS_PSM_CT16S)
            {
                for (uint32_t i = 0u; i < span; ++i) { uint16_t v; std::memcpy(&v, data + offset + (i << 1u), 2u); GSMem::PixelStorageTraits<GSMem::C16S>::Write(GSMem::PageTableC16S, m_vram, dbp, dbw, x + i, y, v); }
            }
            else if (dpsm == GS_PSM_Z16)
            {
                for (uint32_t i = 0u; i < span; ++i) { uint16_t v; std::memcpy(&v, data + offset + (i << 1u), 2u); GSMem::PixelStorageTraits<GSMem::Z16>::Write(GSMem::PageTableZ16, m_vram, dbp, dbw, x + i, y, v); }
            }
            else
            {
                for (uint32_t i = 0u; i < span; ++i) { uint16_t v; std::memcpy(&v, data + offset + (i << 1u), 2u); GSMem::PixelStorageTraits<GSMem::Z16S>::Write(GSMem::PageTableZ16S, m_vram, dbp, dbw, x + i, y, v); }
            }
            offset += span << 1u;
            copied += span;
            x += span;
            if (x >= maxX) { x = dsax; ++y; }
        }
        break;
    case GS_PSM_T8:
        while (offset < sizeBytes && copied < totalPixels)
        {
            const uint32_t span = std::min(maxX - x, std::min(totalPixels - copied, sizeBytes - offset));
            for (uint32_t i = 0u; i < span; ++i)
                GSMem::PixelStorageTraits<GSMem::P8>::Write(GSMem::PageTableP8, m_vram, dbp, dbw, x + i, y, data[offset + i]);
            offset += span;
            copied += span;
            x += span;
            if (x >= maxX) { x = dsax; ++y; }
        }
        break;
    case GS_PSM_T8H:
        while (offset < sizeBytes && copied < totalPixels)
        {
            const uint32_t span = std::min(maxX - x, std::min(totalPixels - copied, sizeBytes - offset));
            for (uint32_t i = 0u; i < span; ++i)
                GSMem::PixelStorageTraits<GSMem::P8H>::Write(GSMem::PageTableC32, m_vram, dbp, dbw, x + i, y, data[offset + i]);
            offset += span;
            copied += span;
            x += span;
            if (x >= maxX) { x = dsax; ++y; }
        }
        break;
    case GS_PSM_T4:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        while (offset < sizeBytes && copied < totalPixels)
        {
            const uint8_t packed = data[offset++];
            if (dpsm == GS_PSM_T4)
                GSMem::PixelStorageTraits<GSMem::P4>::Write(GSMem::PageTableP4, m_vram, dbp, dbw, x, y, packed & 0x0Fu);
            else if (dpsm == GS_PSM_T4HL)
                GSMem::PixelStorageTraits<GSMem::P4HL>::Write(GSMem::PageTableC32, m_vram, dbp, dbw, x, y, packed & 0x0Fu);
            else
                GSMem::PixelStorageTraits<GSMem::P4HH>::Write(GSMem::PageTableC32, m_vram, dbp, dbw, x, y, packed & 0x0Fu);
            ++copied;
            if (++x >= maxX) { x = dsax; ++y; }
            if (copied < totalPixels)
            {
                if (dpsm == GS_PSM_T4)
                    GSMem::PixelStorageTraits<GSMem::P4>::Write(GSMem::PageTableP4, m_vram, dbp, dbw, x, y, (packed >> 4u) & 0x0Fu);
                else if (dpsm == GS_PSM_T4HL)
                    GSMem::PixelStorageTraits<GSMem::P4HL>::Write(GSMem::PageTableC32, m_vram, dbp, dbw, x, y, (packed >> 4u) & 0x0Fu);
                else
                    GSMem::PixelStorageTraits<GSMem::P4HH>::Write(GSMem::PageTableC32, m_vram, dbp, dbw, x, y, (packed >> 4u) & 0x0Fu);
                ++copied;
                if (++x >= maxX) { x = dsax; ++y; }
            }
        }
        break;
    default:
        m_texturePageCache.Invalidate();
        return;
    }

    commitState();
    m_texturePageCache.Invalidate();
    if (s_upProf)
    {
        const auto ut1 = std::chrono::steady_clock::now();
        s_upNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ut1 - ut0).count());
        ++s_upCalls;
        s_upBytes += sizeBytes;
        if (std::chrono::duration_cast<std::chrono::milliseconds>(ut1 - s_upLast).count() >= 1000)
        {
            std::cout << "[prof:upload] ms=" << (s_upNs / 1e6) << " calls=" << s_upCalls
                      << " MB=" << (s_upBytes / 1048576.0) << std::endl;
            s_upNs = 0; s_upCalls = 0; s_upBytes = 0; s_upLast = ut1;
        }
    }
}

void GSCpuBackend::PerformLocalToLocalTransfer()
{
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u)
    {
        m_transferState.direction = 3u;
        return;
    }

    for (uint32_t pixel = 0; pixel < total; ++pixel)
    {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        if ((m_transfer.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_transfer.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value = ReadVramUnlocked(m_transfer.bitbltbuf.spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u),
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        WriteVramUnlocked(m_transfer.bitbltbuf.dpsm,
                          m_transfer.bitbltbuf.dbp,
                          std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                          x + m_transfer.trxpos.dsax,
                          y + m_transfer.trxpos.dsay,
                          value);
    }

    m_transferState.copiedPixels = total;
    m_transferState.direction = 3u;
    m_texturePageCache.Invalidate();
    linearTexCacheFor(this).invalidateRect(m_transfer.bitbltbuf.dpsm,
                                           m_transfer.bitbltbuf.dbp,
                                           std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                                           m_transfer.trxpos.dsax,
                                           m_transfer.trxpos.dsay,
                                           m_transfer.trxpos.dsax + rrw - 1u,
                                           m_transfer.trxpos.dsay + rrh - 1u);
}

void GSCpuBackend::PerformLocalToHostTransfer()
{
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_transfer.bitbltbuf.spsm;
    const uint32_t bpp = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(spsm)));
    const uint32_t total = rrw * rrh;
    m_localToHostBuffer.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel)
    {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = ReadVramUnlocked(spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                sbw,
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        switch (bpp)
        {
        case 32:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            break;
        case 4:
        {
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total)
            {
                const uint32_t nextPixel = pixel + 1u;
                const uint32_t nextX = nextPixel % rrw;
                const uint32_t nextY = nextPixel / rrw;
                next = ReadVramUnlocked(spsm, m_transfer.bitbltbuf.sbp, sbw,
                                        nextX + m_transfer.trxpos.ssax,
                                        nextY + m_transfer.trxpos.ssay);
            }
            m_localToHostBuffer.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_transferState.copiedPixels = total;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || context.frame.fbw == 0u)
        return false;

    bandBatcherFor(this).flush(linearTexCacheFor(this));
    const uint32_t x0 = context.scissor.x0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y0 = context.scissor.y0;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if ((context.fba & 1ull) != 0ull && context.frame.psm != GS_PSM_CT24)
        a |= 0x80u;

    const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
    if (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24)
    {
        const uint32_t source = static_cast<uint32_t>(r) |
                                (static_cast<uint32_t>(g) << 8u) |
                                (static_cast<uint32_t>(b) << 16u) |
                                (static_cast<uint32_t>(a) << 24u);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint32_t pixel = source;
                if (context.frame.fbmsk != 0u)
                {
                    const uint32_t old = ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y);
                    pixel = (pixel & ~context.frame.fbmsk) | (old & context.frame.fbmsk);
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }

    if (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S)
    {
        const uint16_t source = encodeFramePixelPSMCT16(r, g, b, a);
        const uint16_t mask = static_cast<uint16_t>(context.frame.fbmsk);
        for (uint32_t y = y0; y <= y1; ++y)
            for (uint32_t x = x0; x <= x1; ++x)
            {
                uint16_t pixel = source;
                if (mask != 0u)
                {
                    const uint16_t old = static_cast<uint16_t>(ReadVramUnlocked(context.frame.psm, fbp, fbw, x, y));
                    pixel = static_cast<uint16_t>((pixel & ~mask) | (old & mask));
                }
                WriteVramUnlocked(context.frame.psm, fbp, fbw, x, y, pixel);
            }
        return true;
    }
    return false;
}

bool GSCpuBackend::CopyFrameToHostRgba(const GSFrameReg &frame,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outPixels,
                                       bool preserveAlpha,
                                       bool useLocalMemoryLayout,
                                       bool frameBaseIsPages,
                                       uint32_t sourceOriginX,
                                       uint32_t sourceOriginY) const
{
    if (!m_vram || m_vramSize == 0u)
        return false;

    outPixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
    const uint32_t baseBytes = frameBaseIsPages ? frame.fbp * 8192u : frame.fbp * 256u;
    const uint32_t basePtr = frameBaseIsPages ? GSInternal::framePageBaseToBlock(frame.fbp) : frame.fbp;
    const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    const uint32_t bytesPerPixel = (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S) ? 2u : 4u;
    const uint32_t stride = fbw * 64u * bytesPerPixel;

    for (uint32_t y = 0; y < height; ++y)
    {
        uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t sx = sourceOriginX + x;
            const uint32_t sy = sourceOriginY + y;
            if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
            {
                uint32_t color = 0u;
                if (useLocalMemoryLayout)
                    color = ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy);
                else
                {
                    const uint32_t pixelBytes = frame.psm == GS_PSM_CT24 ? 3u : 4u;
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * pixelBytes;
                    if (offset + pixelBytes > m_vramSize)
                        return false;
                    color = m_vram[offset] | (static_cast<uint32_t>(m_vram[offset + 1u]) << 8u) |
                            (static_cast<uint32_t>(m_vram[offset + 2u]) << 16u);
                    if (pixelBytes == 4u)
                        color |= static_cast<uint32_t>(m_vram[offset + 3u]) << 24u;
                }
                dst[x * 4u] = static_cast<uint8_t>(color);
                dst[x * 4u + 1u] = static_cast<uint8_t>(color >> 8u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(color >> 16u);
                dst[x * 4u + 3u] = preserveAlpha && frame.psm != GS_PSM_CT24 ? static_cast<uint8_t>(color >> 24u) : 255u;
            }
            else if (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S)
            {
                uint16_t color = 0u;
                if (useLocalMemoryLayout)
                    color = static_cast<uint16_t>(ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy));
                else
                {
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * 2u;
                    if (offset + 2u > m_vramSize)
                        return false;
                    std::memcpy(&color, m_vram + offset, sizeof(color));
                }
                const uint32_t r = color & 31u;
                const uint32_t g = (color >> 5u) & 31u;
                const uint32_t b = (color >> 10u) & 31u;
                dst[x * 4u] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
                dst[x * 4u + 1u] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
                dst[x * 4u + 2u] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
                dst[x * 4u + 3u] = preserveAlpha ? ((color & 0x8000u) ? 0x80u : 0u) : 255u;
            }
            else
            {
                outPixels.clear();
                return false;
            }
        }
    }
    return true;
}

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{
    // Snapshot local memory under the backend lock, then perform the expensive
    // display conversion without holding the producer-side raster lock.
    thread_local std::vector<uint8_t> snapshot;
    SnapshotVram(snapshot);
    if (snapshot.empty())
        return {};

    thread_local GSCpuBackend snapshotBackend;
    snapshotBackend.Initialize(snapshot.data(), static_cast<uint32_t>(snapshot.size()));
    return snapshotBackend.PresentFromLocalMemory(request);
}

PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)
{
    PresentationFrame result{};
    const GSPmodeState pmode = decodePmode(request.pmode);
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    const bool fieldMode = smode2.interlaced && !smode2.frameMode;
    const bool oddField = (request.vsyncTick & 1ull) != 0ull;
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
    const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2) && (displayFrame2.fbp != displayFrame1.fbp);
#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__)
    {
        static uint64_t s_lastPresentLogTick = 0;
        if (request.vsyncTick >= s_lastPresentLogTick + 60u)
        {
            s_lastPresentLogTick = request.vsyncTick;
            std::vector<uint8_t> ctx0Pixels;
            uint32_t ctx0NonBlack = 0u;
            if (CopyFrameToHostRgba(request.contextFrames[0], width1 ? width1 : 640u, height1 ? height1 : 448u, ctx0Pixels, false, true, true, 0u, 0u))
            {
                ctx0NonBlack = countNonBlackPixels(ctx0Pixels, width1 ? width1 : 640u, height1 ? height1 : 448u);
            }
            std::cout << "[gs:present] tick=" << request.vsyncTick
                      << " valid1=" << valid1 << " valid2=" << valid2
                      << " pmode=0x" << std::hex << request.pmode
                      << " smode2=0x" << request.smode2
                      << " dispfb1=0x" << request.dispfb1 << std::dec
                      << " fbp1=" << displayFrame1.fbp
                      << " fbp2=" << displayFrame2.fbp
                      << " ctx0fbp=" << request.contextFrames[0].fbp
                      << " ctx0nb=" << ctx0NonBlack
                      << " ctx1fbp=" << request.contextFrames[1].fbp
                      << std::endl;
        }
    }
#endif
    if (!valid1 && !valid2)
        return result;

    auto copySource = [&](const GSFrameReg &displayFrame,
                          const GSDisplayReadOrigin &origin,
                          uint32_t width,
                          uint32_t height,
                          bool allowPreferred,
                          bool preserveAlpha,
                          GSFrameReg &selected,
                          std::vector<uint8_t> &pixels,
                          bool &usedPreferred) -> bool
    {
        selected = displayFrame;
        pixels.clear();
        usedPreferred = false;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
            CopyFrameToHostRgba(request.preferredSource, width, height, pixels, preserveAlpha, true, false, 0u, 0u))
        {
            selected = request.preferredSource;
            usedPreferred = true;
        }
        if (pixels.empty() && !CopyFrameToHostRgba(displayFrame, width, height, pixels, preserveAlpha, true, true, origin.x, origin.y))
            return false;

        const uint32_t dispNonBlack = usedPreferred ? 1u : countNonBlackPixels(pixels, width, height);
        if (!usedPreferred && dispNonBlack == 0u)
        {
            for (const GSFrameReg &candidate : request.contextFrames)
            {
                if (candidate.fbp == selected.fbp && candidate.fbw == selected.fbw && candidate.psm == selected.psm)
                    continue;
                std::vector<uint8_t> candidatePixels;
                const bool copyOk = CopyFrameToHostRgba(candidate, width, height, candidatePixels, preserveAlpha, true, true, 0u, 0u);
                const uint32_t candNonBlack = copyOk ? countNonBlackPixels(candidatePixels, width, height) : 0u;
                PS2_IF_AGRESSIVE_LOGS({
                    std::cout << "[gs:fallback] candFbp=" << candidate.fbp
                              << " fbw=" << candidate.fbw
                              << " psm=" << static_cast<uint32_t>(candidate.psm)
                              << " copyOk=" << copyOk
                              << " nonBlack=" << candNonBlack
                              << std::endl;
                });
                if (!copyOk)
                    continue;
                if (candNonBlack > 0u || candidate.fbp == 0u)
                {
                    selected = candidate;
                    pixels.swap(candidatePixels);
                    if (candNonBlack > 0u)
                        break;
                }
            }
        }
        return true;
    };

    if (valid1 && valid2)
    {
        GSFrameReg selected1{}, selected2{};
        std::vector<uint8_t> crt1, crt2;
        bool preferred1 = false, preferred2 = false;
        const bool isFieldSized1 = (fieldMode || (displayFrame1.fbp < 140u && height1 > 256u)) && displayFrame1.fbp < 140u;
        const bool isFieldSized2 = (fieldMode || (displayFrame2.fbp < 140u && height2 > 256u)) && displayFrame2.fbp < 140u;
        const uint32_t vramH1 = isFieldSized1 ? ((height1 >= 256u) ? (height1 / 2u) : height1) : height1;
        const uint32_t vramH2 = isFieldSized2 ? ((height2 >= 256u) ? (height2 / 2u) : height2) : height2;
        const uint32_t targetH1 = isFieldSized1 ? ((height1 >= 256u) ? height1 : (height1 * 2u)) : height1;
        const uint32_t targetH2 = isFieldSized2 ? ((height2 >= 256u) ? height2 : (height2 * 2u)) : height2;
        if (copySource(displayFrame1, origin1, width1, vramH1, false, true, selected1, crt1, preferred1) &&
            copySource(displayFrame2, origin2, width2, vramH2, false, true, selected2, crt2, preferred2))
        {
            const uint32_t targetH = std::max(targetH1, targetH2);
            const uint32_t vramH = std::max(vramH1, vramH2);
            result.width = std::max(width1, width2);
            result.height = targetH;
            result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
            const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
            const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
            const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
            for (uint32_t y = 0; y < result.height; ++y)
                for (uint32_t x = 0; x < result.width; ++x)
                {
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    dst[0] = bgR;
                    dst[1] = bgG;
                    dst[2] = bgB;
                    dst[3] = pmode.alp;
                }
            if (!pmode.slbg)
                for (uint32_t y = 0; y < vramH2; ++y)
                    std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
            for (uint32_t y = 0; y < vramH1; ++y)
                for (uint32_t x = 0; x < width1; ++x)
                {
                    const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    const uint32_t factor = pmode.mmod ? pmode.alp : ((src[3] != 0u) ? std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u) : 255u);
                    dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                    dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                    dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                    dst[3] = pmode.amod ? dst[3] : src[3];
                }
            normalizePresentationAlpha(result.pixels, result.width, vramH);
            if (isFieldSized1 || isFieldSized2)
                applyFieldPresentation(result.pixels, result.width, vramH, targetH, oddField);
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected1.fbp;
            return result;
        }
    }

    const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
    const GSDisplayReadOrigin &origin = valid1 ? origin1 : origin2;
    const uint32_t rawWidth = valid1 ? width1 : width2;
    const uint32_t rawHeight = valid1 ? height1 : height2;
    const bool isFieldSizedBuffer = (fieldMode || (displayFrame.fbp < 140u && rawHeight > 256u)) && displayFrame.fbp < 140u;
    const uint32_t vramH = isFieldSizedBuffer ? ((rawHeight >= 256u) ? (rawHeight / 2u) : rawHeight) : rawHeight;
    const uint32_t targetH = isFieldSizedBuffer ? ((rawHeight >= 256u) ? rawHeight : (rawHeight * 2u)) : rawHeight;
    result.width = rawWidth;
    result.height = targetH;
    GSFrameReg selected = displayFrame;
    if (!copySource(displayFrame, origin, result.width, vramH, true, false, selected, result.pixels, result.usedPreferred))
        return {};
    if (isFieldSizedBuffer)
        applyFieldPresentation(result.pixels, result.width, vramH, targetH, oddField);
    normalizePresentationAlpha(result.pixels, result.width, result.height);
    result.displayFbp = displayFrame.fbp;
    result.sourceFbp = selected.fbp;
    return result;
}

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
namespace
{
    LONG WINAPI ps2RecompCrashVeh(EXCEPTION_POINTERS *info)
    {
        if (info && info->ExceptionRecord && info->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)
        {
            const uintptr_t modBase = reinterpret_cast<uintptr_t>(GetModuleHandleA(nullptr));
            const uintptr_t rip = reinterpret_cast<uintptr_t>(info->ExceptionRecord->ExceptionAddress);
            std::cerr << "[CRASH-VEH] AV rip=0x" << std::hex << rip
                      << " rva=0x" << (rip - modBase)
                      << " addr=0x" << info->ExceptionRecord->ExceptionInformation[1]
                      << std::dec
                      << " prim=" << g_perfStats.gsPrim.load(std::memory_order_relaxed)
                      << " phase=" << g_perfStats.gsPhase.load(std::memory_order_relaxed)
                      << std::endl;
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    void registerCrashTrace()
    {
        AddVectoredExceptionHandler(1, ps2RecompCrashVeh);
    }
}
#else
namespace
{
    void registerCrashTrace() {}
}
#endif
