#pragma once

#include <cstddef>
#include <string_view>

namespace sshf {

constexpr std::string_view paste_begin = "\x1b[200~";
constexpr std::string_view paste_end = "\x1b[201~";
constexpr std::size_t paste_limit = 4 * 1024 * 1024;

} // namespace sshf
