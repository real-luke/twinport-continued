#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace coop_callhook_compat {

inline constexpr std::size_t kRunnerThunkSize = 144;

// Mirrors larp-loader's register-preserving before_thunk; any codegen change
// is rejected until this compatibility check is updated deliberately.
inline bool is_runner_before_thunk(const std::uint8_t* code, std::size_t size,
                                   std::uintptr_t target, std::uintptr_t* callbackOut) {
    if (!code || !callbackOut || size != kRunnerThunkSize) return false;

    std::size_t offset = 0;
    const auto expect = [&](const std::uint8_t* bytes, std::size_t length) {
        const bool matches = std::memcmp(code + offset, bytes, length) == 0;
        offset += length;
        return matches;
    };
    constexpr std::uint8_t prologue[]{
        0x9C, 0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53,
        0x48, 0x81, 0xEC, 0x88, 0x00, 0x00, 0x00
    };
    if (!expect(prologue, sizeof(prologue))) return false;

    for (std::uint8_t reg = 0; reg < 6; ++reg) {
        const std::uint8_t save[]{0xF3, 0x0F, 0x7F, static_cast<std::uint8_t>(0x44 | (reg << 3)),
                                  0x24, static_cast<std::uint8_t>(0x20 + 0x10 * reg)};
        if (!expect(save, sizeof(save))) return false;
    }

    constexpr std::uint8_t beforeCall[]{
        0x48, 0x8D, 0x8C, 0x24, 0x88, 0x00, 0x00, 0x00, 0x48, 0xB8
    };
    if (!expect(beforeCall, sizeof(beforeCall))) return false;
    std::uintptr_t callback = 0;
    std::memcpy(&callback, code + offset, sizeof(callback));
    offset += sizeof(callback);
    if (!callback) return false;

    constexpr std::uint8_t callCallback[]{0xFF, 0xD0};
    if (!expect(callCallback, sizeof(callCallback))) return false;
    for (std::uint8_t reg = 0; reg < 6; ++reg) {
        const std::uint8_t restore[]{0xF3, 0x0F, 0x6F, static_cast<std::uint8_t>(0x44 | (reg << 3)),
                                     0x24, static_cast<std::uint8_t>(0x20 + 0x10 * reg)};
        if (!expect(restore, sizeof(restore))) return false;
    }

    constexpr std::uint8_t epilogue[]{
        0x48, 0x81, 0xC4, 0x88, 0x00, 0x00, 0x00,
        0x41, 0x5B, 0x41, 0x5A, 0x41, 0x59, 0x41, 0x58, 0x5A, 0x59, 0x58, 0x9D,
        0xFF, 0x25, 0x00, 0x00, 0x00, 0x00
    };
    if (!expect(epilogue, sizeof(epilogue))) return false;
    std::uintptr_t jumpTarget = 0;
    std::memcpy(&jumpTarget, code + offset, sizeof(jumpTarget));
    offset += sizeof(jumpTarget);
    if (offset != size || jumpTarget != target) return false;
    *callbackOut = callback;
    return true;
}

} // namespace coop_callhook_compat
