#pragma once

#include <bit>
#include <cstdint>

using Decimal = std::uint64_t;

namespace DecimalFunctions {

inline double decimalToDouble(Decimal value) {
    return std::bit_cast<double>(value);
}

inline Decimal doubleToDecimal(double value) {
    return std::bit_cast<Decimal>(value);
}

} // namespace DecimalFunctions
