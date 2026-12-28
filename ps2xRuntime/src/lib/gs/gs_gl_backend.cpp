#include "runtime/gs/gs_gl_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_memory.h"

#if !defined(PLATFORM_SWITCH) && !defined(__SWITCH__) && !defined(PLATFORM_VITA) && !defined(PLATFORM_ANDROID)

#include "external/glad.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <mutex>
#include <stdexcept>
#include <unordered_map>
#include <vector>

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

namespace
{
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kDefaultFboHeight = 512u;
    static constexpr size_t kMaxTexCacheEntries = 2048u;
    static constexpr size_t kMaxPendingCmds = 65536u;

    std::atomic<const GSGlBackend *> g_activeGlBackend{nullptr};

    inline bool is16BitColorPsm(uint8_t psm)
    {
        return psm == GS_PSM_CT16 || psm == GS_PSM_CT16S;
    }

    inline float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-8f) ? q : 1.0f;
    }

    inline uint32_t rgba5551ToRgba8888(uint16_t c)
    {
        const uint32_t r = ((c >> 0) & 0x1Fu) << 3u;
        const uint32_t g = ((c >> 5) & 0x1Fu) << 3u;
        const uint32_t b = ((c >> 10) & 0x1Fu) << 3u;
        const uint32_t a = ((c >> 15) & 0x01u) << 7u;
        return r | (g << 8u) | (b << 16u) | (a << 24u);
    }

    inline uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = (r == 0u && g == 0u && b == 0u);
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
        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24u);
    }

    inline bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    inline bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    inline uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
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
            GSMem::PixelStorageTraits<GSMem::P4>::Write(GSMem::PageTableP4, vram, bp, bw, x, y, static_cast<uint8_t>(value & 0x0Fu));
            break;
        case GS_PSM_T4HL:
            GSMem::PixelStorageTraits<GSMem::P4HL>::Write(GSMem::PageTableC32, vram, bp, bw, x, y, static_cast<uint8_t>(value & 0x0Fu));
            break;
        case GS_PSM_T4HH:
            GSMem::PixelStorageTraits<GSMem::P4HH>::Write(GSMem::PageTableC32, vram, bp, bw, x, y, static_cast<uint8_t>(value & 0x0Fu));
            break;
        default:
            break;
        }
    }

    inline bool writeVramIfChangedFast(uint32_t psm, uint8_t *vram, uint32_t bp, uint32_t bw,
                                       uint32_t x, uint32_t y, uint32_t value)
    {
        uint32_t valueMask = 0xFFFFFFFFu;
        switch (psm & 0x3Fu)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
            break;
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            valueMask = 0x00FFFFFFu;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            valueMask = 0x0000FFFFu;
            break;
        case GS_PSM_T8:
        case GS_PSM_T8H:
            valueMask = 0x000000FFu;
            break;
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            valueMask = 0x0000000Fu;
            break;
        default:
            return false;
        }

        const uint32_t oldValue = readVramFast(psm, vram, bp, bw, x, y);
        if ((oldValue & valueMask) == (value & valueMask))
            return false;
        writeVramFast(psm, vram, bp, bw, x, y, value);
        return true;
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

        inline bool empty() const
        {
            for (const uint64_t word : w)
            {
                if (word != 0ull)
                    return false;
            }
            return true;
        }

        inline bool overlaps(const PageMask512 &o) const
        {
            return ((w[0] & o.w[0]) | (w[1] & o.w[1]) | (w[2] & o.w[2]) | (w[3] & o.w[3]) |
                    (w[4] & o.w[4]) | (w[5] & o.w[5]) | (w[6] & o.w[6]) | (w[7] & o.w[7])) != 0ull;
        }

        inline void clear()
        {
            w.fill(0ull);
        }

        inline bool mergeIntersection(const PageMask512 &a, const PageMask512 &b)
        {
            uint64_t any = 0ull;
            for (size_t i = 0; i < 8u; ++i)
            {
                const uint64_t inter = a.w[i] & b.w[i];
                w[i] |= inter;
                any |= inter;
            }
            return any != 0ull;
        }

        inline bool hasPage(uint32_t page) const
        {
            page &= 511u;
            return ((w[page >> 6] >> (page & 63u)) & 1ull) != 0ull;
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
            const uint32_t rowStride = std::max<uint32_t>(1u, (std::max<uint32_t>(bw, 1u) * 64u) / pageW);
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

    struct PagePixelMapper
    {
        uint32_t basePage = 0u;
        uint32_t rowStride = 1u;
        uint8_t xPageShift = 6u;
        uint8_t yPageShift = 5u;
        bool subPageOffset = false;

        PagePixelMapper(uint32_t psm, uint32_t bp, uint32_t bw)
        {
            uint32_t pageW = 64u, pageH = 32u;
            getPageExtentForPsm(psm, pageW, pageH);
            basePage = bp >> 5u;
            subPageOffset = (bp & 31u) != 0u;
            rowStride = std::max<uint32_t>(1u, (std::max<uint32_t>(bw, 1u) * 64u) / pageW);
            xPageShift = (pageW == 128u) ? 7u : 6u;
            yPageShift = (pageH == 128u) ? 7u : ((pageH == 64u) ? 6u : 5u);
        }

        inline void add(PageMask512 &mask, uint32_t x, uint32_t y) const
        {
            const uint32_t page = basePage + (y >> yPageShift) * rowStride + (x >> xPageShift);
            mask.setPage(page);
            if (subPageOffset)
                mask.setPage(page + 1u);
        }
    };

    template <GSMem::PixelStorageMode Mode, typename PageTableT>
    void decodeSubRectIndexed(const PageTableT &pt,
                              const uint8_t *vram,
                              uint32_t tbp0,
                              uint32_t tbw,
                              uint32_t x0,
                              uint32_t y0,
                              uint32_t decW,
                              uint32_t decH,
                              const uint32_t *decodedClut,
                              uint32_t *dst)
    {
        for (uint32_t dy = 0u; dy < decH; ++dy)
        {
            uint32_t *row = dst + static_cast<size_t>(dy) * decW;
            const uint32_t vy = y0 + dy;
            for (uint32_t dx = 0u; dx < decW; ++dx)
            {
                const uint32_t idx = GSMem::PixelStorageTraits<Mode>::Read(pt, vram, tbp0, tbw, x0 + dx, vy);
                row[dx] = decodedClut[static_cast<uint8_t>(idx)];
            }
        }
    }

    template <GSMem::PixelStorageMode Mode, typename PageTableT>
    void decodeSubRectDirect(const PageTableT &pt,
                             const uint8_t *vram,
                             uint32_t tbp0,
                             uint32_t tbw,
                             uint32_t x0,
                             uint32_t y0,
                             uint32_t decW,
                             uint32_t decH,
                             const GSTexaReg &texa,
                             uint8_t psm,
                             uint32_t *dst)
    {
        for (uint32_t dy = 0u; dy < decH; ++dy)
        {
            uint32_t *row = dst + static_cast<size_t>(dy) * decW;
            const uint32_t vy = y0 + dy;
            for (uint32_t dx = 0u; dx < decW; ++dx)
            {
                const uint32_t raw = GSMem::PixelStorageTraits<Mode>::Read(pt, vram, tbp0, tbw, x0 + dx, vy);
                if constexpr (Mode == GSMem::C32 || Mode == GSMem::Z32)
                {
                    row[dx] = raw;
                }
                else if constexpr (Mode == GSMem::C16 || Mode == GSMem::C16S ||
                                   Mode == GSMem::Z16 || Mode == GSMem::Z16S)
                {
                    row[dx] = applyTexa(texa, psm, rgba5551ToRgba8888(static_cast<uint16_t>(raw)));
                }
                else
                {
                    row[dx] = applyTexa(texa, psm, raw);
                }
            }
        }
    }

    void decodeTexSubRectFast(uint8_t psm,
                              const uint8_t *vram,
                              uint32_t tbp0,
                              uint32_t tbw,
                              uint32_t x0,
                              uint32_t y0,
                              uint32_t decW,
                              uint32_t decH,
                              const GSTexaReg &texa,
                              const uint32_t *decodedClut,
                              uint32_t *dst)
    {
        switch (psm & 0x3Fu)
        {
        case GS_PSM_CT32:
            decodeSubRectDirect<GSMem::C32>(GSMem::PageTableC32, vram, tbp0, tbw, x0, y0, decW, decH, texa, psm, dst);
            break;
        case GS_PSM_Z32:
            decodeSubRectDirect<GSMem::Z32>(GSMem::PageTableZ32, vram, tbp0, tbw, x0, y0, decW, decH, texa, psm, dst);
            break;
        case GS_PSM_CT24:
            decodeSubRectDirect<GSMem::C24>(GSMem::PageTableC32, vram, tbp0, tbw, x0, y0, decW, decH, texa, psm, dst);
            break;
        case GS_PSM_Z24:
            decodeSubRectDirect<GSMem::Z24>(GSMem::PageTableZ32, vram, tbp0, tbw, x0, y0, decW, decH, texa, psm, dst);
            break;
        case GS_PSM_CT16:
            decodeSubRectDirect<GSMem::C16>(GSMem::PageTableC16, vram, tbp0, tbw, x0, y0, decW, decH, texa, psm, dst);
            break;
        case GS_PSM_CT16S:
            decodeSubRectDirect<GSMem::C16S>(GSMem::PageTableC16S, vram, tbp0, tbw, x0, y0, decW, decH, texa, psm, dst);
            break;
        case GS_PSM_Z16:
            decodeSubRectDirect<GSMem::Z16>(GSMem::PageTableZ16, vram, tbp0, tbw, x0, y0, decW, decH, texa, psm, dst);
            break;
        case GS_PSM_Z16S:
            decodeSubRectDirect<GSMem::Z16S>(GSMem::PageTableZ16S, vram, tbp0, tbw, x0, y0, decW, decH, texa, psm, dst);
            break;
        case GS_PSM_T8:
            decodeSubRectIndexed<GSMem::P8>(GSMem::PageTableP8, vram, tbp0, tbw, x0, y0, decW, decH, decodedClut, dst);
            break;
        case GS_PSM_T8H:
            decodeSubRectIndexed<GSMem::P8H>(GSMem::PageTableC32, vram, tbp0, tbw, x0, y0, decW, decH, decodedClut, dst);
            break;
        case GS_PSM_T4:
            decodeSubRectIndexed<GSMem::P4>(GSMem::PageTableP4, vram, tbp0, tbw, x0, y0, decW, decH, decodedClut, dst);
            break;
        case GS_PSM_T4HL:
            decodeSubRectIndexed<GSMem::P4HL>(GSMem::PageTableC32, vram, tbp0, tbw, x0, y0, decW, decH, decodedClut, dst);
            break;
        case GS_PSM_T4HH:
            decodeSubRectIndexed<GSMem::P4HH>(GSMem::PageTableC32, vram, tbp0, tbw, x0, y0, decW, decH, decodedClut, dst);
            break;
        default:
            std::memset(dst, 0, static_cast<size_t>(decW) * static_cast<size_t>(decH) * sizeof(uint32_t));
            break;
        }
    }

    // Hoisted single-lookup compare+write helper for replayUploadImage (zero per-pixel switch(psm)!)
    template <GSMem::PixelStorageMode Mode, uint32_t ValueMask, typename PageTableT, typename ValT>
    inline bool writePixelHoisted(const PageTableT &pt,
                                  uint8_t *vram,
                                  uint32_t bp,
                                  uint32_t bw,
                                  uint32_t x,
                                  uint32_t y,
                                  ValT val,
                                  bool skipUnchanged)
    {
        if (skipUnchanged)
        {
            const uint32_t oldVal = static_cast<uint32_t>(
                GSMem::PixelStorageTraits<Mode>::Read(pt, vram, bp, bw, x, y));
            if ((oldVal & ValueMask) == (static_cast<uint32_t>(val) & ValueMask))
                return false;
        }
        GSMem::PixelStorageTraits<Mode>::Write(pt, vram, bp, bw, x, y, val);
        return true;
    }

    inline uint32_t decodeClutEntry(const std::array<uint16_t, 512> &clut,
                                    const GSTexaReg &texa,
                                    uint8_t index,
                                    uint8_t cpsm,
                                    uint8_t csm,
                                    uint8_t csa,
                                    uint8_t sourcePsm)
    {
        const bool sixteenBit = (cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S);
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
            return applyTexa(texa, cpsm,
                             static_cast<uint32_t>(clut[clutIndex]) |
                                 (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u));
        case GS_PSM_CT24:
            return applyTexa(texa, cpsm,
                             (static_cast<uint32_t>(clut[clutIndex]) |
                              (static_cast<uint32_t>(clut[clutIndex + 256u]) << 16u)) &
                                 0x00FFFFFFu);
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return applyTexa(texa, cpsm, rgba5551ToRgba8888(clut[clutIndex]));
        default:
            return 0xFFFF00FFu;
        }
    }

    inline uint64_t hashActiveClutSlice(const std::array<uint16_t, 512> &clut,
                                        uint8_t cpsm,
                                        uint8_t csm,
                                        uint8_t csa,
                                        uint8_t sourcePsm)
    {
        const bool fourBit = isFourBitIndexedPsm(sourcePsm);
        const bool sixteenBit = (cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S);
        const uint32_t count = fourBit ? 16u : 256u;
        const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
        const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
        const uint32_t wrapMask = sixteenBit ? 0x1FFu : 0x0FFu;
        const bool csm1EightBit32 = (!sixteenBit && csm == 0u && !fourBit);

        uint64_t h = 14695981039346656037ull;
        if (sixteenBit)
        {
            for (uint32_t i = 0u; i < count; ++i)
            {
                const uint32_t idx = (clutBase + i) & wrapMask;
                h ^= static_cast<uint64_t>(clut[idx]);
                h *= 1099511628211ull;
            }
        }
        else if (csm1EightBit32)
        {
            for (uint32_t i = 0u; i < 256u; ++i)
            {
                const uint32_t block = std::min((i & 0xF0u) + clutBase, 240u);
                const uint32_t idx = block + (i & 0x0Fu);
                const uint32_t packed = static_cast<uint32_t>(clut[idx]) |
                                        (static_cast<uint32_t>(clut[idx + 256u]) << 16u);
                h ^= packed;
                h *= 1099511628211ull;
            }
        }
        else
        {
            for (uint32_t i = 0u; i < count; ++i)
            {
                const uint32_t idx = (clutBase + i) & wrapMask;
                const uint32_t packed = static_cast<uint32_t>(clut[idx]) |
                                        (static_cast<uint32_t>(clut[idx + 256u]) << 16u);
                h ^= packed;
                h *= 1099511628211ull;
            }
        }
        return h;
    }

    inline double maxZForPsm(uint8_t zpsm)
    {
        switch (zpsm)
        {
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return 65535.0;
        case GS_PSM_Z24:
            return 16777215.0;
        case GS_PSM_Z32:
        default:
            return 4294967295.0;
        }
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
            return {true, false};
        return {(smode2 & 0x1ull) != 0ull, ((smode2 >> 1) & 0x1ull) != 0ull};
    }

    void applyFieldPresentation(std::vector<uint8_t> &pixels, uint32_t width, uint32_t vramLines, uint32_t targetHeight)
    {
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

    struct IntRect
    {
        int x0 = INT_MAX;
        int y0 = INT_MAX;
        int x1 = INT_MIN;
        int y1 = INT_MIN;

        inline bool empty() const { return x0 > x1 || y0 > y1; }
        inline void clear() { x0 = INT_MAX; y0 = INT_MAX; x1 = INT_MIN; y1 = INT_MIN; }
        inline void expand(int ax0, int ay0, int ax1, int ay1)
        {
            if (ax0 > ax1 || ay0 > ay1)
                return;
            if (ax0 < x0) x0 = ax0;
            if (ay0 < y0) y0 = ay0;
            if (ax1 > x1) x1 = ax1;
            if (ay1 > y1) y1 = ay1;
        }
        inline bool overlaps(const IntRect &o) const
        {
            if (empty() || o.empty())
                return false;
            return !(o.x1 < x0 || o.x0 > x1 || o.y1 < y0 || o.y0 > y1);
        }
    };

    // Compute conservative source texel bbox for self-feedback overlap test
    IntRect computePrimitiveTexRect(const GSPrimitiveBatch &batch, uint32_t allocW, uint32_t allocH)
    {
        const GSDrawState &st = batch.state;
        const uint64_t clamp = st.context.clamp;
        const uint32_t wms = static_cast<uint32_t>(clamp & 3u);
        const uint32_t wmt = static_cast<uint32_t>((clamp >> 2u) & 3u);
        const int maxAllocX = static_cast<int>(allocW) - 1;
        const int maxAllocY = static_cast<int>(allocH) - 1;
        if (wms > 2u || wmt > 2u || batch.vertexCount == 0u)
        {
            return IntRect{0, 0, maxAllocX, maxAllocY};
        }

        float uMin = 1e30f, uMax = -1e30f;
        float vMin = 1e30f, vMax = -1e30f;
        const uint32_t count = (st.prim.type == GS_PRIM_SPRITE) ? 2u :
                               (st.prim.type == GS_PRIM_POINT) ? 1u :
                               (st.prim.type == GS_PRIM_LINE || st.prim.type == GS_PRIM_LINESTRIP) ? 2u : 3u;
        const uint32_t n = std::min<uint32_t>(count, batch.vertexCount);
        for (uint32_t i = 0u; i < n; ++i)
        {
            const GSVertex &v = batch.vertices[i];
            float uf = 0.0f, vf = 0.0f;
            if (st.prim.fst)
            {
                uf = static_cast<float>(v.u) / 16.0f;
                vf = static_cast<float>(v.v) / 16.0f;
            }
            else
            {
                const float q = fabsQ(v.q);
                uf = (v.s / q) * static_cast<float>(st.textureWidth);
                vf = (v.t / q) * static_cast<float>(st.textureHeight);
            }
            if (uf < uMin) uMin = uf;
            if (uf > uMax) uMax = uf;
            if (vf < vMin) vMin = vf;
            if (vf > vMax) vMax = vf;
        }
        const int pad = st.linearFilter ? 1 : 0;
        int ix0 = static_cast<int>(std::floor(uMin - (st.linearFilter ? 0.5f : 0.0f)));
        int ix1 = static_cast<int>(std::floor(uMax - (st.linearFilter ? 0.5f : 1.0e-3f))) + pad;
        int iy0 = static_cast<int>(std::floor(vMin - (st.linearFilter ? 0.5f : 0.0f)));
        int iy1 = static_cast<int>(std::floor(vMax - (st.linearFilter ? 0.5f : 1.0e-3f))) + pad;
        if (wms == 2u)
        {
            const int rmin = static_cast<int>((clamp >> 4u) & 0x3FFu);
            const int rmax = static_cast<int>((clamp >> 14u) & 0x3FFu);
            ix0 = std::clamp(ix0, rmin, std::max(rmin, rmax));
            ix1 = std::clamp(ix1, rmin, std::max(rmin, rmax));
        }
        if (wmt == 2u)
        {
            const int rmin = static_cast<int>((clamp >> 24u) & 0x3FFu);
            const int rmax = static_cast<int>((clamp >> 34u) & 0x3FFu);
            iy0 = std::clamp(iy0, rmin, std::max(rmin, rmax));
            iy1 = std::clamp(iy1, rmin, std::max(rmin, rmax));
        }
        if (wms == 0u && (ix0 < 0 || ix1 > maxAllocX))
        {
            ix0 = 0;
            ix1 = maxAllocX;
        }
        if (wmt == 0u && (iy0 < 0 || iy1 > maxAllocY))
        {
            iy0 = 0;
            iy1 = maxAllocY;
        }
        ix0 = std::clamp(ix0, 0, maxAllocX);
        ix1 = std::clamp(ix1, 0, maxAllocX);
        iy0 = std::clamp(iy0, 0, maxAllocY);
        iy1 = std::clamp(iy1, 0, maxAllocY);
        return IntRect{ix0, iy0, ix1, iy1};
    }

    IntRect computePrimitiveDstRect(const GSPrimitiveBatch &batch, uint32_t fboW, uint32_t fboH)
    {
        const GSDrawState &st = batch.state;
        const GSContext &ctx = st.context;
        const float ofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
        const float ofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
        float xMin = 1e30f, xMax = -1e30f;
        float yMin = 1e30f, yMax = -1e30f;
        const uint32_t count = (st.prim.type == GS_PRIM_SPRITE) ? 2u :
                               (st.prim.type == GS_PRIM_POINT) ? 1u :
                               (st.prim.type == GS_PRIM_LINE || st.prim.type == GS_PRIM_LINESTRIP) ? 2u : 3u;
        const uint32_t n = std::min<uint32_t>(count, batch.vertexCount);
        for (uint32_t i = 0u; i < n; ++i)
        {
            const float px = batch.vertices[i].x - ofx;
            const float py = batch.vertices[i].y - ofy;
            if (px < xMin) xMin = px;
            if (px > xMax) xMax = px;
            if (py < yMin) yMin = py;
            if (py > yMax) yMax = py;
        }
        // PS2 SPRITE covers [x0, x1) x [y0, y1) (exclusive right/bottom edge!);
        // using ceil(xMax)-1 matches the exact pixels written so adjacent 16px strips stay disjoint!
        int x0 = std::max(static_cast<int>(std::floor(xMin)), static_cast<int>(ctx.scissor.x0));
        int y0 = std::max(static_cast<int>(std::floor(yMin)), static_cast<int>(ctx.scissor.y0));
        int x1Raw = (st.prim.type == GS_PRIM_SPRITE)
                        ? std::max(x0, static_cast<int>(std::ceil(xMax)) - 1)
                        : static_cast<int>(std::ceil(xMax));
        int y1Raw = (st.prim.type == GS_PRIM_SPRITE)
                        ? std::max(y0, static_cast<int>(std::ceil(yMax)) - 1)
                        : static_cast<int>(std::ceil(yMax));
        int x1 = std::min(x1Raw, static_cast<int>(ctx.scissor.x1));
        int y1 = std::min(y1Raw, static_cast<int>(ctx.scissor.y1));
        x0 = std::clamp(x0, 0, static_cast<int>(fboW) - 1);
        x1 = std::clamp(x1, 0, static_cast<int>(fboW) - 1);
        y0 = std::clamp(y0, 0, static_cast<int>(fboH) - 1);
        y1 = std::clamp(y1, 0, static_cast<int>(fboH) - 1);
        if (x0 > x1 || y0 > y1)
            return IntRect{};
        return IntRect{x0, y0, x1, y1};
    }

    // GLSL 330 Core shaders (directly portable to GLSL ES 300 on Switch later)
    static const char *kVertexShaderSrc = R"GLSL(
#version 330 core
layout(location = 0) in vec3 a_pos;    // (ps2X, ps2Y, normZ in [0,1])
layout(location = 1) in vec4 a_color;  // (r,g,b,a) in [0,1] (raw byte / 255.0)
layout(location = 2) in vec3 a_tex;    // fst=1: (u, v, 1.0); fst=0: (s, t, q)
layout(location = 3) in float a_fog;   // fog in [0,1]

uniform vec2 u_fboSize;

out vec4 v_color;
out vec3 v_tex;
out float v_fog;

void main()
{
    // Zero Y-flip coordinate mapping: PS2 y=0 -> ndcY=-1.0 (FBO row 0 == PS2 row 0)
    float ndcX = (a_pos.x / u_fboSize.x) * 2.0 - 1.0;
    float ndcY = (a_pos.y / u_fboSize.y) * 2.0 - 1.0;
    // Reverse-Z: PS2 z in [0, 1] -> gl_Position.z in [-1, 1] -> gl_FragCoord.z in [0, 1]
    float ndcZ = a_pos.z * 2.0 - 1.0;
    gl_Position = vec4(ndcX, ndcY, ndcZ, 1.0);
    v_color = a_color;
    v_tex = a_tex;
    v_fog = a_fog;
}
)GLSL";

    static const char *kFragmentShaderSrc = R"GLSL(
