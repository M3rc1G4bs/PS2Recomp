#include "runtime/ps2_pad.h"
#include "ps2_host_backend.h"
#include <chrono>
#include <cstdlib>
#include <cstring>

namespace
{
    constexpr uint8_t kPadAnalogMarker = 0x73;
    constexpr uint8_t kPadStickCenter = 0x80;

    constexpr uint16_t PAD_LEFT = 0x0080u;
    constexpr uint16_t PAD_DOWN = 0x0040u;
    constexpr uint16_t PAD_RIGHT = 0x0020u;
    constexpr uint16_t PAD_UP = 0x0010u;
    constexpr uint16_t PAD_START = 0x0008u;
    constexpr uint16_t PAD_R3 = 0x0004u;
    constexpr uint16_t PAD_L3 = 0x0002u;
    constexpr uint16_t PAD_SELECT = 0x0001u;
    constexpr uint16_t PAD_SQUARE = 0x8000u;
    constexpr uint16_t PAD_CROSS = 0x4000u;
    constexpr uint16_t PAD_CIRCLE = 0x2000u;
    constexpr uint16_t PAD_TRIANGLE = 0x1000u;
    constexpr uint16_t PAD_R1 = 0x0800u;
    constexpr uint16_t PAD_L1 = 0x0400u;
    constexpr uint16_t PAD_R2 = 0x0200u;
    constexpr uint16_t PAD_L2 = 0x0100u;
}

