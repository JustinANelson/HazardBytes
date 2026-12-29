#include "hb/toolbox/downloader.hpp"
#include "hb/hash.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <string>
#include <vector>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <winhttp.h>
#endif

namespace hb::toolbox {
namespace {

bool eq_icase(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) !=
            std::tolower(static_cast<unsigned char>(b[i]))) {
            return false;
        }
    }
    return true;
}

bool starts_with_icase(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size()) {
        return false;
    }
    return eq_icase(s.substr(0, prefix.size()), prefix);
}

std::filesystem::path fs_path_from_utf8(std::string_view s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

bool copy_local_to_part(const std::filesystem::path& src,
                        const std::filesystem::path& part,
                        std::atomic<bool>* cancel_flag,
                        DownloadProgress* progress,
                        std::string& error_out) {
    std::error_code ec;
    const auto sz = std::filesystem::file_size(src, ec);
    if (ec) {
        error_out = "Source file not found or unreadable.";
        return false;
    }
    if (progress != nullptr) {
        progress->total_bytes.store(sz, std::memory_order_relaxed);
    }

    std::ifstream in(src, std::ios::binary);
    if (!in) {
        error_out = "Failed to open source file.";
        return false;
    }
    std::ofstream out(part, std::ios::binary | std::ios::trunc);
    if (!out) {
        error_out = "Failed to create temporary .part file.";
        return false;
    }

    std::vector<char> buf(64 * 1024);
    std::uint64_t copied = 0;
    while (in) {
        if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
            error_out = "Download cancelled.";
            return false;
        }
        in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
        const std::streamsize got = in.gcount();
        if (got > 0) {
            out.write(buf.data(), got);
            if (!out) {
                error_out = "Write error while staging file.";
                return false;
            }
            copied += static_cast<std::uint64_t>(got);
            if (progress != nullptr) {
                progress->bytes_received.store(copied, std::memory_order_relaxed);
            }
        }
    }
    out.flush();
    return static_cast<bool>(out);
}

#ifdef _WIN32

std::wstring utf8_to_wide(std::string_view str) {
    if (str.empty()) {
        return {};
    }
    const int needed = MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), nullptr, 0);
    if (needed <= 0) {
        return {};
    }
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, str.data(), static_cast<int>(str.size()), out.data(), needed);
    return out;
}

bool download_winhttp(const std::string& url,
                      const std::filesystem::path& part,
                      std::atomic<bool>* cancel_flag,
                      DownloadProgress* progress,
                      std::string& error_out) {
    const std::wstring wurl = utf8_to_wide(url);
    URL_COMPONENTS uc{};
    uc.dwStructSize = sizeof(uc);
    wchar_t host[256]{};
    wchar_t path[2048]{};
    wchar_t extra[1024]{};
    uc.lpszHostName = host;
    uc.dwHostNameLength = static_cast<DWORD>(std::size(host));
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = static_cast<DWORD>(std::size(path));
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = static_cast<DWORD>(std::size(extra));

    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &uc)) {
        error_out = "Invalid URL.";
        return false;
    }

    const std::wstring target = std::wstring(path) + std::wstring(extra);
    HINTERNET hSession = WinHttpOpen(L"HazardBytesToolbox/0.1.0-alpha.1",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (hSession == nullptr) {
        error_out = "WinHttpOpen failed.";
        return false;
    }

    HINTERNET hConnect = WinHttpConnect(hSession, host, uc.nPort, 0);
    if (hConnect == nullptr) {
        WinHttpCloseHandle(hSession);
        error_out = "Failed to connect to host.";
        return false;
    }

    const DWORD flags = (uc.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"GET", target.c_str(),
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (hRequest == nullptr) {
        WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        error_out = "WinHttpOpenRequest failed.";
        return false;
    }

    DWORD redirect_policy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
    WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &redirect_policy, sizeof(redirect_policy));

    bool ok = false;
    if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(hRequest, nullptr)) {
        DWORD status_code = 0;
        DWORD status_sz = sizeof(status_code);
        WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                            WINHTTP_HEADER_NAME_BY_INDEX, &status_code, &status_sz, WINHTTP_NO_HEADER_INDEX);
        if (status_code < 200 || status_code >= 300) {
            error_out = "HTTP status " + std::to_string(status_code);
        } else {
            wchar_t cl_buf[64]{};
            DWORD cl_sz = sizeof(cl_buf);
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_CONTENT_LENGTH,
                                    WINHTTP_HEADER_NAME_BY_INDEX, cl_buf, &cl_sz, WINHTTP_NO_HEADER_INDEX)) {
                const std::uint64_t total = _wcstoui64(cl_buf, nullptr, 10);
                if (progress != nullptr) {
                    progress->total_bytes.store(total, std::memory_order_relaxed);
                }
            }

            std::ofstream out(part, std::ios::binary | std::ios::trunc);
            if (!out) {
                error_out = "Failed to open .part file for writing.";
            } else {
                std::vector<char> buf(64 * 1024);
                std::uint64_t received = 0;
                ok = true;
                while (true) {
                    if (cancel_flag != nullptr && cancel_flag->load(std::memory_order_relaxed)) {
                        error_out = "Download cancelled.";
                        ok = false;
                        break;
                    }
                    DWORD avail = 0;
                    if (!WinHttpQueryDataAvailable(hRequest, &avail)) {
                        error_out = "Network read failed.";
                        ok = false;
                        break;
                    }
                    if (avail == 0) {
                        break;
                    }
                    DWORD to_read = std::min<DWORD>(avail, static_cast<DWORD>(buf.size()));
                    DWORD got = 0;
                    if (!WinHttpReadData(hRequest, buf.data(), to_read, &got)) {
                        error_out = "Network read failed.";
                        ok = false;
                        break;
                    }
                    if (got == 0) {
                        break;
                    }
                    out.write(buf.data(), static_cast<std::streamsize>(got));
                    if (!out) {
                        error_out = "Disk write failed.";
                        ok = false;
                        break;
                    }
                    received += got;
                    if (progress != nullptr) {
                        progress->bytes_received.store(received, std::memory_order_relaxed);
                    }
                }
                out.flush();
                if (ok && !out) {
                    error_out = "Disk flush failed.";
                    ok = false;
                }
            }
        }
    } else {
        error_out = "HTTP request failed (error " + std::to_string(GetLastError()) + ").";
    }

    WinHttpCloseHandle(hRequest);
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return ok;
}