#version 330 core
in vec4 v_color;
in vec3 v_tex;
in float v_fog;

uniform sampler2D u_tex;
uniform int u_tme;
uniform int u_fst;
uniform int u_tfx;
uniform int u_tcc;
uniform int u_linear;
uniform vec2 u_texSize;      // logical PS2 texture size (2^tw, 2^th)
uniform vec2 u_texAllocSize; // physical GL texture size (equals u_texSize normally, or FBO w x h)
uniform ivec2 u_wrapMode;
uniform ivec4 u_clampRegion; // (minU, maxU, minV, maxV)
uniform int u_ate;
uniform int u_atst;
uniform float u_aref;
uniform int u_fge;
uniform vec3 u_fogColor;
uniform int u_fba;
uniform int u_isCt24;

layout(location = 0, index = 0) out vec4 o_color;
layout(location = 0, index = 1) out vec4 o_blendAlpha;

int wrapCoord(int c, int sz, int mode, int rmin, int rmax)
{
    if (mode == 0)
        return c & (sz - 1);
    if (mode == 1)
        return clamp(c, 0, sz - 1);
    if (mode == 2)
        return clamp(c, rmin, rmax);
    return (c & rmin) | rmax;
}

vec4 samplePs2Tex(vec2 texelCoord)
{
    int tw = int(u_texSize.x);
    int th = int(u_texSize.y);
    int aw = int(u_texAllocSize.x);
    int ah = int(u_texAllocSize.y);
    if (u_linear == 0)
    {
        int iu = wrapCoord(int(floor(texelCoord.x)), tw, u_wrapMode.x, u_clampRegion.x, u_clampRegion.y);
        int iv = wrapCoord(int(floor(texelCoord.y)), th, u_wrapMode.y, u_clampRegion.z, u_clampRegion.w);
        iu = clamp(iu, 0, aw - 1);
        iv = clamp(iv, 0, ah - 1);
        return texelFetch(u_tex, ivec2(iu, iv), 0);
    }
    vec2 s = texelCoord - vec2(0.5);
    vec2 f0 = floor(s);
    vec2 frac = s - f0;
    int u0 = int(f0.x);
    int v0 = int(f0.y);
    int wu0 = clamp(wrapCoord(u0,     tw, u_wrapMode.x, u_clampRegion.x, u_clampRegion.y), 0, aw - 1);
    int wu1 = clamp(wrapCoord(u0 + 1, tw, u_wrapMode.x, u_clampRegion.x, u_clampRegion.y), 0, aw - 1);
    int wv0 = clamp(wrapCoord(v0,     th, u_wrapMode.y, u_clampRegion.z, u_clampRegion.w), 0, ah - 1);
    int wv1 = clamp(wrapCoord(v0 + 1, th, u_wrapMode.y, u_clampRegion.z, u_clampRegion.w), 0, ah - 1);
    vec4 c00 = texelFetch(u_tex, ivec2(wu0, wv0), 0);
    vec4 c10 = texelFetch(u_tex, ivec2(wu1, wv0), 0);
    vec4 c01 = texelFetch(u_tex, ivec2(wu0, wv1), 0);
    vec4 c11 = texelFetch(u_tex, ivec2(wu1, wv1), 0);
    return mix(mix(c00, c10, frac.x), mix(c01, c11, frac.x), frac.y);
}

bool alphaTestPass(float a)
{
    if (u_ate == 0)
        return true;
    int ai = int(floor(a * 255.0 + 0.5));
    int refi = int(floor(u_aref * 255.0 + 0.5));
    if (u_atst == 0) return false;
    if (u_atst == 1) return true;
    if (u_atst == 2) return ai < refi;
    if (u_atst == 3) return ai <= refi;
    if (u_atst == 4) return ai == refi;
    if (u_atst == 5) return ai >= refi;
    if (u_atst == 6) return ai > refi;
    if (u_atst == 7) return ai != refi;
    return true;
}

