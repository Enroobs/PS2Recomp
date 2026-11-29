// Implementation of ps2x::mpeg::Raw8Decoder (see include/runtime/ps2_mpeg_raw8.h).
//
// Included at the end of MPEG.cpp (which already builds against FFmpeg) and compiled stand-alone by the offline
// harness (tools/mpeg_raw8_harness.cpp), so both exercise the same code. Self-contained: no runtime dependencies.

#include "runtime/ps2_mpeg_raw8.h"

#include <algorithm>
#include <cstring>
#include <deque>

#if !defined(PS2X_HAS_FFMPEG)
#define PS2X_HAS_FFMPEG 0
#endif

#if PS2X_HAS_FFMPEG
extern "C"
{
#include <libavcodec/avcodec.h>
#include <libavutil/frame.h>
#include <libavutil/pixfmt.h>
}
#endif

namespace ps2x::mpeg
{
    namespace raw8_detail
    {
        constexpr uint32_t kRaw8MacroblockBytes = 384u;
        constexpr uint32_t kRgb32MacroblockBytes = 1024u;
        // A feed that keeps returning "true" without data must not spin forever.
        constexpr int kMaxEmptyFeeds = 64;

        inline uint8_t clamp8(int value) noexcept
        {
            return static_cast<uint8_t>(value < 0 ? 0 : value > 255 ? 255 : value);
        }
    }

    struct Raw8Decoder::Impl
    {
#if PS2X_HAS_FFMPEG
        AVCodecContext *ctx = nullptr;
        AVCodecParserContext *parser = nullptr;
        AVPacket *packet = nullptr;
        AVFrame *frame = nullptr;
        AVFrame *current = nullptr;
        std::deque<AVFrame *> drained; // pictures left after the end-of-data flush
#endif
        std::vector<uint8_t> input;
        size_t inputPos = 0;
        uint32_t startCodeWindow = 0xFFFFFFFFu; // last four fed bytes, to find 00 00 01 B7 across chunk edges
        bool feedDone = false;   // no more bytes will be fed (feed said so, or a sequence end code was fed)
        bool draining = false;   // flush sent; only `drained` pictures remain
        bool haveCurrent = false;
        bool failed = false;
        uint64_t pictures = 0;

        ~Impl()
        {
#if PS2X_HAS_FFMPEG
            if (parser)
                av_parser_close(parser);
            if (ctx)
                avcodec_free_context(&ctx);
            if (packet)
                av_packet_free(&packet);
            if (frame)
                av_frame_free(&frame);
            if (current)
                av_frame_free(&current);
            for (AVFrame *f : drained)
                av_frame_free(&f);
#endif
        }

        bool create()
        {
#if PS2X_HAS_FFMPEG
            const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_MPEG2VIDEO);
            if (!codec)
                return false;
            ctx = avcodec_alloc_context3(codec);
            parser = av_parser_init(AV_CODEC_ID_MPEG2VIDEO);
            packet = av_packet_alloc();
            frame = av_frame_alloc();
            current = av_frame_alloc();
            if (!ctx || !parser || !packet || !frame || !current)
                return false;
            ctx->thread_count = 1; // no frame threading: no extra lookahead, deterministic, light on the host
            return avcodec_open2(ctx, codec, nullptr) >= 0;
#else
            return false;
#endif
        }

        // Like libmpeg, stop reading at a sequence end code (00 00 01 B7): keep the bytes up to it, drop the rest.
        void appendFed(std::vector<uint8_t> &chunk)
        {
            for (size_t i = 0; i < chunk.size(); ++i)
            {
                startCodeWindow = (startCodeWindow << 8) | chunk[i];
                if (startCodeWindow == 0x000001B7u)
                {
                    input.insert(input.end(), chunk.begin(), chunk.begin() + static_cast<ptrdiff_t>(i + 1));
                    feedDone = true;
                    return;
                }
            }
            input.insert(input.end(), chunk.begin(), chunk.end());
        }

#if PS2X_HAS_FFMPEG
        void sendPacket(const uint8_t *data, int size)
        {
            packet->data = const_cast<uint8_t *>(data);
            packet->size = size;
            (void)avcodec_send_packet(ctx, packet); // copies non-refcounted data; errors surface on receive
            packet->data = nullptr;
            packet->size = 0;
        }

