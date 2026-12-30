#include "hb/pdf/recovery.hpp"

#include "annotations.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <system_error>
#include <type_traits>
#include <utility>

#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <csignal>
#  include <unistd.h>
#endif

namespace hb::pdf {
namespace {

constexpr char kMagic[8] = {'H', 'B', 'W', 'O', 'R', 'K', '0', '1'};
constexpr char kEnd[4] = {'D', 'O', 'N', 'E'};
constexpr const char* kExtension = ".hbunsaved";

struct Writer {
    std::vector<char> out;
    template <class T> void num(T v) {
        static_assert(std::is_trivially_copyable_v<T>);
        const auto* p = reinterpret_cast<const char*>(&v);
        out.insert(out.end(), p, p + sizeof(v));
    }
    void text(const std::string& s) {
        num(static_cast<std::uint64_t>(s.size()));
        out.insert(out.end(), s.begin(), s.end());
    }
};

struct Reader {
    const std::vector<char>& in;
    std::size_t at = 0;
    bool ok = true;
    std::size_t left() const { return in.size() - at; }
    template <class T> T num() {
        T v{};
        if (!ok || left() < sizeof(T)) {
            ok = false;
            return v;
        }
        std::memcpy(&v, in.data() + at, sizeof(T));
        at += sizeof(T);
        return v;
    }
    // A count of things that each take at least `each` bytes, so a damaged number cannot ask for all memory.
    std::size_t count(std::size_t each) {
        const auto n = num<std::uint64_t>();
        if (!ok || n > left() / each) {
            ok = false;
            return 0;
        }
        return static_cast<std::size_t>(n);
    }
    std::string text() {
        const std::size_t n = count(1);
        std::string s(in.data() + at, n);
        at += n;
        return s;
    }
};

std::string to_utf8(const std::filesystem::path& p) {
    const auto s = p.u8string();
    return {reinterpret_cast<const char*>(s.data()), s.size()};
}
std::filesystem::path from_utf8(const std::string& s) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

#ifdef _WIN32
std::wstring mutex_name(const std::filesystem::path& file) {
    return L"Local\\HazardBytesPDF-" + file.stem().wstring();
}
#endif

bool owner_is_running(const std::filesystem::path& file) {
#ifdef _WIN32
    HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, mutex_name(file).c_str());
    if (h != nullptr) {
        CloseHandle(h);
        return true;
    }
    return GetLastError() == ERROR_ACCESS_DENIED;
#else
    const long pid = std::strtol(file.stem().string().c_str(), nullptr, 10);
    return pid > 0 && ::kill(static_cast<pid_t>(pid), 0) == 0;
#endif
}

} // namespace

bool write_unsaved_work(const std::filesystem::path& file, const UnsavedWork& work) {
    Writer w;
    w.out.insert(w.out.end(), std::begin(kMagic), std::end(kMagic));
    w.text(to_utf8(work.source));
    w.num(work.written_at);
    w.num(static_cast<std::int32_t>(work.page_index));
    w.num(static_cast<std::uint64_t>(work.known_uids.size()));
    for (const auto& u : work.known_uids) w.text(u);
    w.num(static_cast<std::uint64_t>(work.markups.size()));
    for (const auto& m : work.markups) {
        w.text(m.uid);
        w.num(static_cast<std::int32_t>(m.page_index));
        w.num(static_cast<std::int32_t>(m.kind));
        for (const float v : {m.rect.left, m.rect.bottom, m.rect.right, m.rect.top}) w.num(v);
        w.num(static_cast<std::uint64_t>(m.points.size()));
        for (const auto& [x, y] : m.points) {
            w.num(x);
            w.num(y);
        }
        w.num(m.color_rgba);
        w.num(m.stroke_width);
        w.num(m.font_size);
        w.text(m.text);
        w.text(m.author);
        w.text(m.group);
        const PageBitmap& picture = m.stamp_bitmap;
        w.num(static_cast<std::int32_t>(picture.width));
        w.num(static_cast<std::int32_t>(picture.height));
        w.num(static_cast<std::uint64_t>(picture.bgra.size()));
        w.out.insert(w.out.end(), picture.bgra.begin(), picture.bgra.end());
    }
    w.out.insert(w.out.end(), std::begin(kEnd), std::end(kEnd));

    std::error_code ec;
    std::filesystem::create_directories(file.parent_path(), ec);
    auto part = file;
    part += ".part";
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        out.write(w.out.data(), static_cast<std::streamsize>(w.out.size()));
        out.flush();
        if (!out) {
            out.close();
            std::filesystem::remove(part, ec);
            return false;
        }
    }
    std::filesystem::rename(part, file, ec);
    if (!ec) return true;
    std::filesystem::remove(part, ec);
    return false;
}