void main()
{
    vec4 col = v_color;
    if (u_tme != 0)
    {
        vec2 tc;
        if (u_fst != 0)
        {
            tc = v_tex.xy;
        }
        else
        {
            float q = (abs(v_tex.z) > 1.0e-8) ? v_tex.z : 1.0;
            tc = (v_tex.xy / q) * u_texSize;
        }
        vec4 texel;
        if (u_wrapMode.x <= 1 && u_wrapMode.y <= 1)
        {
            vec2 uv = tc / u_texAllocSize;
            texel = texture(u_tex, uv);
        }
        else
        {
            texel = samplePs2Tex(tc);
        }

        const float kScale = 255.0 / 128.0;
        if (u_tfx == 0) // MODULATE
        {
            col.rgb = clamp(texel.rgb * v_color.rgb * kScale, 0.0, 1.0);
            col.a = (u_tcc != 0) ? clamp(texel.a * v_color.a * kScale, 0.0, 1.0) : v_color.a;
        }
        else if (u_tfx == 1) // DECAL
        {
            col.rgb = texel.rgb;
            col.a = (u_tcc != 0) ? texel.a : v_color.a;
        }
        else if (u_tfx == 2) // HIGHLIGHT
        {
            col.rgb = clamp(texel.rgb * v_color.rgb * kScale + vec3(v_color.a), 0.0, 1.0);
            col.a = (u_tcc != 0) ? clamp(texel.a + v_color.a, 0.0, 1.0) : v_color.a;
        }
        else // HIGHLIGHT2
        {
            col.rgb = clamp(texel.rgb * v_color.rgb * kScale + vec3(v_color.a), 0.0, 1.0);
            col.a = (u_tcc != 0) ? texel.a : v_color.a;
        }
    }

    if (!alphaTestPass(col.a))
        discard;

    if (u_fge != 0)
    {
        col.rgb = mix(u_fogColor, col.rgb, v_fog);
    }

    // Dual-source blend factor: PS2 0x80 == 1.0 (unscaled alpha preserved in o_color.a)
    float blendA = clamp(col.a * (255.0 / 128.0), 0.0, 1.0);

    float outA = col.a;
    if (u_fba != 0 && u_isCt24 == 0)
    {
        int ai = int(floor(outA * 255.0 + 0.5)) | 128;
        outA = float(ai) / 255.0;
    }

    o_color = vec4(col.rgb, outA);
    o_blendAlpha = vec4(blendA, blendA, blendA, blendA);
}
)GLSL";

    struct GlVertex
    {
        float x, y, z;
        float r, g, b, a;
        float u, v, q;
        float fog;
    };

    enum class GlCmdType : uint8_t
    {
        Submit,
        LoadClut,
        BeginTransfer,
        UploadImage,
        ClearFramebuffer,
        TextureFlush,
        Reset,
        WriteVram,
    };

    struct GlCmd
    {
        GlCmdType type = GlCmdType::Reset;
        GSPrimitiveBatch batch{};
        GSTex0Reg tex0{};
        GSTexClutReg texclut{};
        GSTransferCommand transfer{};
        GSContext clearCtx{};
        uint32_t clearRgba = 0u;
        uint32_t wrPsm = 0u, wrBase = 0u, wrBw = 0u, wrX = 0u, wrY = 0u, wrVal = 0u;
        uint32_t uploadOffset = 0u;
        uint32_t uploadSize = 0u;
    };

    // Unify CT32 and CT24 in the same FBO (identical 32-bit VRAM layout; CT24 only masks alpha!)
    struct FboKey
    {
        uint32_t fbp = 0u;
        uint32_t fbw = 0u;
        bool is16Bit = false;
        bool operator==(const FboKey &o) const
        {
            return fbp == o.fbp && fbw == o.fbw && is16Bit == o.is16Bit;
        }
    };

    struct FboKeyHash
    {
        size_t operator()(const FboKey &k) const noexcept
        {
            return (static_cast<size_t>(k.fbp) * 1315423911u) ^
                   (static_cast<size_t>(k.fbw) << 16u) ^
                   (k.is16Bit ? 1u : 0u);
        }
    };

    struct FboEntry
    {
        GLuint fbo = 0u;
        GLuint colorTex = 0u;
        uint32_t fbp = 0u;
        uint32_t fbpBlocks = 0u; // fbp * 32 (matches TEX0.tbp0 block units)
        uint32_t fbw = 0u;
        bool is16Bit = false;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t attachedZbp = 0xFFFFFFFFu;
        uint32_t attachedZbw = 0u;
        uint64_t lastDrawSeq = 0u;
        PageMask512 pages{};
        bool dirty = false;
    };

    struct DepthKey
    {
        uint32_t zbp = 0u;
        uint32_t fbw = 0u;
        bool operator==(const DepthKey &o) const
        {
            return zbp == o.zbp && fbw == o.fbw;
        }
    };

    struct DepthKeyHash
    {
        size_t operator()(const DepthKey &k) const noexcept
        {
            return (static_cast<size_t>(k.zbp) * 2654435761u) ^ static_cast<size_t>(k.fbw);
        }
    };

    struct TexCacheKey
    {
        uint32_t tbp0 = 0u;
        uint8_t tbw = 0u;
        uint8_t psm = 0u;
        uint16_t texW = 0u;
        uint16_t texH = 0u;
        uint8_t cpsm = 0u;
        uint8_t csm = 0u;
        uint8_t csa = 0u;
        uint32_t texaPacked = 0u;
        uint64_t clutHash = 0u;

        bool operator==(const TexCacheKey &o) const
        {
            return tbp0 == o.tbp0 && tbw == o.tbw && psm == o.psm &&
                   texW == o.texW && texH == o.texH &&
                   cpsm == o.cpsm && csm == o.csm && csa == o.csa &&
                   texaPacked == o.texaPacked && clutHash == o.clutHash;
        }
    };

    struct TexCacheKeyHash
    {
        size_t operator()(const TexCacheKey &k) const noexcept
        {
            uint64_t h = 14695981039346656037ull;
            auto mix = [&](uint64_t v) {
                h ^= v;
                h *= 1099511628211ull;
            };
            mix(k.tbp0);
            mix(static_cast<uint64_t>(k.tbw) | (static_cast<uint64_t>(k.psm) << 8u) |
                (static_cast<uint64_t>(k.cpsm) << 16u) | (static_cast<uint64_t>(k.csm) << 24u) |
                (static_cast<uint64_t>(k.csa) << 32u));
            mix(static_cast<uint64_t>(k.texW) | (static_cast<uint64_t>(k.texH) << 16u));
            mix(k.texaPacked);
            mix(k.clutHash);
            return static_cast<size_t>(h);
        }
    };

    struct TexCacheEntry
    {
        GLuint tex = 0u;
        uint32_t w = 0u;
        uint32_t h = 0u;
        PageMask512 pages{};
        PageMask512 dirtyPages{};
        uint64_t lastUsed = 0u;
        bool needsFullUpload = true;
    };

    struct ResolvedTex
    {
        GLuint texId = 0u;
        uint16_t allocW = 1u;
        uint16_t allocH = 1u;
        bool isFboTex = false;
        bool isSelfFeedback = false;
    };

    struct GlDrawKey
    {
        GLenum mode = GL_TRIANGLES;
        uint32_t fbp = 0u;
        uint32_t fbw = 0u;
        uint8_t fpsm = 0u;
        uint32_t fbmsk = 0u;
        uint32_t zbp = 0u;
        uint8_t zpsm = 0u;
        bool zmask = false;
        uint16_t scX0 = 0u, scY0 = 0u, scX1 = 0u, scY1 = 0u;
        GLuint texId = 0u;
        uint16_t texW = 1u, texH = 1u;
        uint16_t texAllocW = 1u, texAllocH = 1u;
        bool tme = false;
        bool fst = false;
        bool linearFilter = false;
        uint8_t tfx = 0u;
        uint8_t tcc = 0u;
        uint64_t clamp = 0u;
        bool abe = false;
        uint64_t alpha = 0u;
        uint64_t test = 0u;
        bool fge = false;
        uint8_t fogR = 0u, fogG = 0u, fogB = 0u;
        uint8_t fba = 0u;

        bool operator==(const GlDrawKey &o) const
        {
            return mode == o.mode &&
                   fbp == o.fbp && fbw == o.fbw && fpsm == o.fpsm && fbmsk == o.fbmsk &&
                   zbp == o.zbp && zpsm == o.zpsm && zmask == o.zmask &&
                   scX0 == o.scX0 && scY0 == o.scY0 && scX1 == o.scX1 && scY1 == o.scY1 &&
                   texId == o.texId && texW == o.texW && texH == o.texH &&
                   texAllocW == o.texAllocW && texAllocH == o.texAllocH &&
                   tme == o.tme && fst == o.fst && linearFilter == o.linearFilter &&
                   tfx == o.tfx && tcc == o.tcc && clamp == o.clamp &&
                   abe == o.abe && alpha == o.alpha && test == o.test &&
                   fge == o.fge && fogR == o.fogR && fogG == o.fogG && fogB == o.fogB &&
                   fba == o.fba;
        }
    };

    struct SavedGlState
    {
        GLint drawFbo = 0;
        GLint readFbo = 0;
        GLint vao = 0;
        GLint vbo = 0;
        GLint program = 0;
        GLint activeTex = 0;
        GLint tex2d = 0;
        GLint viewport[4]{};
        GLint scissorBox[4]{};
        GLboolean scissorTest = GL_FALSE;
        GLboolean blend = GL_FALSE;
        GLint blendSrcRgb = GL_ONE;
        GLint blendDstRgb = GL_ZERO;
        GLint blendSrcAlpha = GL_ONE;
        GLint blendDstAlpha = GL_ZERO;
        GLint blendEqRgb = GL_FUNC_ADD;
        GLint blendEqAlpha = GL_FUNC_ADD;
        GLfloat blendColor[4]{};
        GLboolean depthTest = GL_FALSE;
        GLint depthFunc = GL_LESS;
        GLboolean depthMask = GL_TRUE;
        GLboolean cullFace = GL_FALSE;
        GLboolean colorMask[4]{GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE};
        GLint unpackAlign = 4;
        GLint packAlign = 4;
    };

    void saveGlState(SavedGlState &s)
    {
        glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &s.drawFbo);
        glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &s.readFbo);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &s.vao);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &s.vbo);
        glGetIntegerv(GL_CURRENT_PROGRAM, &s.program);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &s.activeTex);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &s.tex2d);
        glGetIntegerv(GL_VIEWPORT, s.viewport);
        glGetIntegerv(GL_SCISSOR_BOX, s.scissorBox);
        s.scissorTest = glIsEnabled(GL_SCISSOR_TEST);
        s.blend = glIsEnabled(GL_BLEND);
        glGetIntegerv(GL_BLEND_SRC_RGB, &s.blendSrcRgb);
        glGetIntegerv(GL_BLEND_DST_RGB, &s.blendDstRgb);
        glGetIntegerv(GL_BLEND_SRC_ALPHA, &s.blendSrcAlpha);
        glGetIntegerv(GL_BLEND_DST_ALPHA, &s.blendDstAlpha);
        glGetIntegerv(GL_BLEND_EQUATION_RGB, &s.blendEqRgb);
        glGetIntegerv(GL_BLEND_EQUATION_ALPHA, &s.blendEqAlpha);
        glGetFloatv(GL_BLEND_COLOR, s.blendColor);
        s.depthTest = glIsEnabled(GL_DEPTH_TEST);
        glGetIntegerv(GL_DEPTH_FUNC, &s.depthFunc);
        glGetBooleanv(GL_DEPTH_WRITEMASK, &s.depthMask);
        s.cullFace = glIsEnabled(GL_CULL_FACE);
        glGetBooleanv(GL_COLOR_WRITEMASK, s.colorMask);
        glGetIntegerv(GL_UNPACK_ALIGNMENT, &s.unpackAlign);
        glGetIntegerv(GL_PACK_ALIGNMENT, &s.packAlign);
    }

    void restoreGlState(const SavedGlState &s)
    {
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(s.drawFbo));
        glBindFramebuffer(GL_READ_FRAMEBUFFER, static_cast<GLuint>(s.readFbo));
        glBindVertexArray(static_cast<GLuint>(s.vao));
        glBindBuffer(GL_ARRAY_BUFFER, static_cast<GLuint>(s.vbo));
        glUseProgram(static_cast<GLuint>(s.program));
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, static_cast<GLuint>(s.tex2d));
        glActiveTexture(static_cast<GLenum>(s.activeTex));
        glViewport(s.viewport[0], s.viewport[1], s.viewport[2], s.viewport[3]);
        glScissor(s.scissorBox[0], s.scissorBox[1], s.scissorBox[2], s.scissorBox[3]);
        if (s.scissorTest) glEnable(GL_SCISSOR_TEST); else glDisable(GL_SCISSOR_TEST);
        if (s.blend) glEnable(GL_BLEND); else glDisable(GL_BLEND);
        glBlendFuncSeparate(static_cast<GLenum>(s.blendSrcRgb), static_cast<GLenum>(s.blendDstRgb),
                            static_cast<GLenum>(s.blendSrcAlpha), static_cast<GLenum>(s.blendDstAlpha));
        glBlendEquationSeparate(static_cast<GLenum>(s.blendEqRgb), static_cast<GLenum>(s.blendEqAlpha));
        glBlendColor(s.blendColor[0], s.blendColor[1], s.blendColor[2], s.blendColor[3]);
        if (s.depthTest) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
        glDepthFunc(static_cast<GLenum>(s.depthFunc));
        glDepthMask(s.depthMask);
        if (s.cullFace) glEnable(GL_CULL_FACE); else glDisable(GL_CULL_FACE);
        glColorMask(s.colorMask[0], s.colorMask[1], s.colorMask[2], s.colorMask[3]);
        glPixelStorei(GL_UNPACK_ALIGNMENT, s.unpackAlign);
        glPixelStorei(GL_PACK_ALIGNMENT, s.packAlign);
    }

    GLuint compileShader(GLenum type, const char *src)
    {
        GLuint sh = glCreateShader(type);
        glShaderSource(sh, 1, &src, nullptr);
        glCompileShader(sh);
        GLint ok = 0;
        glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
        if (!ok)
        {
            char log[1024]{};
            glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
            std::cerr << "[gs:gl] shader compile error: " << log << std::endl;
            glDeleteShader(sh);
            return 0u;
        }
        return sh;
    }

    GLuint linkProgram(const char *vsSrc, const char *fsSrc)
    {
        GLuint vs = compileShader(GL_VERTEX_SHADER, vsSrc);
        if (!vs)
            return 0u;
        GLuint fs = compileShader(GL_FRAGMENT_SHADER, fsSrc);
        if (!fs)
        {
            glDeleteShader(vs);
            return 0u;
        }
        GLuint prog = glCreateProgram();
        glAttachShader(prog, vs);
        glAttachShader(prog, fs);
        glLinkProgram(prog);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint ok = 0;
        glGetProgramiv(prog, GL_LINK_STATUS, &ok);
        if (!ok)
        {
            char log[1024]{};
            glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
            std::cerr << "[gs:gl] program link error: " << log << std::endl;
            glDeleteProgram(prog);
            return 0u;
        }
        return prog;
    }

    void mapPs2AlphaBlend(uint64_t alphaReg,
                          GLenum &eqRgb,
                          GLenum &srcRgb,
                          GLenum &dstRgb,
                          float &fixAlpha)
    {
        const uint8_t a = static_cast<uint8_t>(alphaReg & 3u);
        const uint8_t b = static_cast<uint8_t>((alphaReg >> 2u) & 3u);
        const uint8_t c = static_cast<uint8_t>((alphaReg >> 4u) & 3u);
        const uint8_t d = static_cast<uint8_t>((alphaReg >> 6u) & 3u);
        const uint8_t fix = static_cast<uint8_t>((alphaReg >> 32u) & 0xFFu);
        fixAlpha = std::min(static_cast<float>(fix) / 128.0f, 1.0f);

        GLenum cFactor = GL_SRC1_ALPHA;
        GLenum invCFactor = GL_ONE_MINUS_SRC1_ALPHA;
        if (c == 1u)
        {
            cFactor = GL_DST_ALPHA;
            invCFactor = GL_ONE_MINUS_DST_ALPHA;
        }
        else if (c == 2u)
        {
            cFactor = GL_CONSTANT_ALPHA;
            invCFactor = GL_ONE_MINUS_CONSTANT_ALPHA;
        }

        eqRgb = GL_FUNC_ADD;
        srcRgb = GL_ONE;
        dstRgb = GL_ZERO;

        if (a == b)
        {
            srcRgb = (d == 0u) ? GL_ONE : GL_ZERO;
            dstRgb = (d == 1u) ? GL_ONE : GL_ZERO;
            return;
        }

        // Handle C=1 (DST_ALPHA): PS2 stores 0x80 == 1.0 in destination alpha, whereas OpenGL
        // GL_DST_ALPHA treats 0x80 as 0.502! Note: for standard cases with C=1 we keep GL_DST_ALPHA
        // (future shader/FBO-copy pass can double Ad if needed), and handle ALL 4-term combinations accurately.
        if (a == 0u && b == 1u && d == 1u) // (Cs - Cd)*C + Cd = Cs*C + Cd*(1-C)
        {
            srcRgb = cFactor;
            dstRgb = invCFactor;
        }
        else if (a == 0u && b == 2u && d == 1u) // Cs*C + Cd (additive)
        {
            srcRgb = cFactor;
            dstRgb = GL_ONE;
        }
        else if (a == 0u && b == 2u && d == 2u) // Cs*C
        {
            srcRgb = cFactor;
            dstRgb = GL_ZERO;
        }
        else if (a == 0u && b == 2u && d == 0u) // Cs*(1+C) -> approx Cs*1 + Cd*0 (clamped)
        {
            srcRgb = GL_ONE;
            dstRgb = GL_ZERO;
        }
        else if (a == 1u && b == 0u && d == 0u) // (Cd - Cs)*C + Cs = Cs*(1-C) + Cd*C
        {
            srcRgb = invCFactor;
            dstRgb = cFactor;
        }
        else if (a == 1u && b == 2u && d == 0u) // Cs + Cd*C
        {
            srcRgb = GL_ONE;
            dstRgb = cFactor;
        }
        else if (a == 1u && b == 2u && d == 1u) // Cd*(1+C) -> approx Cd*1
        {
            srcRgb = GL_ZERO;
            dstRgb = GL_ONE;
        }
        else if (a == 1u && b == 2u && d == 2u) // Cd*C
        {
            srcRgb = GL_ZERO;
            dstRgb = cFactor;
        }
        else if (a == 2u && b == 0u && d == 1u) // Cd - Cs*C (subtractive)
        {
            eqRgb = GL_FUNC_REVERSE_SUBTRACT;
            srcRgb = cFactor;
            dstRgb = GL_ONE;
        }
        else if (a == 2u && b == 0u && d == 0u) // Cs*(1-C)  (alpha=0x0A used by THAW 3D opaque geometry!)
        {
            srcRgb = invCFactor;
            dstRgb = GL_ZERO;
        }
        else if (a == 2u && b == 1u && d == 0u) // Cs - Cd*C
        {
            eqRgb = GL_FUNC_SUBTRACT;
            srcRgb = GL_ONE;
            dstRgb = cFactor;
        }
        else if (a == 2u && b == 1u && d == 1u) // Cd*(1-C)
        {
            srcRgb = GL_ZERO;
            dstRgb = invCFactor;
        }
        else if (a == 0u && b == 1u && d == 2u) // Cs*C - Cd*C
        {
            eqRgb = GL_FUNC_SUBTRACT;
            srcRgb = cFactor;
            dstRgb = cFactor;
        }
        else if (a == 1u && b == 0u && d == 2u) // Cd*C - Cs*C
        {
            eqRgb = GL_FUNC_REVERSE_SUBTRACT;
            srcRgb = cFactor;
            dstRgb = cFactor;
        }
        else if (a == 0u && b == 1u && d == 0u)
        {
            srcRgb = GL_ONE;
            dstRgb = GL_ZERO;
        }
        else
        {
            srcRgb = cFactor;
            dstRgb = invCFactor;
        }
    }
    struct GlShadowState
    {
        bool activeTex0 = false;
        bool cullDisabled = false;
        bool programBound = false;
        bool vaoBound = false;
        bool vboBound = false;
        bool texUnitSet = false;
        GLuint boundDrawFbo = 0xFFFFFFFFu;
        GLuint boundTex0 = 0xFFFFFFFFu;
        GLsizei vpW = -1, vpH = -1;
        int scissorEnabled = -1; // -1 unknown, 0 off, 1 on
        int scX = -1, scY = -1, scW = -1, scH = -1;
        int blendEnabled = -1;
        GLenum blendEqRgb = 0u, blendSrcRgb = 0u, blendDstRgb = 0u;
        float blendFixAlpha = -1.0f;
        int depthEnabled = -1;
        GLenum depthFunc = 0u;
        int depthMask = -1;
        int colorMaskValid = 0;
        GLboolean cR = GL_TRUE, cG = GL_TRUE, cB = GL_TRUE, cA = GL_TRUE;

        // Uniform shadow cache
        bool uniformsValid = false;
        float uFboW = -1.0f, uFboH = -1.0f;
        int uTme = -1, uFst = -1, uTfx = -1, uTcc = -1, uLinear = -1;
        float uTexW = -1.0f, uTexH = -1.0f, uTexAllocW = -1.0f, uTexAllocH = -1.0f;
        int uWms = -1, uWmt = -1;
        int uMinU = -1, uMaxU = -1, uMinV = -1, uMaxV = -1;
        int uAte = -1, uAtst = -1;
        float uAref = -1.0f;
        int uFge = -1;
        float uFogR = -1.0f, uFogG = -1.0f, uFogB = -1.0f;
        int uFba = -1, uIsCt24 = -1;

        void reset() { *this = GlShadowState{}; }
    };

    struct ThreadLocalProducerQueue
    {
        uint64_t ownerId = 0u;
        std::vector<GlCmd> cmds;
        std::vector<uint8_t> uploadBytes;
    };

    static thread_local ThreadLocalProducerQueue t_glLocalQueue;
    static std::atomic<uint64_t> g_nextBackendInstanceId{1u};
    static constexpr size_t kLocalChunkThreshold = 192u;
    static constexpr size_t kLocalUploadThreshold = 65536u;
    static constexpr size_t kDefaultVboRingVertices = (8u * 1024u * 1024u) / sizeof(GlVertex);
} // namespace

struct GSGlBackend::Impl
{
    uint64_t instanceId = g_nextBackendInstanceId.fetch_add(1u, std::memory_order_relaxed);
    // Shared producer-consumer queue (GameThread -> Main UI Thread)
    mutable std::mutex queueMutex;
    std::condition_variable queueSpaceCv;
    std::atomic<bool> shuttingDown{false};
    std::atomic<bool> hasPresentedOnce{false};
    std::vector<GlCmd> pendingCmds;
    std::vector<uint8_t> pendingUploadBytes;
    uint8_t *externalVram = nullptr;
    uint32_t externalVramSize = 0u;

    // Main-thread-owned replay state
    mutable std::mutex replayVramMutex;
    std::vector<uint8_t> replayVram;
    std::array<uint16_t, 512> replayClut{};
    std::array<uint32_t, 2> replayClutCbp{};
    std::array<uint64_t, 512> pageUploadSeq{};
    uint64_t opSeq = 1u;
    GSTransferCommand replayTransfer{};
    GSTransferSnapshot replayTransferState{};
    std::vector<uint8_t> localToHostBuffer;
    size_t localToHostReadPos = 0u;

    // Main-thread-owned GL resources (lazy-initialized on first Present())
    bool glInitAttempted = false;
    bool glReady = false;
    GLuint program = 0u;
    GLuint vao = 0u;
    GLuint vbo = 0u;
    GLuint whiteTex = 0u;
    GLuint selfScratchTex = 0u;
    uint32_t selfScratchW = 0u;
    uint32_t selfScratchH = 0u;
    bool selfScratchValid = false;
    uint32_t selfScratchFbpBlocks = 0xFFFFFFFFu;
    uint32_t selfScratchFbw = 0u;
    bool selfScratchIs16Bit = false;
    IntRect selfDirtyRect{};
    size_t vboCapacityVertices = 0u;
    size_t vboRingVertexCursor = 0u;
    GlShadowState glShadow{};
    std::unordered_map<GLuint, uint32_t> texSamplerCache;

    // Zero-copy presentation state (main-thread-owned, read by UploadFrame right after Present())
    bool dumpFrames = false;
    bool skipUnchangedVramWrites = true;
    uint32_t presentedTexId = 0u;
    uint32_t presentedTexW = 0u;
    uint32_t presentedTexH = 0u;
    uint32_t presentedW = 0u;
    uint32_t presentedH = 0u;
    uint32_t presentedSrcH = 0u;

    // Cached uniform locations
    GLint locFboSize = -1;
    GLint locTex = -1;
    GLint locTme = -1;
    GLint locFst = -1;
    GLint locTfx = -1;
    GLint locTcc = -1;
    GLint locLinear = -1;
    GLint locTexSize = -1;
    GLint locTexAllocSize = -1;
    GLint locWrapMode = -1;
    GLint locClampRegion = -1;
    GLint locAte = -1;
    GLint locAtst = -1;
    GLint locAref = -1;
    GLint locFge = -1;
    GLint locFogColor = -1;
    GLint locFba = -1;
    GLint locIsCt24 = -1;

    std::unordered_map<FboKey, FboEntry, FboKeyHash> fbos;
    std::unordered_map<DepthKey, GLuint, DepthKeyHash> depthRbos;
    std::unordered_map<TexCacheKey, TexCacheEntry, TexCacheKeyHash> texCache;
    std::vector<uint32_t> texDecodeScratch;
    uint64_t texUseCounter = 0u;

    // Current batched draw state
    bool hasPendingBatch = false;
    bool currentBatchIsSelfFeedback = false;
    GlDrawKey currentDrawKey{};
    std::vector<GlVertex> batchVertices;

    // Profiling (when PS2X_PROFILE=1)
    bool profEnabled = false;
    uint64_t profCmds = 0u;
    uint64_t profDraws = 0u;
    uint64_t profTexUploads = 0u;
    uint64_t profTexHits = 0u;
    uint64_t profTexDirtyReloads = 0u;
    uint64_t profTexMisses = 0u;
    uint64_t profTexDecodeNs = 0u;
    uint64_t profVramWriteAttempts = 0u;
    uint64_t profVramWriteChanges = 0u;
    uint64_t profFboTexBinds = 0u;
    uint64_t profSelfCopies = 0u;
    uint64_t profSelfReuses = 0u;
    uint64_t profReplayNs = 0u;
    uint64_t profReadbackNs = 0u;
    std::chrono::steady_clock::time_point profLastPrint{};

    // Temporary drain buffers reused across Present() calls
    std::vector<GlCmd> drainCmds;
    std::vector<uint8_t> drainUploadBytes;

    Impl()
    {
        static std::once_flag tablesOnce;
        std::call_once(tablesOnce, []() { GSMem::InitLookupTables(); });
        replayVram.assign(GSMem::MEMORY_SIZE, 0u);
        pageUploadSeq.fill(0u);
        replayTransfer.direction = 3u;
        replayTransferState.direction = 3u;
        const char *profEnv = std::getenv("PS2X_PROFILE");
        profEnabled = (profEnv && profEnv[0] == '1');
        const char *dumpEnv = std::getenv("PS2X_DUMP_FRAMES");
        const char *verifyEnv = std::getenv("PS2X_AUTO_VERIFY");
        const char *skipWritesEnv = std::getenv("PS2X_GS_SKIP_UNCHANGED_WRITES");
        dumpFrames = (dumpEnv && dumpEnv[0] == '1') || (verifyEnv && verifyEnv[0] == '1');
        skipUnchangedVramWrites = !(skipWritesEnv && skipWritesEnv[0] == '0');
        profLastPrint = std::chrono::steady_clock::now();
    }

