#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>

namespace hb {

std::string sha256_bytes_hex(const std::uint8_t* data, std::size_t len);
std::string sha256_file_hex(const std::filesystem::path& path,
                            std::atomic<bool>* cancel_flag = nullptr);

} // namespace hb