#endif // _WIN32

} // namespace

DownloadResult download_file_verified(const std::string& url_or_path,
                                      const std::filesystem::path& dest_path,
                                      std::string_view expected_sha256_hex,
                                      std::atomic<bool>* cancel_flag,
                                      DownloadProgress* progress) {
    DownloadResult res{};
    if (progress != nullptr) {
        progress->reset();
    }

    std::error_code ec;
    if (dest_path.has_parent_path()) {
        std::filesystem::create_directories(dest_path.parent_path(), ec);
    }

    std::filesystem::path part = dest_path;
    part += ".part";

    bool transfer_ok = false;
    if (starts_with_icase(url_or_path, "http://") || starts_with_icase(url_or_path, "https://")) {
#ifdef _WIN32
        transfer_ok = download_winhttp(url_or_path, part, cancel_flag, progress, res.error);
#else
        res.error = "HTTP downloads require WinHTTP (Windows).";
        transfer_ok = false;
#endif
    } else if (starts_with_icase(url_or_path, "file://")) {
        std::string local = url_or_path.substr(7);
        if (local.size() >= 3 && local[0] == '/' && local[2] == ':') {
            local.erase(0, 1); // strip leading / from file:///C:/...
        }
        transfer_ok = copy_local_to_part(fs_path_from_utf8(local), part, cancel_flag, progress, res.error);
    } else {
        transfer_ok = copy_local_to_part(fs_path_from_utf8(url_or_path), part, cancel_flag, progress, res.error);
    }

    if (!transfer_ok) {
        std::filesystem::remove(part, ec);
        if (progress != nullptr) {
            progress->ok.store(false, std::memory_order_relaxed);
            progress->done.store(true, std::memory_order_relaxed);
        }
        return res;
    }

    res.sha256_hex = hb::sha256_file_hex(part, cancel_flag);
    if (res.sha256_hex.empty()) {
        std::filesystem::remove(part, ec);
        res.error = "Failed to compute SHA-256 of downloaded file.";
        if (progress != nullptr) {
            progress->ok.store(false, std::memory_order_relaxed);
            progress->done.store(true, std::memory_order_relaxed);
        }
        return res;
    }

    if (!expected_sha256_hex.empty() && !eq_icase(res.sha256_hex, expected_sha256_hex)) {
        std::filesystem::remove(part, ec);
        res.error = "SHA-256 verification failed! Expected " + std::string(expected_sha256_hex) +
                    " but got " + res.sha256_hex + ".";
        if (progress != nullptr) {
            progress->ok.store(false, std::memory_order_relaxed);
            progress->done.store(true, std::memory_order_relaxed);
        }
        return res;
    }

    ec.clear();
#ifdef _WIN32
    // Atomic replacement on Windows - preserves existing binary if move fails.
    if (!MoveFileExW(part.c_str(), dest_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD gle = GetLastError();
        std::filesystem::remove(part, ec);
        res.error = "Atomic replace failed (error " + std::to_string(gle) + "). Existing file preserved.";
        if (progress != nullptr) {
            progress->ok.store(false, std::memory_order_relaxed);
            progress->done.store(true, std::memory_order_relaxed);
        }
        return res;
    }
#else
    std::filesystem::rename(part, dest_path, ec);
    if (ec) {
        std::filesystem::remove(part, ec);
        res.error = "Failed to finalize downloaded file: " + ec.message();
        if (progress != nullptr) {
            progress->ok.store(false, std::memory_order_relaxed);
            progress->done.store(true, std::memory_order_relaxed);
        }
        return res;
    }
#endif

    res.ok = true;
    if (progress != nullptr) {
        progress->ok.store(true, std::memory_order_relaxed);
        progress->done.store(true, std::memory_order_relaxed);
    }
    return res;
}

std::unordered_map<std::string, std::string> parse_sha256sums(std::string_view text) {
    std::unordered_map<std::string, std::string> out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t nl = text.find('\n', pos);
        std::string_view line = (nl == std::string_view::npos) ? text.substr(pos) : text.substr(pos, nl - pos);
        pos = (nl == std::string_view::npos) ? text.size() : (nl + 1);
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.size() < 66) continue;
        std::string_view hex = line.substr(0, 64);
        bool hex_ok = true;
        for (char ch : hex) {
            if (!std::isxdigit(static_cast<unsigned char>(ch))) { hex_ok = false; break; }
        }
        if (!hex_ok) continue;
        std::size_t name_start = 64;
        while (name_start < line.size() && (line[name_start] == ' ' || line[name_start] == '\t' || line[name_start] == '*')) {
            ++name_start;
        }
        if (name_start >= line.size()) continue;
        std::string fname(line.substr(name_start));
        std::string hash_low(hex);
        for (char& ch : hash_low) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        out[fname] = hash_low;
    }
    return out;
}

