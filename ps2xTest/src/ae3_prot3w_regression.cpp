#include "ps2_runtime.h"
#include "ps2_runtime_macros.h"
#include <array>
#include <cstring>
#include <iostream>

int main() {
    const std::array<uint32_t,4> input{0x11223344u,0x55667788u,0x99AABBCCu,0xDDEEFF00u};
    const std::array<uint32_t,4> expected{input[1],input[2],input[0],input[3]};
    __m128i original;
    std::memcpy(&original,input.data(),16);
    const __m128i result = PS2_PROT3W(original);
    std::array<uint32_t,4> actual{};
    std::memcpy(actual.data(),&result,16);
    if (actual != expected) {
        std::cerr << "FAIL: PROT3W must rotate xyz and preserve w; actual lanes:" << std::hex;
        for (auto lane : actual) std::cerr << ' ' << lane;
        std::cerr << '\n';
        return 1;
    }
    std::cout << "PASS: PROT3W rotates xyz and preserves w for four distinct lanes\n";
    return 0;
}
