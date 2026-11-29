#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"

#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <vector>

static void require(bool ok, const char *message)
{
    if (!ok)
        throw std::runtime_error(message);
}

int main()
{
    try
    {
        // Runtime objects are deliberately heap-allocated; the full test suite
        // has unrelated Windows host-stack pressure in its TestEnv fixtures.
        auto runtime = std::make_unique<PS2Runtime>();
        auto ctx = std::make_unique<R5900Context>();
        std::vector<uint8_t> ram(PS2_RAM_SIZE);
        constexpr uint32_t rootBase = 0x01FA0000u;
        constexpr uint32_t rootSize = 0x00060000u;
        constexpr uint32_t savedRa = 0x01FFFFC0u;
        constexpr uint64_t expectedRa = 0x0015B730u;
        SET_GPR_U32(ctx.get(), 3, 0x3Cu);
        SET_GPR_U32(ctx.get(), 5, rootBase);
        SET_GPR_U32(ctx.get(), 6, rootSize);
        runtime->handleSyscall(ram.data(), ctx.get(), 0u);
        require(GPR_U32(ctx.get(), 2) == PS2_RAM_SIZE, "SetupThread SP changed");

        const uint32_t irqTop = runtime->reserveAsyncCallbackStack(0x4000u, 16u);
        require(irqTop == rootBase - 0x10u, "IRQ stack overlaps root stack");
        std::memcpy(ram.data() + savedRa, &expectedRa, sizeof(expectedRa));
        const uint64_t callbackRa = 0u;
        std::memcpy(ram.data() + irqTop - 0x30u, &callbackRa, sizeof(callbackRa));
        uint64_t actualRa = 0;
        std::memcpy(&actualRa, ram.data() + savedRa, sizeof(actualRa));
        require(actualRa == expectedRa, "callback overwrote root return address");

        // Repeating setup must not reclaim an already allocated callback stack.
        runtime->handleSyscall(ram.data(), ctx.get(), 0x3Cu);
        const uint32_t nextTop = runtime->reserveAsyncCallbackStack(0x4000u, 16u);
        require(nextTop == irqTop - 0x4000u, "SetupThread reset callback allocation");
        require(runtime->reserveAsyncCallbackStack(PS2_RAM_SIZE, 16u) == 0u,
                "oversized callback allocation should fail");
        uint32_t count = 2;
        while (const uint32_t top = runtime->reserveAsyncCallbackStack(0x4000u, 16u))
        {
            require(top < rootBase && top >= 0x01F00000u, "callback escaped its arena");
            require(++count <= 40u, "callback arena failed to exhaust");
        }
        require(count == 40u, "unexpected protected callback arena capacity");
        std::cout << "PASS: SetupThread preserves root stack; 40 disjoint callback stacks; safe exhaustion\n";
        return 0;
    }
    catch (const std::exception &e)
    {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