std::unordered_map<std::string, std::string> fetch_sha256sums(const std::string& url_or_path) {
    std::error_code ec;
    const auto tmp = std::filesystem::temp_directory_path(ec) / "hb_sha256sums_cache.txt";
    if (ec) return {};
    const auto dl = download_file_verified(url_or_path, tmp);
    if (!dl.ok) {
        std::filesystem::remove(tmp, ec);
        return {};
    }
    std::ifstream in(tmp, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::filesystem::remove(tmp, ec);
    return parse_sha256sums(content);
}

std::string fetch_latest_release_tag(const std::string& repo_slug) {
#ifdef _WIN32
    const std::string path = "/" + repo_slug + "/releases/latest";
    const std::wstring wpath = utf8_to_wide(path);
    HINTERNET hSession = WinHttpOpen(L"HazardBytesToolbox/0.1.0-alpha.4",
                                     WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                     WINHTTP_NO_PROXY_NAME,
                                     WINHTTP_NO_PROXY_BYPASS, 0);
    if (!hSession) return {};
    HINTERNET hConnect = WinHttpConnect(hSession, L"github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    if (!hConnect) {
        WinHttpCloseHandle(hSession);
        return {};
    }
    HINTERNET hRequest = WinHttpOpenRequest(hConnect, L"HEAD", wpath.c_str(),
                                            nullptr, WINHTTP_NO_REFERER,
                                            WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE);
    std::string tag;
    if (hRequest) {
        DWORD no_redir = WINHTTP_OPTION_REDIRECT_POLICY_NEVER;
        WinHttpSetOption(hRequest, WINHTTP_OPTION_REDIRECT_POLICY, &no_redir, sizeof(no_redir));
        if (WinHttpSendRequest(hRequest, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hRequest, nullptr)) {
            wchar_t loc[1024]{};
            DWORD loc_sz = sizeof(loc);
            if (WinHttpQueryHeaders(hRequest, WINHTTP_QUERY_LOCATION,
                                    WINHTTP_HEADER_NAME_BY_INDEX, loc, &loc_sz, WINHTTP_NO_HEADER_INDEX)) {
                const int needed = WideCharToMultiByte(CP_UTF8, 0, loc, -1, nullptr, 0, nullptr, nullptr);
                if (needed > 1) {
                    std::string url(static_cast<std::size_t>(needed), '\0');
                    WideCharToMultiByte(CP_UTF8, 0, loc, -1, url.data(), needed, nullptr, nullptr);
                    if (!url.empty() && url.back() == '\0') url.pop_back();
                    const std::string marker = "/releases/tag/";
                    const std::size_t pos = url.find(marker);
                    if (pos != std::string::npos) {
                        tag = url.substr(pos + marker.size());
                        const std::size_t end = tag.find_first_of("?#/\r\n");
                        if (end != std::string::npos) tag.resize(end);
                    }
                }
            }
        }
        WinHttpCloseHandle(hRequest);
    }
    WinHttpCloseHandle(hConnect);
    WinHttpCloseHandle(hSession);
    return tag;
#else
    (void)repo_slug;
    return {};
#endif
}

} // namespace hb::toolbox
