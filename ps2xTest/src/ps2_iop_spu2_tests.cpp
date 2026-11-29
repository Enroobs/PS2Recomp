#include "MiniTest.h"
#include "../../ps2xIOP/src/emulator/devices/iop_spu2.h"
#include "../../ps2xIOP/src/emulator/core/iop_memory.h"

#include <cstdint>
#include <string>
#include <vector>

using ps2x::iop::detail::IopMemory;
using ps2x::iop::detail::IopSpu2;

namespace
{
    // Core 0 register addresses (KSEG1 form, as IOP code uses them).
    constexpr uint32_t kCore0 = 0xBF900000u;
    constexpr uint32_t voicePitch(uint32_t voice) { return kCore0 + voice * 0x10u + 0x4u; }
    constexpr uint32_t voiceAddr(uint32_t voice, uint32_t field) { return kCore0 + 0x1C0u + voice * 0xCu + field; }
    constexpr uint32_t kKeyOn = kCore0 + 0x1A0u;
    constexpr uint32_t kTsaHi = kCore0 + 0x1A8u;
    constexpr uint32_t kTsaLo = kCore0 + 0x1AAu;
    constexpr uint32_t kData = kCore0 + 0x1ACu;
    constexpr uint32_t kEndx = kCore0 + 0x340u;
    constexpr uint32_t kStatus = kCore0 + 0x344u;
    constexpr uint64_t kBlockCycles = 28u * 768u; // one ADPCM block at pitch 0x1000 (48 kHz)

    uint32_t phys(uint32_t address) { return address & 0x1FFFFFFFu; }

    void setAddress(IopSpu2 &spu, uint32_t hiRegister, uint32_t address)
    {
        spu.write16(phys(hiRegister), static_cast<uint16_t>(address >> 16u));
        spu.write16(phys(hiRegister + 2u), static_cast<uint16_t>(address & 0xFFFFu));
    }

    uint32_t readAddress(IopSpu2 &spu, uint32_t hiRegister)
    {
        return (static_cast<uint32_t>(spu.read16(phys(hiRegister))) << 16u) | spu.read16(phys(hiRegister + 2u));
    }

    // Write one 16-byte ADPCM block (flags in byte 1) through the manual transfer port.
    void writeBlock(IopSpu2 &spu, uint32_t address, uint8_t flags)
    {
        setAddress(spu, kTsaHi, address);
        spu.write16(phys(kData), static_cast<uint16_t>(flags) << 8u);
        for (int i = 1; i < 8; ++i)
            spu.write16(phys(kData), 0u);
    }
}

