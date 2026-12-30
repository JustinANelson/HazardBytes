#include "hb/serial/serial.hpp"
#include "hb/files.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <sstream>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  include <windows.h>
#  include <setupapi.h>
#endif

namespace hb::serial {
namespace {

int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

int com_number(std::string_view port) {
    if (port.size() > 3 &&
        (port[0] == 'C' || port[0] == 'c') &&
        (port[1] == 'O' || port[1] == 'o') &&
        (port[2] == 'M' || port[2] == 'm')) {
        return std::atoi(std::string(port.substr(3)).c_str());
    }
    return 999999;
}

#ifdef _WIN32
// Explicit GUID avoids undefined GUID_DEVINTERFACE_COMPORT link symbol on some MinGW configs.
static constexpr GUID kComPortGuid = {
    0x86E0D1E0, 0x8089, 0x11D0,
    {0x9C, 0xE4, 0x08, 0x00, 0x3E, 0x30, 0x1F, 0x73}
};

std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<std::size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n, nullptr, nullptr);
    if (!out.empty() && out.back() == '\0') out.pop_back();
    return out;
}

std::wstring utf8_to_wide(std::string_view s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

bool is_disconnect_error(DWORD err) {
    return err == ERROR_ACCESS_DENIED ||
           err == ERROR_BAD_COMMAND ||
           err == ERROR_GEN_FAILURE ||
           err == ERROR_DEVICE_NOT_CONNECTED ||
           err == ERROR_OPERATION_ABORTED ||
           err == ERROR_INVALID_HANDLE ||
           err == ERROR_NO_SUCH_DEVICE;
}
#endif

} // namespace

SerialPort::~SerialPort() {
    close();
}

bool SerialPort::open(const SerialConfig& cfg, std::string* err) {
    close();
#ifdef _WIN32
    if (cfg.port.empty()) {
        if (err) *err = "No COM port selected.";
        return false;
    }
    const std::string dev_path = (cfg.port.rfind("\\\\.\\", 0) == 0) ? cfg.port : ("\\\\.\\" + cfg.port);
    const std::wstring wdev = utf8_to_wide(dev_path);
    HANDLE h = CreateFileW(wdev.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD code = GetLastError();
        if (err) *err = code == ERROR_ACCESS_DENIED  ? cfg.port + " is in use by another program."
                      : code == ERROR_FILE_NOT_FOUND ? cfg.port + " is not connected."
                                                     : "Failed to open " + cfg.port + " (error " + std::to_string(code) + ").";
        return false;
    }

    SetupComm(h, 1 << 20, 16384);

    DCB dcb{};
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(h, &dcb)) {
        if (err) *err = "GetCommState failed.";
        CloseHandle(h);
        return false;
    }
    dcb.BaudRate = static_cast<DWORD>(std::max(300, cfg.baud));
    dcb.ByteSize = static_cast<BYTE>(std::clamp(cfg.data_bits, 5, 8));
    dcb.StopBits = (cfg.stop_bits == 2) ? TWOSTOPBITS : ONESTOPBIT;
    dcb.Parity = (cfg.parity == 'E' || cfg.parity == 'e') ? EVENPARITY
               : (cfg.parity == 'O' || cfg.parity == 'o') ? ODDPARITY
                                                           : NOPARITY;
    dcb.fDtrControl = cfg.dtr ? DTR_CONTROL_ENABLE : DTR_CONTROL_DISABLE;
    dcb.fRtsControl = cfg.rts ? RTS_CONTROL_ENABLE : RTS_CONTROL_DISABLE;
    dcb.fBinary = TRUE;
    // Windows hands over whatever the previous program left behind: flow control that nobody asked
    // for holds back sending, and the others drop or replace received bytes.
    dcb.fParity = dcb.Parity != NOPARITY;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fErrorChar = FALSE;
    dcb.fNull = FALSE;
    dcb.fAbortOnError = FALSE;
    if (!SetCommState(h, &dcb)) {
        if (err) *err = "SetCommState failed for " + cfg.port + ".";
        CloseHandle(h);
        return false;
    }

    COMMTIMEOUTS to{};
    to.ReadIntervalTimeout = MAXDWORD;
    to.ReadTotalTimeoutMultiplier = 0;
    to.ReadTotalTimeoutConstant = 0;
    to.WriteTotalTimeoutMultiplier = 12000 / dcb.BaudRate + 1; // ms per byte; slow lines need time for long commands
    to.WriteTotalTimeoutConstant = 1000;
    SetCommTimeouts(h, &to);

    handle_ = h;
    return true;
#else
    (void)cfg;
    if (err) *err = "Serial I/O is Windows-only in this build.";
    return false;
#endif
}

