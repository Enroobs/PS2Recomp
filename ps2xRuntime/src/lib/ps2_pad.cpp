#include "runtime/ps2_pad.h"
#include "ps2_host_backend.h"
#include <cstring>
#include <cstdlib>
#include <cmath>

extern void ps2xSafeLog(const char *fmt, ...);

#if defined(PS2X_HAS_SDL3) // SDL-FE
extern bool ps2xSdlActive();
extern bool ps2xSdlReadPad(uint16_t *btnsActiveLow, uint8_t *sticks);
#else
inline bool ps2xSdlActive() { return false; }
inline bool ps2xSdlReadPad(uint16_t *, uint8_t *) { return false; }
#endif

namespace
{
    // PS2X_GAMEPAD_INDEX=0..3 forces one host controller; anything else means "not set".
    int explicitGamepadIndex()
    {
        const char *value = std::getenv("PS2X_GAMEPAD_INDEX");
        return value && value[0] >= '0' && value[0] <= '3' && value[1] == '\0' ? value[0] - '0' : -1;
    }

    bool gamepadHasInput(int index)
    {
        for (int button = GAMEPAD_BUTTON_LEFT_FACE_UP; button <= GAMEPAD_BUTTON_RIGHT_THUMB; ++button)
            if (IsGamepadButtonDown(index, button))
                return true;
        for (int axis = GAMEPAD_AXIS_LEFT_X; axis <= GAMEPAD_AXIS_RIGHT_Y; ++axis)
            if (std::fabs(GetGamepadAxisMovement(index, axis)) > 0.5f)
                return true;
        return false;
    }

    // Returns -1 when no controller is connected, or when the forced slot is empty. Without an explicit index,
    // follows the controller that last had a button down or a stick deflected, and keeps it until another one
    // is used. A device that reports input all the time (stuck button, axis resting past 0.5) would keep the
    // selection; PS2X_GAMEPAD_INDEX is the way out in that case.
    int selectHostGamepad()
    {
        static const int forced = explicitGamepadIndex();
        if (forced >= 0)
            return IsGamepadAvailable(forced) ? forced : -1;
        static int active = -1;
        if (active >= 0 && IsGamepadAvailable(active) && gamepadHasInput(active))
            return active;
        for (int index = 0; index < 4; ++index)
            if (IsGamepadAvailable(index) && gamepadHasInput(index))
                return active = index;
        if (active < 0 || !IsGamepadAvailable(active))
        {
            active = -1;
            for (int index = 0; index < 4 && active < 0; ++index)
                if (IsGamepadAvailable(index))
                    active = index;
        }
        return active;
    }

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

    if (ps2xSdlActive()) // SDL-FE
    {
        uint16_t b = 0xFFFF;
        uint8_t s[4] = {0x80, 0x80, 0x80, 0x80};
        ps2xSdlReadPad(&b, s);
        data[4] = s[0];
        data[5] = s[1];
        data[6] = s[2];
        data[7] = s[3];
        data[2] = static_cast<uint8_t>(b & 0xFF);
        data[3] = static_cast<uint8_t>(b >> 8);
        return true;
    }

    uint16_t btns = 0xFFFFu;
    // The pad the player last used among the 4 raylib slots (PS2X_GAMEPAD_INDEX=0..3 forces one), logged when
    // it changes. Slot 0 can be a virtual pad (e.g. a keyboard's gamepad emulation); taking the first connected
    // slot hid a real controller in a later slot behind it.
    const int kGamepad = selectHostGamepad();
    const bool useGamepad = kGamepad >= 0;
    static int s_lastPad = -2;
    if (kGamepad != s_lastPad)
    {
        ps2xSafeLog("[pad] gamepad slot %d (%s)\n", kGamepad, kGamepad >= 0 ? GetGamepadName(kGamepad) : "none, keyboard");
        s_lastPad = kGamepad;
    }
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
        auto stick = [](float v) -> uint8_t
        {
            constexpr float kDead = 0.15f; // PERF-JG: per-axis deadzone, rescaled so full tilt still reaches 0/255
            if (v > -kDead && v < kDead)
                return 128;
            const float s = (v > 0.0f ? v - kDead : v + kDead) / (1.0f - kDead);
            const float o = 128.0f + s * 127.0f;
            return static_cast<uint8_t>(o < 0.0f ? 0.0f : (o > 255.0f ? 255.0f : o));
        };
        data[6] = stick(lx);
        data[7] = stick(ly);
        data[4] = stick(rx);
        data[5] = stick(ry);
    }
    // PERF-JG: the keyboard is always active (a phantom/unmapped pad in slot 0 used to disable it); keys only override a stick axis while pressed
    {
        // WASD = left stick, I/J/K/L = right stick (net), arrows = D-pad
        auto axis = [](uint8_t &out, int neg, int pos)
        {
            if (IsKeyDown(neg))
                out = 0;
            else if (IsKeyDown(pos))
                out = 255;
        };
        axis(data[6], KEY_A, KEY_D);
        axis(data[7], KEY_W, KEY_S);
        axis(data[4], KEY_J, KEY_L);
        axis(data[5], KEY_I, KEY_K);
        if (IsKeyDown(KEY_UP))
            clearBit(PAD_UP);
        if (IsKeyDown(KEY_DOWN))
            clearBit(PAD_DOWN);
        if (IsKeyDown(KEY_LEFT))
            clearBit(PAD_LEFT);
        if (IsKeyDown(KEY_RIGHT))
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

    data[2] = static_cast<uint8_t>(btns & 0xFF);
    data[3] = static_cast<uint8_t>(btns >> 8);
    return true;
}