bool PSPadBackend::readState(int /*port*/, int /*slot*/, uint8_t *data, size_t size)
{
    if (!data || size < 32)
        return false;

    std::memset(data, 0, 32);
    data[0] = 0x01;
    data[1] = kPadAnalogMarker;
    data[2] = 0xFF;
    data[3] = 0xFF;
    data[4] = data[5] = data[6] = data[7] = kPadStickCenter;

    uint16_t btns = 0xFFFFu;
    constexpr int kGamepad = 0;
    const bool useGamepad = IsGamepadAvailable(kGamepad);
    auto clearBit = [&btns](uint16_t mask)
    { btns &= ~mask; };

    if (useGamepad)
    {
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_UP))
            clearBit(PAD_UP);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_DOWN))
            clearBit(PAD_DOWN);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_LEFT))
            clearBit(PAD_LEFT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_FACE_RIGHT))
            clearBit(PAD_RIGHT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_DOWN))
            clearBit(PAD_CROSS);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_RIGHT))
            clearBit(PAD_CIRCLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_LEFT))
            clearBit(PAD_SQUARE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_FACE_UP))
            clearBit(PAD_TRIANGLE);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_1))
            clearBit(PAD_L1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_1))
            clearBit(PAD_R1);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_TRIGGER_2))
            clearBit(PAD_L2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_TRIGGER_2))
            clearBit(PAD_R2);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_RIGHT))
            clearBit(PAD_START);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_MIDDLE_LEFT))
            clearBit(PAD_SELECT);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_LEFT_THUMB))
            clearBit(PAD_L3);
        if (IsGamepadButtonDown(kGamepad, GAMEPAD_BUTTON_RIGHT_THUMB))
            clearBit(PAD_R3);

        float lx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_X);
        float ly = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_LEFT_Y);
        float rx = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_X);
        float ry = GetGamepadAxisMovement(kGamepad, GAMEPAD_AXIS_RIGHT_Y);
        data[6] = static_cast<uint8_t>(128 + lx * 127);
        data[7] = static_cast<uint8_t>(128 + ly * 127);
        data[4] = static_cast<uint8_t>(128 + rx * 127);
        data[5] = static_cast<uint8_t>(128 + ry * 127);
    }
    else
    {
        if (IsKeyDown(KEY_UP) || IsKeyDown(KEY_W))
            clearBit(PAD_UP);
        if (IsKeyDown(KEY_DOWN) || IsKeyDown(KEY_S))
            clearBit(PAD_DOWN);
        if (IsKeyDown(KEY_LEFT) || IsKeyDown(KEY_A))
            clearBit(PAD_LEFT);
        if (IsKeyDown(KEY_RIGHT) || IsKeyDown(KEY_D))
            clearBit(PAD_RIGHT);
        if (IsKeyDown(KEY_X) || IsKeyDown(KEY_SPACE))
            clearBit(PAD_CROSS);
        if (IsKeyDown(KEY_C) || IsKeyDown(KEY_ESCAPE))
            clearBit(PAD_CIRCLE);
        if (IsKeyDown(KEY_Z) || IsKeyDown(KEY_KP_0))
            clearBit(PAD_SQUARE);
        if (IsKeyDown(KEY_V) || IsKeyDown(KEY_KP_1))
            clearBit(PAD_TRIANGLE);
        if (IsKeyDown(KEY_Q))
            clearBit(PAD_L1);
        if (IsKeyDown(KEY_E))
            clearBit(PAD_R1);
        if (IsKeyDown(KEY_LEFT_SHIFT))
            clearBit(PAD_L2);
        if (IsKeyDown(KEY_RIGHT_SHIFT))
            clearBit(PAD_R2);
        if (IsKeyDown(KEY_ENTER))
            clearBit(PAD_START);
        if (IsKeyDown(KEY_TAB))
            clearBit(PAD_SELECT);
    }

    if (const char *autoEnv = std::getenv("PS2X_AUTO_INPUT"))
    {
        const int autoMode = std::atoi(autoEnv);
        if (autoMode == 1)
        {
            static uint32_t s_padPollCount = 0u;
            static const auto s_autoStart = std::chrono::steady_clock::now();
            ++s_padPollCount;
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - s_autoStart)
                                       .count();
            const bool timedStartPulse =
                (elapsedMs >= 42000 && elapsedMs < 42600) ||
                (elapsedMs >= 75000 && elapsedMs < 75600) ||
                (elapsedMs >= 90000 && elapsedMs < 90600) ||
                (elapsedMs >= 105000 && elapsedMs < 105600);
            if (s_padPollCount < 100u)
            {
                if (s_padPollCount >= 60u && s_padPollCount < 66u)
                {
                    clearBit(PAD_START);
                }
                else if (s_padPollCount >= 90u && s_padPollCount < 96u)
                {
                    clearBit(PAD_CROSS);
                }
            }
            else
            {
                if ((s_padPollCount >= 115u && s_padPollCount < 119u) || timedStartPulse)
                {
                    clearBit(PAD_START);
                }
                else
                {
                    const uint32_t phase = (s_padPollCount - 100u) % 45u;
                    if (phase >= 20u && phase < 24u)
                    {
                        clearBit(PAD_CROSS);
                    }
                    else if (s_padPollCount >= 220u)
                    {
                        // Push left stick forward to skate/move once live gameplay begins
                        data[7] = 0x20;
                    }
                }
            }
        }
        else if (autoMode == 2)
        {
            // Classic Mode direct-to-gameplay autonomous driver
            static uint32_t s_padPollCount2 = 0u;
            static const auto s_autoStart2 = std::chrono::steady_clock::now();
            ++s_padPollCount2;
            const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now() - s_autoStart2)
                                       .count();
            static uint32_t s_downPolls = 0u;
            static uint32_t s_upPolls = 0u;
            if (elapsedMs < 9500)
            {
                if ((s_padPollCount2 >= 60u && s_padPollCount2 < 66u) ||
                    (s_padPollCount2 >= 115u && s_padPollCount2 < 119u))
                {
                    clearBit(PAD_START);
                }
            }
            else if (elapsedMs >= 13000 && s_downPolls < 3u)
            {
                // Poll-counted tap (immune to menu transition pauses): STORY MODE -> CLASSIC MODE
                ++s_downPolls;
                clearBit(PAD_DOWN);
            }
            else if (elapsedMs >= 28000 && s_upPolls < 3u)
            {
                // Poll-counted tap: wrap ENTER INITIALS cursor from '1' -> 'Done'
                ++s_upPolls;
                clearBit(PAD_UP);
            }
            else if (elapsedMs >= 15000 && elapsedMs < 65000 && s_downPolls >= 3u)
            {
                // Confirm CLASSIC MODE -> Difficulty -> Done -> Level -> PLAY LEVEL
                if (((elapsedMs - 15000) % 2000) < 300)
                {
                    clearBit(PAD_CROSS);
                }
            }
            else if (elapsedMs >= 65000)
            {
                // Live gameplay: push left stick forward + periodic ollie (Cross) & flip trick (Square)
                data[7] = 0x20;
                const auto trickPhase = (elapsedMs - 65000) % 4000;
                if (trickPhase >= 1000 && trickPhase < 1400)
                {
                    clearBit(PAD_CROSS);
                }
                else if (trickPhase >= 1500 && trickPhase < 1850)
                {
                    clearBit(PAD_SQUARE);
                }
            }
        }
    }

    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    return true;
}