void SerialPort::close() {
#ifdef _WIN32
    if (handle_) {
        CloseHandle(static_cast<HANDLE>(handle_));
        handle_ = nullptr;
    }
#endif
}

bool SerialPort::is_open() const {
#ifdef _WIN32
    return handle_ != nullptr;
#else
    return false;
#endif
}

bool SerialPort::set_dtr(bool on) {
#ifdef _WIN32
    if (!handle_) return false;
    return EscapeCommFunction(static_cast<HANDLE>(handle_), on ? SETDTR : CLRDTR) != 0;
#else
    (void)on;
    return false;
#endif
}

bool SerialPort::set_rts(bool on) {
#ifdef _WIN32
    if (!handle_) return false;
    return EscapeCommFunction(static_cast<HANDLE>(handle_), on ? SETRTS : CLRRTS) != 0;
#else
    (void)on;
    return false;
#endif
}

int SerialPort::read_bytes(std::uint8_t* dst, std::size_t max_len, bool* disconnected_out) {
    if (disconnected_out) *disconnected_out = false;
#ifdef _WIN32
    if (!handle_ || !dst || max_len == 0) return 0;
    DWORD errs = 0;
    COMSTAT cs{};
    if (!ClearCommError(static_cast<HANDLE>(handle_), &errs, &cs)) {
        if (disconnected_out && is_disconnect_error(GetLastError())) *disconnected_out = true;
        return -1;
    }
    if (cs.cbInQue == 0) return 0;
    const DWORD want = static_cast<DWORD>(std::min<std::size_t>(max_len, cs.cbInQue));
    DWORD got = 0;
    if (!ReadFile(static_cast<HANDLE>(handle_), dst, want, &got, nullptr)) {
        if (disconnected_out && is_disconnect_error(GetLastError())) *disconnected_out = true;
        return -1;
    }
    return static_cast<int>(got);
#else
    (void)dst;
    (void)max_len;
    return 0;
#endif
}

int SerialPort::write_bytes(const std::uint8_t* src, std::size_t len, std::string* err) {
#ifdef _WIN32
    if (!handle_ || !src || len == 0) return 0;
    DWORD written = 0;
    if (!WriteFile(static_cast<HANDLE>(handle_), src, static_cast<DWORD>(len), &written, nullptr)) {
        if (err) *err = "Write failed (error " + std::to_string(GetLastError()) + ").";
        return -1;
    }
    return static_cast<int>(written);
#else
    (void)src;
    (void)len;
    (void)err;
    return -1;
#endif
}

std::vector<SerialPortInfo> list_serial_ports() {
    std::map<std::string, std::string> by_port;
#ifdef _WIN32
    // 1. Enumerate via SetupAPI to capture USB-serial friendly names
    HDEVINFO hdev = SetupDiGetClassDevsW(&kComPortGuid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (hdev != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA did{};
        did.cbSize = sizeof(did);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(hdev, idx, &did); ++idx) {
            HKEY hkey = SetupDiOpenDevRegKey(hdev, &did, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
            if (hkey == INVALID_HANDLE_VALUE) continue;
            wchar_t pname[64]{};
            DWORD plen = sizeof(pname);
            DWORD ptype = 0;
            if (RegQueryValueExW(hkey, L"PortName", nullptr, &ptype,
                                 reinterpret_cast<LPBYTE>(pname), &plen) == ERROR_SUCCESS &&
                ptype == REG_SZ) {
                const std::string port = wide_to_utf8(pname);
                if (!port.empty() && port.rfind("COM", 0) == 0) {
                    wchar_t fname[256]{};
                    DWORD flen = sizeof(fname);
                    std::string friendly = port;
                    if (SetupDiGetDeviceRegistryPropertyW(hdev, &did, SPDRP_FRIENDLYNAME, nullptr,
                                                          reinterpret_cast<PBYTE>(fname), flen, nullptr)) {
                        const std::string f = wide_to_utf8(fname);
                        if (!f.empty()) friendly = f;
                    }
                    by_port[port] = friendly;
                }
            }
            RegCloseKey(hkey);
        }
        SetupDiDestroyDeviceInfoList(hdev);
    }

    // 2. Merge Registry SERIALCOMM for virtual/legacy COM ports
    HKEY hreg = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &hreg) == ERROR_SUCCESS) {
        for (DWORD idx = 0;; ++idx) {
            wchar_t vname[256]{};
            DWORD vlen = 256;
            wchar_t data[64]{};
            DWORD dlen = sizeof(data);
            DWORD dtype = 0;
            const LONG rc = RegEnumValueW(hreg, idx, vname, &vlen, nullptr, &dtype,
                                          reinterpret_cast<LPBYTE>(data), &dlen);
            if (rc != ERROR_SUCCESS) break;
            if (dtype == REG_SZ) {
                const std::string port = wide_to_utf8(data);
                if (!port.empty() && by_port.find(port) == by_port.end()) {
                    by_port[port] = port;
                }
            }
        }
        RegCloseKey(hreg);
    }
