#pragma once

#include "hb/pdf/document.hpp"

#include <cstdint>
#include <filesystem>
#include <future>
#include <string>
#include <vector>

namespace hb::pdf {

// Markups that were not saved yet, with what is needed to put them back.
struct UnsavedWork {
    std::filesystem::path source;        // the PDF they belong to
    std::int64_t written_at = 0;         // seconds since 1970
    int page_index = 0;
    std::vector<std::string> known_uids; // markups that were in the PDF when it was opened or saved
    std::vector<MarkupItem> markups;
};

bool write_unsaved_work(const std::filesystem::path& file, const UnsavedWork& work);
// False if the file is missing, damaged or incomplete.
bool read_unsaved_work(const std::filesystem::path& file, UnsavedWork& work);

// Our own list, plus markups somebody else added to the PDF in the meantime.
std::vector<MarkupItem> merge_markups(std::vector<MarkupItem> mine, const std::vector<std::string>& known_uids,
                                      const std::vector<MarkupItem>& in_file);

bool same_markups(const std::vector<MarkupItem>& a, const std::vector<MarkupItem>& b);

// Keeps one recovery file for this running app. The file outlives a crash; other running copies of the
// app are recognised, so their files are never offered as leftovers.
class RecoveryFile {
public:
    explicit RecoveryFile(std::filesystem::path folder);
    ~RecoveryFile();
    RecoveryFile(const RecoveryFile&) = delete;
    RecoveryFile& operator=(const RecoveryFile&) = delete;

    // Writes in the background. False if the previous write is still going; try again later.
    bool write(UnsavedWork work);
    // Waits for a write to finish. False if it failed.
    bool finish();
    bool last_write_worked() const noexcept { return last_ok_; }
    void remove(); // nothing is unsaved any more
    const std::filesystem::path& path() const noexcept { return file_; }

    // Files left behind by copies of the app that are no longer running, newest first.
    std::vector<std::filesystem::path> leftovers() const;

private:
    std::filesystem::path folder_, file_;
    void* alive_ = nullptr;
    std::future<bool> writing_;
    bool last_ok_ = true;
};

} // namespace hb::pdf
