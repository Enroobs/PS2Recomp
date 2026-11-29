// GSGpuBackend: a GSRasterBackend that rasterizes on the GPU with parallel-gs (Vulkan compute, LGPL-3.0+).
//
// Built ONLY into ps2x_gs_gpu.dll (see ps2xRuntime/gs_gpu/CMakeLists.txt), never into ps2_runtime.lib, so the
// runner gains no link dependency. The runtime loads the DLL when PS2X_GS_BACKEND=gpu (gs_frontend.cpp) and passes a
// factory for its own GSCpuBackend. That helper works on the host copy of local memory for the operations that
// need host-side logic: Present, local->host transfers and VRAM peeks. The CPU backend remains the default.
//
// Data flow:
//  * Submit: the front end hands over fully decoded primitives that still hold raw register fields. They are
//    re-encoded losslessly as GS register writes (only changed state, then RGBAQ/ST|UV/FOG/XYZ2 per vertex).
//    Strips and fans arrive already assembled, so they become independent LINE/TRIANGLE primitives with the same
//    vertex order (and so the same provoking vertex).
//  * LoadClut: called on every TEX0/TEX2 write. With CLD != 0 it forwards TEXCLUT and TEX0 (real CLD), so
//    parallel-gs runs its own CLUT-load / CBP-compare logic. TEX0 for draws is always sent with CLD=0.
//  * Host->local: BITBLTBUF/TRXPOS/TRXREG/TRXDIR, then the data as GIF IMAGE packets (HWREG for 8-byte tails).
//    Local->local goes to the GPU. Local->host: download local memory, then the CPU helper runs the transfer.
//  * The runtime's 4 MiB local-memory buffer is a mirror of the GPU copy. It is refreshed (map_vram_read) only
//    when someone reads it: Present, local->host, ReadVram, SnapshotVram.
//
// Optional: PS2X_GS_GPU_VERIFY=1 also runs a second CPU backend on its own copy of local memory. At every Present
// it compares that copy with the GPU result, logs the bytes that differ, then re-syncs the CPU copy from the GPU.

#include "runtime/gs/gs_backend.h"

