#include "ps2_native_gamepad.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <Xinput.h>
#endif

bool ps2ReadXInputState(unsigned int index, PSXInputState &state) noexcept
{
    state = {};
#ifdef _WIN32
    if (index >= XUSER_MAX_COUNT)
        return false;
    XINPUT_STATE input{};
    if (::XInputGetState(index, &input) != ERROR_SUCCESS)
        return false;
    const auto &pad = input.Gamepad;
    state = {pad.wButtons, pad.bLeftTrigger, pad.bRightTrigger,
        pad.sThumbLX, pad.sThumbLY, pad.sThumbRX, pad.sThumbRY};
    return true;
#else
    (void)index;
    return false;
#endif
}
