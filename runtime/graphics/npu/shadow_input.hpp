#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace cyport::gfx::npu::shadow_input {

// Vulkan B10G11R11_UFLOAT_PACK32 -> linear UNORM8, only for the discarded shadow tensor.
// Clip HDR values; a probe conversion is not a display tone mapper.
constexpr uint8_t to_unorm(unsigned bits, unsigned mantissa_bits) {
    const unsigned unit = 1u << mantissa_bits;
    const unsigned exponent = bits >> mantissa_bits;
    const unsigned mantissa = bits & (unit - 1);
    if (exponent == 31 && mantissa != 0) return 0;  // NaN
    if (exponent >= 15) return 255;
    const unsigned significand = mantissa + (exponent ? unit : 0);
    const unsigned shift = mantissa_bits + (exponent ? 15 - exponent : 14);
    return static_cast<uint8_t>((significand * 255 + (1u << (shift - 1))) >> shift);
}

template <unsigned MantissaBits>
constexpr auto make_lut() {
    std::array<uint8_t, 1u << (MantissaBits + 5)> table{};
    for (unsigned i = 0; i < table.size(); ++i) table[i] = to_unorm(i, MantissaBits);
    return table;
}

inline constexpr auto kUFloat11 = make_lut<6>();
inline constexpr auto kUFloat10 = make_lut<5>();

inline void pack_rgba8(const void* packed, uint8_t* rgba, std::size_t pixels) {
    auto* src = static_cast<const uint8_t*>(packed);
    for (std::size_t i = 0; i < pixels; ++i, src += 4, rgba += 4) {
        uint32_t word;
        std::memcpy(&word, src, sizeof(word));
        rgba[0] = kUFloat11[word & 0x7ffu];
        rgba[1] = kUFloat11[(word >> 11) & 0x7ffu];
        rgba[2] = kUFloat10[word >> 22];
        rgba[3] = 255;
    }
}

}  // namespace cyport::gfx::npu::shadow_input
