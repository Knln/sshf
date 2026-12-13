#pragma once

#include <array>
#include <cstddef>
#include <span>

namespace sshf {

constexpr std::size_t chunk_size = 4096;

struct ByteChunk {
    std::array<char, chunk_size> data{};
    std::size_t size = 0;

    std::span<const char> bytes() const { return {data.data(), size}; }
};

} // namespace sshf
