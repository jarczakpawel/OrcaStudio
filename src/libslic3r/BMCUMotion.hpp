#pragma once

#include <algorithm>
#include "LocalesUtils.hpp"
#include <cstddef>
#include <cstdint>
#include <string>

namespace Slic3r {

inline std::string bmcu_encode_motion(int unit, int slot, int opcode, int sequence, int distance_mm = 0)
{
    const std::uint64_t data = (std::uint64_t(2) << 50) | (std::uint64_t(unit) << 48) |
        (std::uint64_t(slot) << 46) | (std::uint64_t(opcode) << 42) |
        (std::uint64_t(sequence & 255) << 34) | (std::uint64_t(distance_mm) << 18) | 0x2A55A;
    std::uint8_t crc = 0;
    for (int i = 6; i >= 0; --i) {
        crc ^= static_cast<std::uint8_t>(data >> (i * 8));
        for (int j = 0; j < 8; ++j)
            crc = static_cast<std::uint8_t>((crc << 1) ^ ((crc & 0x80) ? 0x07 : 0));
    }
    const std::uint64_t packed = (data << 8) | crc;
    const auto upper = packed >> 56;
    return "M1004 S1 L" + std::to_string(upper / 3) + " M" + std::to_string(upper % 3) +
        " B" + std::to_string((packed >> 48) & 255) +
        " T" + std::to_string((packed >> 32) & 65535) +
        " O" + std::to_string((packed >> 16) & 65535) +
        " F" + std::to_string(packed & 65535);
}

inline std::string bmcu_expand_macro(const std::string& macro, int unit, int slot, int nozzle, int temperature,
                                     int distance_mm, int wait_seconds, int load_wait_seconds, int& sequence,
                                     double purge_length = 0.0, double prime_length = 0.0)
{
    std::string lines;
    const double purge = purge_length > 0.0 ? purge_length : 30.0;
    const double pulse = std::max(0.0, purge - 23.7);
    size_t cursor = 0;
    while (cursor < macro.size()) {
        const size_t start = macro.find("{{", cursor);
        if (start == std::string::npos) {
            lines.append(macro, cursor);
            break;
        }
        lines.append(macro, cursor, start - cursor);
        const size_t end = macro.find("}}", start + 2);
        if (end == std::string::npos) {
            lines.append(macro, start);
            break;
        }
        const std::string key = macro.substr(start + 2, end - start - 2);
        int opcode = 0;
        if (key == "bmcu_load") opcode = 9;
        else if (key == "bmcu_on_use") opcode = 5;
        else if (key == "bmcu_before_pull_back") opcode = 12;
        else if (key == "bmcu_pull_back") opcode = 11;
        else if (key == "bmcu_stop") opcode = 15;
        if (opcode) lines += bmcu_encode_motion(unit, slot, opcode, ++sequence, opcode == 12 ? distance_mm : 0);
        else if (key == "prime_length") lines += float_to_string_decimal_point(
            purge_length > 0.0 ? prime_length : 0.0, 3);
        else if (key == "prime_x1e_fast") lines += float_to_string_decimal_point(
            purge_length > 0.0 ? std::max(0.0, prime_length - 2.0) : 0.0, 3);
        else if (key == "prime_x1e_slow") lines += float_to_string_decimal_point(
            purge_length > 0.0 ? std::min(prime_length, 2.0) : 0.0, 3);
        else if (key == "purge_initial_1") lines += float_to_string_decimal_point(
            std::min(purge, 20.0), 3);
        else if (key == "purge_initial_2") lines += float_to_string_decimal_point(
            std::min(std::max(0.0, purge - 20.0), 3.7), 3);
        else if (key == "purge_pulse_slow") lines += float_to_string_decimal_point(
            pulse * 0.02, 3);
        else if (key == "purge_pulse_fast") lines += float_to_string_decimal_point(
            pulse * 0.23, 3);
        else if (key == "compensate_2" || key == "compensate_5" || key == "compensate_6")
            lines += purge_length > 0.0 ? key.substr(key.size() - 1) : "0";
        else if (key == "temperature") lines += std::to_string(temperature);
        else if (key == "load_wait_s") lines += std::to_string(load_wait_seconds);
        else if (key == "retract_wait_s") lines += std::to_string(wait_seconds);
        else if (key == "retract_mm") lines += std::to_string(distance_mm);
        else if (key == "unit") lines += std::to_string(unit);
        else if (key == "channel") lines += std::to_string(slot);
        else if (key == "nozzle") lines += std::to_string(nozzle);
        else lines.append(macro, start, end + 2 - start);
        cursor = end + 2;
    }
    if (!lines.empty() && lines.back() != '\n') lines += '\n';
    return lines;
}

}
