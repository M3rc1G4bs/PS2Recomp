#include "runtime/ps2_vu1.h"
#include "ps2_vu1_detail.h"

#include <cmath>
#include <cstring>
#include <limits>

#if defined(__SSE4_1__)
#include <smmintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#endif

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

    // ========================================================================
    // Phase B2.1: 4-lane SIMD FMAC arithmetic (dead-flag fast path)
    // Preserves exact PS2 VU1 FTZ, +-FLT_MAX clamping, and no-guard-bit
    // opposite-sign mantissa truncation (vuFloatAdd/vuFloatSub).
    // ========================================================================
#if defined(__SSE4_1__)
    using VuVec4 = __m128;

    inline VuVec4 vuLoad4(const float *p) { return _mm_loadu_ps(p); }
    inline VuVec4 vuSplat4(float v) { return _mm_set1_ps(v); }

    inline VuVec4 vuNormalize4(VuVec4 v)
    {
        const __m128i bits = _mm_castps_si128(v);
        const __m128i signMask = _mm_set1_epi32(static_cast<int>(0x80000000u));
        const __m128i magMask = _mm_set1_epi32(0x7FFFFFFF);
        const __m128i minNorm = _mm_set1_epi32(0x00800000);
        const __m128i maxNorm = _mm_set1_epi32(0x7F7FFFFF);
        const __m128i sign = _mm_and_si128(bits, signMask);
        const __m128i mag = _mm_and_si128(bits, magMask);
        const __m128i isDenorm = _mm_cmplt_epi32(mag, minNorm);
        const __m128i isInfNan = _mm_cmpgt_epi32(mag, maxNorm);
        __m128i normMag = _mm_andnot_si128(isDenorm, mag);
        normMag = _mm_blendv_epi8(normMag, maxNorm, isInfNan);
        return _mm_castsi128_ps(_mm_or_si128(sign, normMag));
    }

    inline VuVec4 vuFloatAdd4(VuVec4 a, VuVec4 b)
    {
        const __m128i ua = _mm_castps_si128(a);
        const __m128i ub = _mm_castps_si128(b);
        const __m128i diffSign = _mm_srai_epi32(_mm_xor_si128(ua, ub), 31);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i ea = _mm_and_si128(ua, expMask);
        const __m128i eb = _mm_and_si128(ub, expMask);
        const __m128i zero = _mm_setzero_si128();
        const __m128i eaNz = _mm_cmpgt_epi32(ea, zero);
        const __m128i ebNz = _mm_cmpgt_epi32(eb, zero);
        const __m128i expNeq = _mm_xor_si128(_mm_cmpeq_epi32(ea, eb), _mm_set1_epi32(-1));
        const __m128i needMask = _mm_and_si128(diffSign, _mm_and_si128(expNeq, _mm_and_si128(eaNz, ebNz)));

        const __m128i absExpDiff = _mm_abs_epi32(_mm_sub_epi32(ea, eb));
        const __m128i ge24 = _mm_cmpgt_epi32(absExpDiff, _mm_set1_epi32(23 << 23));
        const __m128i clampedDiff = _mm_min_epi32(absExpDiff, _mm_set1_epi32(24 << 23));
        const __m128 twoPowDiff = _mm_castsi128_ps(_mm_add_epi32(clampedDiff, _mm_set1_epi32(127 << 23)));
        const __m128i clearBits = _mm_sub_epi32(_mm_cvttps_epi32(twoPowDiff), _mm_set1_epi32(1));
        const __m128i clearMask = _mm_and_si128(needMask, _mm_or_si128(clearBits, ge24));

        const __m128i clearA = _mm_and_si128(clearMask, _mm_cmpgt_epi32(eb, ea));
        const __m128i clearB = _mm_and_si128(clearMask, _mm_cmpgt_epi32(ea, eb));
        const __m128 ta = _mm_castsi128_ps(_mm_andnot_si128(clearA, ua));
        const __m128 tb = _mm_castsi128_ps(_mm_andnot_si128(clearB, ub));
        return vuNormalize4(_mm_add_ps(ta, tb));
    }

    inline VuVec4 vuFloatSub4(VuVec4 a, VuVec4 b)
    {
        return vuFloatAdd4(a, _mm_xor_ps(b, _mm_set1_ps(-0.0f)));
    }

    inline VuVec4 vuMul4(VuVec4 a, VuVec4 b)
    {
        return vuNormalize4(_mm_mul_ps(a, b));
    }

    inline VuVec4 vuMadd4(VuVec4 acc, VuVec4 a, VuVec4 b)
    {
        return vuFloatAdd4(acc, _mm_mul_ps(a, b));
    }

    inline VuVec4 vuMsub4(VuVec4 acc, VuVec4 a, VuVec4 b)
    {
        return vuFloatSub4(acc, _mm_mul_ps(a, b));
    }

    inline VuVec4 vuMax4(VuVec4 a, VuVec4 b) { return _mm_max_ps(a, b); }
    inline VuVec4 vuMin4(VuVec4 a, VuVec4 b) { return _mm_min_ps(a, b); }
    inline VuVec4 vuAbs4(VuVec4 a) { return _mm_andnot_ps(_mm_set1_ps(-0.0f), a); }

    inline VuVec4 vuCrossLeft4(VuVec4 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 0, 2, 1)); }
    inline VuVec4 vuCrossRight4(VuVec4 v) { return _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 1, 0, 2)); }
    inline VuVec4 vuZeroLaneW4(VuVec4 v) { return _mm_blend_ps(v, _mm_setzero_ps(), 0x8); }

    inline void vuApplyDest4(float *dst, VuVec4 res, uint8_t dest)
    {
        if (dest == 0xFu) [[likely]]
        {
            _mm_storeu_ps(dst, res);
            return;
        }
        alignas(16) static constexpr uint32_t kBlendMasks[16][4] = {
            {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
            {0x00000000u, 0x00000000u, 0x00000000u, 0xFFFFFFFFu},
            {0x00000000u, 0x00000000u, 0xFFFFFFFFu, 0x00000000u},
            {0x00000000u, 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu},
            {0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0x00000000u},
            {0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu},
            {0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u},
            {0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
            {0xFFFFFFFFu, 0x00000000u, 0x00000000u, 0x00000000u},
            {0xFFFFFFFFu, 0x00000000u, 0x00000000u, 0xFFFFFFFFu},
            {0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu, 0x00000000u},
            {0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu},
            {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u, 0x00000000u},
            {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu},
            {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u},
            {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
        };
        const __m128 mask = _mm_castsi128_ps(_mm_load_si128(reinterpret_cast<const __m128i *>(kBlendMasks[dest & 0xFu])));
        const __m128 oldVal = _mm_loadu_ps(dst);
        _mm_storeu_ps(dst, _mm_blendv_ps(oldVal, res, mask));
    }

#elif defined(__ARM_NEON) || defined(__aarch64__)
    using VuVec4 = float32x4_t;

    inline VuVec4 vuLoad4(const float *p) { return vld1q_f32(p); }
    inline VuVec4 vuSplat4(float v) { return vdupq_n_f32(v); }

    inline VuVec4 vuNormalize4(VuVec4 v)
    {
        const uint32x4_t bits = vreinterpretq_u32_f32(v);
        const uint32x4_t signMask = vdupq_n_u32(0x80000000u);
        const uint32x4_t magMask = vdupq_n_u32(0x7FFFFFFFu);
        const uint32x4_t minNorm = vdupq_n_u32(0x00800000u);
        const uint32x4_t maxNorm = vdupq_n_u32(0x7F7FFFFFu);
        const uint32x4_t sign = vandq_u32(bits, signMask);
        const uint32x4_t mag = vandq_u32(bits, magMask);
        const uint32x4_t isDenorm = vcltq_u32(mag, minNorm);
        const uint32x4_t isInfNan = vcgtq_u32(mag, maxNorm);
        uint32x4_t normMag = vbicq_u32(mag, isDenorm);
        normMag = vbslq_u32(isInfNan, maxNorm, normMag);
        return vreinterpretq_f32_u32(vorrq_u32(sign, normMag));
    }

    inline VuVec4 vuFloatAdd4(VuVec4 a, VuVec4 b)
    {
        const uint32x4_t ua = vreinterpretq_u32_f32(a);
        const uint32x4_t ub = vreinterpretq_u32_f32(b);
        const uint32x4_t diffSign = vcltq_s32(vreinterpretq_s32_u32(veorq_u32(ua, ub)), vdupq_n_s32(0));
        const uint32x4_t expMask = vdupq_n_u32(0x7F800000u);
        const uint32x4_t ea = vandq_u32(ua, expMask);
        const uint32x4_t eb = vandq_u32(ub, expMask);
        const uint32x4_t zero = vdupq_n_u32(0u);
        const uint32x4_t eaNz = vcgtq_u32(ea, zero);
        const uint32x4_t ebNz = vcgtq_u32(eb, zero);
        const uint32x4_t expNeq = vmvnq_u32(vceqq_u32(ea, eb));
        const uint32x4_t needMask = vandq_u32(diffSign, vandq_u32(expNeq, vandq_u32(eaNz, ebNz)));

        const uint32x4_t absExpDiff = vabdq_u32(vshrq_n_u32(ea, 23), vshrq_n_u32(eb, 23));
        const uint32x4_t ge24 = vcgeq_u32(absExpDiff, vdupq_n_u32(24u));
        const uint32x4_t clampedDiff = vminq_u32(absExpDiff, vdupq_n_u32(24u));
        const uint32x4_t clearBits = vsubq_u32(vshlq_u32(vdupq_n_u32(1u), vreinterpretq_s32_u32(clampedDiff)), vdupq_n_u32(1u));
        const uint32x4_t clearMask = vandq_u32(needMask, vorrq_u32(clearBits, ge24));

        const uint32x4_t clearA = vandq_u32(clearMask, vcgtq_u32(eb, ea));
        const uint32x4_t clearB = vandq_u32(clearMask, vcgtq_u32(ea, eb));
        const float32x4_t ta = vreinterpretq_f32_u32(vbicq_u32(ua, clearA));
        const float32x4_t tb = vreinterpretq_f32_u32(vbicq_u32(ub, clearB));
        return vuNormalize4(vaddq_f32(ta, tb));
    }

    inline VuVec4 vuFloatSub4(VuVec4 a, VuVec4 b)
    {
        return vuFloatAdd4(a, vnegq_f32(b));
    }

    inline VuVec4 vuMul4(VuVec4 a, VuVec4 b)
    {
        return vuNormalize4(vmulq_f32(a, b));
    }

    inline VuVec4 vuMadd4(VuVec4 acc, VuVec4 a, VuVec4 b)
    {
        return vuFloatAdd4(acc, vmulq_f32(a, b));
    }

    inline VuVec4 vuMsub4(VuVec4 acc, VuVec4 a, VuVec4 b)
    {
        return vuFloatSub4(acc, vmulq_f32(a, b));
    }

    inline VuVec4 vuMax4(VuVec4 a, VuVec4 b) { return vbslq_f32(vcgtq_f32(a, b), a, b); }
    inline VuVec4 vuMin4(VuVec4 a, VuVec4 b) { return vbslq_f32(vcltq_f32(a, b), a, b); }
    inline VuVec4 vuAbs4(VuVec4 a) { return vabsq_f32(a); }

    inline VuVec4 vuCrossLeft4(VuVec4 v)
    {
        alignas(16) float tmp[4];
        vst1q_f32(tmp, v);
        const float out[4] = {tmp[1], tmp[2], tmp[0], tmp[3]};
        return vld1q_f32(out);
    }

    inline VuVec4 vuCrossRight4(VuVec4 v)
    {
        alignas(16) float tmp[4];
        vst1q_f32(tmp, v);
        const float out[4] = {tmp[2], tmp[0], tmp[1], tmp[3]};
        return vld1q_f32(out);
    }

    inline VuVec4 vuZeroLaneW4(VuVec4 v) { return vsetq_lane_f32(0.0f, v, 3); }

    inline void vuApplyDest4(float *dst, VuVec4 res, uint8_t dest)
    {
        if (dest == 0xFu) [[likely]]
        {
            vst1q_f32(dst, res);
            return;
        }
        alignas(16) static constexpr uint32_t kBlendMasks[16][4] = {
            {0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u},
            {0x00000000u, 0x00000000u, 0x00000000u, 0xFFFFFFFFu},
            {0x00000000u, 0x00000000u, 0xFFFFFFFFu, 0x00000000u},
            {0x00000000u, 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu},
            {0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0x00000000u},
            {0x00000000u, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu},
            {0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u},
            {0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
            {0xFFFFFFFFu, 0x00000000u, 0x00000000u, 0x00000000u},
            {0xFFFFFFFFu, 0x00000000u, 0x00000000u, 0xFFFFFFFFu},
            {0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu, 0x00000000u},
            {0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu, 0xFFFFFFFFu},
            {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u, 0x00000000u},
            {0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u, 0xFFFFFFFFu},
            {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u},
            {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
        };
        const uint32x4_t mask = vld1q_u32(kBlendMasks[dest & 0xFu]);
        const float32x4_t oldVal = vld1q_f32(dst);
        vst1q_f32(dst, vbslq_f32(mask, res, oldVal));
    }

#else
    struct VuVec4
    {
        float f[4];
    };

    inline VuVec4 vuLoad4(const float *p) { return VuVec4{{p[0], p[1], p[2], p[3]}}; }
    inline VuVec4 vuSplat4(float v) { return VuVec4{{v, v, v, v}}; }

    inline VuVec4 vuNormalize4(VuVec4 v)
    {
        return VuVec4{{normalizeOperandFast(v.f[0]), normalizeOperandFast(v.f[1]),
                       normalizeOperandFast(v.f[2]), normalizeOperandFast(v.f[3])}};
    }

    inline VuVec4 vuFloatAdd4(VuVec4 a, VuVec4 b)
    {
        return vuNormalize4(VuVec4{{vuFloatAdd(a.f[0], b.f[0]), vuFloatAdd(a.f[1], b.f[1]),
                                    vuFloatAdd(a.f[2], b.f[2]), vuFloatAdd(a.f[3], b.f[3])}});
    }

    inline VuVec4 vuFloatSub4(VuVec4 a, VuVec4 b)
    {
        return vuNormalize4(VuVec4{{vuFloatSub(a.f[0], b.f[0]), vuFloatSub(a.f[1], b.f[1]),
                                    vuFloatSub(a.f[2], b.f[2]), vuFloatSub(a.f[3], b.f[3])}});
    }

    inline VuVec4 vuMul4(VuVec4 a, VuVec4 b)
    {
        return vuNormalize4(VuVec4{{a.f[0] * b.f[0], a.f[1] * b.f[1],
                                    a.f[2] * b.f[2], a.f[3] * b.f[3]}});
    }

    inline VuVec4 vuMadd4(VuVec4 acc, VuVec4 a, VuVec4 b)
    {
        return vuNormalize4(VuVec4{{vuFloatAdd(acc.f[0], a.f[0] * b.f[0]),
                                    vuFloatAdd(acc.f[1], a.f[1] * b.f[1]),
                                    vuFloatAdd(acc.f[2], a.f[2] * b.f[2]),
                                    vuFloatAdd(acc.f[3], a.f[3] * b.f[3])}});
    }

    inline VuVec4 vuMsub4(VuVec4 acc, VuVec4 a, VuVec4 b)
    {
        return vuNormalize4(VuVec4{{vuFloatSub(acc.f[0], a.f[0] * b.f[0]),
                                    vuFloatSub(acc.f[1], a.f[1] * b.f[1]),
                                    vuFloatSub(acc.f[2], a.f[2] * b.f[2]),
                                    vuFloatSub(acc.f[3], a.f[3] * b.f[3])}});
    }

    inline VuVec4 vuMax4(VuVec4 a, VuVec4 b)
    {
        return VuVec4{{a.f[0] > b.f[0] ? a.f[0] : b.f[0], a.f[1] > b.f[1] ? a.f[1] : b.f[1],
                       a.f[2] > b.f[2] ? a.f[2] : b.f[2], a.f[3] > b.f[3] ? a.f[3] : b.f[3]}};
    }

    inline VuVec4 vuMin4(VuVec4 a, VuVec4 b)
    {
        return VuVec4{{a.f[0] < b.f[0] ? a.f[0] : b.f[0], a.f[1] < b.f[1] ? a.f[1] : b.f[1],
                       a.f[2] < b.f[2] ? a.f[2] : b.f[2], a.f[3] < b.f[3] ? a.f[3] : b.f[3]}};
    }

    inline VuVec4 vuAbs4(VuVec4 a)
    {
        return VuVec4{{std::fabs(a.f[0]), std::fabs(a.f[1]), std::fabs(a.f[2]), std::fabs(a.f[3])}};
    }

    inline VuVec4 vuCrossLeft4(VuVec4 v) { return VuVec4{{v.f[1], v.f[2], v.f[0], v.f[3]}}; }
    inline VuVec4 vuCrossRight4(VuVec4 v) { return VuVec4{{v.f[2], v.f[0], v.f[1], v.f[3]}}; }
    inline VuVec4 vuZeroLaneW4(VuVec4 v) { return VuVec4{{v.f[0], v.f[1], v.f[2], 0.0f}}; }

    inline void vuApplyDest4(float *dst, VuVec4 res, uint8_t dest)
    {
        if (dest & 0x8u) dst[0] = res.f[0];
        if (dest & 0x4u) dst[1] = res.f[1];
        if (dest & 0x2u) dst[2] = res.f[2];
        if (dest & 0x1u) dst[3] = res.f[3];
    }
#endif

    // Returns true if handled via dead-flag 4-lane SIMD path; false falls through to scalar path
    // (used for CLIP, ITOF*, FTOI*, reserved ops, etc.).
    inline bool execUpperNoFlagsSimd(uint32_t instr, uint8_t op, uint8_t dest,
                                     float *vd, float *vtDest, float *accDst,
                                     const float *vsRaw, const float *vtRaw,
                                     const float *accRaw, float qReg, float iReg)
    {
        if (op <= 0x2Fu)
        {
            if (dest == 0u)
                return true;
            switch (op)
            {
            case 0x00:
            case 0x01:
            case 0x02:
            case 0x03: // ADDbc
                vuApplyDest4(vd, vuFloatAdd4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[op & 3u]))), dest);
                return true;
            case 0x04:
            case 0x05:
            case 0x06:
            case 0x07: // SUBbc
                vuApplyDest4(vd, vuFloatSub4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[op & 3u]))), dest);
                return true;
            case 0x08:
            case 0x09:
            case 0x0A:
            case 0x0B: // MADDbc
                vuApplyDest4(vd, vuMadd4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[op & 3u]))), dest);
                return true;
            case 0x0C:
            case 0x0D:
            case 0x0E:
            case 0x0F: // MSUBbc
                vuApplyDest4(vd, vuMsub4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[op & 3u]))), dest);
                return true;
            case 0x10:
            case 0x11:
            case 0x12:
            case 0x13: // MAXbc
                vuApplyDest4(vd, vuMax4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[op & 3u]))), dest);
                return true;
            case 0x14:
            case 0x15:
            case 0x16:
            case 0x17: // MINIbc
                vuApplyDest4(vd, vuMin4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[op & 3u]))), dest);
                return true;
            case 0x18:
            case 0x19:
            case 0x1A:
            case 0x1B: // MULbc
                vuApplyDest4(vd, vuMul4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[op & 3u]))), dest);
                return true;
            case 0x1C: // MULq
                vuApplyDest4(vd, vuMul4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(qReg))), dest);
                return true;
            case 0x1D: // MAXi
                vuApplyDest4(vd, vuMax4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x1E: // MULi
                vuApplyDest4(vd, vuMul4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x1F: // MINIi
                vuApplyDest4(vd, vuMin4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x20: // ADDq
                vuApplyDest4(vd, vuFloatAdd4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(qReg))), dest);
                return true;
            case 0x21: // MADDq
                vuApplyDest4(vd, vuMadd4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(qReg))), dest);
                return true;
            case 0x22: // ADDi
                vuApplyDest4(vd, vuFloatAdd4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x23: // MADDi
                vuApplyDest4(vd, vuMadd4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x24: // SUBq
                vuApplyDest4(vd, vuFloatSub4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(qReg))), dest);
                return true;
            case 0x25: // MSUBq
                vuApplyDest4(vd, vuMsub4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(qReg))), dest);
                return true;
            case 0x26: // SUBi
                vuApplyDest4(vd, vuFloatSub4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x27: // MSUBi
                vuApplyDest4(vd, vuMsub4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x28: // ADD
                vuApplyDest4(vd, vuFloatAdd4(vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            case 0x29: // MADD
                vuApplyDest4(vd, vuMadd4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            case 0x2A: // MUL
                vuApplyDest4(vd, vuMul4(vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            case 0x2B: // MAX
                vuApplyDest4(vd, vuMax4(vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            case 0x2C: // SUB
                vuApplyDest4(vd, vuFloatSub4(vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            case 0x2D: // MSUB
                vuApplyDest4(vd, vuMsub4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            case 0x2E: // OPMSUB
            {
                const VuVec4 lhs = vuCrossLeft4(vuNormalize4(vuLoad4(vsRaw)));
                const VuVec4 rhs = vuCrossRight4(vuNormalize4(vuLoad4(vtRaw)));
                const VuVec4 r = vuZeroLaneW4(vuMsub4(vuNormalize4(vuLoad4(accRaw)), lhs, rhs));
                vuApplyDest4(vd, r, dest);
                return true;
            }
            case 0x2F: // MINI
                vuApplyDest4(vd, vuMin4(vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            default:
                return false;
            }
        }

        if (op >= 0x3Cu)
        {
            const uint8_t specialOp = static_cast<uint8_t>((instr & 0x3u) | ((instr >> 4) & 0x7Cu));
            switch (specialOp)
            {
            case 0x00:
            case 0x01:
            case 0x02:
            case 0x03: // ADDAbc
                if (dest != 0u)
                    vuApplyDest4(accDst, vuFloatAdd4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[specialOp & 3u]))), dest);
                return true;
            case 0x04:
            case 0x05:
            case 0x06:
            case 0x07: // SUBAbc
                if (dest != 0u)
                    vuApplyDest4(accDst, vuFloatSub4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[specialOp & 3u]))), dest);
                return true;
            case 0x08:
            case 0x09:
            case 0x0A:
            case 0x0B: // MADDAbc
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMadd4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[specialOp & 3u]))), dest);
                return true;
            case 0x0C:
            case 0x0D:
            case 0x0E:
            case 0x0F: // MSUBAbc
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMsub4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[specialOp & 3u]))), dest);
                return true;
            case 0x18:
            case 0x19:
            case 0x1A:
            case 0x1B: // MULAbc
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMul4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(vtRaw[specialOp & 3u]))), dest);
                return true;
            case 0x1C: // MULAq
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMul4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(qReg))), dest);
                return true;
            case 0x1D: // ABS
                if (dest != 0u)
                    vuApplyDest4(vtDest, vuAbs4(vuNormalize4(vuLoad4(vsRaw))), dest);
                return true;
            case 0x1E: // MULAi
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMul4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x20: // ADDAq
                if (dest != 0u)
                    vuApplyDest4(accDst, vuFloatAdd4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(qReg))), dest);
                return true;
            case 0x21: // MADDAq
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMadd4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(qReg))), dest);
                return true;
            case 0x22: // ADDAi
                if (dest != 0u)
                    vuApplyDest4(accDst, vuFloatAdd4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x23: // MADDAi
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMadd4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x24: // SUBAq
                if (dest != 0u)
                    vuApplyDest4(accDst, vuFloatSub4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(qReg))), dest);
                return true;
            case 0x25: // MSUBAq
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMsub4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(qReg))), dest);
                return true;
            case 0x26: // SUBAi
                if (dest != 0u)
                    vuApplyDest4(accDst, vuFloatSub4(vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x27: // MSUBAi
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMsub4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuSplat4(normalizeOperandFast(iReg))), dest);
                return true;
            case 0x28: // ADDA
                if (dest != 0u)
                    vuApplyDest4(accDst, vuFloatAdd4(vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            case 0x29: // MADDA
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMadd4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            case 0x2A: // MULA
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMul4(vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            case 0x2C: // SUBA
                if (dest != 0u)
                    vuApplyDest4(accDst, vuFloatSub4(vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            case 0x2D: // MSUBA
                if (dest != 0u)
                    vuApplyDest4(accDst, vuMsub4(vuNormalize4(vuLoad4(accRaw)), vuNormalize4(vuLoad4(vsRaw)), vuNormalize4(vuLoad4(vtRaw))), dest);
                return true;
            case 0x2E: // OPMULA
                if (dest != 0u)
                {
                    const VuVec4 lhs = vuCrossLeft4(vuNormalize4(vuLoad4(vsRaw)));
                    const VuVec4 rhs = vuCrossRight4(vuNormalize4(vuLoad4(vtRaw)));
                    vuApplyDest4(accDst, vuZeroLaneW4(vuMul4(lhs, rhs)), dest);
                }
                return true;
            default:
                return false;
            }
        }
        return false;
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

    if (t_vu1SkipFmacFlags) [[likely]]
    {
        if (execUpperNoFlagsSimd(instr, op, dest, vd, m_state.vf[ft], m_state.acc,
                                 vsRaw, vtRaw, accRaw, m_state.q, m_state.i))
            return;
    }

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
