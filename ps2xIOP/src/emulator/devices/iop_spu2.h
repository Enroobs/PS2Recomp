#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace ps2x::iop::detail
{
    // Minimal SPU2 model: the register window of both cores, 2 MiB of sound RAM, and per-voice ADPCM
    // address progression (NAX / ENDX). It produces no audio. Voices advance with IOP time so that
    // IOP sound drivers which poll a voice's play position (streaming drivers watching NAX cross the
    // halves of a ring buffer) make progress exactly as on hardware.
    //
    // Addresses are in 16-bit units, as on the SPU2: SSA/LSAX/NAX/TSA are 20-bit halfword addresses
    // (high register = bits 16..19, low register = bits 0..15). An ADPCM block is 16 bytes = 8 units and
    // holds 28 samples; byte 1 of a block carries the flags (bit 0 loop end, bit 1 repeat, bit 2 loop start).
    class IopSpu2
    {
    public:
        static constexpr uint32_t kBase = 0x1F900000u;
        static constexpr uint32_t kRegisterBytes = 0x800u;
        static constexpr uint32_t kCoreStride = 0x400u;
        static constexpr uint32_t kRamHalfwords = 0x100000u; // 2 MiB
        static constexpr uint32_t kAddressMask = kRamHalfwords - 1u;
        static constexpr uint32_t kVoices = 24u;
        static constexpr uint64_t kCyclesPerSample = 768u; // 36.864 MHz IOP clock / 48 kHz
        static constexpr uint32_t kSamplesPerBlock = 28u;
        static constexpr uint32_t kHalfwordsPerBlock = 8u;

        // Register offsets inside one core's 0x400-byte window.
        static constexpr uint32_t kRegVoicePitch = 0x004u;  // + voice * 0x10
        static constexpr uint32_t kRegKeyOn = 0x1A0u;       // voices 0..15, +2 voices 16..23
        static constexpr uint32_t kRegKeyOff = 0x1A4u;      // voices 0..15, +2 voices 16..23
        static constexpr uint32_t kRegTransferAddrHi = 0x1A8u;
        static constexpr uint32_t kRegTransferAddrLo = 0x1AAu;
        static constexpr uint32_t kRegTransferData = 0x1ACu;
        static constexpr uint32_t kRegVoiceAddr = 0x1C0u;   // + voice * 0xC: SSA hi/lo, LSAX hi/lo, NAX hi/lo
        static constexpr uint32_t kRegEndx = 0x340u;        // voices 0..15, +2 voices 16..23
        static constexpr uint32_t kRegStatus = 0x344u;

        IopSpu2();

        void reset();
        void attachClock(const uint64_t *cycles) noexcept;

        [[nodiscard]] static bool owns(uint32_t physicalAddress) noexcept
        {
            return physicalAddress >= kBase && physicalAddress < kBase + kRegisterBytes;
        }

        // Halfword register access. Reads are not const: reading NAX or ENDX first advances the voices.
        [[nodiscard]] uint16_t read16(uint32_t physicalAddress);
        void write16(uint32_t physicalAddress, uint16_t value);

        // IOP DMA into sound RAM at the core's transfer address (channel 4 = core 0, channel 7 = core 1).
        void dmaWrite(uint32_t core, const uint8_t *data, uint32_t bytes);
        void setStatusBits(uint32_t core, uint16_t bits);

        [[nodiscard]] uint16_t ramHalfword(uint32_t halfwordAddress) const noexcept
        {
            return m_ram[halfwordAddress & kAddressMask];
        }

    private:
        struct Voice
        {
            uint32_t startAddress = 0u;
            uint32_t loopAddress = 0u;
            uint32_t nextAddress = 0u;
            uint16_t pitch = 0u;
            bool active = false;
            uint32_t samplePosition = 0u; // samples already played in the current block
            uint64_t phase = 0u;          // accumulated cycles * pitch not yet turned into samples
        };

        struct Core
        {
            std::array<Voice, kVoices> voices{};
            uint32_t endx = 0u;
            uint64_t lastCycle = 0u;
        };

        [[nodiscard]] uint64_t now() const noexcept { return m_clock ? *m_clock : 0u; }
        [[nodiscard]] uint16_t &reg(uint32_t core, uint32_t offset) noexcept;
        [[nodiscard]] uint32_t composedAddress(uint32_t core, uint32_t hiOffset) noexcept;
        void storeAddress(uint32_t core, uint32_t hiOffset, uint32_t address) noexcept;
        [[nodiscard]] uint8_t blockFlags(uint32_t halfwordAddress) const noexcept;

        void advance(uint32_t core);
        void stepVoice(Core &state, uint32_t voiceIndex, uint64_t samples);
        void keyOn(uint32_t core, uint32_t mask);
        void keyOff(uint32_t core, uint32_t mask);

        std::vector<uint16_t> m_regs;
        std::vector<uint16_t> m_ram;
        std::array<Core, 2> m_cores{};
        const uint64_t *m_clock = nullptr;
    };
}
