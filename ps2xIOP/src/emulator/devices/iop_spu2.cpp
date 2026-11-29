#include "iop_spu2.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kVoiceAddrStride = 0xCu;
        constexpr uint32_t kVoiceAddrEnd = IopSpu2::kRegVoiceAddr + IopSpu2::kVoices * kVoiceAddrStride;
        constexpr uint32_t kVoiceParamEnd = IopSpu2::kVoices * 0x10u;
        constexpr uint8_t kFlagLoopEnd = 0x01u;
        constexpr uint8_t kFlagRepeat = 0x02u;
        constexpr uint8_t kFlagLoopStart = 0x04u;
        // Upper bound on blocks processed per voice per advance. A read normally covers a few
        // milliseconds; this only stops a pathological gap (or a zero-length loop) from spinning.
        constexpr uint64_t kMaxBlocksPerAdvance = 1u << 20u;

        // Opt-in diagnostic: PS2X_SPU2_TRACE=1 logs voice setup, key on/off, transfers, loop events and
        // changes of the NAX/ENDX values the IOP reads back (capped so a long run stays readable).
        bool spu2TraceEnabled()
        {
            static const bool enabled = std::getenv("PS2X_SPU2_TRACE") != nullptr;
            return enabled;
        }
        template <typename... Args>
        void spu2Trace(const char *format, Args... args)
        {
            static unsigned lines = 0u;
            if (!spu2TraceEnabled() || lines >= 6000u)
                return;
            ++lines;
            std::fprintf(stderr, "[spu2] ");
            std::fprintf(stderr, format, args...);
            std::fputc(10, stderr);
        }
    }

    IopSpu2::IopSpu2()
        : m_regs(kRegisterBytes / 2u), m_ram(kRamHalfwords)
    {
        reset();
    }

    void IopSpu2::reset()
    {
        std::fill(m_regs.begin(), m_regs.end(), uint16_t{0});
        std::fill(m_ram.begin(), m_ram.end(), uint16_t{0});
        for (Core &core : m_cores)
        {
            core = Core{};
            core.lastCycle = now();
        }
    }

    void IopSpu2::attachClock(const uint64_t *cycles) noexcept
    {
        m_clock = cycles;
        for (Core &core : m_cores)
            core.lastCycle = now();
    }

    uint16_t &IopSpu2::reg(uint32_t core, uint32_t offset) noexcept
    {
        return m_regs[((core * kCoreStride) + offset) / 2u];
    }

    uint32_t IopSpu2::composedAddress(uint32_t core, uint32_t hiOffset) noexcept
    {
        const uint32_t hi = reg(core, hiOffset) & 0xFu;
        const uint32_t lo = reg(core, hiOffset + 2u);
        return ((hi << 16u) | lo) & kAddressMask;
    }

    void IopSpu2::storeAddress(uint32_t core, uint32_t hiOffset, uint32_t address) noexcept
    {
        address &= kAddressMask;
        reg(core, hiOffset) = static_cast<uint16_t>(address >> 16u);
        reg(core, hiOffset + 2u) = static_cast<uint16_t>(address & 0xFFFFu);
    }

    uint8_t IopSpu2::blockFlags(uint32_t halfwordAddress) const noexcept
    {
        // Byte 0 of a block is shift/filter, byte 1 the flags; sound RAM is little-endian.
        return static_cast<uint8_t>(m_ram[halfwordAddress & kAddressMask] >> 8u);
    }

    uint16_t IopSpu2::read16(uint32_t physicalAddress)
    {
        const uint32_t rel = (physicalAddress - kBase) & ~1u;
        const uint32_t core = rel / kCoreStride;
        const uint32_t offset = rel % kCoreStride;

        if (offset >= kRegVoiceAddr && offset < kVoiceAddrEnd)
        {
            const uint32_t voice = (offset - kRegVoiceAddr) / kVoiceAddrStride;
            const uint32_t field = (offset - kRegVoiceAddr) % kVoiceAddrStride;
            if (field == 8u || field == 0xAu)
            {
                advance(core);
                const uint32_t nax = m_cores[core].voices[voice].nextAddress;
                if (spu2TraceEnabled() && field == 0xAu)
                {
                    static uint32_t lastNax[2][kVoices] = {};
                    if (lastNax[core][voice] != nax)
                    {
                        lastNax[core][voice] = nax;
                        spu2Trace("read NAX c%u v%u = 0x%05x active=%d t=%llu", core, voice, nax,
                                  m_cores[core].voices[voice].active ? 1 : 0, static_cast<unsigned long long>(now()));
                    }
                }
                return field == 8u ? static_cast<uint16_t>(nax >> 16u) : static_cast<uint16_t>(nax & 0xFFFFu);
            }
            if (field == 4u || field == 6u)
            {
                // The loop address follows loop-start flags met during playback.
                advance(core);
                const uint32_t lsa = m_cores[core].voices[voice].loopAddress;
                return field == 4u ? static_cast<uint16_t>(lsa >> 16u) : static_cast<uint16_t>(lsa & 0xFFFFu);
            }
        }
        if (offset == kRegEndx || offset == kRegEndx + 2u)
        {
            advance(core);
            const uint32_t endx = m_cores[core].endx;
            if (spu2TraceEnabled())
            {
                static uint32_t lastEndx[2] = {};
                if (lastEndx[core] != endx)
                {
                    lastEndx[core] = endx;
                    spu2Trace("read ENDX c%u = 0x%06x t=%llu", core, endx, static_cast<unsigned long long>(now()));
                }
            }
            return offset == kRegEndx ? static_cast<uint16_t>(endx & 0xFFFFu) : static_cast<uint16_t>((endx >> 16u) & 0xFFu);
        }
        return m_regs[rel / 2u];
    }

    void IopSpu2::write16(uint32_t physicalAddress, uint16_t value)
    {
        const uint32_t rel = (physicalAddress - kBase) & ~1u;
        const uint32_t core = rel / kCoreStride;
        const uint32_t offset = rel % kCoreStride;

        if (offset < kVoiceParamEnd && (offset & 0xFu) == kRegVoicePitch)
        {
            advance(core); // time so far was played at the old pitch
            m_regs[rel / 2u] = value;
            m_cores[core].voices[offset / 0x10u].pitch = static_cast<uint16_t>(value & 0x3FFFu);
            spu2Trace("set PITCH c%u v%u = 0x%04x", core, offset / 0x10u, value);
            return;
        }
        if (offset >= kRegVoiceAddr && offset < kVoiceAddrEnd)
        {
            const uint32_t voiceIndex = (offset - kRegVoiceAddr) / kVoiceAddrStride;
            const uint32_t field = (offset - kRegVoiceAddr) % kVoiceAddrStride;
            const uint32_t fieldBase = kRegVoiceAddr + voiceIndex * kVoiceAddrStride + (field & ~2u);
            advance(core);
            m_regs[rel / 2u] = value;
            Voice &voice = m_cores[core].voices[voiceIndex];
            const uint32_t address = composedAddress(core, fieldBase);
            if (field < 4u)
                voice.startAddress = address;
            else if (field < 8u)
                voice.loopAddress = address;
            else
            {
                voice.nextAddress = address;
                voice.samplePosition = 0u;
            }
            if (field & 2u)
                spu2Trace("set %s c%u v%u = 0x%05x", field < 4u ? "SSA" : (field < 8u ? "LSAX" : "NAX"), core, voiceIndex, address);
            return;
        }

        switch (offset)
        {
        case kRegKeyOn:
            m_regs[rel / 2u] = value;
            keyOn(core, value);
            return;
        case kRegKeyOn + 2u:
            m_regs[rel / 2u] = value;
            keyOn(core, static_cast<uint32_t>(value & 0xFFu) << 16u);
            return;
        case kRegKeyOff:
            m_regs[rel / 2u] = value;
            keyOff(core, value);
            return;
        case kRegKeyOff + 2u:
            m_regs[rel / 2u] = value;
            keyOff(core, static_cast<uint32_t>(value & 0xFFu) << 16u);
            return;
        case kRegTransferData:
        {
            // Manual transfer: each write stores one halfword at the transfer address and advances it.
            const uint32_t address = composedAddress(core, kRegTransferAddrHi);
            m_ram[address] = value;
            storeAddress(core, kRegTransferAddrHi, address + 1u);
            return;
        }
        default:
            m_regs[rel / 2u] = value;
            return;
        }
    }

    void IopSpu2::dmaWrite(uint32_t core, const uint8_t *data, uint32_t bytes)
    {
        if (!data || core > 1u)
            return;
        uint32_t address = composedAddress(core, kRegTransferAddrHi);
        const uint32_t halfwords = bytes / 2u;
        spu2Trace("DMA c%u TSA=0x%05x bytes=0x%x firstFlags=0x%02x lastFlags=0x%02x", core, address, bytes,
                  bytes >= 2u ? data[1] : 0u, bytes >= 16u ? data[bytes - 15u] : 0u);
        for (uint32_t i = 0; i < halfwords; ++i)
        {
            m_ram[address] = static_cast<uint16_t>(data[2u * i] | (static_cast<uint16_t>(data[2u * i + 1u]) << 8u));
            address = (address + 1u) & kAddressMask;
        }
        storeAddress(core, kRegTransferAddrHi, address);
    }

    void IopSpu2::setStatusBits(uint32_t core, uint16_t bits)
    {
        if (core > 1u)
            return;
        reg(core, kRegStatus) |= bits;
    }

    void IopSpu2::keyOn(uint32_t core, uint32_t mask)
    {
        advance(core);
        if (mask != 0u)
            spu2Trace("KON c%u mask=0x%06x t=%llu", core, mask, static_cast<unsigned long long>(now()));
        Core &state = m_cores[core];
        for (uint32_t v = 0; v < kVoices; ++v)
        {
            if ((mask & (1u << v)) == 0u)
                continue;
            Voice &voice = state.voices[v];
            voice.active = true;
            voice.nextAddress = voice.startAddress;
            voice.samplePosition = 0u;
            voice.phase = 0u;
            state.endx &= ~(1u << v);
            if (blockFlags(voice.nextAddress) & kFlagLoopStart)
                voice.loopAddress = voice.nextAddress;
        }
    }

    void IopSpu2::keyOff(uint32_t core, uint32_t mask)
    {
        advance(core);
        if (mask != 0u)
            spu2Trace("KOFF c%u mask=0x%06x t=%llu", core, mask, static_cast<unsigned long long>(now()));
        Core &state = m_cores[core];
        for (uint32_t v = 0; v < kVoices; ++v)
            if (mask & (1u << v))
                state.voices[v].active = false;
    }

    void IopSpu2::advance(uint32_t core)
    {
        Core &state = m_cores[core];
        const uint64_t current = now();
        if (current <= state.lastCycle)
        {
            state.lastCycle = current;
            return;
        }
        const uint64_t elapsed = current - state.lastCycle;
        state.lastCycle = current;
        constexpr uint64_t kPhasePerSample = kCyclesPerSample * 0x1000u; // pitch 0x1000 = 48 kHz
        for (uint32_t v = 0; v < kVoices; ++v)
        {
            Voice &voice = state.voices[v];
            if (!voice.active || voice.pitch == 0u)
                continue;
            voice.phase += elapsed * voice.pitch;
            const uint64_t samples = voice.phase / kPhasePerSample;
            voice.phase %= kPhasePerSample;
            if (samples != 0u)
                stepVoice(state, v, samples);
        }
    }

    void IopSpu2::stepVoice(Core &state, uint32_t voiceIndex, uint64_t samples)
    {
        Voice &voice = state.voices[voiceIndex];
        uint64_t blocks = 0u;
        while (samples != 0u && voice.active)
        {
            const uint64_t remaining = kSamplesPerBlock - voice.samplePosition;
            if (samples < remaining)
            {
                voice.samplePosition += static_cast<uint32_t>(samples);
                return;
            }
            samples -= remaining;
            voice.samplePosition = 0u;

            // Finished the block at NAX: its flags decide where playback continues.
            const uint8_t flags = blockFlags(voice.nextAddress);
            if (flags & kFlagLoopEnd)
            {
                spu2Trace("loop-end v%u at 0x%05x flags=0x%02x -> 0x%05x%s", voiceIndex, voice.nextAddress, flags,
                          voice.loopAddress, (flags & kFlagRepeat) ? "" : " (stop)");
                state.endx |= 1u << voiceIndex;
                voice.nextAddress = voice.loopAddress;
                if ((flags & kFlagRepeat) == 0u)
                    voice.active = false; // one-shot end: the voice falls silent
            }
            else
            {
                voice.nextAddress = (voice.nextAddress + kHalfwordsPerBlock) & kAddressMask;
            }

            if (blockFlags(voice.nextAddress) & kFlagLoopStart)
                voice.loopAddress = voice.nextAddress;

            if (++blocks >= kMaxBlocksPerAdvance)
                return;
        }
    }
}
