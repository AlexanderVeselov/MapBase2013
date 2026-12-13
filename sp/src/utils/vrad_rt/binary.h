#pragma once
#include "bake.h"
#include <cstring>

namespace bake
{
using View = std::span<uint8_t const>;

inline View Slice(View data, size_t offset, size_t length)
{
    Check(offset <= data.size() && length <= data.size() - offset, "Truncated material resource");
    return data.subspan(offset, length);
}

// Unaligned little-endian fields in Source PC file formats.
template<class T>
T Field(View data, size_t offset)
{
    T value;
    std::memcpy(&value, Slice(data, offset, sizeof(T)).data(), sizeof(T));
    return value;
}
}  // namespace bake