        void takeCurrent(AVFrame *source)
        {
            av_frame_unref(current);
            av_frame_move_ref(current, source);
            haveCurrent = true;
            ++pictures;
        }

        // End of data: flush the parser's last picture, then collect every delayed picture the decoder still holds.
        void beginDrain()
        {
            uint8_t *out = nullptr;
            int outSize = 0;
            av_parser_parse2(parser, ctx, &out, &outSize, nullptr, 0, AV_NOPTS_VALUE, AV_NOPTS_VALUE, 0);
            if (outSize > 0)
                sendPacket(out, outSize);
            (void)avcodec_send_packet(ctx, nullptr);
            for (;;)
            {
                AVFrame *f = av_frame_alloc();
                if (!f || avcodec_receive_frame(ctx, f) != 0)
                {
                    av_frame_free(&f);
                    break;
                }
                drained.push_back(f);
            }
            draining = true;
            feedDone = true;
        }
#endif

        Result next(const Feed &feed)
        {
#if PS2X_HAS_FFMPEG
            if (failed)
                return Result::Error;
            if (!ctx && !create())
            {
                failed = true;
                return Result::Error;
            }
            int emptyFeeds = 0;
            for (;;)
            {
                if (draining)
                {
                    if (drained.empty())
                        return Result::End;
                    AVFrame *f = drained.front();
                    drained.pop_front();
                    takeCurrent(f);
                    av_frame_free(&f);
                    return Result::Picture;
                }
                if (avcodec_receive_frame(ctx, frame) == 0)
                {
                    takeCurrent(frame);
                    return Result::Picture;
                }
                // EAGAIN (or a recoverable decode error): give the decoder more data.
                if (inputPos >= input.size())
                {
                    input.clear();
                    inputPos = 0;
                    if (!feedDone)
                    {
                        std::vector<uint8_t> chunk;
                        if (!feed(chunk))
                            feedDone = true;
                        else if (chunk.empty() && ++emptyFeeds >= raw8_detail::kMaxEmptyFeeds)
                            feedDone = true;
                        else
                            appendFed(chunk);
                    }
                    if (input.empty())
                    {
                        if (feedDone)
                            beginDrain();
                        continue;
                    }
                }
                while (inputPos < input.size())
                {
                    uint8_t *out = nullptr;
                    int outSize = 0;
                    const int used = av_parser_parse2(parser, ctx, &out, &outSize, input.data() + inputPos,
                                                      static_cast<int>(input.size() - inputPos), AV_NOPTS_VALUE,
                                                      AV_NOPTS_VALUE, 0);
                    if (used < 0)
                    {
                        inputPos = input.size();
                        break;
                    }
                    inputPos += static_cast<size_t>(used);
                    if (outSize > 0)
                    {
                        sendPacket(out, outSize);
                        break; // try to receive a picture before parsing further
                    }
                }
            }
#else
            (void)feed;
            return Result::End;
#endif
        }