    ~Impl()
    {
        shuttingDown.store(true, std::memory_order_release);
        queueSpaceCv.notify_all();
        destroyGlResources();
    }

    void flushLocalProducerQueue(bool notifyWaiters = false)
    {
        if (t_glLocalQueue.ownerId != instanceId)
        {
            t_glLocalQueue.cmds.clear();
            t_glLocalQueue.uploadBytes.clear();
            t_glLocalQueue.ownerId = instanceId;
            return;
        }
        if (t_glLocalQueue.cmds.empty())
            return;

        std::unique_lock<std::mutex> lock(queueMutex);
        waitForQueueSpace(lock);
        const uint32_t baseOff = static_cast<uint32_t>(pendingUploadBytes.size());
        if (!t_glLocalQueue.uploadBytes.empty())
        {
            pendingUploadBytes.insert(pendingUploadBytes.end(),
                                      t_glLocalQueue.uploadBytes.begin(),
                                      t_glLocalQueue.uploadBytes.end());
        }
        pendingCmds.reserve(pendingCmds.size() + t_glLocalQueue.cmds.size());
        for (GlCmd &c : t_glLocalQueue.cmds)
        {
            if (c.type == GlCmdType::UploadImage)
                c.uploadOffset += baseOff;
            pendingCmds.push_back(std::move(c));
        }
        t_glLocalQueue.cmds.clear();
        t_glLocalQueue.uploadBytes.clear();
        if (notifyWaiters)
            queueSpaceCv.notify_all();
    }

    void enqueueLocalCmd(GlCmd &&cmd, bool forceFlush = false)
    {
        if (t_glLocalQueue.ownerId != instanceId)
        {
            t_glLocalQueue.cmds.clear();
            t_glLocalQueue.uploadBytes.clear();
            t_glLocalQueue.ownerId = instanceId;
        }
        t_glLocalQueue.cmds.push_back(std::move(cmd));
        if (forceFlush ||
            t_glLocalQueue.cmds.size() >= kLocalChunkThreshold ||
            t_glLocalQueue.uploadBytes.size() >= kLocalUploadThreshold)
        {
            flushLocalProducerQueue();
        }
    }

    void waitForQueueSpace(std::unique_lock<std::mutex> &lock)
    {
        // Only pace GameThread once Present() has run at least once (avoids stalling early boot before InitWindow)
        if (!hasPresentedOnce.load(std::memory_order_acquire))
            return;
        static std::atomic<bool> s_loggedCap{false};
        if (pendingCmds.size() > kMaxPendingCmds && !s_loggedCap.exchange(true, std::memory_order_relaxed))
        {
            std::cout << "[gs:gl] queue backpressure engaged (>=" << kMaxPendingCmds << " cmds)" << std::endl;
        }
        while (pendingCmds.size() > kMaxPendingCmds && !shuttingDown.load(std::memory_order_acquire))
        {
            queueSpaceCv.wait_for(lock, std::chrono::milliseconds(16));
        }
    }

    void invalidateSelfScratch()
    {
        selfScratchValid = false;
        selfScratchFbpBlocks = 0xFFFFFFFFu;
        selfDirtyRect.clear();
    }

    void destroyGlResources()
    {
        if (!glReady)
            return;
        for (auto &kv : fbos)
        {
            if (kv.second.fbo) glDeleteFramebuffers(1, &kv.second.fbo);
            if (kv.second.colorTex) glDeleteTextures(1, &kv.second.colorTex);
        }
        fbos.clear();
        for (auto &kv : depthRbos)
        {
            if (kv.second) glDeleteRenderbuffers(1, &kv.second);
        }
        depthRbos.clear();
        for (auto &kv : texCache)
        {
            if (kv.second.tex) glDeleteTextures(1, &kv.second.tex);
        }
        texCache.clear();
        if (selfScratchTex) glDeleteTextures(1, &selfScratchTex);
        if (whiteTex) glDeleteTextures(1, &whiteTex);
        if (vbo) glDeleteBuffers(1, &vbo);
        if (vao) glDeleteVertexArrays(1, &vao);
        if (program) glDeleteProgram(program);
        selfScratchTex = whiteTex = vbo = vao = program = 0u;
        selfScratchW = selfScratchH = 0u;
        vboCapacityVertices = 0u;
        vboRingVertexCursor = 0u;
        presentedTexId = 0u;
        glShadow.reset();
        texSamplerCache.clear();
        invalidateSelfScratch();
        glReady = false;
    }