#include "context.hpp"
#include "device.hpp"
#include "gs_interface.hpp"
#include "thread_id.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace
{
    using ParallelGS::RegisterAddr;

    constexpr uint32_t kNumRegs = 0x64;
    constexpr uint64_t kInvalid = ~0ull; // Never a value written by the encoder (all fields would be out of range).

    uint64_t packTex0(const GSTex0Reg &t, uint32_t cld)
    {
        return (uint64_t(t.tbp0) & 0x3FFFu) | ((uint64_t(t.tbw) & 0x3Fu) << 14) | ((uint64_t(t.psm) & 0x3Fu) << 20) |
               ((uint64_t(t.tw) & 0xFu) << 26) | ((uint64_t(t.th) & 0xFu) << 30) | ((uint64_t(t.tcc) & 1u) << 34) |
               ((uint64_t(t.tfx) & 3u) << 35) | ((uint64_t(t.cbp) & 0x3FFFu) << 37) | ((uint64_t(t.cpsm) & 0xFu) << 51) |
               ((uint64_t(t.csm) & 1u) << 55) | ((uint64_t(t.csa) & 0x1Fu) << 56) | ((uint64_t(cld) & 7u) << 61);
    }
    uint64_t packFrame(const GSFrameReg &f)
    {
        return (uint64_t(f.fbp) & 0x1FFu) | ((uint64_t(f.fbw) & 0x3Fu) << 16) | ((uint64_t(f.psm) & 0x3Fu) << 24) |
               (uint64_t(f.fbmsk) << 32);
    }
    uint64_t packZbuf(const GSZbufReg &z)
    {
        return (uint64_t(z.zbp) & 0x1FFu) | ((uint64_t(z.psm) & 0xFu) << 24) | (uint64_t(z.zmask ? 1u : 0u) << 32);
    }
    uint64_t packScissor(const GSScissorReg &s)
    {
        return (uint64_t(s.x0) & 0x7FFu) | ((uint64_t(s.x1) & 0x7FFu) << 16) | ((uint64_t(s.y0) & 0x7FFu) << 32) |
               ((uint64_t(s.y1) & 0x7FFu) << 48);
    }
    uint64_t packXyoffset(const GSXYOffsetReg &o) { return uint64_t(o.ofx) | (uint64_t(o.ofy) << 32); }
    uint64_t packTexa(const GSTexaReg &t) { return uint64_t(t.ta0) | (uint64_t(t.aem ? 1u : 0u) << 15) | (uint64_t(t.ta1) << 32); }
    uint64_t packTexclut(const GSTexClutReg &t)
    {
        return (uint64_t(t.cbw) & 0x3Fu) | ((uint64_t(t.cou) & 0x3Fu) << 6) | ((uint64_t(t.cov) & 0x3FFu) << 12);
    }
    uint64_t packPrim(const GSPrimReg &p, uint32_t type)
    {
        return uint64_t(type & 7u) | (uint64_t(p.iip) << 3) | (uint64_t(p.tme) << 4) | (uint64_t(p.fge) << 5) |
               (uint64_t(p.abe) << 6) | (uint64_t(p.aa1) << 7) | (uint64_t(p.fst) << 8) | (uint64_t(p.ctxt) << 9) |
               (uint64_t(p.fix) << 10);
    }
    uint64_t packBitbltbuf(const GSBitBltBuf &b)
    {
        return (uint64_t(b.sbp) & 0x3FFFu) | ((uint64_t(b.sbw) & 0x3Fu) << 16) | ((uint64_t(b.spsm) & 0x3Fu) << 24) |
               ((uint64_t(b.dbp) & 0x3FFFu) << 32) | ((uint64_t(b.dbw) & 0x3Fu) << 48) | ((uint64_t(b.dpsm) & 0x3Fu) << 56);
    }
    uint64_t packTrxpos(const GSTrxPos &p)
    {
        return (uint64_t(p.ssax) & 0x7FFu) | ((uint64_t(p.ssay) & 0x7FFu) << 16) | ((uint64_t(p.dsax) & 0x7FFu) << 32) |
               ((uint64_t(p.dsay) & 0x7FFu) << 48) | ((uint64_t(p.dir) & 3u) << 59);
    }
    uint64_t packTrxreg(const GSTrxReg &r) { return (uint64_t(r.rrw) & 0xFFFu) | ((uint64_t(r.rrh) & 0xFFFu) << 32); }

    uint32_t listTypeFor(GSPrimType type)
    {
        switch (type)
        {
        case GS_PRIM_POINT: return 0;
        case GS_PRIM_LINE:
        case GS_PRIM_LINESTRIP: return 1;
        case GS_PRIM_TRIANGLE:
        case GS_PRIM_TRISTRIP:
        case GS_PRIM_TRIFAN: return 3;
        case GS_PRIM_SPRITE: return 6;
        default: return 7;
        }
    }

    uint32_t floatBits(float f)
    {
        uint32_t u;
        std::memcpy(&u, &f, 4);
        return u;
    }

    bool envFlag(const char *name)
    {
        const char *v = std::getenv(name);
        return v && v[0] == '1' && v[1] == '\0';
    }

    using CpuHelperFactory = GSRasterBackend *(*)();

    // Granite keys per-thread state by a registered index. The runtime calls the backend from the thread that built
    // it, the game thread and (PS2X_GS_THREAD=1) the GS worker, never concurrently, so they all share index 0.
    inline void ensureGraniteThread()
    {
        static thread_local bool registered = false;
        if (!registered)
        {
            Util::register_thread_index(0);
            registered = true;
        }
    }

    struct VulkanGS
    {
        Vulkan::Context context;
        Vulkan::Device device;
        ParallelGS::GSInterface gs;
    };

    class GSGpuBackend final : public GSRasterBackend
    {
    public:
        GSGpuBackend(std::unique_ptr<VulkanGS> vk, CpuHelperFactory makeCpu)
            : m_vk(std::move(vk)), m_makeCpu(makeCpu)
        {
            m_cpu.reset(m_makeCpu());
            m_verify = envFlag("PS2X_GS_GPU_VERIFY");
            if (m_verify)
            {
                m_ref.reset(m_makeCpu());
                std::cerr << "[gs-gpu] verify mode: a CPU backend runs alongside and is compared at every Present" << std::endl;
            }
            invalidateCache();
        }

        ~GSGpuBackend() override
        {
            ensureGraniteThread();
            if (m_vk)
                m_vk->device.wait_idle();
        }

        void Initialize(uint8_t *vram, uint32_t vramSize) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_vram = vram;
            m_vramSize = std::min<uint32_t>(vramSize, 4u * 1024u * 1024u);
            m_cpu->Initialize(vram, vramSize);
            if (m_verify)
            {
                m_refVram.assign(vram, vram + vramSize);
                m_ref->Initialize(m_refVram.data(), vramSize);
            }
            // The host buffer may already hold data (setRasterBackend copies the old backend's memory into it).
            uploadAll();
            gs().reset_context_state();
            invalidateCache();
            m_mirrorValid = true;
        }

        void Reset() override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            gs().reset_context_state();
            invalidateCache();
            m_carryLen = 0;
            m_transferDir = 3;
            m_snapshot = {};
            m_cpu->Reset();
            if (m_verify)
                m_ref->Reset();
        }

        void Submit(const GSPrimitiveBatch &batch) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify)
                m_ref->Submit(batch);
            const uint32_t listType = listTypeFor(batch.state.prim.type);
            if (listType == 7u)
                return;
            m_mirrorValid = false;
            ++m_stats.prims;

            const GSDrawState &s = batch.state;
            const GSContext &c = s.context;
            const uint32_t ci = s.prim.ctxt ? 1u : 0u;
            emit(uint32_t(RegisterAddr::FRAME_1) + ci, packFrame(c.frame));
            emit(uint32_t(RegisterAddr::ZBUF_1) + ci, packZbuf(c.zbuf));
            emit(uint32_t(RegisterAddr::SCISSOR_1) + ci, packScissor(c.scissor));
            emit(uint32_t(RegisterAddr::XYOFFSET_1) + ci, packXyoffset(c.xyoffset));
            emit(uint32_t(RegisterAddr::TEST_1) + ci, c.test);
            emit(uint32_t(RegisterAddr::ALPHA_1) + ci, c.alpha);
            emit(uint32_t(RegisterAddr::FBA_1) + ci, c.fba);
            if (s.prim.tme)
            {
                emit(uint32_t(RegisterAddr::TEX0_1) + ci, packTex0(c.tex0, 0u));
                emit(uint32_t(RegisterAddr::TEX1_1) + ci, c.tex1);
                emit(uint32_t(RegisterAddr::CLAMP_1) + ci, c.clamp);
                emit(uint32_t(RegisterAddr::MIPTBP1_1) + ci, c.miptbp1);
                emit(uint32_t(RegisterAddr::MIPTBP2_1) + ci, c.miptbp2);
                emit(uint32_t(RegisterAddr::TEXA), packTexa(s.texa));
            }
            if (s.prim.fge)
                emit(uint32_t(RegisterAddr::FOGCOL), uint64_t(s.fogR) | (uint64_t(s.fogG) << 8) | (uint64_t(s.fogB) << 16));
            emit(uint32_t(RegisterAddr::PABE), s.pabe ? 1u : 0u);
            emit(uint32_t(RegisterAddr::DIMX), s.dimx);
            emit(uint32_t(RegisterAddr::DTHE), s.dthe);
            emit(uint32_t(RegisterAddr::COLCLAMP), s.colclamp);
            emit(uint32_t(RegisterAddr::SCANMSK), s.scanmsk);
            emit(uint32_t(RegisterAddr::PRIM), packPrim(s.prim, listType));

            for (uint32_t i = 0; i < batch.vertexCount; ++i)
            {
                const GSVertex &v = batch.vertices[i];
                emit(uint32_t(RegisterAddr::RGBAQ), uint64_t(v.r) | (uint64_t(v.g) << 8) | (uint64_t(v.b) << 16) |
                                                        (uint64_t(v.a) << 24) | (uint64_t(floatBits(v.q)) << 32));
                if (s.prim.tme)
                {
                    if (s.prim.fst)
                        emit(uint32_t(RegisterAddr::UV), uint64_t(v.u & 0x3FFFu) | (uint64_t(v.v & 0x3FFFu) << 16));
                    else
                        emit(uint32_t(RegisterAddr::ST), uint64_t(floatBits(v.s)) | (uint64_t(floatBits(v.t)) << 32));
                }
                if (s.prim.fge)
                    emit(uint32_t(RegisterAddr::FOG), uint64_t(v.fog) << 56);
                // x, y are raw 12.4 / 16 and z is the raw integer, so these conversions are exact.
                const uint64_t x = uint64_t(uint32_t(v.x * 16.0f) & 0xFFFFu);
                const uint64_t y = uint64_t(uint32_t(v.y * 16.0f) & 0xFFFFu);
                const uint64_t z = uint64_t(uint32_t(v.z));
                write(uint32_t(RegisterAddr::XYZ2), x | (y << 16) | (z << 32));
            }
        }

        void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify)
                m_ref->LoadClut(tex0, texclut);
            if (tex0.cld == 0u)
                return;
            emit(uint32_t(RegisterAddr::TEXCLUT), packTexclut(texclut));
            write(uint32_t(RegisterAddr::TEX0_1), packTex0(tex0, tex0.cld));
            m_cache[uint32_t(RegisterAddr::TEX0_1)] = kInvalid; // Draws re-send TEX0_1 with CLD=0.
            ++m_stats.clutLoads;
        }

        void BeginTransfer(const GSTransferCommand &command) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify && command.direction != 1u)
                m_ref->BeginTransfer(command);
            m_carryLen = 0;
            m_transferDir = command.direction & 3u;
            m_snapshot = {};
            m_snapshot.direction = m_transferDir;
            m_snapshot.totalPixels = uint32_t(command.trxreg.rrw) * uint32_t(command.trxreg.rrh);
            if (m_transferDir == 1u)
            {
                // Local->host: the CPU helper reads the downloaded mirror (covers every PSM, PSMT4 included).
                downloadMirror();
                m_cpu->BeginTransfer(command);
                ++m_stats.readbacks;
                return;
            }
            write(uint32_t(RegisterAddr::BITBLTBUF), packBitbltbuf(command.bitbltbuf));
            write(uint32_t(RegisterAddr::TRXPOS), packTrxpos(command.trxpos));
            write(uint32_t(RegisterAddr::TRXREG), packTrxreg(command.trxreg));
            write(uint32_t(RegisterAddr::TRXDIR), m_transferDir);
            if (m_transferDir != 3u)
                m_mirrorValid = false;
            if (m_transferDir == 2u)
            {
                m_snapshot.copiedPixels = m_snapshot.totalPixels;
                ++m_stats.localCopies;
            }
        }

        void UploadImage(const uint8_t *data, uint32_t sizeBytes) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify)
                m_ref->UploadImage(data, sizeBytes);
            if (!data || sizeBytes == 0u || m_transferDir != 0u)
                return;
            m_mirrorValid = false;
            m_stats.uploadBytes += sizeBytes;

            // Complete a partial 64-bit word from the previous call.
            if (m_carryLen != 0u)
            {
                const uint32_t take = std::min<uint32_t>(8u - m_carryLen, sizeBytes);
                std::memcpy(m_carry + m_carryLen, data, take);
                m_carryLen += take;
                data += take;
                sizeBytes -= take;
                if (m_carryLen < 8u)
                    return;
                flushCarryWord();
            }

            // Whole 128-bit words as GIF IMAGE packets (NLOOP is 15 bits).
            uint32_t qwords = sizeBytes / 16u;
            while (qwords != 0u)
            {
                const uint32_t n = std::min<uint32_t>(qwords, 0x7FFFu);
                m_image.resize(16u + size_t(n) * 16u);
                const uint64_t tag0 = uint64_t(n) | (uint64_t(2u) << 58); // NLOOP=n, FLG=IMAGE
                std::memcpy(m_image.data(), &tag0, 8);
                std::memset(m_image.data() + 8, 0, 8);
                std::memcpy(m_image.data() + 16, data, size_t(n) * 16u);
                gs().gif_transfer(3u, m_image.data(), m_image.size());
                data += size_t(n) * 16u;
                sizeBytes -= n * 16u;
                qwords -= n;
            }
            // 64-bit tail through HWREG, anything smaller waits for the next call.
            while (sizeBytes >= 8u)
            {
                uint64_t word;
                std::memcpy(&word, data, 8);
                write(uint32_t(RegisterAddr::HWREG), word);
                data += 8;
                sizeBytes -= 8u;
            }
            if (sizeBytes != 0u)
            {
                std::memcpy(m_carry, data, sizeBytes);
                m_carryLen = sizeBytes;
            }
        }

        void Flush() override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            gs().flush();
        }

        void TextureFlush() override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify)
                m_ref->TextureFlush();
            write(uint32_t(RegisterAddr::TEXFLUSH), 0u);
        }

        void Sync(GSSyncReason) override {}

        PresentationFrame Present(const GSPresentationRequest &request) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const auto t0 = std::chrono::steady_clock::now();
            downloadMirror();
            const auto t1 = std::chrono::steady_clock::now();
            m_stats.downloadNs += uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count());
            ++m_stats.presents;
            if (m_verify)
                verifyFrame();
            maybeReportStats();
            return m_cpu->Present(request);
        }

        bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify)
                m_ref->ClearFramebuffer(context, rgba);
            // Same predicate as GSCpuBackend::ClearFramebuffer (GSThreadedBackend predicts it the same way).
            const uint8_t psm = context.frame.psm;
            if (!m_vram || context.frame.fbw == 0u ||
                !(psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSM_CT16 || psm == GS_PSM_CT16S))
                return false;
            m_mirrorValid = false;

            // The CPU version fills the scissor rectangle (window coordinates, FBMSK and FBA honoured, no Z write).
            // Draw the same as one untextured sprite through context 1, then forget the touched register cache.
            GSZbufReg zbuf = context.zbuf;
            zbuf.zmask = true;
            GSXYOffsetReg zero{};
            write(uint32_t(RegisterAddr::FRAME_1), packFrame(context.frame));
            write(uint32_t(RegisterAddr::ZBUF_1), packZbuf(zbuf));
            write(uint32_t(RegisterAddr::SCISSOR_1), packScissor(context.scissor));
            write(uint32_t(RegisterAddr::XYOFFSET_1), packXyoffset(zero));
            write(uint32_t(RegisterAddr::TEST_1), (1ull << 16) | (1ull << 17)); // ZTE=1, ZTST=ALWAYS, no ATE/DATE
            write(uint32_t(RegisterAddr::FBA_1), context.fba);
            write(uint32_t(RegisterAddr::DTHE), 0u);
            write(uint32_t(RegisterAddr::SCANMSK), 0u);
            write(uint32_t(RegisterAddr::PRIM), 6u); // SPRITE, flat, no texture/fog/blend/AA, context 1
            write(uint32_t(RegisterAddr::RGBAQ), uint64_t(rgba) | (uint64_t(floatBits(1.0f)) << 32));
            const uint64_t x0 = uint64_t(context.scissor.x0) << 4, y0 = uint64_t(context.scissor.y0) << 4;
            const uint64_t x1 = uint64_t(std::max(context.scissor.x1, context.scissor.x0) + 1u) << 4;
            const uint64_t y1 = uint64_t(std::max(context.scissor.y1, context.scissor.y0) + 1u) << 4;
            write(uint32_t(RegisterAddr::XYZ2), (x0 & 0xFFFFu) | ((y0 & 0xFFFFu) << 16));
            write(uint32_t(RegisterAddr::XYZ2), (x1 & 0xFFFFu) | ((y1 & 0xFFFFu) << 16));
            for (RegisterAddr reg : {RegisterAddr::FRAME_1, RegisterAddr::ZBUF_1, RegisterAddr::SCISSOR_1,
                                     RegisterAddr::XYOFFSET_1, RegisterAddr::TEST_1, RegisterAddr::FBA_1,
                                     RegisterAddr::DTHE, RegisterAddr::SCANMSK, RegisterAddr::PRIM, RegisterAddr::RGBAQ})
                m_cache[uint32_t(reg)] = kInvalid;
            ++m_stats.clears;
            return true;
        }

        uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            return m_cpu->ConsumeLocalToHostBytes(dst, maxBytes);
        }

        uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const_cast<GSGpuBackend *>(this)->downloadMirror();
            return m_cpu->ReadVram(psm, base, bw, x, y);
        }

        void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_verify)
                m_ref->WriteVram(psm, base, bw, x, y, value);
            // Rare (debug pokes): patch the up-to-date mirror, then hand all of it back to the GPU.
            downloadMirror();
            m_cpu->WriteVram(psm, base, bw, x, y, value);
            uploadAll();
        }

        void SnapshotVram(std::vector<uint8_t> &out) const override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            const_cast<GSGpuBackend *>(this)->downloadMirror();
            out.assign(m_vram, m_vram + m_vramSize);
        }

        GSTransferSnapshot GetTransferSnapshot() const override
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_transferDir == 1u)
                return m_cpu->GetTransferSnapshot();
            return m_snapshot;
        }

    private:
        ParallelGS::GSInterface &gs()
        {
            ensureGraniteThread();
            return m_vk->gs;
        }

        void write(uint32_t reg, uint64_t value)
        {
            ensureGraniteThread();
            m_vk->gs.write_register(RegisterAddr(reg), value);
            m_cache[reg] = value;
        }

        void emit(uint32_t reg, uint64_t value)
        {
            if (m_cache[reg] != value)
                write(reg, value);
        }

        void invalidateCache()
        {
            m_cache.fill(kInvalid);
            // PRIM carries the attributes (the front end already resolved PRMODE vs PRIM).
            write(uint32_t(RegisterAddr::PRMODECONT), 1u);
        }

        void flushCarryWord()
        {
            uint64_t word;
            std::memcpy(&word, m_carry, 8);
            write(uint32_t(RegisterAddr::HWREG), word);
            m_carryLen = 0;
        }

        void downloadMirror()
        {
            if (m_mirrorValid || !m_vram)
                return;
            const void *src = gs().map_vram_read(0, m_vramSize);
            if (src)
                std::memcpy(m_vram, src, m_vramSize);
            m_mirrorValid = true;
            ++m_stats.downloads;
        }

        void uploadAll()
        {
            if (!m_vram)
                return;
            void *dst = gs().map_vram_write(0, m_vramSize);
            if (dst)
                std::memcpy(dst, m_vram, m_vramSize);
            gs().end_vram_write(0, m_vramSize);
            gs().flush();
        }

        void verifyFrame()
        {
            const uint32_t pageBytes = 8192u;
            uint32_t diffBytes = 0, diffPages = 0, firstPage = UINT32_MAX;
            for (uint32_t p = 0; p * pageBytes < m_vramSize; ++p)
            {
                const uint8_t *a = m_vram + size_t(p) * pageBytes;
                const uint8_t *b = m_refVram.data() + size_t(p) * pageBytes;
                if (std::memcmp(a, b, pageBytes) == 0)
                    continue;
                ++diffPages;
                if (firstPage == UINT32_MAX)
                    firstPage = p;
                for (uint32_t i = 0; i < pageBytes; ++i)
                    diffBytes += a[i] != b[i];
            }
            ++m_verifyFrames;
            if (diffBytes != 0u)
                ++m_verifyFramesWithDiff;
            m_verifyDiffBytes += diffBytes;
            if (m_verifyFrames <= 20u || (m_verifyFrames % 300u) == 0u)
                std::cerr << "[gs-gpu:verify] frame " << m_verifyFrames << ": " << diffBytes << " bytes differ in "
                          << diffPages << " pages (first page " << (firstPage == UINT32_MAX ? -1 : int(firstPage))
                          << "); frames with diffs " << m_verifyFramesWithDiff << "/" << m_verifyFrames << std::endl;
            const char *dumpAt = std::getenv("PS2X_GS_GPU_VERIFY_DUMP");
            if (dumpAt && m_verifyFrames == uint32_t(std::strtoul(dumpAt, nullptr, 10)))
            {
                FILE *f = std::fopen("gs_gpu_vram.bin", "wb");
                if (f) { std::fwrite(m_vram, 1, m_vramSize, f); std::fclose(f); }
                f = std::fopen("gs_cpu_vram.bin", "wb");
                if (f) { std::fwrite(m_refVram.data(), 1, m_vramSize, f); std::fclose(f); }
                std::cerr << "[gs-gpu:verify] dumped gs_gpu_vram.bin / gs_cpu_vram.bin at frame " << m_verifyFrames << std::endl;
            }
            // Re-sync so the next comparison measures one frame of divergence, not accumulated drift.
            std::memcpy(m_refVram.data(), m_vram, m_vramSize);
        }

        void maybeReportStats()
        {
            if ((m_stats.presents % 600u) != 0u)
                return;
            std::cerr << "[gs-gpu] presents=" << m_stats.presents << " prims=" << m_stats.prims
                      << " clut=" << m_stats.clutLoads << " uploadMB=" << (m_stats.uploadBytes >> 20)
                      << " localCopies=" << m_stats.localCopies << " readbacks=" << m_stats.readbacks
                      << " clears=" << m_stats.clears << " downloads=" << m_stats.downloads
                      << " avgPresentWaitUs=" << (m_stats.downloadNs / 1000u / std::max<uint64_t>(1u, m_stats.presents))
                      << std::endl;
        }

        struct Stats
        {
            uint64_t presents = 0, prims = 0, clutLoads = 0, uploadBytes = 0, localCopies = 0, readbacks = 0,
                     clears = 0, downloads = 0, downloadNs = 0;
        };

        // Every call is serialized, like GSCpuBackend: the runtime calls Present (and VRAM peeks) from the window
        // thread while the GS worker keeps submitting, and parallel-gs / Granite are single-threaded here.
        mutable std::mutex m_mutex;
        std::unique_ptr<VulkanGS> m_vk;
        CpuHelperFactory m_makeCpu;
        std::unique_ptr<GSRasterBackend> m_cpu;
        uint8_t *m_vram = nullptr;
        uint32_t m_vramSize = 0;
        bool m_mirrorValid = true;
        std::array<uint64_t, kNumRegs> m_cache{};
        uint8_t m_carry[8]{};
        uint32_t m_carryLen = 0;
        uint32_t m_transferDir = 3;
        GSTransferSnapshot m_snapshot{};
        std::vector<uint8_t> m_image;
        Stats m_stats;

        bool m_verify = false;
        std::unique_ptr<GSRasterBackend> m_ref;
        std::vector<uint8_t> m_refVram;
        uint32_t m_verifyFrames = 0, m_verifyFramesWithDiff = 0;
        uint64_t m_verifyDiffBytes = 0;
    };

    void setError(char *err, size_t errSize, const std::string &text)
    {
        if (err && errSize)
        {
            const size_t n = std::min(errSize - 1, text.size());
            std::memcpy(err, text.data(), n);
            err[n] = '\0';
        }
    }
}

