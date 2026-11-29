#pragma once

#include <cstdint>

// Width, in 640-per-scanline pixels, that the GS picture occupies on screen.
//
// The CRTC reads MAGH+1 video clocks (VCK) per framebuffer pixel. In NTSC/PAL a full scanline is 2560 VCK, i.e.
// 4 VCK per pixel of a 640-wide picture, so each presented pixel is (MAGH+1)/4 logical pixels wide. A game with
// a 512-wide framebuffer and MAGH=4 (AE3) therefore fills a 640-wide picture; presenting the 512 pixels 1:1
// squeezes the image.
//
// The stretch is computed per pixel (presentWidth * (MAGH+1) / 4) so a picture the presenter clamped to the
// host buffer keeps the hardware pixel aspect. It is only applied when DW spans an NTSC/PAL-length line
// (DW+1 >= 2048 VCK): progressive, HD and VESA modes use fewer VCK per pixel and are left 1:1 (the runtime does
// not track SMODE1, so their exact ratio is unknown here).
//
// Returns presentWidth when the register does not describe a usable picture or the stretch is outside 0.5x..4x.
inline uint32_t ps2DisplayLogicalWidth(uint64_t display, uint32_t presentWidth)
{
    const uint32_t dw = static_cast<uint32_t>((display >> 32) & 0x0FFFu);
    const uint32_t magh = static_cast<uint32_t>((display >> 23) & 0x0Fu);
    if (presentWidth == 0u || dw + 1u < 2048u)
        return presentWidth;
    const uint32_t logical = (presentWidth * (magh + 1u)) / 4u;
    if (logical < 64u || logical * 2u < presentWidth || logical > presentWidth * 4u)
        return presentWidth;
    return logical;
}

// Selects the DISPLAY register of the circuit the presenter reads: circuit 1 when PMODE.EN1 is set and it
// is configured, otherwise circuit 2 (mirrors GSCpuBackend::PresentFromLocalMemory). When both circuits are
// merged the presenter's width is max(width1, width2); this still returns DISPLAY1 (known approximation).
inline uint64_t ps2ActiveDisplayRegister(uint64_t pmode, uint64_t display1, uint64_t dispfb1, uint64_t display2)
{
    const bool en1 = (pmode & 1u) != 0u;
    const bool configured1 = display1 != 0u || ((dispfb1 >> 9) & 0x3Fu) != 0u;
    return (en1 && configured1) ? display1 : display2;
}