    bool ensureGlInitialized()
    {
        if (glInitAttempted)
            return glReady;
        glInitAttempted = true;

        if (!glCreateShader || !glGenFramebuffers || !glGenVertexArrays)
        {
            std::cerr << "[gs:gl] OpenGL 3.3 entry points not loaded yet!" << std::endl;
            glInitAttempted = false;
            return false;
        }

        program = linkProgram(kVertexShaderSrc, kFragmentShaderSrc);
        if (!program)
            return false;

        locFboSize = glGetUniformLocation(program, "u_fboSize");
        locTex = glGetUniformLocation(program, "u_tex");
        locTme = glGetUniformLocation(program, "u_tme");
        locFst = glGetUniformLocation(program, "u_fst");
        locTfx = glGetUniformLocation(program, "u_tfx");
        locTcc = glGetUniformLocation(program, "u_tcc");
        locLinear = glGetUniformLocation(program, "u_linear");
        locTexSize = glGetUniformLocation(program, "u_texSize");
        locTexAllocSize = glGetUniformLocation(program, "u_texAllocSize");
        locWrapMode = glGetUniformLocation(program, "u_wrapMode");
        locClampRegion = glGetUniformLocation(program, "u_clampRegion");
        locAte = glGetUniformLocation(program, "u_ate");
        locAtst = glGetUniformLocation(program, "u_atst");
        locAref = glGetUniformLocation(program, "u_aref");
        locFge = glGetUniformLocation(program, "u_fge");
        locFogColor = glGetUniformLocation(program, "u_fogColor");
        locFba = glGetUniformLocation(program, "u_fba");
        locIsCt24 = glGetUniformLocation(program, "u_isCt24");

        glGenVertexArrays(1, &vao);
        glGenBuffers(1, &vbo);
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        vboCapacityVertices = kDefaultVboRingVertices;
        vboRingVertexCursor = 0u;
        glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vboCapacityVertices * sizeof(GlVertex)), nullptr, GL_STREAM_DRAW);

        const GLsizei stride = static_cast<GLsizei>(sizeof(GlVertex));
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void *>(offsetof(GlVertex, x)));
        glEnableVertexAttribArray(1);
        glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void *>(offsetof(GlVertex, r)));
        glEnableVertexAttribArray(2);
        glVertexAttribPointer(2, 3, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void *>(offsetof(GlVertex, u)));
        glEnableVertexAttribArray(3);
        glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<const void *>(offsetof(GlVertex, fog)));

        glGenTextures(1, &whiteTex);
        glBindTexture(GL_TEXTURE_2D, whiteTex);
        const uint32_t whitePixel = 0xFFFFFFFFu;
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &whitePixel);

        const char *glVer = reinterpret_cast<const char *>(glGetString(GL_VERSION));
        const char *glRen = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
        std::cout << "[gs:gl] GSGlBackend initialized (OpenGL "
                  << (glVer ? glVer : "unknown")
                  << " | " << (glRen ? glRen : "unknown")
                  << " | present=" << (dumpFrames ? "readback" : "zero-copy") << ")" << std::endl;

        glReady = true;
        return true;
    }

    FboEntry &getOrCreateFbo(uint32_t fbp, uint32_t fbw, uint8_t fpsm)
    {
        const uint32_t effFbw = std::max<uint32_t>(fbw, 1u);
        const bool is16 = is16BitColorPsm(fpsm);
        FboKey key{fbp, effFbw, is16};
        auto it = fbos.find(key);
        if (it != fbos.end())
            return it->second;

        FboEntry entry{};
        entry.fbp = fbp;
        entry.fbpBlocks = GSInternal::framePageBaseToBlock(fbp);
        entry.fbw = effFbw;
        entry.is16Bit = is16;
        entry.width = effFbw * 64u;
        entry.height = kDefaultFboHeight;
        entry.pages = PageMask512::fromRect(is16 ? GS_PSM_CT16 : GS_PSM_CT32,
                                            entry.fbpBlocks, effFbw, 0u, 0u,
                                            entry.width - 1u, entry.height - 1u);

        glGenTextures(1, &entry.colorTex);
        glBindTexture(GL_TEXTURE_2D, entry.colorTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
                     static_cast<GLsizei>(entry.width), static_cast<GLsizei>(entry.height),
                     0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);

        glGenFramebuffers(1, &entry.fbo);
        glBindFramebuffer(GL_FRAMEBUFFER, entry.fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, entry.colorTex, 0);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glShadow.boundDrawFbo = entry.fbo;
        glShadow.boundTex0 = entry.colorTex;
        glShadow.scissorEnabled = 0;
        glShadow.colorMaskValid = 1;
        glShadow.cR = glShadow.cG = glShadow.cB = glShadow.cA = GL_TRUE;
        texSamplerCache[entry.colorTex] = 0x101u; // NEAREST + CLAMP_TO_EDGE + CLAMP_TO_EDGE

        auto [insIt, _] = fbos.emplace(key, entry);
        return insIt->second;
    }

    GLuint getOrCreateDepthRbo(uint32_t zbp, uint32_t fbw, GLuint attachFbo)
    {
        const uint32_t effFbw = std::max<uint32_t>(fbw, 1u);
        DepthKey key{zbp, effFbw};
        auto it = depthRbos.find(key);
        if (it != depthRbos.end())
            return it->second;

        GLuint rbo = 0u;
        glGenRenderbuffers(1, &rbo);
        glBindRenderbuffer(GL_RENDERBUFFER, rbo);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT32F,
                              static_cast<GLsizei>(effFbw * 64u), static_cast<GLsizei>(kDefaultFboHeight));
        glBindRenderbuffer(GL_RENDERBUFFER, 0u);

        // Initialize new depth buffer to 0.0 for reverse-Z (PS2 closer = larger Z)
        glBindFramebuffer(GL_FRAMEBUFFER, attachFbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rbo);
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glClearDepth(0.0);
        glClear(GL_DEPTH_BUFFER_BIT);
        glShadow.boundDrawFbo = attachFbo;
        glShadow.scissorEnabled = 0;
        glShadow.depthMask = 1;

        depthRbos.emplace(key, rbo);
        return rbo;
    }

    void bindFboWithDepth(FboEntry &fbo, uint32_t zbp, uint32_t fbw)
    {
        if (glShadow.boundDrawFbo != fbo.fbo)
        {
            glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
            glShadow.boundDrawFbo = fbo.fbo;
        }
        const uint32_t effFbw = std::max<uint32_t>(fbw, 1u);
        if (fbo.attachedZbp != zbp || fbo.attachedZbw != effFbw)
        {
            const GLuint rbo = getOrCreateDepthRbo(zbp, effFbw, fbo.fbo);
            if (glShadow.boundDrawFbo != fbo.fbo)
            {
                glBindFramebuffer(GL_FRAMEBUFFER, fbo.fbo);
                glShadow.boundDrawFbo = fbo.fbo;
            }
            glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, rbo);
            fbo.attachedZbp = zbp;
            fbo.attachedZbw = effFbw;
        }
    }

    void markPagesUploaded(const PageMask512 &mask)
    {
        const uint64_t seq = ++opSeq;
        for (uint32_t word = 0u; word < 8u; ++word)
        {
            uint64_t bits = mask.w[word];
            while (bits != 0ull)
            {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(bits));
                pageUploadSeq[(word << 6u) | b] = seq;
                bits &= (bits - 1ull);
            }
        }
        if (selfScratchValid)
        {
            const FboKey sk{selfScratchFbpBlocks >> 5u, selfScratchFbw, selfScratchIs16Bit};
            auto it = fbos.find(sk);
            if (it == fbos.end() || it->second.pages.overlaps(mask))
                invalidateSelfScratch();
        }
    }

    bool writeVramTracked(uint32_t psm, uint8_t *vram, uint32_t bp, uint32_t bw,
                          uint32_t x, uint32_t y, uint32_t value)
    {
        bool changed = true;
        if (skipUnchangedVramWrites)
            changed = writeVramIfChangedFast(psm, vram, bp, bw, x, y, value);
        else
            writeVramFast(psm, vram, bp, bw, x, y, value);
        if (profEnabled)
        {
            ++profVramWriteAttempts;
            profVramWriteChanges += changed ? 1u : 0u;
        }
        return changed;
    }

    bool fboWasUploadedAfterDraw(const FboEntry &fbo) const
    {
        if (fbo.lastDrawSeq == 0u)
            return true;
        for (uint32_t word = 0u; word < 8u; ++word)
        {
            uint64_t bits = fbo.pages.w[word];
            while (bits != 0ull)
            {
                const uint32_t b = static_cast<uint32_t>(__builtin_ctzll(bits));
                if (pageUploadSeq[(word << 6u) | b] > fbo.lastDrawSeq)
                    return true;
                bits &= (bits - 1ull);
            }
        }
        return false;
    }

    void invalidateTexCachePages(const PageMask512 &mask)
    {
        for (auto &kv : texCache)
        {
            if (!kv.second.needsFullUpload)
                kv.second.dirtyPages.mergeIntersection(kv.second.pages, mask);
        }
    }

    void invalidateAllTexCache()
    {
        for (auto &kv : texCache)
        {
            kv.second.needsFullUpload = true;
            kv.second.dirtyPages.clear();
        }
    }

    void evictLruTexIfNeeded()
    {
        if (texCache.size() < kMaxTexCacheEntries)
            return;
        auto oldest = texCache.begin();
        for (auto it = texCache.begin(); it != texCache.end(); ++it)
        {
            if (it->second.lastUsed < oldest->second.lastUsed)
                oldest = it;
        }
        if (oldest != texCache.end())
        {
            if (oldest->second.tex)
            {
                texSamplerCache.erase(oldest->second.tex);
                if (glShadow.boundTex0 == oldest->second.tex)
                    glShadow.boundTex0 = 0xFFFFFFFFu;
                glDeleteTextures(1, &oldest->second.tex);
            }
            texCache.erase(oldest);
        }
    }

    GLuint snapshotFboToSelfScratch(const FboEntry &srcFbo, const IntRect *subRect)
    {
        if (!selfScratchTex)
            glGenTextures(1, &selfScratchTex);
        if (!glShadow.activeTex0)
        {
            glActiveTexture(GL_TEXTURE0);
            glShadow.activeTex0 = true;
        }
        glBindTexture(GL_TEXTURE_2D, selfScratchTex);
        glShadow.boundTex0 = selfScratchTex;

        const bool needRealloc = (selfScratchW != srcFbo.width || selfScratchH != srcFbo.height);
        const bool sameFbo = selfScratchValid &&
                             selfScratchFbpBlocks == srcFbo.fbpBlocks &&
                             selfScratchFbw == srcFbo.fbw &&
                             selfScratchIs16Bit == srcFbo.is16Bit;
        if (needRealloc)
        {
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
            texSamplerCache[selfScratchTex] = 0x101u; // NEAREST + CLAMP_S + CLAMP_T
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
                         static_cast<GLsizei>(srcFbo.width), static_cast<GLsizei>(srcFbo.height),
                         0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            selfScratchW = srcFbo.width;
            selfScratchH = srcFbo.height;
        }

        glBindFramebuffer(GL_READ_FRAMEBUFFER, srcFbo.fbo);
        if (!needRealloc && sameFbo && subRect && !subRect->empty())
        {
            // Partial refresh of only the dirty rect written since last snapshot (+1px safety border for bilinear!)
            // IMPORTANT: ensure GL_SCISSOR_TEST is disabled before glCopyTexSubImage2D (note: glCopyTexSubImage2D
            // does not obey scissor, and we always bind READ_FRAMEBUFFER = srcFbo.fbo).
            const int rx0 = std::clamp(subRect->x0 - 1, 0, static_cast<int>(srcFbo.width) - 1);
            const int ry0 = std::clamp(subRect->y0 - 1, 0, static_cast<int>(srcFbo.height) - 1);
            const int rx1 = std::clamp(subRect->x1 + 1, 0, static_cast<int>(srcFbo.width) - 1);
            const int ry1 = std::clamp(subRect->y1 + 1, 0, static_cast<int>(srcFbo.height) - 1);
            if (rx0 <= rx1 && ry0 <= ry1)
            {
                glCopyTexSubImage2D(GL_TEXTURE_2D, 0, rx0, ry0, rx0, ry0,
                                    static_cast<GLsizei>(rx1 - rx0 + 1),
                                    static_cast<GLsizei>(ry1 - ry0 + 1));
            }
        }
        else
        {
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0,
                                static_cast<GLsizei>(srcFbo.width), static_cast<GLsizei>(srcFbo.height));
        }

        selfScratchValid = true;
        selfScratchFbpBlocks = srcFbo.fbpBlocks;
        selfScratchFbw = srcFbo.fbw;
        selfScratchIs16Bit = srcFbo.is16Bit;
        selfDirtyRect.clear();
        ++profSelfCopies;
        return selfScratchTex;
    }

    FboEntry *findFboForTexture(const GSTex0Reg &tex0)
    {
        if (tex0.psm != GS_PSM_CT32 && tex0.psm != GS_PSM_CT24 &&
            tex0.psm != GS_PSM_CT16 && tex0.psm != GS_PSM_CT16S)
        {
            return nullptr;
        }
        const bool tex16 = is16BitColorPsm(tex0.psm);
        FboEntry *best = nullptr;
        for (auto &kv : fbos)
        {
            FboEntry &e = kv.second;
            if (e.fbpBlocks != tex0.tbp0 || e.is16Bit != tex16 || e.lastDrawSeq == 0u)
                continue;
            if (fboWasUploadedAfterDraw(e))
                continue;
            if (!best ||
                (e.fbw == tex0.tbw && best->fbw != tex0.tbw) ||
                (e.fbw == best->fbw && e.lastDrawSeq > best->lastDrawSeq))
            {
                best = &e;
            }
        }
        return best;
    }

    ResolvedTex acquireTexture(const GSPrimitiveBatch &batch,
                               uint32_t currentDrawFbpBlocks,
                               uint32_t currentDrawFbw,
                               bool currentDrawIs16Bit)
    {
        const GSDrawState &st = batch.state;
        const GSTex0Reg &tex0 = st.context.tex0;
        const GSTexaReg &texa = st.texa;

        // 1. Check FBO-as-texture first (keeps THAW render-to-texture bloom/blur/menu 100% on GPU!)
        if (FboEntry *srcFbo = findFboForTexture(tex0))
        {
            ResolvedTex rt{};
            rt.allocW = static_cast<uint16_t>(srcFbo->width);
            rt.allocH = static_cast<uint16_t>(srcFbo->height);
            rt.isFboTex = true;

            const bool isSelf = (srcFbo->fbpBlocks == currentDrawFbpBlocks &&
                                 srcFbo->fbw == currentDrawFbw &&
                                 srcFbo->is16Bit == currentDrawIs16Bit);
            if (isSelf)
            {
                rt.isSelfFeedback = true;
                const bool scratchMatches = selfScratchValid &&
                                            selfScratchFbpBlocks == srcFbo->fbpBlocks &&
                                            selfScratchFbw == srcFbo->fbw &&
                                            selfScratchIs16Bit == srcFbo->is16Bit;
                const IntRect srcRect = computePrimitiveTexRect(batch, srcFbo->width, srcFbo->height);
                const IntRect dstRect = computePrimitiveDstRect(batch, srcFbo->width, srcFbo->height);
                if (scratchMatches && !selfDirtyRect.overlaps(srcRect))
                {
                    // Disjoint self-feedback strip: reuse selfScratchTex WITHOUT flushing or copying!
                    rt.texId = selfScratchTex;
                    ++profSelfReuses;
                }
                else
                {
                    // Flush pending draws into srcFbo, then update selfScratchTex (full copy on first
                    // snapshot of a self-feedback pass, partial copy otherwise with +1px border).
                    flushDrawBatch();
                    const IntRect prevDirty = selfDirtyRect;
                    rt.texId = snapshotFboToSelfScratch(*srcFbo, scratchMatches ? &prevDirty : nullptr);
                }
                (void)dstRect;
            }
            else
            {
                if (hasPendingBatch &&
                    GSInternal::framePageBaseToBlock(currentDrawKey.fbp) == srcFbo->fbpBlocks &&
                    is16BitColorPsm(currentDrawKey.fpsm) == srcFbo->is16Bit)
                {
                    flushDrawBatch();
                }
                rt.texId = srcFbo->colorTex;
            }
            ++profFboTexBinds;
            return rt;
        }

        // 2. VRAM texture decode cache (keyed by content hash of active CLUT slice)
        const uint32_t w = std::max<uint32_t>(1u, st.textureWidth);
        const uint32_t h = std::max<uint32_t>(1u, st.textureHeight);
        const bool fourBit = isFourBitIndexedPsm(tex0.psm);
        const bool eightBit = isEightBitIndexedPsm(tex0.psm);
        const bool indexed = fourBit || eightBit;
        const uint32_t texaPacked = static_cast<uint32_t>(texa.ta0) |
                                    (static_cast<uint32_t>(texa.ta1) << 8u) |
                                    (static_cast<uint32_t>(texa.aem ? 1u : 0u) << 16u);

        TexCacheKey key{};
        key.tbp0 = tex0.tbp0;
        key.tbw = tex0.tbw;
        key.psm = tex0.psm;
        key.texW = static_cast<uint16_t>(w);
        key.texH = static_cast<uint16_t>(h);
        key.cpsm = indexed ? tex0.cpsm : 0u;
        key.csm = indexed ? tex0.csm : 0u;
        key.csa = indexed ? tex0.csa : 0u;
        key.texaPacked = texaPacked;
        key.clutHash = indexed ? hashActiveClutSlice(replayClut, tex0.cpsm, tex0.csm, tex0.csa, tex0.psm) : 0ull;

        auto it = texCache.find(key);
        if (it != texCache.end() && !it->second.needsFullUpload && it->second.dirtyPages.empty())
        {
            it->second.lastUsed = ++texUseCounter;
            ++profTexHits;
            return ResolvedTex{it->second.tex, static_cast<uint16_t>(w), static_cast<uint16_t>(h), false, false};
        }

        if (it == texCache.end())
            ++profTexMisses;
        else
            ++profTexDirtyReloads;

        const auto decodeStart = profEnabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

        const uint8_t *vram = replayVram.data();
        const uint32_t tbw = std::max<uint32_t>(tex0.tbw, 1u);
        std::array<uint32_t, 256> decodedClut{};
        if (indexed)
        {
            const uint32_t count = fourBit ? 16u : 256u;
            for (uint32_t ci = 0u; ci < count; ++ci)
            {
                decodedClut[ci] = decodeClutEntry(replayClut, texa, static_cast<uint8_t>(ci),
                                                  tex0.cpsm, tex0.csm, tex0.csa, tex0.psm);
            }
        }

        GLuint glTex = 0u;
        const bool canPartialUpdate = (it != texCache.end() &&
                                       it->second.tex != 0u &&
                                       it->second.w == w &&
                                       it->second.h == h &&
                                       !it->second.needsFullUpload &&
                                       !it->second.dirtyPages.empty());

        if (canPartialUpdate)
        {
            // Compute tight texel bounding box of ONLY the dirty pages in this texture!
            uint32_t pageW = 64u, pageH = 32u;
            getPageExtentForPsm(tex0.psm, pageW, pageH);
            const uint32_t basePage = tex0.tbp0 >> 5u;
            const bool subPageOffset = (tex0.tbp0 & 31u) != 0u;
            const uint32_t rowStride = std::max<uint32_t>(1u, (tbw * 64u) / pageW);
            const uint32_t numCols = (w + pageW - 1u) / pageW;
            const uint32_t numRows = (h + pageH - 1u) / pageH;

            uint32_t ux0 = w, uy0 = h, ux1 = 0u, uy1 = 0u;
            const PageMask512 &dp = it->second.dirtyPages;
            for (uint32_t r = 0u; r < numRows; ++r)
            {
                const uint32_t rowBase = basePage + r * rowStride;
                for (uint32_t c = 0u; c < numCols; ++c)
                {
                    const uint32_t p = rowBase + c;
                    if (dp.hasPage(p) || (subPageOffset && dp.hasPage(p + 1u)))
                    {
                        const uint32_t px0 = c * pageW;
                        const uint32_t py0 = r * pageH;
                        const uint32_t px1 = std::min<uint32_t>(w - 1u, px0 + pageW - 1u);
                        const uint32_t py1 = std::min<uint32_t>(h - 1u, py0 + pageH - 1u);
                        if (px0 < ux0) ux0 = px0;
                        if (py0 < uy0) uy0 = py0;
                        if (px1 > ux1) ux1 = px1;
                        if (py1 > uy1) uy1 = py1;
                    }
                }
            }

            glTex = it->second.tex;
            if (ux0 <= ux1 && uy0 <= uy1)
            {
                const uint32_t decW = ux1 - ux0 + 1u;
                const uint32_t decH = uy1 - uy0 + 1u;
                texDecodeScratch.resize(static_cast<size_t>(decW) * static_cast<size_t>(decH));
                decodeTexSubRectFast(tex0.psm, vram, tex0.tbp0, tbw, ux0, uy0, decW, decH,
                                     texa, decodedClut.data(), texDecodeScratch.data());
                if (profEnabled)
                {
                    const auto decodeEnd = std::chrono::steady_clock::now();
                    profTexDecodeNs += static_cast<uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(decodeEnd - decodeStart).count());
                }
                if (!glShadow.activeTex0)
                {
                    glActiveTexture(GL_TEXTURE0);
                    glShadow.activeTex0 = true;
                }
                glBindTexture(GL_TEXTURE_2D, glTex);
                glShadow.boundTex0 = glTex;
                glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
                glTexSubImage2D(GL_TEXTURE_2D, 0,
                                static_cast<GLint>(ux0), static_cast<GLint>(uy0),
                                static_cast<GLsizei>(decW), static_cast<GLsizei>(decH),
                                GL_RGBA, GL_UNSIGNED_BYTE, texDecodeScratch.data());
                ++profTexUploads;
            }
            it->second.dirtyPages.clear();
            it->second.lastUsed = ++texUseCounter;
            return ResolvedTex{glTex, static_cast<uint16_t>(w), static_cast<uint16_t>(h), false, false};
        }

        // Full texture decode (first creation, resize, or Reset)
        texDecodeScratch.resize(static_cast<size_t>(w) * static_cast<size_t>(h));
        decodeTexSubRectFast(tex0.psm, vram, tex0.tbp0, tbw, 0u, 0u, w, h,
                             texa, decodedClut.data(), texDecodeScratch.data());
        if (profEnabled)
        {
            const auto decodeEnd = std::chrono::steady_clock::now();
            profTexDecodeNs += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(decodeEnd - decodeStart).count());
        }

        if (it != texCache.end() && it->second.tex != 0u && it->second.w == w && it->second.h == h)
        {
            glTex = it->second.tex;
            if (!glShadow.activeTex0)
            {
                glActiveTexture(GL_TEXTURE0);
                glShadow.activeTex0 = true;
            }
            glBindTexture(GL_TEXTURE_2D, glTex);
            glShadow.boundTex0 = glTex;
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0,
                            static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                            GL_RGBA, GL_UNSIGNED_BYTE, texDecodeScratch.data());
            it->second.needsFullUpload = false;
            it->second.dirtyPages.clear();
            it->second.lastUsed = ++texUseCounter;
        }
        else
        {
            if (it != texCache.end())
            {
                if (it->second.tex)
                {
                    texSamplerCache.erase(it->second.tex);
                    if (glShadow.boundTex0 == it->second.tex)
                        glShadow.boundTex0 = 0xFFFFFFFFu;
                    glDeleteTextures(1, &it->second.tex);
                }
                texCache.erase(it);
            }
            evictLruTexIfNeeded();

            glGenTextures(1, &glTex);
            if (!glShadow.activeTex0)
            {
                glActiveTexture(GL_TEXTURE0);
                glShadow.activeTex0 = true;
            }
            glBindTexture(GL_TEXTURE_2D, glTex);
            glShadow.boundTex0 = glTex;
            glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_REPEAT);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_REPEAT);
            texSamplerCache[glTex] = 0x100u; // NEAREST + REPEAT + REPEAT
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8,
                         static_cast<GLsizei>(w), static_cast<GLsizei>(h),
                         0, GL_RGBA, GL_UNSIGNED_BYTE, texDecodeScratch.data());

            TexCacheEntry entry{};
            entry.tex = glTex;
            entry.w = w;
            entry.h = h;
            entry.pages = PageMask512::fromRect(tex0.psm, tex0.tbp0, tbw, 0u, 0u, w - 1u, h - 1u);
            entry.dirtyPages.clear();
            entry.lastUsed = ++texUseCounter;
            entry.needsFullUpload = false;
            texCache.emplace(key, entry);
        }

        ++profTexUploads;
        return ResolvedTex{glTex, static_cast<uint16_t>(w), static_cast<uint16_t>(h), false, false};
    }

    void flushDrawBatch()
    {
        if (!hasPendingBatch || batchVertices.empty())
        {
            hasPendingBatch = false;
            batchVertices.clear();
            return;
        }

        const GlDrawKey &k = currentDrawKey;
        FboEntry &fbo = getOrCreateFbo(k.fbp, k.fbw, k.fpsm);
        bindFboWithDepth(fbo, k.zbp, k.fbw);
        fbo.dirty = true;
        fbo.lastDrawSeq = ++opSeq;

        const GLsizei vpW = static_cast<GLsizei>(fbo.width);
        const GLsizei vpH = static_cast<GLsizei>(fbo.height);
        if (glShadow.vpW != vpW || glShadow.vpH != vpH)
        {
            glViewport(0, 0, vpW, vpH);
            glShadow.vpW = vpW;
            glShadow.vpH = vpH;
        }

        const int scX = static_cast<int>(k.scX0);
        const int scY = static_cast<int>(k.scY0);
        const int scW = std::max(0, static_cast<int>(k.scX1) - scX + 1);
        const int scH = std::max(0, static_cast<int>(k.scY1) - scY + 1);
        if (scW == 0 || scH == 0)
        {
            hasPendingBatch = false;
            currentBatchIsSelfFeedback = false;
            batchVertices.clear();
            return;
        }
        if (glShadow.scissorEnabled != 1)
        {
            glEnable(GL_SCISSOR_TEST);
            glShadow.scissorEnabled = 1;
        }
        if (glShadow.scX != scX || glShadow.scY != scY || glShadow.scW != scW || glShadow.scH != scH)
        {
            glScissor(scX, scY, scW, scH);
            glShadow.scX = scX; glShadow.scY = scY; glShadow.scW = scW; glShadow.scH = scH;
        }

        // Depth test (reverse-Z: PS2 closer = larger Z)
        const uint32_t ztst = static_cast<uint32_t>((k.test >> 17u) & 3u);
        const bool zte = ((k.test >> 16u) & 1u) != 0u;
        const bool zWriteBase = !k.zmask;
        GLenum dfunc = GL_ALWAYS;
        if (zte)
        {
            switch (ztst)
            {
            case 0u: dfunc = GL_NEVER; break;
            case 1u: dfunc = GL_ALWAYS; break;
            case 2u: dfunc = GL_GEQUAL; break;
            case 3u: dfunc = GL_GREATER; break;
            default: dfunc = GL_ALWAYS; break;
            }
        }

        // Color write mask from FBMSK + CT24 alpha lock
        const GLboolean maskR = ((k.fbmsk & 0x000000FFu) != 0x000000FFu) ? GL_TRUE : GL_FALSE;
        const GLboolean maskG = ((k.fbmsk & 0x0000FF00u) != 0x0000FF00u) ? GL_TRUE : GL_FALSE;
        const GLboolean maskB = ((k.fbmsk & 0x00FF0000u) != 0x00FF0000u) ? GL_TRUE : GL_FALSE;
        const GLboolean maskA = ((k.fpsm != GS_PSM_CT24) && ((k.fbmsk & 0xFF000000u) != 0xFF000000u)) ? GL_TRUE : GL_FALSE;
        const bool anyColorWrite = (maskR || maskG || maskB || maskA);

        if (k.abe)
        {
            GLenum eqRgb = GL_FUNC_ADD, srcRgb = GL_ONE, dstRgb = GL_ZERO;
            float fixAlpha = 1.0f;
            mapPs2AlphaBlend(k.alpha, eqRgb, srcRgb, dstRgb, fixAlpha);
            if (glShadow.blendEnabled != 1)
            {
                glEnable(GL_BLEND);
                glShadow.blendEnabled = 1;
            }
            if (glShadow.blendEqRgb != eqRgb)
            {
                glBlendEquationSeparate(eqRgb, GL_FUNC_ADD);
                glShadow.blendEqRgb = eqRgb;
            }
            if (glShadow.blendSrcRgb != srcRgb || glShadow.blendDstRgb != dstRgb)
            {
                glBlendFuncSeparate(srcRgb, dstRgb, GL_ONE, GL_ZERO);
                glShadow.blendSrcRgb = srcRgb;
                glShadow.blendDstRgb = dstRgb;
            }
            if (glShadow.blendFixAlpha != fixAlpha)
            {
                glBlendColor(fixAlpha, fixAlpha, fixAlpha, fixAlpha);
                glShadow.blendFixAlpha = fixAlpha;
            }
        }
        else if (glShadow.blendEnabled != 0)
        {
            glDisable(GL_BLEND);
            glShadow.blendEnabled = 0;
        }

        if (!glShadow.cullDisabled)
        {
            glDisable(GL_CULL_FACE);
            glShadow.cullDisabled = true;
        }

        if (!glShadow.programBound)
        {
            glUseProgram(program);
            glShadow.programBound = true;
        }
        if (!glShadow.texUnitSet)
        {
            glUniform1i(locTex, 0);
            glShadow.texUnitSet = true;
        }

        const float fboWf = static_cast<float>(fbo.width);
        const float fboHf = static_cast<float>(fbo.height);
        const int tmeI = k.tme ? 1 : 0;
        const int fstI = k.fst ? 1 : 0;
        const int tfxI = static_cast<int>(k.tfx);
        const int tccI = static_cast<int>(k.tcc);
        const int linI = k.linearFilter ? 1 : 0;
        const float texWf = static_cast<float>(k.texW);
        const float texHf = static_cast<float>(k.texH);
        const float texAllocWf = static_cast<float>(k.texAllocW);
        const float texAllocHf = static_cast<float>(k.texAllocH);
        const int wms = static_cast<int>(k.clamp & 3u);
        const int wmt = static_cast<int>((k.clamp >> 2u) & 3u);
        const int minU = static_cast<int>((k.clamp >> 4u) & 0x3FFu);
        const int maxU = static_cast<int>((k.clamp >> 14u) & 0x3FFu);
        const int minV = static_cast<int>((k.clamp >> 24u) & 0x3FFu);
        const int maxV = static_cast<int>((k.clamp >> 34u) & 0x3FFu);
        const int ate = static_cast<int>(k.test & 1ull);
        const int atst = static_cast<int>((k.test >> 1u) & 7u);
        const float aref = static_cast<float>((k.test >> 4u) & 0xFFu) / 255.0f;
        const int afail = static_cast<int>((k.test >> 12u) & 3u);
        const int fgeI = k.fge ? 1 : 0;
        const float fogRf = k.fogR / 255.0f;
        const float fogGf = k.fogG / 255.0f;
        const float fogBf = k.fogB / 255.0f;
        const int fbaI = k.fba ? 1 : 0;
        const int isCt24I = (k.fpsm == GS_PSM_CT24) ? 1 : 0;

        if (!glShadow.uniformsValid || glShadow.uFboW != fboWf || glShadow.uFboH != fboHf)
        {
            glUniform2f(locFboSize, fboWf, fboHf);
            glShadow.uFboW = fboWf; glShadow.uFboH = fboHf;
        }
        if (!glShadow.uniformsValid || glShadow.uTme != tmeI) { glUniform1i(locTme, tmeI); glShadow.uTme = tmeI; }
        if (!glShadow.uniformsValid || glShadow.uFst != fstI) { glUniform1i(locFst, fstI); glShadow.uFst = fstI; }
        if (!glShadow.uniformsValid || glShadow.uTfx != tfxI) { glUniform1i(locTfx, tfxI); glShadow.uTfx = tfxI; }
        if (!glShadow.uniformsValid || glShadow.uTcc != tccI) { glUniform1i(locTcc, tccI); glShadow.uTcc = tccI; }
        if (!glShadow.uniformsValid || glShadow.uLinear != linI) { glUniform1i(locLinear, linI); glShadow.uLinear = linI; }
        if (!glShadow.uniformsValid || glShadow.uTexW != texWf || glShadow.uTexH != texHf)
        {
            glUniform2f(locTexSize, texWf, texHf);
            glShadow.uTexW = texWf; glShadow.uTexH = texHf;
        }
        if (!glShadow.uniformsValid || glShadow.uTexAllocW != texAllocWf || glShadow.uTexAllocH != texAllocHf)
        {
            glUniform2f(locTexAllocSize, texAllocWf, texAllocHf);
            glShadow.uTexAllocW = texAllocWf; glShadow.uTexAllocH = texAllocHf;
        }
        if (!glShadow.uniformsValid || glShadow.uWms != wms || glShadow.uWmt != wmt)
        {
            glUniform2i(locWrapMode, wms, wmt);
            glShadow.uWms = wms; glShadow.uWmt = wmt;
        }
        if (!glShadow.uniformsValid || glShadow.uMinU != minU || glShadow.uMaxU != maxU ||
            glShadow.uMinV != minV || glShadow.uMaxV != maxV)
        {
            glUniform4i(locClampRegion, minU, maxU, minV, maxV);
            glShadow.uMinU = minU; glShadow.uMaxU = maxU; glShadow.uMinV = minV; glShadow.uMaxV = maxV;
        }
        if (!glShadow.uniformsValid || glShadow.uAtst != atst) { glUniform1i(locAtst, atst); glShadow.uAtst = atst; }
        if (!glShadow.uniformsValid || glShadow.uAref != aref) { glUniform1f(locAref, aref); glShadow.uAref = aref; }
        if (!glShadow.uniformsValid || glShadow.uFge != fgeI) { glUniform1i(locFge, fgeI); glShadow.uFge = fgeI; }
        if (!glShadow.uniformsValid || glShadow.uFogR != fogRf || glShadow.uFogG != fogGf || glShadow.uFogB != fogBf)
        {
            glUniform3f(locFogColor, fogRf, fogGf, fogBf);
            glShadow.uFogR = fogRf; glShadow.uFogG = fogGf; glShadow.uFogB = fogBf;
        }
        if (!glShadow.uniformsValid || glShadow.uFba != fbaI) { glUniform1i(locFba, fbaI); glShadow.uFba = fbaI; }
        if (!glShadow.uniformsValid || glShadow.uIsCt24 != isCt24I) { glUniform1i(locIsCt24, isCt24I); glShadow.uIsCt24 = isCt24I; }
        glShadow.uniformsValid = true;

        if (!glShadow.activeTex0)
        {
            glActiveTexture(GL_TEXTURE0);
            glShadow.activeTex0 = true;
        }
        const GLuint bindTex = (k.tme && k.texId != 0u) ? k.texId : whiteTex;
        if (glShadow.boundTex0 != bindTex)
        {
            glBindTexture(GL_TEXTURE_2D, bindTex);
            glShadow.boundTex0 = bindTex;
        }
        if (k.tme && k.texId != 0u)
        {
            const bool fboSizeMismatch = (k.texAllocW != k.texW || k.texAllocH != k.texH);
            const bool clampS = (wms == 1 || fboSizeMismatch);
            const bool clampT = (wmt == 1 || fboSizeMismatch);
            const uint32_t packedParams = 0x100u |
                                          (k.linearFilter ? 1u : 0u) |
                                          (clampS ? 2u : 0u) |
                                          (clampT ? 4u : 0u);
            auto spIt = texSamplerCache.find(bindTex);
            if (spIt == texSamplerCache.end() || spIt->second != packedParams)
            {
                const GLint filt = k.linearFilter ? GL_LINEAR : GL_NEAREST;
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, clampS ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, clampT ? GL_CLAMP_TO_EDGE : GL_REPEAT);
                texSamplerCache[bindTex] = packedParams;
            }
        }

        if (!glShadow.vaoBound)
        {
            glBindVertexArray(vao);
            glShadow.vaoBound = true;
        }
        if (!glShadow.vboBound)
        {
            glBindBuffer(GL_ARRAY_BUFFER, vbo);
            glShadow.vboBound = true;
        }

        // Persistent 8 MB ring VBO: append via unsynchronized glMapBufferRange (avoids Mesa/radeonsi
        // glBufferSubData busy-VBO stalls), orphan via glBufferData(..., nullptr, GL_STREAM_DRAW) ONLY on wrap!
        const size_t vertCountSz = batchVertices.size();
        const size_t bytesNeeded = vertCountSz * sizeof(GlVertex);
        if (vertCountSz > vboCapacityVertices)
        {
            vboCapacityVertices = std::max(vertCountSz, vboCapacityVertices * 2u);
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vboCapacityVertices * sizeof(GlVertex)), nullptr, GL_STREAM_DRAW);
            vboRingVertexCursor = 0u;
        }
        else if (vboRingVertexCursor + vertCountSz > vboCapacityVertices)
        {
            glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(vboCapacityVertices * sizeof(GlVertex)), nullptr, GL_STREAM_DRAW);
            vboRingVertexCursor = 0u;
        }
        const GLint firstVertex = static_cast<GLint>(vboRingVertexCursor);
        const GLintptr byteOffset = static_cast<GLintptr>(vboRingVertexCursor * sizeof(GlVertex));
        void *mapped = glMapBufferRange(GL_ARRAY_BUFFER,
                                        byteOffset,
                                        static_cast<GLsizeiptr>(bytesNeeded),
                                        GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
        if (mapped)
        {
            std::memcpy(mapped, batchVertices.data(), bytesNeeded);
            glUnmapBuffer(GL_ARRAY_BUFFER);
        }
        else
        {
            glBufferSubData(GL_ARRAY_BUFFER,
                            byteOffset,
                            static_cast<GLsizeiptr>(bytesNeeded),
                            batchVertices.data());
        }
        vboRingVertexCursor += vertCountSz;
        const GLsizei vertCount = static_cast<GLsizei>(vertCountSz);

        auto issuePass = [&](bool enableAte, GLboolean cR, GLboolean cG, GLboolean cB, GLboolean cA, bool writeZ) {
            if (!cR && !cG && !cB && !cA && !writeZ)
                return;
            const int ateI = enableAte ? 1 : 0;
            if (glShadow.uAte != ateI)
            {
                glUniform1i(locAte, ateI);
                glShadow.uAte = ateI;
            }
            if (!glShadow.colorMaskValid || glShadow.cR != cR || glShadow.cG != cG || glShadow.cB != cB || glShadow.cA != cA)
            {
                glColorMask(cR, cG, cB, cA);
                glShadow.colorMaskValid = 1;
                glShadow.cR = cR; glShadow.cG = cG; glShadow.cB = cB; glShadow.cA = cA;
            }
            if (!zte && !writeZ)
            {
                if (glShadow.depthEnabled != 0) { glDisable(GL_DEPTH_TEST); glShadow.depthEnabled = 0; }
                if (glShadow.depthMask != 0) { glDepthMask(GL_FALSE); glShadow.depthMask = 0; }
            }
            else
            {
                if (glShadow.depthEnabled != 1) { glEnable(GL_DEPTH_TEST); glShadow.depthEnabled = 1; }
                if (glShadow.depthFunc != dfunc) { glDepthFunc(dfunc); glShadow.depthFunc = dfunc; }
                const int dm = writeZ ? 1 : 0;
                if (glShadow.depthMask != dm) { glDepthMask(writeZ ? GL_TRUE : GL_FALSE); glShadow.depthMask = dm; }
            }
            glDrawArrays(k.mode, firstVertex, vertCount);
            ++profDraws;
        };

        if (ate == 0 || atst == 1)
        {
            issuePass(false, maskR, maskG, maskB, maskA, zWriteBase);
        }
        else if (atst == 0)
        {
            if (afail == 1)
                issuePass(false, maskR, maskG, maskB, maskA, false);
            else if (afail == 2)
                issuePass(false, GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE, zWriteBase);
            else if (afail == 3)
                issuePass(false, maskR, maskG, maskB, (k.fpsm == GS_PSM_CT32) ? GL_FALSE : maskA, false);
        }
        else if (afail == 0)
        {
            issuePass(true, maskR, maskG, maskB, maskA, zWriteBase);
        }
        else if (afail == 1)
        {
            if (!zWriteBase)
            {
                issuePass(false, maskR, maskG, maskB, maskA, false);
            }
            else
            {
                if (anyColorWrite)
                    issuePass(false, maskR, maskG, maskB, maskA, false);
                issuePass(true, GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE, true);
            }
        }
        else if (afail == 2)
        {
            if (!zWriteBase)
            {
                issuePass(true, maskR, maskG, maskB, maskA, false);
            }
            else
            {
                if (anyColorWrite)
                    issuePass(true, maskR, maskG, maskB, maskA, false);
                issuePass(false, GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE, true);
            }
        }
        else
        {
            if (k.fpsm != GS_PSM_CT32)
            {
                if (!zWriteBase)
                {
                    issuePass(false, maskR, maskG, maskB, maskA, false);
                }
                else
                {
                    if (anyColorWrite)
                        issuePass(false, maskR, maskG, maskB, maskA, false);
                    issuePass(true, GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE, true);
                }
            }
            else
            {
                if (maskR || maskG || maskB)
                    issuePass(false, maskR, maskG, maskB, GL_FALSE, false);
                if (maskA || zWriteBase)
                    issuePass(true, GL_FALSE, GL_FALSE, GL_FALSE, maskA, zWriteBase);
            }
        }

        hasPendingBatch = false;
        currentBatchIsSelfFeedback = false;
        batchVertices.clear();
    }

    void replayLoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
    {
        const bool fourBit = isFourBitIndexedPsm(tex0.psm);
        const bool eightBit = isEightBitIndexedPsm(tex0.psm);
        if (!fourBit && !eightBit)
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
            replayClutCbp[0] = tex0.cbp;
            break;
        case 3u:
            replayClutCbp[1] = tex0.cbp;
            break;
        case 4u:
            if (replayClutCbp[0] == tex0.cbp)
                return;
            replayClutCbp[0] = tex0.cbp;
            break;
        case 5u:
            if (replayClutCbp[1] == tex0.cbp)
                return;
            replayClutCbp[1] = tex0.cbp;
            break;
        default:
            return;
        }

        const bool sixteenBit = (tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S);
        const bool thirtyTwoBit = (tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24);
        if (!sixteenBit && !thirtyTwoBit)
            return;

        const uint32_t entryCount = fourBit ? 16u : 256u;
        const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
        const uint32_t destBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;
        const bool loadCsm1Suffix = (tex0.csm == 0u && thirtyTwoBit && !fourBit);
        const uint32_t firstEntry = loadCsm1Suffix ? destBase : 0u;

        const uint8_t *vram = replayVram.data();
        for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
        {
            uint32_t sx = 0u, sy = 0u, sw = 1u;
            if (tex0.csm == 0u)
            {
                const uint32_t srcIdx = swizzleClutIndexCSM1(entry);
                sx = srcIdx & 0x0Fu;
                sy = srcIdx >> 4u;
            }
            else
            {
                sw = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
                sx = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
                sy = static_cast<uint32_t>(texclut.cov);
            }

            const uint32_t raw = readVramFast(tex0.cpsm, vram, tex0.cbp, sw, sx, sy);
            const uint32_t dst = (loadCsm1Suffix ? entry : destBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
            if (sixteenBit)
            {
                replayClut[dst] = static_cast<uint16_t>(raw);
            }
            else
            {
                replayClut[dst] = static_cast<uint16_t>(raw & 0xFFFFu);
                replayClut[dst + 256u] = static_cast<uint16_t>(raw >> 16u);
            }
        }
    }

    void replayBeginTransfer(const GSTransferCommand &cmd)
    {
        replayTransfer = cmd;
        replayTransferState.x = cmd.trxpos.dsax;
        replayTransferState.y = cmd.trxpos.dsay;
        replayTransferState.totalPixels = static_cast<uint32_t>(cmd.trxreg.rrw) * static_cast<uint32_t>(cmd.trxreg.rrh);
        replayTransferState.copiedPixels = 0u;
        replayTransferState.direction = cmd.direction;
        replayTransferState.localToHostPendingBytes = 0u;

        if (cmd.direction == 2u)
        {
            const uint32_t rrw = cmd.trxreg.rrw;
            const uint32_t rrh = cmd.trxreg.rrh;
            const uint32_t total = rrw * rrh;
            if (total == 0u)
            {
                replayTransferState.direction = 3u;
                return;
            }
            uint8_t *vram = replayVram.data();
            const uint32_t sbw = std::max<uint32_t>(cmd.bitbltbuf.sbw, 1u);
            const uint32_t dbw = std::max<uint32_t>(cmd.bitbltbuf.dbw, 1u);
            PageMask512 changedPages{};
            const PagePixelMapper dstPageMapper(cmd.bitbltbuf.dpsm, cmd.bitbltbuf.dbp, dbw);
            for (uint32_t pixel = 0u; pixel < total; ++pixel)
            {
                uint32_t x = pixel % rrw;
                uint32_t y = pixel / rrw;
                if ((cmd.trxpos.dir & 0x2u) != 0u) x = rrw - x - 1u;
                if ((cmd.trxpos.dir & 0x1u) != 0u) y = rrh - y - 1u;
                const uint32_t val = readVramFast(cmd.bitbltbuf.spsm, vram, cmd.bitbltbuf.sbp, sbw,
                                                  x + cmd.trxpos.ssax, y + cmd.trxpos.ssay);
                const uint32_t dx = x + cmd.trxpos.dsax;
                const uint32_t dy = y + cmd.trxpos.dsay;
                if (writeVramTracked(cmd.bitbltbuf.dpsm, vram, cmd.bitbltbuf.dbp, dbw, dx, dy, val))
                    dstPageMapper.add(changedPages, dx, dy);
            }
            replayTransferState.copiedPixels = total;
            replayTransferState.direction = 3u;
            if (!changedPages.empty())
            {
                markPagesUploaded(changedPages);
                invalidateTexCachePages(changedPages);
            }
        }
    }

    void replayUploadImage(const uint8_t *data, uint32_t sizeBytes)
    {
        if (!data || sizeBytes == 0u || replayTransferState.direction != 0u)
            return;
        const uint32_t rrw = replayTransfer.trxreg.rrw;
        const uint32_t rrh = replayTransfer.trxreg.rrh;
        const uint32_t totalPixels = replayTransferState.totalPixels;
        if (rrw == 0u || rrh == 0u || totalPixels == 0u)
            return;

        const uint32_t dbp = replayTransfer.bitbltbuf.dbp;
        const uint32_t dbw = std::max<uint32_t>(replayTransfer.bitbltbuf.dbw, 1u);
        const uint8_t dpsm = replayTransfer.bitbltbuf.dpsm;
        const uint32_t dsax = replayTransfer.trxpos.dsax;
        const uint32_t dsay = replayTransfer.trxpos.dsay;
        const uint32_t maxX = dsax + rrw;

        uint8_t *vram = replayVram.data();
        PageMask512 changedPages{};
        const PagePixelMapper dstPageMapper(dpsm, dbp, dbw);
        const bool skipSame = skipUnchangedVramWrites;
        uint64_t localAttempts = 0u;
        uint64_t localChanges = 0u;
        uint32_t offset = 0u;
        uint32_t copied = replayTransferState.copiedPixels;
        uint32_t x = replayTransferState.x;
        uint32_t y = replayTransferState.y;

        auto uploadSpan32 = [&](auto modeTag, const auto &pt) {
            constexpr GSMem::PixelStorageMode Mode = decltype(modeTag)::value;
            while (offset + 4u <= sizeBytes && copied < totalPixels)
            {
                const uint32_t span = std::min(maxX - x, std::min(totalPixels - copied, (sizeBytes - offset) >> 2u));
                localAttempts += span;
                for (uint32_t i = 0u; i < span; ++i)
                {
                    uint32_t val = 0u;
                    std::memcpy(&val, data + offset + (i << 2u), 4u);
                    const uint32_t px = x + i;
                    if (writePixelHoisted<Mode, 0xFFFFFFFFu>(pt, vram, dbp, dbw, px, y, val, skipSame))
                    {
                        ++localChanges;
                        dstPageMapper.add(changedPages, px, y);
                    }
                }
                offset += span << 2u;
                copied += span;
                x += span;
                if (x >= maxX) { x = dsax; ++y; }
            }
        };

        auto uploadSpan24 = [&](auto modeTag, const auto &pt) {
            constexpr GSMem::PixelStorageMode Mode = decltype(modeTag)::value;
            while (offset + 3u <= sizeBytes && copied < totalPixels)
            {
                const uint32_t span = std::min(maxX - x, std::min(totalPixels - copied, (sizeBytes - offset) / 3u));
                localAttempts += span;
                for (uint32_t i = 0u; i < span; ++i)
                {
                    const uint32_t o = offset + i * 3u;
                    const uint32_t val = static_cast<uint32_t>(data[o]) |
                                         (static_cast<uint32_t>(data[o + 1u]) << 8u) |
                                         (static_cast<uint32_t>(data[o + 2u]) << 16u);
                    const uint32_t px = x + i;
                    if (writePixelHoisted<Mode, 0x00FFFFFFu>(pt, vram, dbp, dbw, px, y, val, skipSame))
                    {
                        ++localChanges;
                        dstPageMapper.add(changedPages, px, y);
                    }
                }
                offset += span * 3u;
                copied += span;
                x += span;
                if (x >= maxX) { x = dsax; ++y; }
            }
        };

        auto uploadSpan16 = [&](auto modeTag, const auto &pt) {
            constexpr GSMem::PixelStorageMode Mode = decltype(modeTag)::value;
            while (offset + 2u <= sizeBytes && copied < totalPixels)
            {
                const uint32_t span = std::min(maxX - x, std::min(totalPixels - copied, (sizeBytes - offset) >> 1u));
                localAttempts += span;
                for (uint32_t i = 0u; i < span; ++i)
                {
                    uint16_t val = 0u;
                    std::memcpy(&val, data + offset + (i << 1u), 2u);
                    const uint32_t px = x + i;
                    if (writePixelHoisted<Mode, 0x0000FFFFu>(pt, vram, dbp, dbw, px, y, val, skipSame))
                    {
                        ++localChanges;
                        dstPageMapper.add(changedPages, px, y);
                    }
                }
                offset += span << 1u;
                copied += span;
                x += span;
                if (x >= maxX) { x = dsax; ++y; }
            }
        };

        auto uploadSpan8 = [&](auto modeTag, const auto &pt) {
            constexpr GSMem::PixelStorageMode Mode = decltype(modeTag)::value;
            while (offset < sizeBytes && copied < totalPixels)
            {
                const uint32_t span = std::min(maxX - x, std::min(totalPixels - copied, sizeBytes - offset));
                localAttempts += span;
                for (uint32_t i = 0u; i < span; ++i)
                {
                    const uint32_t px = x + i;
                    if (writePixelHoisted<Mode, 0x000000FFu>(pt, vram, dbp, dbw, px, y, data[offset + i], skipSame))
                    {
                        ++localChanges;
                        dstPageMapper.add(changedPages, px, y);
                    }
                }
                offset += span;
                copied += span;
                x += span;
                if (x >= maxX) { x = dsax; ++y; }
            }
        };

        auto uploadSpan4 = [&](auto modeTag, const auto &pt) {
            constexpr GSMem::PixelStorageMode Mode = decltype(modeTag)::value;
            while (offset < sizeBytes && copied < totalPixels)
            {
                const uint8_t packed = data[offset++];
                ++localAttempts;
                if (writePixelHoisted<Mode, 0x0000000Fu>(pt, vram, dbp, dbw, x, y, static_cast<uint8_t>(packed & 0x0Fu), skipSame))
                {
                    ++localChanges;
                    dstPageMapper.add(changedPages, x, y);
                }
                ++copied;
                if (++x >= maxX) { x = dsax; ++y; }
                if (copied < totalPixels)
                {
                    ++localAttempts;
                    if (writePixelHoisted<Mode, 0x0000000Fu>(pt, vram, dbp, dbw, x, y, static_cast<uint8_t>((packed >> 4u) & 0x0Fu), skipSame))
                    {
                        ++localChanges;
                        dstPageMapper.add(changedPages, x, y);
                    }
                    ++copied;
                    if (++x >= maxX) { x = dsax; ++y; }
                }
            }
        };

        switch (dpsm)
        {
        case GS_PSM_CT32: uploadSpan32(std::integral_constant<GSMem::PixelStorageMode, GSMem::C32>{}, GSMem::PageTableC32); break;
        case GS_PSM_Z32:  uploadSpan32(std::integral_constant<GSMem::PixelStorageMode, GSMem::Z32>{}, GSMem::PageTableZ32); break;
        case GS_PSM_CT24: uploadSpan24(std::integral_constant<GSMem::PixelStorageMode, GSMem::C24>{}, GSMem::PageTableC32); break;
        case GS_PSM_Z24:  uploadSpan24(std::integral_constant<GSMem::PixelStorageMode, GSMem::Z24>{}, GSMem::PageTableZ32); break;
        case GS_PSM_CT16: uploadSpan16(std::integral_constant<GSMem::PixelStorageMode, GSMem::C16>{}, GSMem::PageTableC16); break;
        case GS_PSM_CT16S: uploadSpan16(std::integral_constant<GSMem::PixelStorageMode, GSMem::C16S>{}, GSMem::PageTableC16S); break;
        case GS_PSM_Z16:  uploadSpan16(std::integral_constant<GSMem::PixelStorageMode, GSMem::Z16>{}, GSMem::PageTableZ16); break;
        case GS_PSM_Z16S: uploadSpan16(std::integral_constant<GSMem::PixelStorageMode, GSMem::Z16S>{}, GSMem::PageTableZ16S); break;
        case GS_PSM_T8:   uploadSpan8(std::integral_constant<GSMem::PixelStorageMode, GSMem::P8>{}, GSMem::PageTableP8); break;
        case GS_PSM_T8H:  uploadSpan8(std::integral_constant<GSMem::PixelStorageMode, GSMem::P8H>{}, GSMem::PageTableC32); break;
        case GS_PSM_T4:   uploadSpan4(std::integral_constant<GSMem::PixelStorageMode, GSMem::P4>{}, GSMem::PageTableP4); break;
        case GS_PSM_T4HL: uploadSpan4(std::integral_constant<GSMem::PixelStorageMode, GSMem::P4HL>{}, GSMem::PageTableC32); break;
        case GS_PSM_T4HH: uploadSpan4(std::integral_constant<GSMem::PixelStorageMode, GSMem::P4HH>{}, GSMem::PageTableC32); break;
        default: break;
        }
        if (profEnabled)
        {
            profVramWriteAttempts += localAttempts;
            profVramWriteChanges += localChanges;
        }

        if (!changedPages.empty())
        {
            markPagesUploaded(changedPages);
            invalidateTexCachePages(changedPages);
        }

        replayTransferState.copiedPixels = std::min<uint32_t>(totalPixels, copied);
        if (replayTransferState.copiedPixels >= totalPixels)
        {
            replayTransferState.direction = 3u;
            replayTransferState.totalPixels = 0u;
            replayTransferState.x = dsax;
            replayTransferState.y = dsay;
        }
        else
        {
            replayTransferState.x = x;
            replayTransferState.y = y;
        }
    }

    void replayClearFramebuffer(const GSContext &ctx, uint32_t rgba)
    {
        flushDrawBatch();
        if (ctx.frame.fbw == 0u)
            return;

        FboEntry &fbo = getOrCreateFbo(ctx.frame.fbp, ctx.frame.fbw, ctx.frame.psm);
        bindFboWithDepth(fbo, ctx.zbuf.zbp, ctx.frame.fbw);
        fbo.dirty = true;
        fbo.lastDrawSeq = ++opSeq;

        const int x0 = static_cast<int>(ctx.scissor.x0);
        const int y0 = static_cast<int>(ctx.scissor.y0);
        const int w = std::max(0, static_cast<int>(ctx.scissor.x1) - x0 + 1);
        const int h = std::max(0, static_cast<int>(ctx.scissor.y1) - y0 + 1);
        if (w == 0 || h == 0)
            return;

        if (selfScratchValid &&
            selfScratchFbpBlocks == fbo.fbpBlocks &&
            selfScratchFbw == fbo.fbw &&
            selfScratchIs16Bit == fbo.is16Bit)
        {
            invalidateSelfScratch();
        }

        uint8_t r = static_cast<uint8_t>(rgba);
        uint8_t g = static_cast<uint8_t>(rgba >> 8u);
        uint8_t b = static_cast<uint8_t>(rgba >> 16u);
        uint8_t a = static_cast<uint8_t>(rgba >> 24u);
        if ((ctx.fba & 1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24)
            a |= 0x80u;

        const bool maskR = (ctx.frame.fbmsk & 0x000000FFu) != 0x000000FFu;
        const bool maskG = (ctx.frame.fbmsk & 0x0000FF00u) != 0x0000FF00u;
        const bool maskB = (ctx.frame.fbmsk & 0x00FF0000u) != 0x00FF0000u;
        const bool maskA = (ctx.frame.psm != GS_PSM_CT24) && ((ctx.frame.fbmsk & 0xFF000000u) != 0xFF000000u);

        glViewport(0, 0, static_cast<GLsizei>(fbo.width), static_cast<GLsizei>(fbo.height));
        glShadow.vpW = static_cast<GLsizei>(fbo.width);
        glShadow.vpH = static_cast<GLsizei>(fbo.height);
        glEnable(GL_SCISSOR_TEST);
        glShadow.scissorEnabled = 1;
        glScissor(x0, y0, w, h);
        glShadow.scX = x0; glShadow.scY = y0; glShadow.scW = w; glShadow.scH = h;
        glColorMask(maskR ? GL_TRUE : GL_FALSE,
                    maskG ? GL_TRUE : GL_FALSE,
                    maskB ? GL_TRUE : GL_FALSE,
                    maskA ? GL_TRUE : GL_FALSE);
        glShadow.colorMaskValid = 1;
        glShadow.cR = maskR ? GL_TRUE : GL_FALSE;
        glShadow.cG = maskG ? GL_TRUE : GL_FALSE;
        glShadow.cB = maskB ? GL_TRUE : GL_FALSE;
        glShadow.cA = maskA ? GL_TRUE : GL_FALSE;
        glClearColor(r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f);
        GLbitfield clearMask = GL_COLOR_BUFFER_BIT;
        if (!ctx.zbuf.zmask)
        {
            glDepthMask(GL_TRUE);
            glShadow.depthMask = 1;
            glClearDepth(0.0);
            clearMask |= GL_DEPTH_BUFFER_BIT;
        }
        glClear(clearMask);
    }

    void replaySubmit(const GSPrimitiveBatch &batch)
    {
        if (batch.vertexCount == 0u)
            return;

        const GSDrawState &st = batch.state;
        const GSContext &ctx = st.context;
        const uint32_t fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
        const bool is16 = is16BitColorPsm(ctx.frame.psm);

        const bool zte = ((ctx.test >> 16u) & 1u) != 0u;
        const uint32_t ztst = static_cast<uint32_t>((ctx.test >> 17u) & 3u);
        if (zte && ztst == 0u)
            return;

        GLenum mode = GL_TRIANGLES;
        switch (st.prim.type)
        {
        case GS_PRIM_POINT:
            mode = GL_POINTS;
            break;
        case GS_PRIM_LINE:
        case GS_PRIM_LINESTRIP:
            mode = GL_LINES;
            break;
        case GS_PRIM_TRIANGLE:
        case GS_PRIM_TRISTRIP:
        case GS_PRIM_TRIFAN:
        case GS_PRIM_SPRITE:
            mode = GL_TRIANGLES;
            break;
        default:
            return;
        }

        const uint32_t drawFbpBlocks = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
        // Flush pending batch BEFORE acquireTexture() whenever the render target FBO changes,
        // or when a pending non-self draw writes into the FBO we are about to sample.
        // Without this, strip 0 of a render-to-texture pass calls findFboForTexture() before
        // the producer pass flushes (seeing stale lastDrawSeq / unrendered FBO -> x=0..20 seam!).
        if (hasPendingBatch)
        {
            const bool targetChanged = (currentDrawKey.fbp != ctx.frame.fbp ||
                                        currentDrawKey.fbw != fbw ||
                                        is16BitColorPsm(currentDrawKey.fpsm) != is16);
            const bool samplingPendingNonSelf =
                st.prim.tme &&
                !currentBatchIsSelfFeedback &&
                GSInternal::framePageBaseToBlock(currentDrawKey.fbp) == ctx.tex0.tbp0;
            if (targetChanged || samplingPendingNonSelf)
            {
                flushDrawBatch();
            }
        }

        ResolvedTex rtex{};
        bool isSelfFeedbackDraw = false;
        if (st.prim.tme)
        {
            rtex = acquireTexture(batch, drawFbpBlocks, fbw, is16);
            isSelfFeedbackDraw = rtex.isSelfFeedback;
        }

        GlDrawKey key{};
        key.mode = mode;
        key.fbp = ctx.frame.fbp;
        key.fbw = fbw;
        key.fpsm = ctx.frame.psm;
        key.fbmsk = ctx.frame.fbmsk;
        key.zbp = ctx.zbuf.zbp;
        key.zpsm = ctx.zbuf.psm;
        key.zmask = ctx.zbuf.zmask;
        key.scX0 = ctx.scissor.x0;
        key.scY0 = ctx.scissor.y0;
        key.scX1 = ctx.scissor.x1;
        key.scY1 = ctx.scissor.y1;
        key.texId = rtex.texId;
        key.texW = std::max<uint16_t>(1u, st.textureWidth);
        key.texH = std::max<uint16_t>(1u, st.textureHeight);
        key.texAllocW = st.prim.tme ? std::max<uint16_t>(1u, rtex.allocW) : 1u;
        key.texAllocH = st.prim.tme ? std::max<uint16_t>(1u, rtex.allocH) : 1u;
        key.tme = st.prim.tme;
        key.fst = st.prim.fst;
        key.linearFilter = st.linearFilter;
        key.tfx = ctx.tex0.tfx;
        key.tcc = ctx.tex0.tcc;
        key.clamp = ctx.clamp;
        key.abe = st.prim.abe;
        key.alpha = ctx.alpha;
        key.test = ctx.test;
        key.fge = st.prim.fge;
        key.fogR = st.fogR;
        key.fogG = st.fogG;
        key.fogB = st.fogB;
        key.fba = static_cast<uint8_t>(ctx.fba & 1ull);

        if (hasPendingBatch && !(key == currentDrawKey))
        {
            flushDrawBatch();
        }
        if (!hasPendingBatch)
        {
            currentDrawKey = key;
            currentBatchIsSelfFeedback = isSelfFeedbackDraw;
            hasPendingBatch = true;
        }

        // Keep selfScratchTex valid ONLY within a contiguous self-feedback pass!
        // Any non-self-feedback draw to the backing FBO invalidates selfScratchValid so the
        // next self-feedback pass starts from a fresh full FBO snapshot (fixes x=0..18 stale strip!).
        const bool isScratchFbo = selfScratchValid &&
                                  selfScratchFbpBlocks == drawFbpBlocks &&
                                  selfScratchFbw == fbw &&
                                  selfScratchIs16Bit == is16;
        if (isScratchFbo)
        {
            if (isSelfFeedbackDraw)
            {
                const IntRect dstRect = computePrimitiveDstRect(batch, fbw * 64u, kDefaultFboHeight);
                if (!dstRect.empty())
                    selfDirtyRect.expand(dstRect.x0, dstRect.y0, dstRect.x1, dstRect.y1);
            }
            else
            {
                invalidateSelfScratch();
            }
        }

        const float ofx = static_cast<float>(ctx.xyoffset.ofx) / 16.0f;
        const float ofy = static_cast<float>(ctx.xyoffset.ofy) / 16.0f;
        const double invMaxZ = 1.0 / maxZForPsm(ctx.zbuf.psm);

        auto makeVert = [&](const GSVertex &v, const GSVertex &colorSrc, double zVal) -> GlVertex {
            GlVertex gv{};
            gv.x = v.x - ofx;
            gv.y = v.y - ofy;
            const double nz = std::clamp(zVal * invMaxZ, 0.0, 1.0);
            gv.z = static_cast<float>(nz);
            gv.r = static_cast<float>(colorSrc.r) / 255.0f;
            gv.g = static_cast<float>(colorSrc.g) / 255.0f;
            gv.b = static_cast<float>(colorSrc.b) / 255.0f;
            gv.a = static_cast<float>(colorSrc.a) / 255.0f;
            if (st.prim.fst)
            {
                gv.u = static_cast<float>(v.u) / 16.0f;
                gv.v = static_cast<float>(v.v) / 16.0f;
                gv.q = 1.0f;
            }
            else
            {
                gv.u = v.s;
                gv.v = v.t;
                gv.q = fabsQ(v.q);
            }
            gv.fog = static_cast<float>(colorSrc.fog) / 255.0f;
            return gv;
        };

        if (st.prim.type == GS_PRIM_SPRITE)
        {
            if (batch.vertexCount < 2u)
                return;
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            const float x0 = v0.x - ofx;
            const float y0 = v0.y - ofy;
            const float x1 = v1.x - ofx;
            const float y1 = v1.y - ofy;
            const float nz = static_cast<float>(std::clamp(v1.z * invMaxZ, 0.0, 1.0));
            const float r = static_cast<float>(v1.r) / 255.0f;
            const float g = static_cast<float>(v1.g) / 255.0f;
            const float b = static_cast<float>(v1.b) / 255.0f;
            const float a = static_cast<float>(v1.a) / 255.0f;
            const float fog = static_cast<float>(v1.fog) / 255.0f;

            float u0 = 0.0f, tv0 = 0.0f, u1 = 0.0f, tv1 = 0.0f;
            if (st.prim.fst)
            {
                u0 = static_cast<float>(v0.u) / 16.0f;
                tv0 = static_cast<float>(v0.v) / 16.0f;
                u1 = static_cast<float>(v1.u) / 16.0f;
                tv1 = static_cast<float>(v1.v) / 16.0f;
            }
            else
            {
                const float q0 = fabsQ(v0.q);
                const float q1 = fabsQ(v1.q);
                u0 = v0.s / q0;
                tv0 = v0.t / q0;
                u1 = v1.s / q1;
                tv1 = v1.t / q1;
            }

            const GlVertex tl{x0, y0, nz, r, g, b, a, u0, tv0, 1.0f, fog};
            const GlVertex tr{x1, y0, nz, r, g, b, a, u1, tv0, 1.0f, fog};
            const GlVertex br{x1, y1, nz, r, g, b, a, u1, tv1, 1.0f, fog};
            const GlVertex bl{x0, y1, nz, r, g, b, a, u0, tv1, 1.0f, fog};

            batchVertices.push_back(tl);
            batchVertices.push_back(tr);
            batchVertices.push_back(br);
            batchVertices.push_back(tl);
            batchVertices.push_back(br);
            batchVertices.push_back(bl);
        }
        else if (st.prim.type == GS_PRIM_TRIANGLE || st.prim.type == GS_PRIM_TRISTRIP || st.prim.type == GS_PRIM_TRIFAN)
        {
            if (batch.vertexCount < 3u)
                return;
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            const GSVertex &v2 = batch.vertices[2];
            const GSVertex &c0 = st.prim.iip ? v0 : v2;
            const GSVertex &c1 = st.prim.iip ? v1 : v2;
            batchVertices.push_back(makeVert(v0, c0, v0.z));
            batchVertices.push_back(makeVert(v1, c1, v1.z));
            batchVertices.push_back(makeVert(v2, v2, v2.z));
        }
        else if (st.prim.type == GS_PRIM_LINE || st.prim.type == GS_PRIM_LINESTRIP)
        {
            if (batch.vertexCount < 2u)
                return;
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            const GSVertex &c0 = st.prim.iip ? v0 : v1;
            batchVertices.push_back(makeVert(v0, c0, v0.z));
            batchVertices.push_back(makeVert(v1, v1, v1.z));
        }
        else if (st.prim.type == GS_PRIM_POINT)
        {
            const GSVertex &v0 = batch.vertices[0];
            batchVertices.push_back(makeVert(v0, v0, v0.z));
        }
    }

    void replayAllPending()
    {
        drainCmds.clear();
        drainUploadBytes.clear();
        {
            std::lock_guard<std::mutex> lock(queueMutex);
            drainCmds.swap(pendingCmds);
            drainUploadBytes.swap(pendingUploadBytes);
        }
        // Wake GameThread immediately after O(1) swap!
        queueSpaceCv.notify_all();

        if (drainCmds.empty())
            return;

        std::lock_guard<std::mutex> vramLock(replayVramMutex);
        profCmds += drainCmds.size();
        for (const GlCmd &cmd : drainCmds)
        {
            switch (cmd.type)
            {
            case GlCmdType::Submit:
                replaySubmit(cmd.batch);
                break;
            case GlCmdType::LoadClut:
                flushDrawBatch();
                replayLoadClut(cmd.tex0, cmd.texclut);
                break;
            case GlCmdType::BeginTransfer:
                flushDrawBatch();
                replayBeginTransfer(cmd.transfer);
                break;
            case GlCmdType::UploadImage:
                flushDrawBatch();
                if (cmd.uploadOffset + cmd.uploadSize <= drainUploadBytes.size())
                {
                    replayUploadImage(drainUploadBytes.data() + cmd.uploadOffset, cmd.uploadSize);
                }
                break;
            case GlCmdType::ClearFramebuffer:
                replayClearFramebuffer(cmd.clearCtx, cmd.clearRgba);
                break;
            case GlCmdType::TextureFlush:
                break;
            case GlCmdType::WriteVram:
            {
                flushDrawBatch();
                const uint32_t effBw = std::max<uint32_t>(cmd.wrBw, 1u);
                if (writeVramTracked(cmd.wrPsm, replayVram.data(), cmd.wrBase, effBw,
                                     cmd.wrX, cmd.wrY, cmd.wrVal))
                {
                    PageMask512 m{};
                    const PagePixelMapper mapper(cmd.wrPsm, cmd.wrBase, effBw);
                    mapper.add(m, cmd.wrX, cmd.wrY);
                    markPagesUploaded(m);
                    invalidateTexCachePages(m);
                }
                break;
            }
            case GlCmdType::Reset:
                flushDrawBatch();
                invalidateSelfScratch();
                replayClut.fill(0u);
                replayClutCbp.fill(0u);
                pageUploadSeq.fill(0u);
                opSeq = 1u;
                replayTransfer = {};
                replayTransfer.direction = 3u;
                replayTransferState = {};
                replayTransferState.direction = 3u;
                invalidateAllTexCache();
                for (auto &kv : fbos)
                {
                    glBindFramebuffer(GL_FRAMEBUFFER, kv.second.fbo);
                    glDisable(GL_SCISSOR_TEST);
                    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
                    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
                    glClear(GL_COLOR_BUFFER_BIT);
                    kv.second.dirty = false;
                    kv.second.lastDrawSeq = 0u;
                }
                glShadow.reset();
                presentedTexId = 0u;
                break;
            }
        }
        flushDrawBatch();
    }

    FboEntry *findFboForDisplay(const GSFrameReg &frame)
    {
        const uint32_t effFbw = frame.fbw ? frame.fbw : (kHostFrameWidth / 64u);
        const bool is16 = is16BitColorPsm(frame.psm);
        FboKey exact{frame.fbp, effFbw, is16};
        auto it = fbos.find(exact);
        if (it != fbos.end() && it->second.lastDrawSeq > 0u)
            return &it->second;
        FboEntry *best = nullptr;
        for (auto &kv : fbos)
        {
            if (kv.first.fbp == frame.fbp && kv.second.lastDrawSeq > 0u)
            {
                if (!best || kv.second.lastDrawSeq > best->lastDrawSeq)
                    best = &kv.second;
            }
        }
        return best;
    }

    bool readbackFboToPresentation(const FboEntry &fbo,
                                   uint32_t width,
                                   uint32_t height,
                                   uint32_t originX,
                                   uint32_t originY,
                                   std::vector<uint8_t> &outPixels)
    {
        if (originX >= fbo.width || originY >= fbo.height)
            return false;
        const uint32_t readW = std::min<uint32_t>(width, fbo.width - originX);
        const uint32_t readH = std::min<uint32_t>(height, fbo.height - originY);
        if (readW == 0u || readH == 0u)
            return false;

        outPixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
        std::vector<uint8_t> tmp(static_cast<size_t>(readW) * static_cast<size_t>(readH) * 4u);

        glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo.fbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        glReadPixels(static_cast<GLint>(originX), static_cast<GLint>(originY),
                     static_cast<GLsizei>(readW), static_cast<GLsizei>(readH),
                     GL_RGBA, GL_UNSIGNED_BYTE, tmp.data());

        for (uint32_t y = 0u; y < readH; ++y)
        {
            const uint8_t *srcRow = tmp.data() + static_cast<size_t>(y) * readW * 4u;
            uint8_t *dstRow = outPixels.data() + static_cast<size_t>(y) * kHostFrameWidth * 4u;
            for (uint32_t x = 0u; x < readW; ++x)
            {
                dstRow[x * 4u + 0u] = srcRow[x * 4u + 0u];
                dstRow[x * 4u + 1u] = srcRow[x * 4u + 1u];
                dstRow[x * 4u + 2u] = srcRow[x * 4u + 2u];
                dstRow[x * 4u + 3u] = 255u;
            }
        }
        return true;
    }
};

