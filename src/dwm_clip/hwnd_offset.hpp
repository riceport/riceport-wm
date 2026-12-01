#pragma once

#include <cstddef>
#include <cstdint>
#include <windows.h>
#include "hde64.h"

namespace qs::windows::dwmclip {

inline std::size_t detectHwndOffset(const BYTE* function) {
    std::size_t consumed = 0;
    for (int i = 0; i < 10 && consumed < 128; ++i) {
        hde64s instruction {};
        const auto length = hde64_disasm(function + consumed, &instruction);
        if (!length || instruction.flags & F_ERROR) break;
        if (instruction.opcode == 0x8b && instruction.flags & F_MODRM &&
            instruction.modrm_rm == 1 && instruction.rex_b == 0 &&
            (instruction.modrm_mod == 1 || instruction.modrm_mod == 2)) {
            const auto displacement = instruction.modrm_mod == 1
                ? static_cast<std::int8_t>(instruction.disp.disp8)
                : static_cast<std::int32_t>(instruction.disp.disp32);
            if (displacement >= 0x10 && displacement <= 0x800)
                return static_cast<std::size_t>(displacement);
        }
        consumed += length;
        if (instruction.opcode == 0xc3 || instruction.opcode == 0xc2) break;
    }
    return SIZE_MAX;
}

} // namespace qs::windows::dwmclip
