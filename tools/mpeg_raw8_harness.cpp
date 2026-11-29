// Offline harness for ps2x::mpeg::Raw8Decoder: decodes an MPEG-2 elementary stream fed in fixed-size chunks
// (like a game's bitstream ring) and dumps one picture in RAW8 macroblock layout.
// usage: mpeg_raw8_harness <stream.m2v> <chunk bytes> <picture index> <out.raw8> [raster|column]
// Prints: pictures=<n> width=<w> height=<h> dumped=<index or -1>

#define PS2X_HAS_FFMPEG 1
#include "../ps2xRuntime/src/lib/Kernel/Stubs/MpegRaw8Decoder.inl"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>

int main(int argc, char **argv)
{
    if (argc < 5)
    {
        std::fprintf(stderr, "usage: %s stream.m2v chunk index out.raw8\n", argv[0]);
        return 2;
    }
    std::ifstream in(argv[1], std::ios::binary);
    const std::vector<uint8_t> stream((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const size_t chunk = static_cast<size_t>(std::strtoul(argv[2], nullptr, 10));
    const long want = std::strtol(argv[3], nullptr, 10);
    const auto order = (argc > 5 && std::strcmp(argv[5], "column") == 0) ? ps2x::mpeg::Raw8Decoder::MacroblockOrder::ColumnMajor
                                                                          : ps2x::mpeg::Raw8Decoder::MacroblockOrder::Raster;
    size_t pos = 0;
    ps2x::mpeg::Raw8Decoder decoder;
    const auto feed = [&](std::vector<uint8_t> &out) {
        if (pos >= stream.size())
            return false;
        const size_t n = std::min(chunk, stream.size() - pos);
        out.insert(out.end(), stream.begin() + static_cast<ptrdiff_t>(pos), stream.begin() + static_cast<ptrdiff_t>(pos + n));
        pos += n;
        return true;
    };
    long index = 0, dumped = -1;
    int w = 0, h = 0;
    for (;;)
    {
        const auto r = decoder.nextPicture(feed);
        if (r != ps2x::mpeg::Raw8Decoder::Result::Picture)
            break;
        w = decoder.width();
        h = decoder.height();
        if (index == want)
        {
            const uint32_t mbs = static_cast<uint32_t>(((w + 15) / 16) * ((h + 15) / 16));
            std::vector<uint8_t> out(static_cast<size_t>(mbs) * 384u);
            decoder.packRaw8(out.data(), mbs, order);
            std::ofstream(argv[4], std::ios::binary).write(reinterpret_cast<const char *>(out.data()), static_cast<std::streamsize>(out.size()));
            dumped = index;
        }
        ++index;
    }
    std::printf("pictures=%ld width=%d height=%d dumped=%ld\n", index, w, h, dumped);
    return 0;
}