GSGlBackend::GSGlBackend()
    : m_impl(std::make_unique<Impl>())
{
    g_activeGlBackend.store(this, std::memory_order_release);
}

GSGlBackend::~GSGlBackend()
{
    const GSGlBackend *expected = this;
    g_activeGlBackend.compare_exchange_strong(expected, nullptr, std::memory_order_acq_rel);
}

void GSGlBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS GL backend requires at least 4 MiB of VRAM");
    if (t_glLocalQueue.ownerId == m_impl->instanceId)
    {
        t_glLocalQueue.cmds.clear();
        t_glLocalQueue.uploadBytes.clear();
    }
    {
        std::lock_guard<std::mutex> lock(m_impl->queueMutex);
        m_impl->externalVram = vram;
        m_impl->externalVramSize = vramSize;
        m_impl->pendingCmds.clear();
        m_impl->pendingUploadBytes.clear();
    }
    m_impl->queueSpaceCv.notify_all();
    {
        std::lock_guard<std::mutex> lock(m_impl->replayVramMutex);
        if (vram && vramSize >= GSMem::MEMORY_SIZE)
            m_impl->replayVram.assign(vram, vram + GSMem::MEMORY_SIZE);
        else
            m_impl->replayVram.assign(GSMem::MEMORY_SIZE, 0u);
    }
    Reset();
}

