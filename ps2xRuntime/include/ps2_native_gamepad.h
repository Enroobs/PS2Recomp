#pragma once

#include <cstdint>

// Raw, read-only Windows controller state. Keep platform headers away from
// raylib's similarly named window functions and keep translation testable.
struct PSXInputState
{
    uint16_t buttons = 0u;
    uint8_t leftTrigger = 0u, rightTrigger = 0u;
    int16_t leftX = 0, leftY = 0, rightX = 0, rightY = 0;
};

bool ps2ReadXInputState(unsigned int index, PSXInputState &state) noexcept;