// ABI handshake: the runtime passes the sizes of the structs that cross the boundary as it compiled them.
struct PS2xGsGpuAbi
{
    uint32_t version;
    uint32_t sizeofPrimitiveBatch;
    uint32_t sizeofPresentationRequest;
    uint32_t sizeofPresentationFrame;
    uint32_t sizeofTransferCommand;
    uint32_t sizeofTransferSnapshot;
};

extern "C" __declspec(dllexport) GSRasterBackend *ps2x_gs_gpu_create(const PS2xGsGpuAbi *abi,
                                                                     CpuHelperFactory makeCpuHelper,
                                                                     char *err, size_t errSize)
{
    try
    {
        if (!abi || abi->version != 1u || abi->sizeofPrimitiveBatch != sizeof(GSPrimitiveBatch) ||
            abi->sizeofPresentationRequest != sizeof(GSPresentationRequest) ||
            abi->sizeofPresentationFrame != sizeof(PresentationFrame) ||
            abi->sizeofTransferCommand != sizeof(GSTransferCommand) ||
            abi->sizeofTransferSnapshot != sizeof(GSTransferSnapshot))
        {
            setError(err, errSize, "ABI mismatch between runtime and ps2x_gs_gpu.dll (rebuild the DLL)");
            return nullptr;
        }
        if (!makeCpuHelper)
        {
            setError(err, errSize, "no CPU helper factory");
            return nullptr;
        }
        if (!Vulkan::Context::init_loader(nullptr))
        {
            setError(err, errSize, "Vulkan loader (vulkan-1.dll) not found");
            return nullptr;
        }
        auto vk = std::make_unique<VulkanGS>();
        vk->context.set_num_thread_indices(1);
        if (!vk->context.init_instance_and_device(nullptr, 0, nullptr, 0,
                                                  Vulkan::CONTEXT_CREATION_ENABLE_PUSH_DESCRIPTOR_BIT |
                                                      Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_HEAP_BIT |
                                                      Vulkan::CONTEXT_CREATION_ENABLE_DESCRIPTOR_BUFFER_BIT))
        {
            setError(err, errSize, "Vulkan instance/device creation failed");
            return nullptr;
        }
        vk->device.set_context(vk->context);
        vk->device.init_frame_contexts(4);
        ParallelGS::GSOptions options{};
        if (!vk->gs.init(&vk->device, options))
        {
            setError(err, errSize, "parallel-gs init failed (missing Vulkan features?)");
            return nullptr;
        }
        std::cerr << "[gs-gpu] parallel-gs on " << vk->context.get_gpu_props().deviceName << std::endl;
        return new GSGpuBackend(std::move(vk), makeCpuHelper);
    }
    catch (const std::exception &e)
    {
        setError(err, errSize, std::string("exception: ") + e.what());
        return nullptr;
    }
}