void GSGlBackend::Reset()
{
    m_impl->flushLocalProducerQueue();
    GlCmd cmd{};
    cmd.type = GlCmdType::Reset;
    m_impl->enqueueLocalCmd(std::move(cmd), true);
    m_impl->queueSpaceCv.notify_all();
}

void GSGlBackend::Submit(const GSPrimitiveBatch &batch)
{
    if (batch.vertexCount == 0u)
        return;
    GlCmd cmd{};
    cmd.type = GlCmdType::Submit;
    cmd.batch = batch;
    m_impl->enqueueLocalCmd(std::move(cmd));
}

void GSGlBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    if (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm))
        return;
    if (tex0.cld == 0u || tex0.cld == 6u || tex0.cld == 7u)
        return;
    GlCmd cmd{};
    cmd.type = GlCmdType::LoadClut;
    cmd.tex0 = tex0;
    cmd.texclut = texclut;
    m_impl->enqueueLocalCmd(std::move(cmd));
}

void GSGlBackend::BeginTransfer(const GSTransferCommand &command)
{
    GlCmd cmd{};
    cmd.type = GlCmdType::BeginTransfer;
    cmd.transfer = command;
    m_impl->enqueueLocalCmd(std::move(cmd), command.direction == 1u);
}

void GSGlBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0u)
        return;
    if (t_glLocalQueue.ownerId != m_impl->instanceId)
    {
        t_glLocalQueue.cmds.clear();
        t_glLocalQueue.uploadBytes.clear();
        t_glLocalQueue.ownerId = m_impl->instanceId;
    }
    GlCmd cmd{};
    cmd.type = GlCmdType::UploadImage;
    cmd.uploadOffset = static_cast<uint32_t>(t_glLocalQueue.uploadBytes.size());
    cmd.uploadSize = sizeBytes;
    t_glLocalQueue.uploadBytes.insert(t_glLocalQueue.uploadBytes.end(), data, data + sizeBytes);
    m_impl->enqueueLocalCmd(std::move(cmd));
}

