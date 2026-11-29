// Isolated protocol tests: production responder, synthetic VFI, no game assets.
#include "IopSifResponder.h"
#include "ps2_runtime.h"
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <stdexcept>

namespace fs = std::filesystem;
using namespace ps2x_iop_responder;
static PS2Runtime::IoPaths testPaths;
const PS2Runtime::IoPaths &PS2Runtime::getIoPaths() { return testPaths; }
uint32_t ps2x_iop_responder::allocateIopHeapBlock(uint32_t) { return 0x01A00000u; }

static void require(bool ok, const char *message)
{
    if (!ok) throw std::runtime_error(message);
}
static void word(std::vector<uint8_t> &ram, uint32_t address, uint32_t value)
{
    std::memcpy(ram.data() + address, &value, 4u);
}
static uint32_t word(const std::vector<uint8_t> &ram, uint32_t address)
{
    uint32_t value;
    std::memcpy(&value, ram.data() + address, 4u);
    return value;
}

struct Fixture
{
    fs::path directory = fs::temp_directory_path() /
        ("ae3-sif-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    std::vector<uint8_t> ram = std::vector<uint8_t>(PS2_RAM_SIZE);
    static constexpr uint32_t packet = 0x00600000u, ring = 0x01A00438u;
    static constexpr uint32_t dest = 0x5000u;
    Fixture()
    {
        require(fs::create_directory(directory), "fixture directory collision");
        testPaths.elfDirectory = directory;
        std::vector<uint8_t> archive(0x808u);
        std::memcpy(archive.data(), "VFI\0", 4u);
        word(archive, 0x10u, 1u); // one file, zero parent folders
        word(archive, 0x14u, 0x20u);
        word(archive, 0x1Cu, 0x38u);
        word(archive, 0x20u, 24u); // record size 24, parent 0
        word(archive, 0x24u, 1u); // sector 1
        word(archive, 0x28u, 8u);
        std::memcpy(archive.data() + 0x2Cu, "font.bin", 9u);
        std::memcpy(archive.data() + 0x800u, "ABCDEFGH", 8u);
        std::ofstream out(directory / "DATA.BIN", std::ios::binary);
        out.write(reinterpret_cast<const char *>(archive.data()), archive.size());
        out.close();
        reset();
        word(ram, kGuestSifCmdData, packet);
        for (auto pair : {std::pair{27u, 1u}, {28u, 1u}, {29u, 512u}, {30u, 1u}, {31u, 1u}})
        {
            word(ram, 0x1000u, 24u);
            word(ram, 0x1008u, kSifCmdSetSreg);
            word(ram, 0x1010u, pair.first);
            word(ram, 0x1014u, pair.second);
            observeOutboundTransfer(ram.data(), 0x1000u, 0u, 24u);
        }
        require(stageNextInboundPacket(ram.data()), "handshake base missing");
        require(word(ram, packet + 0x14u) == ring, "wrong ring base");
        require(stageNextInboundPacket(ram.data()), "handshake ready missing");
        require(!hasPendingInbound(), "extra handshake packets");
        word(ram, 0x1000u, 16u);
        word(ram, 0x1008u, 1u);
    }
    ~Fixture()
    {
        reset();
        std::error_code error;
        fs::remove_all(directory, error);
    }
    void request(uint32_t op, const char *name, uint32_t offset = 0u,
                 uint32_t length = 8u, uint32_t destination = dest, uint32_t flags = 4u)
    {
        std::fill_n(ram.data() + ring, 64u, 0u);
        word(ram, ring, 64u);
        word(ram, ring + 4u, op);
        word(ram, ring + 8u, 0x00700000u);
        word(ram, ring + 12u, 17u);
        word(ram, ring + 16u, destination);
        word(ram, ring + 20u, op == kFileOpGetStat ? flags : offset);
        word(ram, ring + 24u, length);
        word(ram, ring + 28u, flags);
        const uint32_t nameOffset = op == kFileOpGetStat ? 24u : 32u;
        require(std::strlen(name) < 64u - nameOffset, "test filename too long");
        std::memcpy(ram.data() + ring + nameOffset, name, std::strlen(name) + 1u);
        std::fill_n(ram.data() + dest, 16u, 0xCCu);
        observeOutboundBulk(ram.data(), 0x1000u, ring, 64u);
        require(ram[dest] == 0xCCu, "data became visible before packet staging");
        require(stageNextInboundPacket(ram.data()), "completion missing");
        require(word(ram, packet + kNotifyConsumePtr) == ring + 64u, "consume pointer not advanced");
        require(word(ram, packet + kNotifyReqId) == 17u, "request id mismatch");
        require(word(ram, packet + kNotifyComplete) == 1u, "completion flag missing");
        require(!hasPendingInbound(), "unexpected duplicate completion");
    }
    void failed() const
    {
        require(word(ram, packet + kNotifyResult) == 0xFFFFFFFFu, "failure reported as success");
        require(ram[dest] == 0xCCu, "failure changed data");
    }
    void directoryArchive(uint16_t staticParent = 28u)
    {
        // Raw table order intentionally differs from alphabetical order.
        std::vector<uint8_t> archive(0x808u);
        std::memcpy(archive.data(), "VFI\0", 4u);
        word(archive, 0x10u, 3u | (6u << 16));
        word(archive, 0x14u, 0x20u);
        word(archive, 0x18u, 0x68u);
        word(archive, 0x1Cu, 0xC0u);
        const char *names[] = {"Zeta.bin", "Alpha.bin", "nested.bin"};
        for (uint32_t i = 0; i < 3; ++i)
        {
            const uint32_t at = 0x20u + i * 24u;
            word(archive, at, 24u | ((i == 2 ? 72u : 40u) << 16));
            word(archive, at + 4u, 1u);
            word(archive, at + 8u, 8u);
            std::memcpy(archive.data() + at + 12u, names[i], std::strlen(names[i]) + 1u);
        }
        const auto folder = [&](uint32_t at, uint16_t bytes, uint16_t parent, const char *name) {
            word(archive, 0x68u + at, bytes | (uint32_t(bytes) << 16));
            word(archive, 0x6Cu + at, parent);
            std::memcpy(archive.data() + 0x70u + at, name, std::strlen(name) + 1u);
        };
        folder(0, 12, 0, "bin");
        folder(12, 16, 0, "debug");
        folder(28, 12, 12, "us");
        folder(40, 16, staticParent, "static");
        folder(56, 16, 40, "empty");
        folder(72, 16, 40, "nested");
        std::memcpy(archive.data() + 0x800u, "ABCDEFGH", 8u);
        std::ofstream out(directory / "DATA.BIN", std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(archive.data()), archive.size());
    }
};

int main()
{
#ifdef _WIN32
    _putenv_s("PS2X_IOP_FILESERVER", "1");
    _putenv_s("PS2X_IOP_RESPONDER", "1");
    _putenv_s("PS2X_DATA_BIN", "");
#else
    setenv("PS2X_IOP_FILESERVER", "1", 1);
    setenv("PS2X_IOP_RESPONDER", "1", 1);
    unsetenv("PS2X_DATA_BIN");
#endif
    try
    {
        Fixture f;
        observeOutboundTransfer(f.ram.data(), 0x1000u, 0u, 16u);
        require(!hasPendingInbound(), "command header decoded as ring payload");
        f.request(kFileOpGetStat, "font.bin");
        require(word(f.ram, f.packet) == 112u, "wrong stat packet size");
        require(word(f.ram, f.packet + 0x38u) == 8u, "wrong VFI stat size");
        f.request(kFileOpLoad, "FONT.BIN");
        require(word(f.ram, f.packet + kNotifyOpcode) == kFileOpRead, "LOAD must notify READ");
        require(word(f.ram, f.packet + kNotifyResult) == 8u, "wrong read count");
        require(std::memcmp(f.ram.data() + f.dest, "ABCDEFGH", 8u) == 0, "wrong file bytes");
        require(f.ram[f.dest + 8u] == 0xCCu, "write exceeded requested bytes");
        f.request(kFileOpLoad, "font.bin", 2u, 3u, 0x20000000u + f.dest);
        require(std::memcmp(f.ram.data() + f.dest, "CDE", 3u) == 0, "offset or RAM alias wrong");
        require(f.ram[f.dest + 3u] == 0xCCu, "slice overrun");
        f.request(kFileOpLoad, "font.bin", 6u, 8u);
        require(word(f.ram, f.packet + kNotifyResult) == 2u, "EOF read count wrong");
        require(std::memcmp(f.ram.data() + f.dest, "GH", 2u) == 0, "EOF bytes wrong");
        f.request(kFileOpLoad, "font.bin", 8u, 0u);
        require(word(f.ram, f.packet + kNotifyResult) == 0u, "empty read failed");
        f.request(kFileOpLoad, "missing.bin"); f.failed();
        f.request(kFileOpLoad, "font.bin", 9u); f.failed();
        f.request(kFileOpLoad, "font.bin", 0u, 8u, PS2_RAM_SIZE - 4u); f.failed();
        f.request(kFileOpLoad, "font.bin", 0u, 8u, 0x10000000u); f.failed();
        f.request(kFileOpLoad, "font.bin", 0u, 8u, f.dest, 0x10004u); f.failed();
        f.request(kFileOpLoad, "font.bin", 0u, 8u, f.dest, 0u); f.failed();
        fs::resize_file(f.directory / "DATA.BIN", 0x803u);
        f.request(kFileOpLoad, "font.bin"); f.failed();
        Fixture d;
        d.directoryArchive();
        std::fill_n(d.ram.data() + d.dest, 1024u, 0xCCu);
        d.request(10u, "debug/us/static", 64u, 1024u);
        require(word(d.ram, d.packet) == 48u, "GETDIR notification must not contain stat payload");
        require(word(d.ram, d.packet + kNotifyOpcode) == 10u, "GETDIR completion opcode wrong");
        require(word(d.ram, d.packet + kNotifyResult) == 4u, "GETDIR did not list actual children");
        require(word(d.ram, d.dest) == 0x1000u, "directory stat mode wrong");
        require(word(d.ram, d.dest + 128u) == 0x2000u, "file stat mode wrong");
        require(word(d.ram, d.dest + 136u) == 8u, "directory file size wrong");
        const char *expected[] = {"empty", "nested", "Zeta.bin", "Alpha.bin"};
        require(d.ram[d.dest + 304u] == 0xCCu, "GETDIR exceeded packed output length");
        for (uint32_t i = 0; i < 4; ++i)
        {
            const auto ptr = word(d.ram, d.dest + 256u + i * 4u);
            require(ptr >= d.dest + 272u && ptr < d.dest + 1024u, "name pointer outside packed tail");
            require(std::strcmp(reinterpret_cast<const char *>(d.ram.data() + ptr), expected[i]) == 0,
                    "GETDIR order, basename or case wrong");
        }
        d.request(10u, "DEBUG/US/STATIC/", 4u, 260u, 0x20000000u + d.dest);
        require(word(d.ram, d.packet + kNotifyResult) == 4u, "GETDIR alias/folder normalization failed");
        require(word(d.ram, d.dest + 256u) >= 0x20000000u + d.dest + 272u,
                "GETDIR name pointer lost EE alias");
        d.request(10u, "debug/us/static/empty", 0u, 260u);
        require(word(d.ram, d.packet + kNotifyResult) == 0u, "empty folder confused with missing");
        require(d.ram[d.dest] == 0xCCu, "empty listing wrote a phantom entry");
        d.request(10u, "debug/us/static/nested", 1u, 260u);
        require(word(d.ram, d.packet + kNotifyResult) == 1u, "nested folder not indexed");
        require(word(d.ram, d.dest) == 0x2000u, "nested file mode wrong");
        require(std::strcmp(reinterpret_cast<const char *>(d.ram.data() + word(d.ram, d.dest + 64u)),
                            "nested.bin") == 0, "nested file basename wrong");
        d.request(10u, "debug/us/missing", 64u, 1024u);
        require(word(d.ram, d.packet + kNotifyResult) == uint32_t(-2), "missing folder error wrong");
        for (const auto limits : {std::pair{3u, 1024u}, {64u, 259u}})
        {
            d.request(10u, "debug/us/static", limits.first, limits.second);
            require(word(d.ram, d.packet + kNotifyResult) == uint32_t(-12), "GETDIR capacity error wrong");
            require(d.ram[d.dest] == 0xCCu, "GETDIR error partially wrote data");
        }
        d.request(10u, "debug/us/static", 64u, 1024u, PS2_RAM_SIZE - 32u); d.failed();
        d.request(10u, "debug/us/static", 64u, 1024u, 0x10000000u); d.failed();
        d.request(10u, "debug/us/static", 64u, 1024u, d.dest, 0u); d.failed();
        for (const uint16_t invalidParent : {uint16_t(40u), uint16_t(0x1234u)})
        {
            Fixture invalid;
            invalid.directoryArchive(invalidParent);
            invalid.request(10u, "debug/us/static", 64u, 1024u);
            invalid.failed(); // Cycle or dangling parent: reject the index atomically.
        }
        std::cout << "PASS: VFI stat/load/directory, ordering, pointers, aliases, limits and errors\n";
        return 0;
    }
    catch (const std::exception &e)
    {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
