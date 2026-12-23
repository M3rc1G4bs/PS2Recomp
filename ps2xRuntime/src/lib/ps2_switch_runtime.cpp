#if defined(PLATFORM_SWITCH) || defined(__SWITCH__)

#include <switch.h>
#include "raylib.h"

#if defined(__ARM_NEON) || defined(__aarch64__)
#include <arm_neon.h>
#define PS2X_SWITCH_HAS_NEON 1
#else
#define PS2X_SWITCH_HAS_NEON 0
#endif

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace
{
    constexpr int kScreenWidth = 1280;
    constexpr int kScreenHeight = 720;

    static Framebuffer s_fb;
    static bool s_fbInitialized = false;
    static void *s_linearFb = nullptr;
    static u32 s_fbStride = 0;

    static PadState s_pad;
    static bool s_padInitialized = false;

    // Guest texture tracking (must own pixel buffer because callers may free source Image before DrawTexturePro)
    static std::vector<uint32_t> s_guestTexture;
    static int s_texWidth = 640;
    static int s_texHeight = 448;
    static bool s_hasNewFrame = false;

    // Deferred margin-only clear state to avoid clearing the full 1280x720 framebuffer twice per frame
    static uint32_t s_clearColor = 0xFF000000u;
    static bool s_clearPending = false;
    static bool s_drewFrame = false;

    // Cached horizontal resample LUT for the active source/dest rect
    static uint16_t s_xMap[kScreenWidth];
    static int s_mapSx0 = -1;
    static int s_mapSw = -1;
    static int s_mapRawDx0 = -1;
    static int s_mapRawDw = -1;
    static int s_mapDx0 = -1;
    static int s_mapDw = -1;
    static bool s_mapFlipX = false;

    static int s_targetFps = 60;

    inline uint32_t packColorRGBA(Color color)
    {
        return (static_cast<uint32_t>(color.a) << 24) |
               (static_cast<uint32_t>(color.b) << 16) |
               (static_cast<uint32_t>(color.g) << 8) |
               static_cast<uint32_t>(color.r);
    }

    inline void fillSpanU32(uint32_t *dst, int count, uint32_t value)
    {
        if (count <= 0)
            return;

#if PS2X_SWITCH_HAS_NEON
        const uint32x4_t v = vdupq_n_u32(value);
        int x = 0;
        for (; x + 16 <= count; x += 16)
        {
            vst1q_u32(dst + x + 0, v);
            vst1q_u32(dst + x + 4, v);
            vst1q_u32(dst + x + 8, v);
            vst1q_u32(dst + x + 12, v);
        }
        for (; x + 4 <= count; x += 4)
        {
            vst1q_u32(dst + x, v);
        }
        for (; x < count; ++x)
        {
            dst[x] = value;
        }
#else
        std::fill_n(dst, count, value);
#endif
    }

    inline void streamRowToFb(uint32_t *dst, const uint32_t *src, int count)
    {
        if (count <= 0)
            return;

#if PS2X_SWITCH_HAS_NEON
        int x = 0;
        for (; x + 16 <= count; x += 16)
        {
            uint32x4_t v0 = vld1q_u32(src + x + 0);
            uint32x4_t v1 = vld1q_u32(src + x + 4);
            uint32x4_t v2 = vld1q_u32(src + x + 8);
            uint32x4_t v3 = vld1q_u32(src + x + 12);
            vst1q_u32(dst + x + 0, v0);
            vst1q_u32(dst + x + 4, v1);
            vst1q_u32(dst + x + 8, v2);
            vst1q_u32(dst + x + 12, v3);
        }
        for (; x + 4 <= count; x += 4)
        {
            vst1q_u32(dst + x, vld1q_u32(src + x));
        }
        for (; x < count; ++x)
        {
            dst[x] = src[x];
        }
#else
        std::memcpy(dst, src, static_cast<size_t>(count) * sizeof(uint32_t));
#endif
    }

    inline void sampleRow2x(uint32_t *dstRowBuf, const uint32_t *srcRow, int sw)
    {
#if PS2X_SWITCH_HAS_NEON
        int sx = 0;
        for (; sx + 4 <= sw; sx += 4)
        {
            uint32x4_t p = vld1q_u32(srcRow + sx);
            uint32x4x2_t dup = vzipq_u32(p, p);
            vst1q_u32(dstRowBuf + sx * 2 + 0, dup.val[0]);
            vst1q_u32(dstRowBuf + sx * 2 + 4, dup.val[1]);
        }
        for (; sx < sw; ++sx)
        {
            const uint32_t px = srcRow[sx];
            dstRowBuf[sx * 2 + 0] = px;
            dstRowBuf[sx * 2 + 1] = px;
        }
#else
        for (int sx = 0; sx < sw; ++sx)
        {
            const uint32_t px = srcRow[sx];
            dstRowBuf[sx * 2 + 0] = px;
            dstRowBuf[sx * 2 + 1] = px;
        }
#endif
    }

    inline void updateXMap(int sx0, int sw, int rawDx0, int rawDw, int dx0, int dw, bool flipX)
    {
        if (s_mapSx0 == sx0 && s_mapSw == sw &&
            s_mapRawDx0 == rawDx0 && s_mapRawDw == rawDw &&
            s_mapDx0 == dx0 && s_mapDw == dw &&
            s_mapFlipX == flipX)
        {
            return;
        }

        const int xOffset = dx0 - rawDx0;
        for (int x = 0; x < dw; ++x)
        {
            int relX = static_cast<int>((static_cast<int64_t>(x + xOffset) * sw) / rawDw);
            if (relX < 0)
                relX = 0;
            else if (relX >= sw)
                relX = sw - 1;

            const int srcX = flipX ? (sx0 + sw - 1 - relX) : (sx0 + relX);
            s_xMap[x] = static_cast<uint16_t>(srcX);
        }

        s_mapSx0 = sx0;
        s_mapSw = sw;
        s_mapRawDx0 = rawDx0;
        s_mapRawDw = rawDw;
        s_mapDx0 = dx0;
        s_mapDw = dw;
        s_mapFlipX = flipX;
    }

    inline float normalizeStickAxis(s32 raw, bool invert)
    {
        float value = static_cast<float>(raw) / 32767.0f;
        if (invert)
            value = -value;
        return std::clamp(value, -1.0f, 1.0f);
    }
}