void GSGlBackend::Flush()
{
    m_impl->flushLocalProducerQueue();
}

void GSGlBackend::TextureFlush()
{
    GlCmd cmd{};
    cmd.type = GlCmdType::TextureFlush;
    m_impl->enqueueLocalCmd(std::move(cmd));
}

void GSGlBackend::Sync(GSSyncReason)
{
    m_impl->flushLocalProducerQueue();
}

bool GSGlBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    if (context.frame.fbw == 0u)
        return false;
    GlCmd cmd{};
    cmd.type = GlCmdType::ClearFramebuffer;
    cmd.clearCtx = context;
    cmd.clearRgba = rgba;
    m_impl->enqueueLocalCmd(std::move(cmd), true);
    return true;
}

uint32_t GSGlBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> lock(m_impl->replayVramMutex);
    if (!dst || maxBytes == 0u || m_impl->localToHostReadPos >= m_impl->localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_impl->localToHostBuffer.size() - m_impl->localToHostReadPos);
    std::memcpy(dst, m_impl->localToHostBuffer.data() + m_impl->localToHostReadPos, count);
    m_impl->localToHostReadPos += count;
    m_impl->replayTransferState.localToHostPendingBytes = m_impl->localToHostBuffer.size() - m_impl->localToHostReadPos;
    return static_cast<uint32_t>(count);
}

uint32_t GSGlBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::mutex> lock(m_impl->replayVramMutex);
    if (m_impl->replayVram.size() < GSMem::MEMORY_SIZE)
        return 0u;
    return readVramFast(psm, m_impl->replayVram.data(), base, std::max<uint32_t>(bw, 1u), x, y);
}

void GSGlBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    GlCmd cmd{};
    cmd.type = GlCmdType::WriteVram;
    cmd.wrPsm = psm;
    cmd.wrBase = base;
    cmd.wrBw = bw;
    cmd.wrX = x;
    cmd.wrY = y;
    cmd.wrVal = value;
    m_impl->enqueueLocalCmd(std::move(cmd));
}

void GSGlBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> lock(m_impl->replayVramMutex);
    out = m_impl->replayVram;
}

GSTransferSnapshot GSGlBackend::GetTransferSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_impl->replayVramMutex);
    return m_impl->replayTransferState;
}

PresentationFrame GSGlBackend::Present(const GSPresentationRequest &request)
{
    PresentationFrame result{};
    m_impl->hasPresentedOnce.store(true, std::memory_order_release);

    SavedGlState saved{};
    if (!m_impl->ensureGlInitialized())
        return result;

    saveGlState(saved);
    m_impl->glShadow.reset();

    const auto t0 = m_impl->profEnabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    m_impl->replayAllPending();
    const auto t1 = m_impl->profEnabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    const GSPmodeState pmode = decodePmode(request.pmode);
    const GSSmode2State smode2 = decodeSMode2(request.smode2);
    const bool fieldMode = smode2.interlaced && !smode2.frameMode;
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2) &&
                        (displayFrame2.fbp != displayFrame1.fbp);

    if (valid1 || valid2)
    {
        const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
        const uint32_t rawWidth = valid1 ? width1 : width2;
        const uint32_t rawHeight = valid1 ? height1 : height2;
        const bool isFieldSized = (fieldMode || (displayFrame.fbp < 140u && rawHeight > 256u)) &&
                                  displayFrame.fbp < 140u;
        const uint32_t vramH = isFieldSized ? ((rawHeight >= 256u) ? (rawHeight / 2u) : rawHeight) : rawHeight;
        const uint32_t targetH = isFieldSized ? ((rawHeight >= 256u) ? rawHeight : (rawHeight * 2u)) : rawHeight;

        FboEntry *targetFbo = nullptr;
        uint32_t selectedFbp = displayFrame.fbp;
        bool usedPreferred = false;

        if (request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp)
        {
            targetFbo = m_impl->findFboForDisplay(request.preferredSource);
            if (targetFbo)
            {
                selectedFbp = request.preferredSource.fbp;
                usedPreferred = true;
            }
        }
        if (!targetFbo)
        {
            targetFbo = m_impl->findFboForDisplay(displayFrame);
        }
        if (!targetFbo)
        {
            for (const GSFrameReg &cand : request.contextFrames)
            {
                targetFbo = m_impl->findFboForDisplay(cand);
                if (targetFbo)
                {
                    selectedFbp = cand.fbp;
                    break;
                }
            }
        }

        if (targetFbo)
        {
            if (!m_impl->dumpFrames)
            {
                // Zero-copy GPU presentation: expose FBO colorTex directly, skip glReadPixels completely!
                glBindTexture(GL_TEXTURE_2D, targetFbo->colorTex);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                m_impl->texSamplerCache.erase(targetFbo->colorTex);
                m_impl->presentedTexId = targetFbo->colorTex;
                m_impl->presentedTexW = targetFbo->width;
                m_impl->presentedTexH = targetFbo->height;
                m_impl->presentedW = std::min<uint32_t>(rawWidth, targetFbo->width);
                m_impl->presentedH = targetH;
                m_impl->presentedSrcH = std::min<uint32_t>(vramH, targetFbo->height);
                // Return empty pixels (UploadFrame binds presentedTexId directly without UpdateTexture!)
                result.width = m_impl->presentedW;
                result.height = m_impl->presentedH;
                result.displayFbp = displayFrame.fbp;
                result.sourceFbp = selectedFbp;
                result.usedPreferred = usedPreferred;
            }
            else if (m_impl->readbackFboToPresentation(*targetFbo, rawWidth, vramH,
                                                       static_cast<uint32_t>(((valid1 ? request.dispfb1 : request.dispfb2) >> 32u) & 0x7FFu),
                                                       static_cast<uint32_t>(((valid1 ? request.dispfb1 : request.dispfb2) >> 43u) & 0x7FFu),
                                                       result.pixels))
            {
                m_impl->presentedTexId = 0u;
                if (isFieldSized)
                    applyFieldPresentation(result.pixels, rawWidth, vramH, targetH);
                result.width = rawWidth;
                result.height = targetH;
                result.displayFbp = displayFrame.fbp;
                result.sourceFbp = selectedFbp;
                result.usedPreferred = usedPreferred;
            }
        }
        else
        {
            m_impl->presentedTexId = 0u;
        }
    }
    else
    {
        m_impl->presentedTexId = 0u;
    }

    restoreGlState(saved);

    if (m_impl->profEnabled)
    {
        const auto t2 = std::chrono::steady_clock::now();
        m_impl->profReplayNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
        m_impl->profReadbackNs += static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(t2 - t1).count());
        if (std::chrono::duration_cast<std::chrono::milliseconds>(t2 - m_impl->profLastPrint).count() >= 1000)
        {
            std::cout << "[prof:gl] cmds=" << m_impl->profCmds
                      << " draws=" << m_impl->profDraws
                      << " texHits=" << m_impl->profTexHits
                      << " texUploads=" << m_impl->profTexUploads
                      << " texDirtyReloads=" << m_impl->profTexDirtyReloads
                      << " texMisses=" << m_impl->profTexMisses
                      << " texDecodeMs=" << (m_impl->profTexDecodeNs / 1e6)
                      << " vramWrites=" << m_impl->profVramWriteAttempts
                      << " vramChanges=" << m_impl->profVramWriteChanges
                      << " skipSameWrites=" << (m_impl->skipUnchangedVramWrites ? 1 : 0)
                      << " fboTex=" << m_impl->profFboTexBinds
                      << " selfCopy=" << m_impl->profSelfCopies
                      << " selfReuse=" << m_impl->profSelfReuses
                      << " replayMs=" << (m_impl->profReplayNs / 1e6)
                      << " readbackMs=" << (m_impl->profReadbackNs / 1e6)
                      << " fbos=" << m_impl->fbos.size()
                      << " texCache=" << m_impl->texCache.size()
                      << std::endl;
            m_impl->profCmds = 0u;
            m_impl->profDraws = 0u;
            m_impl->profTexUploads = 0u;
            m_impl->profTexHits = 0u;
            m_impl->profTexDirtyReloads = 0u;
            m_impl->profTexMisses = 0u;
            m_impl->profTexDecodeNs = 0u;
            m_impl->profVramWriteAttempts = 0u;
            m_impl->profVramWriteChanges = 0u;
            m_impl->profFboTexBinds = 0u;
            m_impl->profSelfCopies = 0u;
            m_impl->profSelfReuses = 0u;
            m_impl->profReplayNs = 0u;
            m_impl->profReadbackNs = 0u;
            m_impl->profLastPrint = t2;
        }
    }

    return result;
}

bool GSGlBackend::TryGetPresentedTexture(uint32_t &outTexId,
                                         uint32_t &outTexWidth,
                                         uint32_t &outTexHeight,
                                         uint32_t &outPresentWidth,
                                         uint32_t &outPresentHeight,
                                         uint32_t &outSrcHeight) const
{
    if (m_impl->presentedTexId == 0u || m_impl->presentedW == 0u || m_impl->presentedH == 0u)
        return false;
    outTexId = m_impl->presentedTexId;
    outTexWidth = m_impl->presentedTexW;
    outTexHeight = m_impl->presentedTexH;
    outPresentWidth = m_impl->presentedW;
    outPresentHeight = m_impl->presentedH;
    outSrcHeight = m_impl->presentedSrcH;
    return true;
}

bool gsGlTryGetPresentedTexture(uint32_t &outTexId,
                                uint32_t &outTexWidth,
                                uint32_t &outTexHeight,
                                uint32_t &outPresentWidth,
                                uint32_t &outPresentHeight,
                                uint32_t &outSrcHeight)
{
    const GSGlBackend *backend = g_activeGlBackend.load(std::memory_order_acquire);
    if (!backend)
        return false;
    return backend->TryGetPresentedTexture(outTexId, outTexWidth, outTexHeight,
                                           outPresentWidth, outPresentHeight, outSrcHeight);
}

#else

struct GSGlBackend::Impl {};

GSGlBackend::GSGlBackend() : m_impl(std::make_unique<Impl>()) {}
GSGlBackend::~GSGlBackend() = default;
void GSGlBackend::Initialize(uint8_t *, uint32_t) {}
void GSGlBackend::Reset() {}
void GSGlBackend::Submit(const GSPrimitiveBatch &) {}
void GSGlBackend::LoadClut(const GSTex0Reg &, const GSTexClutReg &) {}
void GSGlBackend::BeginTransfer(const GSTransferCommand &) {}
void GSGlBackend::UploadImage(const uint8_t *, uint32_t) {}
void GSGlBackend::Flush() {}
void GSGlBackend::TextureFlush() {}
void GSGlBackend::Sync(GSSyncReason) {}
PresentationFrame GSGlBackend::Present(const GSPresentationRequest &) { return {}; }
bool GSGlBackend::ClearFramebuffer(const GSContext &, uint32_t) { return false; }
uint32_t GSGlBackend::ConsumeLocalToHostBytes(uint8_t *, uint32_t) { return 0u; }
uint32_t GSGlBackend::ReadVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) const { return 0u; }
void GSGlBackend::WriteVram(uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t) {}
void GSGlBackend::SnapshotVram(std::vector<uint8_t> &out) const { out.clear(); }
GSTransferSnapshot GSGlBackend::GetTransferSnapshot() const { return {}; }
bool GSGlBackend::TryGetPresentedTexture(uint32_t &, uint32_t &, uint32_t &, uint32_t &, uint32_t &, uint32_t &) const { return false; }
bool gsGlTryGetPresentedTexture(uint32_t &, uint32_t &, uint32_t &, uint32_t &, uint32_t &, uint32_t &) { return false; }

#endif
