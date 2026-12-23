#include "runtime/ps2_vu1.h"
#include "ps2_vu1_detail.h"

#include <cmath>
#include <cstring>
#include <limits>

namespace
{
    inline constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }

    inline float normalizeOperandFast(float value)
    {
        uint32_t bits = 0u;
        std::memcpy(&bits, &value, sizeof(bits));
        const uint32_t mag = bits & 0x7FFFFFFFu;
        if (mag == 0u || (mag >= 0x00800000u && mag <= 0x7F7FFFFFu)) [[likely]]
            return value;
        if (mag < 0x00800000u)
            bits &= 0x80000000u;
        else
            bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
        return value;
    }

    int32_t vuFloatToInt(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }

    // PS2 VU FMAC add/sub shifts the smaller-exponent mantissa right and truncates
    // shifted-out bits before adding/subtracting (no IEEE-754 guard/round/sticky bits).
    inline float vuFloatAdd(float a, float b)
    {
        uint32_t ua = 0u;
        uint32_t ub = 0u;
        std::memcpy(&ua, &a, sizeof(ua));
        std::memcpy(&ub, &b, sizeof(ub));
        if (((ua ^ ub) & 0x80000000u) != 0u)
        {
            const uint32_t ea = (ua >> 23) & 0xFFu;
            const uint32_t eb = (ub >> 23) & 0xFFu;
            if (ea != eb && ea != 0u && eb != 0u && ea != 0xFFu && eb != 0xFFu)
            {
                if (ea > eb)
                {
                    const uint32_t diff = ea - eb;
                    if (diff >= 24u)
                        return a;
                    ub &= ~((1u << diff) - 1u);
                    std::memcpy(&b, &ub, sizeof(b));
                }
                else
                {
                    const uint32_t diff = eb - ea;
                    if (diff >= 24u)
                        return b;
                    ua &= ~((1u << diff) - 1u);
                    std::memcpy(&a, &ua, sizeof(a));
                }
            }
        }
        return a + b;
    }

    inline float vuFloatSub(float a, float b)
    {
        return vuFloatAdd(a, -b);
    }

    inline bool exactSumOverflowsFloatMax(double x, double y, double sum)
    {
        constexpr double maximum = static_cast<double>(std::numeric_limits<float>::max());
        const double absSum = std::fabs(sum);
        if (absSum > maximum)
            return true;
        if (absSum < maximum) [[likely]]
            return false;
        if (std::signbit(x) != std::signbit(y))
            return false;
        const double absX = std::fabs(x);
        const double absY = std::fabs(y);
        const double big = absX >= absY ? absX : absY;
        const double small = absX >= absY ? absY : absX;
        return small > (maximum - big);
    }

    inline uint8_t normalizeFmacExactDouble(float &value, double exactResult, bool forceOverflow = false)
    {
        const bool negative = std::signbit(exactResult);
        const double magnitude = std::fabs(exactResult);
        constexpr double maximum = static_cast<double>(std::numeric_limits<float>::max());
        constexpr double minimum = static_cast<double>(std::numeric_limits<float>::min());
        uint8_t flags = negative ? 0x2u : 0u;

        uint32_t bits = negative ? 0x80000000u : 0u;
        if (forceOverflow || magnitude > maximum)
        {
            flags |= 0x8u;
            bits |= 0x7F7FFFFFu;
            std::memcpy(&value, &bits, sizeof(value));
        }
        else if (magnitude == 0.0)
        {
            flags |= 0x1u;
            std::memcpy(&value, &bits, sizeof(value));
        }
        else if (magnitude < minimum)
        {
            flags |= 0x5u;
            std::memcpy(&value, &bits, sizeof(value));
        }
        return flags;
    }

    inline uint8_t fmacAddSubLane(float a, float b, bool isSub, float &outVal)
    {
        const float r = isSub ? vuFloatSub(a, b) : vuFloatAdd(a, b);
        outVal = r;
        uint32_t bits = 0u;
        std::memcpy(&bits, &r, sizeof(bits));
        const uint32_t mag = bits & 0x7FFFFFFFu;
        if (mag >= 0x01000000u && mag < 0x7F7FFFFFu) [[likely]]
            return static_cast<uint8_t>((bits >> 30) & 0x2u);

        const double dx = static_cast<double>(a);
        const double db = static_cast<double>(b);
        const double dy = isSub ? -db : db;
        const double exact = isSub ? (dx - db) : (dx + db);
        return normalizeFmacExactDouble(outVal, exact, exactSumOverflowsFloatMax(dx, dy, exact));
    }

    inline uint8_t fmacMulLane(float a, float b, float &outVal)
    {
        const float r = a * b;
        outVal = r;
        uint32_t bits = 0u;
        std::memcpy(&bits, &r, sizeof(bits));
        const uint32_t mag = bits & 0x7FFFFFFFu;
        if (mag >= 0x00800000u && mag < 0x7F7FFFFFu) [[likely]]
            return static_cast<uint8_t>((bits >> 30) & 0x2u);

        const double exact = static_cast<double>(a) * static_cast<double>(b);
        return normalizeFmacExactDouble(outVal, exact);
    }

    inline uint8_t fmacMaddSubLane(float accVal, float lhs, float rhs, bool isSub,
                                   float &outVal, uint32_t &extraSticky)
    {
        const float prod = lhs * rhs;
        const float r = isSub ? vuFloatSub(accVal, prod) : vuFloatAdd(accVal, prod);
        outVal = r;

        uint32_t prodBits = 0u;
        uint32_t resBits = 0u;
        std::memcpy(&prodBits, &prod, sizeof(prodBits));
        std::memcpy(&resBits, &r, sizeof(resBits));
        const uint32_t prodMag = prodBits & 0x7FFFFFFFu;
        const uint32_t resMag = resBits & 0x7FFFFFFFu;
        const uint32_t prodExp = prodMag >> 23;
        const uint32_t resExp = resMag >> 23;

        if (prodMag >= 0x00800000u && prodMag < 0x7F7FFFFFu &&
            resMag >= 0x02000000u && resMag <= 0x7F7FFFFDu &&
            resExp + 21u >= prodExp) [[likely]]
        {
            extraSticky |= (prodBits >> 30) & 0x2u;
            return static_cast<uint8_t>((resBits >> 30) & 0x2u);
        }

        const double exactProd = static_cast<double>(lhs) * static_cast<double>(rhs);
        float prodDummy = prod;
        const uint8_t prodFlags = normalizeFmacExactDouble(prodDummy, exactProd);
        extraSticky |= prodFlags & 0xFu;

        const double da = static_cast<double>(accVal);
        const double dp = isSub ? -exactProd : exactProd;
        const double exactRes = isSub ? (da - exactProd) : (da + exactProd);
        return normalizeFmacExactDouble(outVal, exactRes, exactSumOverflowsFloatMax(da, dp, exactRes));
    }
}