#endif
    std::vector<SerialPortInfo> out;
    out.reserve(by_port.size());
    for (const auto& [p, f] : by_port) {
        out.push_back({p, f});
    }
    std::sort(out.begin(), out.end(), [](const SerialPortInfo& a, const SerialPortInfo& b) {
        const int na = com_number(a.port);
        const int nb = com_number(b.port);
        if (na != nb) return na < nb;
        return a.port < b.port;
    });
    return out;
}

std::vector<std::uint8_t> apply_line_ending(std::string_view text, EolMode eol) {
    std::vector<std::uint8_t> out(text.begin(), text.end());
    if (eol == EolMode::LF) {
        out.push_back('\n');
    } else if (eol == EolMode::CR) {
        out.push_back('\r');
    } else if (eol == EolMode::CRLF) {
        out.push_back('\r');
        out.push_back('\n');
    }
    return out;
}

bool parse_hex_input(std::string_view hex_str, std::vector<std::uint8_t>& out, std::string* err) {
    out.clear();
    // "1 3 0" means three bytes, so each separated group is read on its own.
    std::string group;
    auto finish_group = [&]() {
        if (group.empty()) return true;
        if (group.size() == 1) group.insert(group.begin(), '0');
        if (group.size() % 2 != 0) {
            if (err) *err = "\"" + group + "\" has an odd number of hex digits.";
            return false;
        }
        for (std::size_t i = 0; i < group.size(); i += 2) {
            out.push_back(static_cast<std::uint8_t>((hex_val(group[i]) << 4) | hex_val(group[i + 1])));
        }
        group.clear();
        return true;
    };
    for (std::size_t i = 0; i < hex_str.size(); ++i) {
        const char c = hex_str[i];
        const bool prefix = c == '0' && i + 1 < hex_str.size() && (hex_str[i + 1] == 'x' || hex_str[i + 1] == 'X');
        if (prefix || std::isspace(static_cast<unsigned char>(c)) || c == ',' || c == '-' || c == ':') {
            if (!finish_group()) return false;
            if (prefix) ++i;
            continue;
        }
        if (hex_val(c) < 0) {
            if (err) *err = std::string("Invalid hex character: '") + c + "'";
            return false;
        }
        group.push_back(c);
    }
    if (!finish_group()) return false;
    if (out.empty()) {
        if (err) *err = "Enter one or more hex bytes (e.g. 01 03 00 00 00 02).";
        return false;
    }
    return true;
}

std::string format_hex_dump(const std::uint8_t* data, std::size_t len, std::size_t bytes_per_row) {
    if (!data || len == 0 || bytes_per_row == 0) return {};
    std::string out;
    char hdr[16];
    for (std::size_t off = 0; off < len; off += bytes_per_row) {
        if (off > 0) out.push_back('\n');
        std::snprintf(hdr, sizeof(hdr), "%04zX  ", off);
        out += hdr;
        std::string ascii;
        ascii.reserve(bytes_per_row);
        for (std::size_t c = 0; c < bytes_per_row; ++c) {
            if (off + c < len) {
                char hb[4];
                std::snprintf(hb, sizeof(hb), "%02X ", data[off + c]);
                out += hb;
                const unsigned char ch = data[off + c];
                ascii.push_back((ch >= 32 && ch <= 126) ? static_cast<char>(ch) : '.');
            } else {
                out += "   ";
            }
        }
        out += " |";
        out += ascii;
        out += '|';
    }
    return out;
}

bool export_session_log(const std::filesystem::path& path,
                        const std::vector<SerialChunk>& chunks,
                        bool hex_mode,
                        bool show_timestamps) {
    std::ostringstream out;
    for (const auto& ch : chunks) {
        const char* tag = (ch.dir == 1) ? "TX" : (ch.dir == 2) ? "SYS" : "RX";
        if (show_timestamps && !ch.timestamp.empty()) {
            out << '[' << ch.timestamp << "] ";
        }
        out << '[' << tag << "] ";
        if (hex_mode && ch.dir != 2) {
            out << '\n' << format_hex_dump(ch.bytes.data(), ch.bytes.size()) << '\n';
        } else {
            out.write(reinterpret_cast<const char*>(ch.bytes.data()), static_cast<std::streamsize>(ch.bytes.size()));
            if (ch.bytes.empty() || ch.bytes.back() != '\n') out << '\n';
        }
    }
    return write_file_atomic(path, out.str());
}

} // namespace hb::serial