extern "C"
{
    void SetConfigFlags(unsigned int)
    {
    }

    void InitWindow(int width, int height, const char *title)
    {
        (void)width;
        (void)height;
        (void)title;

        // Initialize romfs if available
        romfsInit();

        // Initialize default input for Switch
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeAny(&s_pad);
        s_padInitialized = true;

        // Create linear 1280x720 framebuffer (native Switch screen resolution)
        Result rc = framebufferCreate(&s_fb, nwindowGetDefault(), kScreenWidth, kScreenHeight, PIXEL_FORMAT_RGBA_8888, 2);
        if (R_SUCCEEDED(rc))
        {
            rc = framebufferMakeLinear(&s_fb);
            if (R_SUCCEEDED(rc))
            {
                s_fbInitialized = true;
            }
        }

        s_guestTexture.resize(640 * 512, 0);
    }

    bool WindowShouldClose(void)
    {
        return !appletMainLoop();
    }

    void CloseWindow(void)
    {
        if (s_fbInitialized)
        {
            framebufferClose(&s_fb);
            s_fbInitialized = false;
        }
        romfsExit();
    }

    bool IsWindowReady(void)
    {
        return s_fbInitialized;
    }

    int GetScreenWidth(void)
    {
        return kScreenWidth;
    }

    int GetScreenHeight(void)
    {
        return kScreenHeight;
    }

    void SetTargetFPS(int fps)
    {
        s_targetFps = fps > 0 ? fps : 60;
    }

    int GetFPS(void)
    {
        return s_targetFps;
    }

    void BeginDrawing(void)
    {
        if (s_padInitialized)
        {
            padUpdate(&s_pad);
        }

        s_clearPending = false;
        s_drewFrame = false;

        if (s_fbInitialized)
        {
            s_linearFb = framebufferBegin(&s_fb, &s_fbStride);
        }
    }

    void EndDrawing(void)
    {
        if (s_fbInitialized && s_linearFb)
        {
            if (s_clearPending && !s_drewFrame)
            {
                uint32_t *dstBase = reinterpret_cast<uint32_t *>(s_linearFb);
                const int strideDwords = static_cast<int>(s_fbStride / 4u);
                if (strideDwords >= kScreenWidth)
                {
                    for (int y = 0; y < kScreenHeight; ++y)
                    {
                        fillSpanU32(dstBase + y * strideDwords, kScreenWidth, s_clearColor);
                    }
                }
            }
            s_clearPending = false;
            s_drewFrame = false;
            framebufferEnd(&s_fb);
            s_linearFb = nullptr;
        }
    }

    void ClearBackground(Color color)
    {
        if (!s_linearFb || !s_fbInitialized)
            return;

        // Defer clear so DrawTexturePro only clears pillarbox/letterbox margins once per scanline.
        s_clearColor = packColorRGBA(color);
        s_clearPending = true;
        s_drewFrame = false;
    }

    Image GenImageColor(int width, int height, Color color)
    {
        Image img{};
        img.width = width;
        img.height = height;
        img.mipmaps = 1;
        img.format = 7; // RGBA
        img.data = std::malloc(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
        if (img.data)
        {
            const uint32_t c = packColorRGBA(color);
            uint32_t *p = reinterpret_cast<uint32_t *>(img.data);
            std::fill_n(p, static_cast<size_t>(width) * static_cast<size_t>(height), c);
        }
        return img;
    }

    void UnloadImage(Image image)
    {
        if (image.data)
        {
            std::free(image.data);
        }
    }

    Texture2D LoadTextureFromImage(Image image)
    {
        Texture2D tex{};
        tex.id = 1;
        tex.width = image.width;
        tex.height = image.height;
        tex.mipmaps = image.mipmaps;
        tex.format = image.format;
        return tex;
    }

    void UpdateTexture(Texture2D texture, const void *pixels)
    {
        if (!pixels)
            return;

        const int w = texture.width > 0 ? texture.width : 640;
        const int h = texture.height > 0 ? texture.height : 448;
        const size_t totalPixels = static_cast<size_t>(w) * static_cast<size_t>(h);

        if (s_guestTexture.size() < totalPixels)
        {
            s_guestTexture.resize(totalPixels);
        }
        s_texWidth = w;
        s_texHeight = h;
        std::memcpy(s_guestTexture.data(), pixels, totalPixels * sizeof(uint32_t));
        s_hasNewFrame = true;
    }

    void UnloadTexture(Texture2D)
    {
    }

    void DrawTexturePro(Texture2D texture, Rectangle source, Rectangle dest, Vector2 origin, float rotation, Color tint)
    {
        (void)texture;
        (void)rotation;
        (void)tint;

        if (!s_linearFb || !s_fbInitialized || s_guestTexture.empty() || s_texWidth <= 0 || s_texHeight <= 0)
            return;

        const int strideDwords = static_cast<int>(s_fbStride / 4u);
        if (strideDwords < kScreenWidth)
            return;

        // Resolve source rectangle (respects presentWidth x presentHeight instead of full 640x512 backing texture)
        const bool flipX = (source.width < 0.0f);
        const bool flipY = (source.height < 0.0f);
        const float srcWFloat = (source.width != 0.0f) ? std::fabs(source.width) : static_cast<float>(s_texWidth);
        const float srcHFloat = (source.height != 0.0f) ? std::fabs(source.height) : static_cast<float>(s_texHeight);

        const int sx0 = std::clamp(static_cast<int>(std::lround(source.x)), 0, s_texWidth - 1);
        const int sy0 = std::clamp(static_cast<int>(std::lround(source.y)), 0, s_texHeight - 1);
        const int sw = std::clamp(static_cast<int>(std::lround(srcWFloat)), 1, s_texWidth - sx0);
        const int sh = std::clamp(static_cast<int>(std::lround(srcHFloat)), 1, s_texHeight - sy0);

        // Resolve destination rectangle (aspect-correct pillarboxed/letterboxed in 1280x720)
        int rawDx0 = 0;
        int rawDy0 = 0;
        int rawDw = kScreenWidth;
        int rawDh = kScreenHeight;
        if (dest.width > 0.0f && dest.height > 0.0f)
        {
            rawDx0 = static_cast<int>(std::lround(dest.x - origin.x));
            rawDy0 = static_cast<int>(std::lround(dest.y - origin.y));
            rawDw = std::max(1, static_cast<int>(std::lround(dest.width)));
            rawDh = std::max(1, static_cast<int>(std::lround(dest.height)));
        }

        const int dx0 = std::clamp(rawDx0, 0, kScreenWidth);
        const int dy0 = std::clamp(rawDy0, 0, kScreenHeight);
        const int dx1 = std::clamp(rawDx0 + rawDw, 0, kScreenWidth);
        const int dy1 = std::clamp(rawDy0 + rawDh, 0, kScreenHeight);
        const int dw = dx1 - dx0;
        const int dh = dy1 - dy0;
        if (dw <= 0 || dh <= 0)
            return;

        uint32_t *dstBase = reinterpret_cast<uint32_t *>(s_linearFb);
        const uint32_t *srcBase = s_guestTexture.data();
        const bool clearMargins = s_clearPending;
        const uint32_t clearColor = s_clearColor;

        const bool fast1x = (!flipX) && (rawDw == sw) && (dx0 == rawDx0) && (dw == sw);
        const bool fast2x = (!flipX) && (rawDw == sw * 2) && (dx0 == rawDx0) && (dw == rawDw);
        if (!fast1x && !fast2x)
        {
            updateXMap(sx0, sw, rawDx0, rawDw, dx0, dw, flipX);
        }

        // Top letterbox margin
        if (clearMargins)
        {
            for (int y = 0; y < dy0; ++y)
            {
                fillSpanU32(dstBase + y * strideDwords, kScreenWidth, clearColor);
            }
        }

        // L1-cached staging row: avoids uncached read-back from write-combined linear framebuffer
        // when duplicating vertical rows (~38% of rows for 448 -> 720) and maximizes 64-byte WC bursts.
        alignas(64) uint32_t rowBuf[kScreenWidth];
        int prevSrcY = -1;

        for (int y = dy0; y < dy1; ++y)
        {
            int relY = static_cast<int>((static_cast<int64_t>(y - rawDy0) * sh) / rawDh);
            if (relY < 0)
                relY = 0;
            else if (relY >= sh)
                relY = sh - 1;
            const int srcY = flipY ? (sy0 + sh - 1 - relY) : (sy0 + relY);

            if (srcY != prevSrcY)
            {
                const uint32_t *srcRow = srcBase + static_cast<size_t>(srcY) * static_cast<size_t>(s_texWidth);
                if (fast2x)
                {
                    sampleRow2x(rowBuf, srcRow + sx0, sw);
                }
                else if (fast1x)
                {
                    std::memcpy(rowBuf, srcRow + sx0, static_cast<size_t>(dw) * sizeof(uint32_t));
                }
                else
                {
                    int x = 0;
                    for (; x + 4 <= dw; x += 4)
                    {
                        rowBuf[x + 0] = srcRow[s_xMap[x + 0]];
                        rowBuf[x + 1] = srcRow[s_xMap[x + 1]];
                        rowBuf[x + 2] = srcRow[s_xMap[x + 2]];
                        rowBuf[x + 3] = srcRow[s_xMap[x + 3]];
                    }
                    for (; x < dw; ++x)
                    {
                        rowBuf[x] = srcRow[s_xMap[x]];
                    }
                }
                prevSrcY = srcY;
            }

            // Strictly sequential left-to-right scanline writes into write-combined linear framebuffer
            uint32_t *dstRow = dstBase + y * strideDwords;
            if (clearMargins && dx0 > 0)
            {
                fillSpanU32(dstRow, dx0, clearColor);
            }
            streamRowToFb(dstRow + dx0, rowBuf, dw);
            if (clearMargins && dx1 < kScreenWidth)
            {
                fillSpanU32(dstRow + dx1, kScreenWidth - dx1, clearColor);
            }
        }

        // Bottom letterbox margin
        if (clearMargins)
        {
            for (int y = dy1; y < kScreenHeight; ++y)
            {
                fillSpanU32(dstBase + y * strideDwords, kScreenWidth, clearColor);
            }
        }

        s_drewFrame = true;
    }

    void InitAudioDevice(void) {}
    void CloseAudioDevice(void) {}
    bool IsAudioDeviceReady(void) { return false; }

    Wave LoadWaveFromMemory(const char *, const unsigned char *, int) { return Wave{}; }
    void UnloadWave(Wave) {}
    Sound LoadSoundFromWave(Wave) { return Sound{}; }
    void UnloadSound(Sound) {}
    void PlaySound(Sound) {}
    void StopSound(Sound) {}
    bool IsSoundPlaying(Sound) { return false; }
    void SetSoundPitch(Sound, float) {}
    void SetSoundVolume(Sound, float) {}

    bool IsGamepadAvailable(int gamepad)
    {
        return gamepad == 0 && s_padInitialized;
    }

    bool IsGamepadButtonDown(int gamepad, int button)
    {
        if (gamepad != 0 || !s_padInitialized)
            return false;

        const u64 cur = padGetButtons(&s_pad);

        switch (button)
        {
        case GAMEPAD_BUTTON_LEFT_FACE_UP:    return (cur & HidNpadButton_Up) != 0;
        case GAMEPAD_BUTTON_LEFT_FACE_DOWN:  return (cur & HidNpadButton_Down) != 0;
        case GAMEPAD_BUTTON_LEFT_FACE_LEFT:  return (cur & HidNpadButton_Left) != 0;
        case GAMEPAD_BUTTON_LEFT_FACE_RIGHT: return (cur & HidNpadButton_Right) != 0;

        case GAMEPAD_BUTTON_RIGHT_FACE_DOWN: return (cur & HidNpadButton_B) != 0; // Cross
        case GAMEPAD_BUTTON_RIGHT_FACE_RIGHT:return (cur & HidNpadButton_A) != 0; // Circle
        case GAMEPAD_BUTTON_RIGHT_FACE_LEFT: return (cur & HidNpadButton_Y) != 0; // Square
        case GAMEPAD_BUTTON_RIGHT_FACE_UP:   return (cur & HidNpadButton_X) != 0; // Triangle

        case GAMEPAD_BUTTON_LEFT_TRIGGER_1:  return (cur & HidNpadButton_L) != 0;
        case GAMEPAD_BUTTON_RIGHT_TRIGGER_1: return (cur & HidNpadButton_R) != 0;
        case GAMEPAD_BUTTON_LEFT_TRIGGER_2:  return (cur & HidNpadButton_ZL) != 0;
        case GAMEPAD_BUTTON_RIGHT_TRIGGER_2: return (cur & HidNpadButton_ZR) != 0;

        case GAMEPAD_BUTTON_MIDDLE_LEFT:     return (cur & HidNpadButton_Minus) != 0; // Select
        case GAMEPAD_BUTTON_MIDDLE_RIGHT:    return (cur & HidNpadButton_Plus) != 0;  // Start
        case GAMEPAD_BUTTON_LEFT_THUMB:      return (cur & HidNpadButton_StickL) != 0;
        case GAMEPAD_BUTTON_RIGHT_THUMB:     return (cur & HidNpadButton_StickR) != 0;
        default: return false;
        }
    }

    float GetGamepadAxisMovement(int gamepad, int axis)
    {
        if (gamepad != 0 || !s_padInitialized)
            return 0.0f;

        switch (axis)
        {
        case GAMEPAD_AXIS_LEFT_X:
            return normalizeStickAxis(padGetStickPos(&s_pad, 0).x, false);
        case GAMEPAD_AXIS_LEFT_Y:
            return normalizeStickAxis(padGetStickPos(&s_pad, 0).y, true);
        case GAMEPAD_AXIS_RIGHT_X:
            return normalizeStickAxis(padGetStickPos(&s_pad, 1).x, false);
        case GAMEPAD_AXIS_RIGHT_Y:
            return normalizeStickAxis(padGetStickPos(&s_pad, 1).y, true);
        default:
            return 0.0f;
        }
    }

    bool IsKeyDown(int)
    {
        return false;
    }

    bool IsKeyPressed(int)
    {
        return false;
    }
}

#endif // PLATFORM_SWITCH