bool read_unsaved_work(const std::filesystem::path& file, UnsavedWork& work) {
    std::vector<char> data;
    {
        std::ifstream in(file, std::ios::binary | std::ios::ate);
        if (!in) return false;
        const auto size = static_cast<std::streamoff>(in.tellg());
        if (size < static_cast<std::streamoff>(sizeof(kMagic) + sizeof(kEnd))) return false;
        data.resize(static_cast<std::size_t>(size));
        in.seekg(0);
        if (!in.read(data.data(), size)) return false;
    }
    if (std::memcmp(data.data(), kMagic, sizeof(kMagic)) != 0) return false;

    Reader r{data, sizeof(kMagic)};
    UnsavedWork found;
    try {
        found.source = from_utf8(r.text());
    } catch (const std::system_error&) { // not valid UTF-8
        return false;
    }
    found.written_at = r.num<std::int64_t>();
    found.page_index = r.num<std::int32_t>();
    for (std::size_t n = r.count(8); r.ok && n > 0; --n) found.known_uids.push_back(r.text());
    for (std::size_t n = r.count(8); r.ok && n > 0; --n) {
        MarkupItem m{};
        m.uid = r.text();
        m.page_index = r.num<std::int32_t>();
        m.kind = static_cast<MarkupKind>(r.num<std::int32_t>());
        m.rect.left = r.num<float>();
        m.rect.bottom = r.num<float>();
        m.rect.right = r.num<float>();
        m.rect.top = r.num<float>();
        for (std::size_t p = r.count(2 * sizeof(float)); r.ok && p > 0; --p) {
            const float x = r.num<float>();
            const float y = r.num<float>();
            m.points.emplace_back(x, y);
        }
        m.color_rgba = r.num<std::uint32_t>();
        m.stroke_width = r.num<float>();
        m.font_size = r.num<float>();
        m.text = r.text();
        m.author = r.text();
        m.group = r.text();
        PageBitmap picture;
        picture.width = r.num<std::int32_t>();
        picture.height = r.num<std::int32_t>();
        const std::size_t size = r.count(1);
        if (!r.ok || picture.width < 0 || picture.height < 0 ||
            size != static_cast<std::uint64_t>(picture.width) * static_cast<std::uint64_t>(picture.height) * 4u) {
            return false;
        }
        if (size > 0) {
            const auto* p = reinterpret_cast<const std::uint8_t*>(data.data() + r.at);
            picture.bgra.assign(p, p + size);
            r.at += size;
            m.stamp_bitmap = std::move(picture);
        }
        found.markups.push_back(std::move(m));
    }
    if (!r.ok || r.left() != sizeof(kEnd) || std::memcmp(data.data() + r.at, kEnd, sizeof(kEnd)) != 0) return false;
    work = std::move(found);
    return true;
}

std::vector<MarkupItem> merge_markups(std::vector<MarkupItem> mine, const std::vector<std::string>& known_uids,
                                      const std::vector<MarkupItem>& in_file) {
    std::vector<std::string> known = known_uids;
    for (const auto& m : mine) known.push_back(m.uid);
    for (const auto& m : in_file) {
        if (std::find(known.begin(), known.end(), m.uid) == known.end()) mine.push_back(m);
    }
    return mine;
}

bool same_markups(const std::vector<MarkupItem>& a, const std::vector<MarkupItem>& b) {
    return std::equal(a.begin(), a.end(), b.begin(), b.end(), detail::same_markup);
}

RecoveryFile::RecoveryFile(std::filesystem::path folder) : folder_(std::move(folder)) {
#ifdef _WIN32
    const auto pid = static_cast<unsigned long long>(GetCurrentProcessId());
#else
    const auto pid = static_cast<unsigned long long>(::getpid());
#endif
    const auto now = std::chrono::system_clock::now().time_since_epoch().count();
    file_ = folder_ / (std::to_string(pid) + "-" + std::to_string(now) + kExtension);
#ifdef _WIN32
    alive_ = CreateMutexW(nullptr, FALSE, mutex_name(file_).c_str()); // Windows drops it when the app ends, however it ends
#endif
}

RecoveryFile::~RecoveryFile() {
    if (writing_.valid()) writing_.wait();
#ifdef _WIN32
    if (alive_ != nullptr) CloseHandle(static_cast<HANDLE>(alive_));
#endif
}

bool RecoveryFile::write(UnsavedWork work) {
    if (writing_.valid()) {
        if (writing_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return false;
        last_ok_ = writing_.get();
    }
    work.written_at = std::chrono::duration_cast<std::chrono::seconds>(
                          std::chrono::system_clock::now().time_since_epoch()).count();
    writing_ = std::async(std::launch::async, [file = file_, w = std::move(work)] { return write_unsaved_work(file, w); });
    return true;
}

bool RecoveryFile::finish() {
    if (writing_.valid()) last_ok_ = writing_.get();
    return last_ok_;
}

void RecoveryFile::remove() {
    finish();
    last_ok_ = true;
    std::error_code ec;
    std::filesystem::remove(file_, ec);
}

std::vector<std::filesystem::path> RecoveryFile::leftovers() const {
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> found;
    std::error_code ec;
    for (std::filesystem::directory_iterator it(folder_, ec), end; !ec && it != end; it.increment(ec)) {
        const auto& p = it->path();
        if (p.extension() != kExtension || p == file_ || owner_is_running(p)) continue;
        std::error_code time_ec;
        found.emplace_back(std::filesystem::last_write_time(p, time_ec), p);
    }
    std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::vector<std::filesystem::path> out;
    for (auto& f : found) out.push_back(std::move(f.second));
    return out;
}

} // namespace hb::pdf
