/**
 * @file AppFileSwap.h
 * @brief Replaces the installed app files and puts the old ones back if anything fails.
 */
#pragma once

#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <thread>
#include <vector>

namespace AppFileSwap {

namespace fs = std::filesystem;
using Log = std::function<void(const std::string &)>;

inline constexpr const char *BackupDirName = ".update-backup";
/// Exists while files are being replaced; if it is found at the start, the last update was cut off.
inline constexpr const char *InProgressName = ".update-in-progress";

enum class Result {
    Installed, ///< The new version is complete.
    KeptOld,   ///< Nothing changed.
    Broken     ///< Old files could not be moved back and are still in the backup folder.
};

/// UTF-8, because path::string() throws on Windows for names outside the system code page.
inline std::string toUtf8(const fs::path &path) {
    const std::u8string text = path.u8string();
    return {text.begin(), text.end()};
}

/// Moves a file or folder over @p to, waiting up to @p attempts half seconds for programs that still hold it open.
inline bool moveWithRetry(const fs::path &from, const fs::path &to, int attempts, const Log &log) {
    std::error_code ec;
    for (int i = 0; i < attempts; ++i) {
        if (i > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
        }
        fs::remove_all(to, ec);
        fs::rename(from, to, ec);
        if (!ec) {
            return true;
        }
    }
    log("Failed to move " + toUtf8(from) + ": " + ec.message());
    return false;
}

/**
 * @brief Replaces every top-level entry of @p appDir that also exists in @p newDir; other files are kept.
 *
 * Old entries are moved to a backup folder in @p appDir first and moved back if any step fails.
 * If the last update was cut off, its backup is moved back before anything else.
 */
inline Result replaceAppFiles(const fs::path &appDir, const fs::path &newDir, const Log &log, int attempts = 20) {
    const fs::path backupDir = appDir / BackupDirName;
    const fs::path inProgress = appDir / InProgressName;
    std::error_code ec;

    const auto entriesOf = [&ec](const fs::path &dir) {
        std::vector<fs::path> names;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            names.push_back(it->path().filename());
        }
        return names;
    };
    const auto putBack = [&](const std::vector<fs::path> &names) {
        log("Restoring the previous version.");
        bool restored = true;
        for (const fs::path &name : names) {
            restored = moveWithRetry(backupDir / name, appDir / name, attempts, log) && restored;
        }
        if (!restored) {
            log("Some old files are still in " + toUtf8(backupDir));
            return Result::Broken;
        }
        fs::remove(inProgress, ec); // Before the backup goes: without it the folder counts as leftovers.
        fs::remove_all(backupDir, ec);
        return Result::KeptOld;
    };

    if (fs::exists(inProgress, ec) && fs::exists(backupDir, ec)) {
        const std::vector<fs::path> interrupted = entriesOf(backupDir);
        if (ec || putBack(interrupted) == Result::Broken) {
            return Result::Broken;
        }
    }

    const std::vector<fs::path> names = entriesOf(newDir);
    if (ec || names.empty()) {
        log("Failed to read the new version: " + (ec ? ec.message() : std::string("it is empty")));
        return Result::KeptOld;
    }

    // Leftovers of an earlier update; a file may still have been in use when that one finished.
    fs::remove_all(backupDir, ec);
    fs::create_directories(backupDir, ec);
    if (ec) {
        log("Failed to create the backup folder: " + ec.message());
        return Result::KeptOld;
    }
    if (!std::ofstream(inProgress)) {
        log("Failed to write to the app folder.");
        return Result::KeptOld;
    }

    std::vector<fs::path> moved;
    std::vector<fs::path> added;
    const auto rollBack = [&]() {
        for (const fs::path &name : added) {
            fs::remove_all(appDir / name, ec);
        }
        return putBack(moved);
    };

    for (const fs::path &name : names) {
        const fs::path target = appDir / name;
        if (fs::exists(target, ec)) {
            if (!moveWithRetry(target, backupDir / name, attempts, log)) {
                return rollBack();
            }
            moved.push_back(name);
        }
        added.push_back(name);
        fs::copy(newDir / name, target, fs::copy_options::recursive, ec);
        if (ec) {
            log("Failed to copy " + toUtf8(name) + ": " + ec.message());
            return rollBack();
        }
    }

    fs::remove(inProgress, ec);
    fs::remove_all(backupDir, ec);
    return Result::Installed;
}

} // namespace AppFileSwap
