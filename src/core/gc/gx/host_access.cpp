#include "gc/gx/host_access.hpp"

#include <algorithm>
#include <cstring>

namespace ezy::gc::gx {

HostAccess decode_host_access(const std::uint8_t* code) {
    const auto* p = code;
    bool word = false, repeat = false;
    for (;; ++p) {
        if (*p == 0x66) word = true;
        else if (*p == 0xF2 || *p == 0xF3) repeat = true;
        else break;
    }
    unsigned rex = 0;
    if ((*p & 0xF0) == 0x40) rex = *p++;
    if (repeat) return {};  // SSE scalar moves, string moves
    const unsigned size = rex & 8 ? 8 : word ? 2 : 4;
    HostAccess a;
    bool byte_register = false;
    switch (*p++) {
        case 0x88: a = {.bytes = 1, .store = true, .reg_bytes = 1}, byte_register = true; break;
        case 0x89: a = {.bytes = size, .store = true, .reg_bytes = size}; break;
        case 0x8A: a = {.bytes = 1, .reg_bytes = 1}, byte_register = true; break;
        case 0x8B: a = {.bytes = size, .reg_bytes = size}; break;
        case 0x0F:
            switch (*p++) {
                case 0xB6: a = {.bytes = 1, .reg_bytes = size}; break;  // MOVZX
                case 0xB7: a = {.bytes = 2, .reg_bytes = size}; break;
                case 0x38:
                    if (*p != 0xF0 && *p != 0xF1) return {};
                    a = {.bytes = size, .store = *p++ == 0xF1, .big_endian = true, .reg_bytes = size};
                    break;
                default: return {};
            }
            break;
        default: return {};
    }
    const unsigned modrm = *p++, mod = modrm >> 6, rm = modrm & 7;
    if (mod == 3) return {};
    a.reg = (modrm >> 3 & 7) | (rex & 4) << 1;
    const unsigned base = rm == 4 ? *p++ & 7u : rm;
    p += mod == 1 ? 1 : mod == 2 || base == 5 ? 4 : 0;
    // Without REX, byte registers 4 to 7 are AH to BH.
    if (!(byte_register && !rex && a.reg >= 4)) a.length = static_cast<unsigned>(p - code);
    return a;
}

void run_host_access(const HostAccess& access, std::uint8_t* memory, std::uint64_t* registers) {
    std::uint8_t bytes[8]{};
    auto& reg = registers[access.reg];
    if (access.store) {
        std::memcpy(bytes, &reg, 8);
        if (access.big_endian) std::reverse(bytes, bytes + access.bytes);
        std::memcpy(memory, bytes, access.bytes);
        return;
    }
    std::memcpy(bytes, memory, access.bytes);
    if (access.big_endian) std::reverse(bytes, bytes + access.bytes);
    if (access.reg_bytes >= 4) reg = 0;
    std::memcpy(&reg, bytes, access.reg_bytes);
}

}  // namespace ezy::gc::gx