        bool finished() const noexcept
        {
#if PS2X_HAS_FFMPEG
            return failed || (draining && drained.empty());
#else
            return true;
#endif
        }
    };

    Raw8Decoder::Raw8Decoder() : m_impl(std::make_unique<Impl>()) {}
    Raw8Decoder::~Raw8Decoder() = default;

    void Raw8Decoder::reset()
    {
        const bool failed = m_impl->failed;
        m_impl = std::make_unique<Impl>();
        m_impl->failed = failed; // a missing decoder stays missing
    }

    Raw8Decoder::Result Raw8Decoder::nextPicture(const Feed &feed) { return m_impl->next(feed); }

    bool Raw8Decoder::finished() const noexcept { return m_impl->finished(); }

    int Raw8Decoder::width() const noexcept
    {
#if PS2X_HAS_FFMPEG
        return m_impl->haveCurrent ? m_impl->current->width : 0;
#else
        return 0;
#endif
    }

    int Raw8Decoder::height() const noexcept
    {
#if PS2X_HAS_FFMPEG
        return m_impl->haveCurrent ? m_impl->current->height : 0;
#else
        return 0;
#endif
    }

    uint64_t Raw8Decoder::picturesDecoded() const noexcept { return m_impl->pictures; }

    void Raw8Decoder::fillBlackRaw8(uint8_t *dst, uint32_t macroblocks)
    {
        for (uint32_t mb = 0; mb < macroblocks; ++mb, dst += raw8_detail::kRaw8MacroblockBytes)
        {
            std::memset(dst, 0x10, 256u);
            std::memset(dst + 256u, 0x80, 128u);
        }
    }

    bool Raw8Decoder::packRaw8(uint8_t *dst, uint32_t macroblocks, MacroblockOrder order, uint32_t columnHeight) const
    {
#if PS2X_HAS_FFMPEG
        const AVFrame *f = m_impl->current;
        if (!m_impl->haveCurrent || !dst)
            return false;
        if (f->format != AV_PIX_FMT_YUV420P || f->width <= 0 || f->height <= 0)
        {
            fillBlackRaw8(dst, macroblocks);
            return true;
        }
        const int mbW = (f->width + 15) / 16;
        const int mbH = (f->height + 15) / 16;
        // Column-major buffers may have more rows than the picture (padded texture height): use the caller's.
        const int rows = columnHeight != 0u ? static_cast<int>(columnHeight) : mbH;
        const int cw = (f->width + 1) / 2, ch = (f->height + 1) / 2;
        for (uint32_t mb = 0; mb < macroblocks; ++mb, dst += raw8_detail::kRaw8MacroblockBytes)
        {
            const bool columnMajor = order == MacroblockOrder::ColumnMajor;
            const int mbx = static_cast<int>(columnMajor ? mb / static_cast<uint32_t>(rows) : mb % static_cast<uint32_t>(mbW));
            const int mby = static_cast<int>(columnMajor ? mb % static_cast<uint32_t>(rows) : mb / static_cast<uint32_t>(mbW));
            if (mbx >= mbW || mby >= mbH)
            {
                fillBlackRaw8(dst, 1u);
                continue;
            }
            for (int y = 0; y < 16; ++y)
            {
                const int row = std::min(mby * 16 + y, f->height - 1);
                const uint8_t *src = f->data[0] + static_cast<ptrdiff_t>(row) * f->linesize[0];
                for (int x = 0; x < 16; ++x)
                    dst[y * 16 + x] = src[std::min(mbx * 16 + x, f->width - 1)];
            }
            for (int plane = 1; plane <= 2; ++plane)
            {
                uint8_t *out = dst + 256 + (plane - 1) * 64;
                for (int y = 0; y < 8; ++y)
                {
                    const int row = std::min(mby * 8 + y, ch - 1);
                    const uint8_t *src = f->data[plane] + static_cast<ptrdiff_t>(row) * f->linesize[plane];
                    for (int x = 0; x < 8; ++x)
                        out[y * 8 + x] = src[std::min(mbx * 8 + x, cw - 1)];
                }
            }
        }
        return true;
#else
        (void)dst;
        (void)macroblocks;
        (void)order;
        (void)columnHeight;
        return false;
#endif
    }

    bool Raw8Decoder::packRgb32(uint8_t *dst, uint32_t macroblocks, MacroblockOrder order, uint32_t columnHeight) const
    {
        std::vector<uint8_t> raw(static_cast<size_t>(macroblocks) * raw8_detail::kRaw8MacroblockBytes);
        if (!dst || !packRaw8(raw.data(), macroblocks, order, columnHeight))
            return false;
        for (uint32_t mb = 0; mb < macroblocks; ++mb)
        {
            const uint8_t *in = raw.data() + static_cast<size_t>(mb) * raw8_detail::kRaw8MacroblockBytes;
            uint8_t *out = dst + static_cast<size_t>(mb) * raw8_detail::kRgb32MacroblockBytes;
            for (int y = 0; y < 16; ++y)
            {
                for (int x = 0; x < 16; ++x)
                {
                    const int c = in[y * 16 + x] - 16;
                    const int d = in[256 + (y / 2) * 8 + x / 2] - 128;
                    const int e = in[320 + (y / 2) * 8 + x / 2] - 128;
                    uint8_t *px = out + (y * 16 + x) * 4;
                    px[0] = raw8_detail::clamp8((298 * c + 409 * e + 128) >> 8);
                    px[1] = raw8_detail::clamp8((298 * c - 100 * d - 208 * e + 128) >> 8);
                    px[2] = raw8_detail::clamp8((298 * c + 516 * d + 128) >> 8);
                    px[3] = 0x80;
                }
            }
        }
        return true;
    }
}