// ============================================================================
// Upper instructions (FMAC pipeline)
// ============================================================================
void VU1Interpreter::execUpper(uint32_t instr)
{
    const uint8_t op = static_cast<uint8_t>(instr & 0x3Fu);
    if (op >= 0x3Cu)
    {
        const uint8_t specialOp = static_cast<uint8_t>((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
        if (specialOp == 0x2Fu || specialOp == 0x30u) // NOP
            return;
    }

    m_currentUpperInstruction = instr;
    const uint8_t dest = DEST(instr);
    const uint8_t ft = FT(instr);
    const uint8_t fs = FS(instr);
    const uint8_t fd = FD(instr);

    float *vd = m_state.vf[fd];
    const float *vsRaw = m_state.vf[fs];
    const float *vtRaw = m_state.vf[ft];
    const float *accRaw = m_state.acc;
    float result[4]{};
    uint8_t laneFlags[4]{};

    // Upper opcode decoding (bits 5:0 of upper word)
    switch (op)
    {
    case 0x00:
    case 0x01:
    case 0x02:
    case 0x03: // ADDbc
    {
        if (dest == 0u)
            return;
        const float bc = normalizeOperandFast(vtRaw[op & 3u]);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), bc, false, result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07: // SUBbc
    {
        if (dest == 0u)
            return;
        const float bc = normalizeOperandFast(vtRaw[op & 3u]);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), bc, true, result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B: // MADDbc
    {
        if (dest == 0u)
            return;
        const float bc = normalizeOperandFast(vtRaw[op & 3u]);
        uint32_t extraSticky = 0u;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                           normalizeOperandFast(vsRaw[c]), bc,
                                           false, result[c], extraSticky);
        }
        updateFmacFlags(laneFlags, dest, extraSticky);
        applyDest(vd, result, dest);
        return;
    }
    case 0x0C:
    case 0x0D:
    case 0x0E:
    case 0x0F: // MSUBbc
    {
        if (dest == 0u)
            return;
        const float bc = normalizeOperandFast(vtRaw[op & 3u]);
        uint32_t extraSticky = 0u;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                           normalizeOperandFast(vsRaw[c]), bc,
                                           true, result[c], extraSticky);
        }
        updateFmacFlags(laneFlags, dest, extraSticky);
        applyDest(vd, result, dest);
        return;
    }
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x13: // MAXbc
    {
        if (dest == 0u)
            return;
        const float bc = normalizeOperandFast(vtRaw[op & 3u]);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            const float s = normalizeOperandFast(vsRaw[c]);
            result[c] = (s > bc) ? s : bc;
        }
        applyDest(vd, result, dest);
        return;
    }
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17: // MINIbc
    {
        if (dest == 0u)
            return;
        const float bc = normalizeOperandFast(vtRaw[op & 3u]);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            const float s = normalizeOperandFast(vsRaw[c]);
            result[c] = (s < bc) ? s : bc;
        }
        applyDest(vd, result, dest);
        return;
    }
    case 0x18:
    case 0x19:
    case 0x1A:
    case 0x1B: // MULbc
    {
        if (dest == 0u)
            return;
        const float bc = normalizeOperandFast(vtRaw[op & 3u]);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMulLane(normalizeOperandFast(vsRaw[c]), bc, result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x1C: // MULq
    {
        if (dest == 0u)
            return;
        const float q = normalizeOperandFast(m_state.q);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMulLane(normalizeOperandFast(vsRaw[c]), q, result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x1D: // MAXi
    {
        if (dest == 0u)
            return;
        const float i = normalizeOperandFast(m_state.i);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            const float s = normalizeOperandFast(vsRaw[c]);
            result[c] = (s > i) ? s : i;
        }
        applyDest(vd, result, dest);
        return;
    }
    case 0x1E: // MULi
    {
        if (dest == 0u)
            return;
        const float i = normalizeOperandFast(m_state.i);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMulLane(normalizeOperandFast(vsRaw[c]), i, result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x1F: // MINIi
    {
        if (dest == 0u)
            return;
        const float i = normalizeOperandFast(m_state.i);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            const float s = normalizeOperandFast(vsRaw[c]);
            result[c] = (s < i) ? s : i;
        }
        applyDest(vd, result, dest);
        return;
    }
    case 0x20: // ADDq
    {
        if (dest == 0u)
            return;
        const float q = normalizeOperandFast(m_state.q);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), q, false, result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x21: // MADDq
    {
        if (dest == 0u)
            return;
        const float q = normalizeOperandFast(m_state.q);
        uint32_t extraSticky = 0u;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                           normalizeOperandFast(vsRaw[c]), q,
                                           false, result[c], extraSticky);
        }
        updateFmacFlags(laneFlags, dest, extraSticky);
        applyDest(vd, result, dest);
        return;
    }
    case 0x22: // ADDi
    {
        if (dest == 0u)
            return;
        const float i = normalizeOperandFast(m_state.i);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), i, false, result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x23: // MADDi
    {
        if (dest == 0u)
            return;
        const float i = normalizeOperandFast(m_state.i);
        uint32_t extraSticky = 0u;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                           normalizeOperandFast(vsRaw[c]), i,
                                           false, result[c], extraSticky);
        }
        updateFmacFlags(laneFlags, dest, extraSticky);
        applyDest(vd, result, dest);
        return;
    }
    case 0x24: // SUBq
    {
        if (dest == 0u)
            return;
        const float q = normalizeOperandFast(m_state.q);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), q, true, result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x25: // MSUBq
    {
        if (dest == 0u)
            return;
        const float q = normalizeOperandFast(m_state.q);
        uint32_t extraSticky = 0u;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                           normalizeOperandFast(vsRaw[c]), q,
                                           true, result[c], extraSticky);
        }
        updateFmacFlags(laneFlags, dest, extraSticky);
        applyDest(vd, result, dest);
        return;
    }
    case 0x26: // SUBi
    {
        if (dest == 0u)
            return;
        const float i = normalizeOperandFast(m_state.i);
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), i, true, result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x27: // MSUBi
    {
        if (dest == 0u)
            return;
        const float i = normalizeOperandFast(m_state.i);
        uint32_t extraSticky = 0u;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                           normalizeOperandFast(vsRaw[c]), i,
                                           true, result[c], extraSticky);
        }
        updateFmacFlags(laneFlags, dest, extraSticky);
        applyDest(vd, result, dest);
        return;
    }
    case 0x28: // ADD
    {
        if (dest == 0u)
            return;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]),
                                          normalizeOperandFast(vtRaw[c]),
                                          false, result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x29: // MADD
    {
        if (dest == 0u)
            return;
        uint32_t extraSticky = 0u;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                           normalizeOperandFast(vsRaw[c]),
                                           normalizeOperandFast(vtRaw[c]),
                                           false, result[c], extraSticky);
        }
        updateFmacFlags(laneFlags, dest, extraSticky);
        applyDest(vd, result, dest);
        return;
    }
    case 0x2A: // MUL
    {
        if (dest == 0u)
            return;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMulLane(normalizeOperandFast(vsRaw[c]),
                                       normalizeOperandFast(vtRaw[c]),
                                       result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x2B: // MAX
    {
        if (dest == 0u)
            return;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            const float s = normalizeOperandFast(vsRaw[c]);
            const float t = normalizeOperandFast(vtRaw[c]);
            result[c] = (s > t) ? s : t;
        }
        applyDest(vd, result, dest);
        return;
    }
    case 0x2C: // SUB
    {
        if (dest == 0u)
            return;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]),
                                          normalizeOperandFast(vtRaw[c]),
                                          true, result[c]);
        }
        updateFmacFlags(laneFlags, dest, 0u);
        applyDest(vd, result, dest);
        return;
    }
    case 0x2D: // MSUB
    {
        if (dest == 0u)
            return;
        uint32_t extraSticky = 0u;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                           normalizeOperandFast(vsRaw[c]),
                                           normalizeOperandFast(vtRaw[c]),
                                           true, result[c], extraSticky);
        }
        updateFmacFlags(laneFlags, dest, extraSticky);
        applyDest(vd, result, dest);
        return;
    }
    case 0x2E: // OPMSUB
    {
        if (dest == 0u)
            return;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        uint32_t extraSticky = 0u;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            const float lhs = normalizeOperandFast(vsRaw[crossLeft[c]]);
            const float rhs = normalizeOperandFast(vtRaw[crossRight[c]]);
            if (c < 3u)
            {
                laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                               lhs, rhs, true, result[c], extraSticky);
            }
            else
            {
                float prodDummy = 0.0f;
                extraSticky |= fmacMulLane(lhs, rhs, prodDummy) & 0xFu;
                result[3] = 0.0f;
                laneFlags[3] = 0x1u;
            }
        }
        updateFmacFlags(laneFlags, dest, extraSticky);
        applyDest(vd, result, dest);
        return;
    }
    case 0x2F: // MINI
    {
        if (dest == 0u)
            return;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            if ((dest & laneForComponent(c)) == 0u)
                continue;
            const float s = normalizeOperandFast(vsRaw[c]);
            const float t = normalizeOperandFast(vtRaw[c]);
            result[c] = (s < t) ? s : t;
        }
        applyDest(vd, result, dest);
        return;
    }

    // Upper special group (low op 0x3C..0x3F).
    // Like lower1 special, the real selector is not just bits 5:0.  Dobie decodes:
    //   op = (instr & 0x3) | ((instr >> 4) & 0x7C)
    // Several instructions in this group also use FT as the destination, not FD.
    case 0x3C:
    case 0x3D:
    case 0x3E:
    case 0x3F:
    {
        const uint8_t specialOp = static_cast<uint8_t>((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
        float *vtDest = m_state.vf[ft];

        switch (specialOp)
        {
        case 0x00:
        case 0x01:
        case 0x02:
        case 0x03: // ADDAbc
        {
            if (dest == 0u)
                return;
            const float bc = normalizeOperandFast(vtRaw[specialOp & 3u]);
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), bc, false, result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x04:
        case 0x05:
        case 0x06:
        case 0x07: // SUBAbc
        {
            if (dest == 0u)
                return;
            const float bc = normalizeOperandFast(vtRaw[specialOp & 3u]);
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), bc, true, result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x08:
        case 0x09:
        case 0x0A:
        case 0x0B: // MADDAbc
        {
            if (dest == 0u)
                return;
            const float bc = normalizeOperandFast(vtRaw[specialOp & 3u]);
            uint32_t extraSticky = 0u;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                               normalizeOperandFast(vsRaw[c]), bc,
                                               false, result[c], extraSticky);
            }
            updateFmacFlags(laneFlags, dest, extraSticky);
            applyDestAcc(result, dest);
            return;
        }
        case 0x0C:
        case 0x0D:
        case 0x0E:
        case 0x0F: // MSUBAbc
        {
            if (dest == 0u)
                return;
            const float bc = normalizeOperandFast(vtRaw[specialOp & 3u]);
            uint32_t extraSticky = 0u;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                               normalizeOperandFast(vsRaw[c]), bc,
                                               true, result[c], extraSticky);
            }
            updateFmacFlags(laneFlags, dest, extraSticky);
            applyDestAcc(result, dest);
            return;
        }
        case 0x10: // ITOF0
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                int32_t iv;
                std::memcpy(&iv, &vsRaw[c], 4);
                result[c] = static_cast<float>(iv);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x11: // ITOF4
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                int32_t iv;
                std::memcpy(&iv, &vsRaw[c], 4);
                result[c] = static_cast<float>(iv) * (1.0f / 16.0f);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x12: // ITOF12
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                int32_t iv;
                std::memcpy(&iv, &vsRaw[c], 4);
                result[c] = static_cast<float>(iv) * (1.0f / 4096.0f);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x13: // ITOF15
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                int32_t iv;
                std::memcpy(&iv, &vsRaw[c], 4);
                result[c] = static_cast<float>(iv) * (1.0f / 32768.0f);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x14: // FTOI0
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                int32_t iv = vuFloatToInt(normalizeOperandFast(vsRaw[c]), 1.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x15: // FTOI4
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                int32_t iv = vuFloatToInt(normalizeOperandFast(vsRaw[c]), 16.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x16: // FTOI12
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                int32_t iv = vuFloatToInt(normalizeOperandFast(vsRaw[c]), 4096.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x17: // FTOI15
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                int32_t iv = vuFloatToInt(normalizeOperandFast(vsRaw[c]), 32768.0f);
                std::memcpy(&result[c], &iv, 4);
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x18:
        case 0x19:
        case 0x1A:
        case 0x1B: // MULAbc
        {
            if (dest == 0u)
                return;
            const float bc = normalizeOperandFast(vtRaw[specialOp & 3u]);
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMulLane(normalizeOperandFast(vsRaw[c]), bc, result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x1C: // MULAq
        {
            if (dest == 0u)
                return;
            const float q = normalizeOperandFast(m_state.q);
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMulLane(normalizeOperandFast(vsRaw[c]), q, result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x1D: // ABS
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                result[c] = std::fabs(normalizeOperandFast(vsRaw[c]));
            }
            applyDest(vtDest, result, dest);
            return;
        case 0x1E: // MULAi
        {
            if (dest == 0u)
                return;
            const float i = normalizeOperandFast(m_state.i);
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMulLane(normalizeOperandFast(vsRaw[c]), i, result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x1F: // CLIP
        {
            uint32_t wBits = 0u;
            std::memcpy(&wBits, &m_state.vf[ft][3], sizeof(wBits));
            const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;

            const auto exceedsClipPlane = [limit](float value, uint32_t signMask)
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                bits ^= signMask;
                int32_t orderedBits = 0;
                std::memcpy(&orderedBits, &bits, sizeof(orderedBits));
                return orderedBits > limit;
            };

            uint32_t flags = 0u;
            if (exceedsClipPlane(m_state.vf[fs][0], 0x00000000u))
                flags |= 0x01u;
            if (exceedsClipPlane(m_state.vf[fs][0], 0x80000000u))
                flags |= 0x02u;
            if (exceedsClipPlane(m_state.vf[fs][1], 0x00000000u))
                flags |= 0x04u;
            if (exceedsClipPlane(m_state.vf[fs][1], 0x80000000u))
                flags |= 0x08u;
            if (exceedsClipPlane(m_state.vf[fs][2], 0x00000000u))
                flags |= 0x10u;
            if (exceedsClipPlane(m_state.vf[fs][2], 0x80000000u))
                flags |= 0x20u;
            queueClip(flags);
            return;
        }
        case 0x20: // ADDAq
        {
            if (dest == 0u)
                return;
            const float q = normalizeOperandFast(m_state.q);
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), q, false, result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x21: // MADDAq
        {
            if (dest == 0u)
                return;
            const float q = normalizeOperandFast(m_state.q);
            uint32_t extraSticky = 0u;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                               normalizeOperandFast(vsRaw[c]), q,
                                               false, result[c], extraSticky);
            }
            updateFmacFlags(laneFlags, dest, extraSticky);
            applyDestAcc(result, dest);
            return;
        }
        case 0x22: // ADDAi
        {
            if (dest == 0u)
                return;
            const float i = normalizeOperandFast(m_state.i);
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), i, false, result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x23: // MADDAi
        {
            if (dest == 0u)
                return;
            const float i = normalizeOperandFast(m_state.i);
            uint32_t extraSticky = 0u;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                               normalizeOperandFast(vsRaw[c]), i,
                                               false, result[c], extraSticky);
            }
            updateFmacFlags(laneFlags, dest, extraSticky);
            applyDestAcc(result, dest);
            return;
        }
        case 0x24: // SUBAq
        {
            if (dest == 0u)
                return;
            const float q = normalizeOperandFast(m_state.q);
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), q, true, result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x25: // MSUBAq
        {
            if (dest == 0u)
                return;
            const float q = normalizeOperandFast(m_state.q);
            uint32_t extraSticky = 0u;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                               normalizeOperandFast(vsRaw[c]), q,
                                               true, result[c], extraSticky);
            }
            updateFmacFlags(laneFlags, dest, extraSticky);
            applyDestAcc(result, dest);
            return;
        }
        case 0x26: // SUBAi
        {
            if (dest == 0u)
                return;
            const float i = normalizeOperandFast(m_state.i);
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]), i, true, result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x27: // MSUBAi
        {
            if (dest == 0u)
                return;
            const float i = normalizeOperandFast(m_state.i);
            uint32_t extraSticky = 0u;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                               normalizeOperandFast(vsRaw[c]), i,
                                               true, result[c], extraSticky);
            }
            updateFmacFlags(laneFlags, dest, extraSticky);
            applyDestAcc(result, dest);
            return;
        }
        case 0x28: // ADDA
        {
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]),
                                              normalizeOperandFast(vtRaw[c]),
                                              false, result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x29: // MADDA
        {
            if (dest == 0u)
                return;
            uint32_t extraSticky = 0u;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                               normalizeOperandFast(vsRaw[c]),
                                               normalizeOperandFast(vtRaw[c]),
                                               false, result[c], extraSticky);
            }
            updateFmacFlags(laneFlags, dest, extraSticky);
            applyDestAcc(result, dest);
            return;
        }
        case 0x2A: // MULA
        {
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMulLane(normalizeOperandFast(vsRaw[c]),
                                           normalizeOperandFast(vtRaw[c]),
                                           result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x2C: // SUBA
        {
            if (dest == 0u)
                return;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacAddSubLane(normalizeOperandFast(vsRaw[c]),
                                              normalizeOperandFast(vtRaw[c]),
                                              true, result[c]);
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x2D: // MSUBA
        {
            if (dest == 0u)
                return;
            uint32_t extraSticky = 0u;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                laneFlags[c] = fmacMaddSubLane(normalizeOperandFast(accRaw[c]),
                                               normalizeOperandFast(vsRaw[c]),
                                               normalizeOperandFast(vtRaw[c]),
                                               true, result[c], extraSticky);
            }
            updateFmacFlags(laneFlags, dest, extraSticky);
            applyDestAcc(result, dest);
            return;
        }
        case 0x2E: // OPMULA
        {
            if (dest == 0u)
                return;
            static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                if ((dest & laneForComponent(c)) == 0u)
                    continue;
                if (c < 3u)
                {
                    laneFlags[c] = fmacMulLane(normalizeOperandFast(vsRaw[crossLeft[c]]),
                                               normalizeOperandFast(vtRaw[crossRight[c]]),
                                               result[c]);
                }
                else
                {
                    result[3] = 0.0f;
                    laneFlags[3] = 0x1u;
                }
            }
            updateFmacFlags(laneFlags, dest, 0u);
            applyDestAcc(result, dest);
            return;
        }
        case 0x2F:
        case 0x30: // NOP
            return;
        default:
            reportReservedInstruction(true, instr);
            return;
        }
    }

    case 0x30:
    case 0x31:
    case 0x32:
    case 0x33:
    default:
        reportReservedInstruction(true, instr);
        return;
    }
}
