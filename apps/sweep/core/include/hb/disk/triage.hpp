#pragma once

#include <cstdint>
#include <filesystem>
#include <string>

namespace hb::disk {

enum class SignatureStatus : std::uint8_t {
    Unknown = 0,
    SignedValid = 1,
    SignedUntrusted = 2,
    Unsigned = 3,
    Error = 4,
};

struct SignatureInfo {
    SignatureStatus status = SignatureStatus::Unknown;
    std::string signer;
    std::string detail;
};

const char* signature_status_name(SignatureStatus s);
SignatureInfo verify_authenticode_offline(const std::filesystem::path& path);

} // namespace hb::disk
