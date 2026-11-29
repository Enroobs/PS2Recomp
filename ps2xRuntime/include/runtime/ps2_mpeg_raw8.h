#pragma once
// Host MPEG-2 decoder that hands out pictures in the PS2 IPU's macroblock layouts.
//
// Games that link Sony's libmpeg decode movies through the IPU, which this runtime does not emulate. A game
// override can replace libmpeg's "get picture" call with this decoder: it pulls elementary-stream bytes through a
// caller-supplied feed (so the game's own bitstream ring stays the source of truth), decodes one picture per call
// in display order, and writes it the way the IPU would:
//   RAW8  : per macroblock 384 bytes = Y 16x16, Cb 8x8, Cr 8x8 (unsigned samples, no range conversion)
//   RGB32 : per macroblock 1024 bytes = 16x16 RGBA, alpha 0x80 (BT.601, studio range input)
// Macroblock order is selectable: Sony libmpeg's GetPicture output (what AE3 consumes) is column-major, i.e.
// macroblock i is at column i / mbHeight, row i % mbHeight. Raster (row-major) order is also available.
//
// The implementation lives in src/lib/Kernel/Stubs/MpegRaw8Decoder.inl (FFmpeg); without FFmpeg every call
// reports End.

#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

namespace ps2x::mpeg
{
    class Raw8Decoder
    {
    public:
        // Appends the next chunk of elementary-stream bytes to `out`. Returns false when the stream has no more
        // data (the decoder then drains its delayed pictures and finally reports End).
        using Feed = std::function<bool(std::vector<uint8_t> &out)>;

        enum class MacroblockOrder
        {
            ColumnMajor, // libmpeg GetPicture layout
            Raster,
        };

        enum class Result
        {
            Picture, // a new picture is available (width()/height()/pack*())
            End,     // stream exhausted and fully drained
            Error,   // decoder could not be created; treat like End
        };

        Raw8Decoder();
        ~Raw8Decoder();
        Raw8Decoder(const Raw8Decoder &) = delete;
        Raw8Decoder &operator=(const Raw8Decoder &) = delete;

        void reset();
        Result nextPicture(const Feed &feed);

        // True once the stream is fully drained: the picture just returned (if any) was the last one. Lets a caller
        // signal end-of-stream in the same call that delivers the final picture, as libmpeg does.
        [[nodiscard]] bool finished() const noexcept;

        [[nodiscard]] int width() const noexcept;
        [[nodiscard]] int height() const noexcept;
        [[nodiscard]] uint64_t picturesDecoded() const noexcept;

        // Write `macroblocks` macroblocks of the current picture. Macroblocks beyond the picture are filled with
        // black (Y=0x10, Cb=Cr=0x80 / RGB 0,0,0). `columnHeight` = macroblock rows per column in the destination
        // (column-major only; 0 = the picture's own height). Returns false if there is no current picture.
        // Decoding stops at a sequence end code (00 00 01 B7) in the fed bytes, as libmpeg does.
        bool packRaw8(uint8_t *dst, uint32_t macroblocks, MacroblockOrder order = MacroblockOrder::ColumnMajor,
                      uint32_t columnHeight = 0u) const;
        bool packRgb32(uint8_t *dst, uint32_t macroblocks, MacroblockOrder order = MacroblockOrder::ColumnMajor,
                       uint32_t columnHeight = 0u) const;

        // Black in the given layout, for callers that have no picture yet.
        static void fillBlackRaw8(uint8_t *dst, uint32_t macroblocks);

    private:
        struct Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