void register_ps2_iop_spu2_tests()
{
    MiniTest::Case("IOPSpu2", [](TestCase &tc)
    {
        tc.Run("SPU2 voice NAX advances one ADPCM block per 28 samples at pitch 0x1000", [](TestCase &t)
        {
            uint64_t clock = 1000u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            setAddress(spu, voiceAddr(0, 0), 0x2000u);   // SSA
            spu.write16(phys(voicePitch(0)), 0x1000u);
            spu.write16(phys(kKeyOn), 0x0001u);
            t.Equals(readAddress(spu, voiceAddr(0, 8)), 0x2000u, "key-on loads NAX from SSA");
            clock += kBlockCycles - 1u;
            t.Equals(readAddress(spu, voiceAddr(0, 8)), 0x2000u, "NAX stays inside the first block until 28 samples played");
            clock += 1u;
            t.Equals(readAddress(spu, voiceAddr(0, 8)), 0x2008u, "after 28 samples NAX moves to the next 16-byte block (8 halfwords)");
            clock += 3u * kBlockCycles;
            t.Equals(readAddress(spu, voiceAddr(0, 8)), 0x2020u, "three more blocks");
        });

        tc.Run("SPU2 pitch scales playback speed", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            setAddress(spu, voiceAddr(3, 0), 0x4000u);
            spu.write16(phys(voicePitch(3)), 0x2000u); // 96 kHz: twice as fast
            spu.write16(phys(kKeyOn), 1u << 3u);
            clock += 2u * kBlockCycles;
            t.Equals(readAddress(spu, voiceAddr(3, 8)), 0x4020u, "double pitch plays four blocks in two blocks' time");
        });

        tc.Run("SPU2 loop end with repeat jumps to the loop start and sets ENDX", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            writeBlock(spu, 0x3000u, 0x04u); // loop start
            writeBlock(spu, 0x3008u, 0x00u);
            writeBlock(spu, 0x3010u, 0x03u); // loop end + repeat
            setAddress(spu, voiceAddr(1, 0), 0x3000u);
            spu.write16(phys(voicePitch(1)), 0x1000u);
            spu.write16(phys(kKeyOn), 1u << 1u);
            t.Equals(readAddress(spu, voiceAddr(1, 4)), 0x3000u, "loop-start flag on the first block sets LSAX");
            t.Equals(static_cast<uint32_t>(spu.read16(phys(kEndx))), 0u, "ENDX clear after key-on");
            clock += 3u * kBlockCycles;
            t.Equals(readAddress(spu, voiceAddr(1, 8)), 0x3000u, "after the loop-end block NAX returns to the loop start");
            t.Equals(static_cast<uint32_t>(spu.read16(phys(kEndx))), 1u << 1u, "ENDX bit set for the voice");
            clock += kBlockCycles;
            t.Equals(readAddress(spu, voiceAddr(1, 8)), 0x3008u, "playback keeps looping");
        });

        tc.Run("SPU2 loop end without repeat stops the voice", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            writeBlock(spu, 0x5000u, 0x05u); // loop start + loop end, no repeat (one-shot)
            setAddress(spu, voiceAddr(0, 0), 0x5000u);
            spu.write16(phys(voicePitch(0)), 0x1000u);
            spu.write16(phys(kKeyOn), 1u);
            clock += 10u * kBlockCycles;
            t.Equals(readAddress(spu, voiceAddr(0, 8)), 0x5000u, "one-shot voice parks at its loop address");
            t.Equals(static_cast<uint32_t>(spu.read16(phys(kEndx))), 1u, "ENDX set");
        });

        tc.Run("SPU2 registers are routed through IOP memory as 16-bit accesses", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            IopMemory memory;
            memory.attachSpu2(&spu);
            memory.write16(voiceAddr(2, 0), 0x0001u);    // SSA hi
            memory.write16(voiceAddr(2, 2), 0x2340u);    // SSA lo -> 0x12340
            memory.write16(voicePitch(2), 0x1000u);
            memory.write16(kKeyOn, 1u << 2u);            // one KON write, not two byte writes
            clock += kBlockCycles;
            const uint32_t nax = (static_cast<uint32_t>(memory.read16(voiceAddr(2, 8))) << 16u) | memory.read16(voiceAddr(2, 0xA));
            t.Equals(nax, 0x12348u, "NAX read through IOP memory reflects playback");
            const uint32_t viaWord = memory.read32(voiceAddr(2, 8));
            t.Equals(viaWord, (0x2348u << 16u) | 0x0001u, "a 32-bit read returns hi in the low half, lo in the high half");
        });

        tc.Run("IOP SPU DMA copies RAM into SPU2 sound RAM at the transfer address", [](TestCase &t)
        {
            uint64_t clock = 0u;
            IopSpu2 spu;
            spu.attachClock(&clock);
            IopMemory memory;
            memory.attachSpu2(&spu);
            std::vector<uint8_t> pattern(0x100u);
            for (size_t i = 0; i < pattern.size(); ++i)
                pattern[i] = static_cast<uint8_t>(i * 7u + 3u);
            t.IsTrue(memory.writeRam(0x10000u, pattern.data(), pattern.size()), "stage pattern in IOP RAM");
            memory.write16(kTsaHi, 0x0000u);
            memory.write16(kTsaLo, 0x4000u);
            memory.write32(0x1F8010C0u, 0x00010000u);            // MADR
            memory.write32(0x1F8010C4u, (1u << 16u) | 0x40u);    // 1 block of 0x40 words = 0x100 bytes
            memory.write32(0x1F8010C8u, 0x01000201u);            // start, from RAM to device
            bool same = true;
            for (uint32_t i = 0; i < 0x80u; ++i)
            {
                const uint16_t expected = static_cast<uint16_t>(pattern[2u * i] | (pattern[2u * i + 1u] << 8u));
                if (spu.ramHalfword(0x4000u + i) != expected) { same = false; break; }
            }
            t.IsTrue(same, "sound RAM holds the transferred bytes");
            t.Equals(static_cast<uint32_t>(memory.read16(kTsaLo)), 0x4080u, "TSA advanced past the transfer");
            t.IsTrue((memory.read16(kStatus) & 0x80u) != 0u, "core status keeps the existing DMA bit");
            t.IsTrue(memory.takeDmaStart().has_value(), "the completion interrupt is still scheduled");
        });
    });
}
