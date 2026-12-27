#include "AppFileSwap.h"

#include <filesystem>
#include <fstream>
#include <cstdlib>
#include <string>
#include <vector>
#include <iostream>
#include <chrono>
#include <ctime>

#if defined(_WIN32)
#include <windows.h>
#include <shlobj.h>
#else
#include <cerrno>
#include <unistd.h>
#include <signal.h>
#include <sys/wait.h>
#endif

namespace fs = std::filesystem;
using AppFileSwap::toUtf8;

struct InstallArgs {
    bool install = false;
    fs::path appDir;
    fs::path newDir;
    fs::path updatesDir;
    fs::path exeName;
    // AppImage mode (Linux)
    fs::path appImagePath;  ///< Path to the current AppImage file
    fs::path newFilePath;   ///< Path to the new AppImage to install
    // Cross-platform
    int waitPid = 0;        ///< PID of main app to wait for before installing
};

static fs::path g_updatesDir;

// ── Logging ─────────────────────────────────────────────────────────────────

enum class LogLevel { Info, Warn, Error };

static const char *levelTag(LogLevel l) {
    switch (l) {
        case LogLevel::Warn:  return "WARN ";
        case LogLevel::Error: return "ERROR";
        default:              return "INFO ";
    }
}

static std::string logTimestamp() {
    const auto t = std::chrono::system_clock::to_time_t(std::chrono::system_clock::now());
    char buf[20];
    std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", std::localtime(&t));
    return buf;
}

static void appendLog(const fs::path &appDir, const std::string &message,
                      LogLevel level = LogLevel::Info) {
    std::error_code ec;
    fs::path updatesDir = g_updatesDir.empty() ? (appDir / "updates") : g_updatesDir;
    fs::create_directories(updatesDir, ec);
    const fs::path logPath = updatesDir / "updater.log";
    std::ofstream logFile(logPath, std::ios::app);
    if (logFile.is_open()) {
        logFile << "[" << logTimestamp() << "] [" << levelTag(level) << "] " << message << "\n";
    }
}

static void logAndStderr(const fs::path &appDir, const std::string &message,
                         LogLevel level = LogLevel::Error) {
    appendLog(appDir, message, level);
    std::cerr << "[" << levelTag(level) << "] " << message << "\n";
}

// ── Error dialogs ────────────────────────────────────────────────────────────

#if defined(_WIN32)
static void showErrorDialog(const fs::path & /*logPath*/, const std::wstring &message) {
    MessageBoxW(nullptr, message.c_str(), L"TrenchKit Updater", MB_OK | MB_ICONERROR);
}
#else
/// Tries zenity, kdialog, or xmessage to show a modal error to the user.
/// Falls back silently if none are available (logAndStderr already wrote to stderr).
static void showErrorDialog(const fs::path &logPath, const std::string &message) {
    const std::string full = message + "\n\nSee log for details:\n" + logPath.string();

    struct Tool { const char *exe; std::vector<const char *> args; };
    // Build argv lists; placeholders replaced below
    const std::string zenityText  = "--text=" + full;
    const std::string kdialogText = full;
    const Tool tools[] = {
        {"zenity",   {"zenity",   "--error", "--title=TrenchKit Updater", zenityText.c_str(),  nullptr}},
        {"kdialog",  {"kdialog",  "--error", kdialogText.c_str(), "--title", "TrenchKit Updater", nullptr}},
        {"xmessage", {"xmessage", "-center", full.c_str(), nullptr}},
    };

    for (const auto &tool : tools) {
        pid_t p = fork();
        if (p == 0) {
            execvp(tool.exe, const_cast<char *const *>(tool.args.data()));
            _exit(127);
        } else if (p > 0) {
            int status = 0;
            waitpid(p, &status, 0);
            // execvp returns 127 when the binary isn't found; 0 means the dialog was shown
            if (WIFEXITED(status) && WEXITSTATUS(status) != 127) return;
        }
    }
}
#endif

// ── Helpers ──────────────────────────────────────────────────────────────────

/// @p Char is wchar_t on Windows: the narrow arguments cannot hold names outside the system code page.
template <typename Char>
static bool parseArgs(int argc, Char **argv, InstallArgs &out) {
    for (int i = 1; i < argc; ++i) {
        const fs::path arg = argv[i];
        if (arg == "--install") {
            out.install = true;
        } else if (arg == "--app-dir" && i + 1 < argc) {
            out.appDir = fs::path(argv[++i]);
        } else if (arg == "--new-dir" && i + 1 < argc) {
            out.newDir = fs::path(argv[++i]);
        } else if (arg == "--updates-dir" && i + 1 < argc) {
            out.updatesDir = fs::path(argv[++i]);
        } else if (arg == "--exe-name" && i + 1 < argc) {
            out.exeName = fs::path(argv[++i]);
        } else if (arg == "--appimage-path" && i + 1 < argc) {
            out.appImagePath = fs::path(argv[++i]);
        } else if (arg == "--new-file" && i + 1 < argc) {
            out.newFilePath = fs::path(argv[++i]);
        } else if (arg == "--pid" && i + 1 < argc) {
            try { out.waitPid = std::stoi(argv[++i]); } catch (...) {}
        }
    }
    const bool directoryMode = out.install && !out.appDir.empty()
                                && !out.newDir.empty() && !out.exeName.empty();
    const bool appImageMode  = out.install && !out.appImagePath.empty()
                                && !out.newFilePath.empty();
    return directoryMode || appImageMode;
}

#if defined(_WIN32)
static void waitForAppExit(const fs::path &appDir, int /*pid*/) {
    HANDLE hMutex = OpenMutexW(SYNCHRONIZE, FALSE, L"Global\\TrenchKitRunning");
    if (hMutex) {
        appendLog(appDir, "Waiting for mutex release (app exit)...");
        const DWORD result = WaitForSingleObject(hMutex, 30000);
        CloseHandle(hMutex);
        if (result == WAIT_TIMEOUT)
            appendLog(appDir, "Timed out waiting for app mutex (30s). Proceeding anyway.", LogLevel::Warn);
        else
            appendLog(appDir, "Mutex released — app has exited.");
    } else {
        appendLog(appDir, "Mutex not found, assuming app already exited.");
    }
    Sleep(500);
}
#else
static void waitForAppExit(const fs::path &logDir, int pid) {
    if (pid > 0) {
        appendLog(logDir, "Waiting for PID " + std::to_string(pid) + " to exit...");
        int elapsed = 0;
        bool timedOut = true;
        for (; elapsed < 30; ++elapsed) {
            if (kill(static_cast<pid_t>(pid), 0) != 0 && errno == ESRCH) {
                timedOut = false;
                break;
            }
            sleep(1);
        }
        if (timedOut)
            appendLog(logDir, "Timed out waiting for PID " + std::to_string(pid)
                      + " after 30s. Proceeding anyway.", LogLevel::Warn);
        else
            appendLog(logDir, "PID " + std::to_string(pid) + " exited after "
                      + std::to_string(elapsed) + "s.");
    } else {
        appendLog(logDir, "No PID provided, waiting briefly...");
        sleep(1);
    }
}
#endif

#if defined(_WIN32)
static bool launchApp(const fs::path &appDir, const fs::path &exeName) {
    const fs::path exePath = appDir / exeName;
    const HINSTANCE result = ShellExecuteW(
        nullptr,
        L"open",
        exePath.c_str(),
        nullptr,
        appDir.c_str(),
        SW_SHOWNORMAL);
    return reinterpret_cast<intptr_t>(result) > 32;
}
#endif

#if defined(_WIN32)
int wmain(int argc, wchar_t **argv) {
#else
int main(int argc, char **argv) {
#endif
    InstallArgs args;
    if (!parseArgs(argc, argv, args)) {
        std::cerr << "Usage:\n"
                  << "  Directory mode: TrenchKitUpdater --install --app-dir <dir> --new-dir <dir> "
                     "--exe-name <name> [--updates-dir <dir>] [--pid <pid>]\n"
                  << "  AppImage mode:  TrenchKitUpdater --install --appimage-path <file> "
                     "--new-file <file> [--updates-dir <dir>] [--pid <pid>]\n";
        return 1;
    }

    if (!args.updatesDir.empty()) {
        g_updatesDir = args.updatesDir;
    }

    // Determine a path to use for logging
    const fs::path logDir = !args.appDir.empty() ? args.appDir
                          : !args.appImagePath.empty() ? args.appImagePath.parent_path()
                          : fs::path(".");

    // Resolve the log file path so we can include it in error dialogs
    const fs::path resolvedLog = (g_updatesDir.empty() ? (logDir / "updates") : g_updatesDir) / "updater.log";

    appendLog(logDir, "Updater started.");
    appendLog(logDir, "Log file: " + toUtf8(resolvedLog));

    // Log all arguments for diagnostics
    if (!args.appDir.empty())       appendLog(logDir, "  --app-dir       " + toUtf8(args.appDir));
    if (!args.newDir.empty())       appendLog(logDir, "  --new-dir       " + toUtf8(args.newDir));
    if (!args.updatesDir.empty())   appendLog(logDir, "  --updates-dir   " + toUtf8(args.updatesDir));
    if (!args.exeName.empty())      appendLog(logDir, "  --exe-name      "
                                              + toUtf8(args.exeName));
    if (!args.appImagePath.empty()) appendLog(logDir, "  --appimage-path " + toUtf8(args.appImagePath));
    if (!args.newFilePath.empty())  appendLog(logDir, "  --new-file      " + toUtf8(args.newFilePath));
    if (args.waitPid > 0)           appendLog(logDir, "  --pid           " + std::to_string(args.waitPid));

#if !defined(_WIN32)
    // ── AppImage mode (Linux) ────────────────────────────────────────────────
    if (!args.appImagePath.empty()) {
        appendLog(logDir, "Mode: AppImage");
        appendLog(logDir, "Current AppImage: " + toUtf8(args.appImagePath));
        appendLog(logDir, "New AppImage:     " + toUtf8(args.newFilePath));

        waitForAppExit(logDir, args.waitPid);

        if (!fs::exists(args.newFilePath)) {
            logAndStderr(logDir, "New AppImage not found: " + toUtf8(args.newFilePath));
            showErrorDialog(resolvedLog, "Update failed: new AppImage not found at:\n" + toUtf8(args.newFilePath));
            return 1;
        }

        std::error_code ec;
        // Prefer atomic rename (works when src and dst are on the same filesystem)
        fs::rename(args.newFilePath, args.appImagePath, ec);
        if (ec) {
            appendLog(logDir, "rename failed (" + ec.message() + "), falling back to copy.");
            ec.clear();
            // Copied next to the old file first, so a failed copy leaves the old one usable.
            const fs::path partPath = args.appImagePath.string() + ".part";
            fs::copy_file(args.newFilePath, partPath, fs::copy_options::overwrite_existing, ec);
            if (!ec) {
                fs::rename(partPath, args.appImagePath, ec);
            }
            if (ec) {
                logAndStderr(logDir, "Failed to replace AppImage: " + ec.message());
                std::error_code removeEc;
                fs::remove(partPath, removeEc);
                showErrorDialog(resolvedLog, "Update failed: could not replace the AppImage.\n" + ec.message());
                return 1;
            }
            fs::remove(args.newFilePath, ec);
        }

        // Ensure executable bit is set
        fs::permissions(args.appImagePath,
            fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
            fs::perm_options::add, ec);
        if (ec) {
            appendLog(logDir, "Warning: failed to set AppImage executable permissions: " + ec.message(),
                      LogLevel::Warn);
        }

        appendLog(logDir, "Update applied. Relaunching: " + toUtf8(args.appImagePath));
        execl(args.appImagePath.c_str(), args.appImagePath.filename().c_str(), nullptr);
        logAndStderr(logDir, "execl failed — please relaunch manually.");
        showErrorDialog(resolvedLog, "Update applied, but TrenchKit failed to relaunch.\nPlease start it manually.");
        return 1;
    }
#endif

    // ── Directory mode ───────────────────────────────────────────────────────
    appendLog(logDir, "Mode: directory");
    appendLog(logDir, "App dir: " + toUtf8(args.appDir));
    appendLog(logDir, "New dir: " + toUtf8(args.newDir));
    appendLog(logDir, "Exe name: " + toUtf8(args.exeName));

#if defined(_WIN32)
    waitForAppExit(args.appDir, args.waitPid);
#else
    waitForAppExit(logDir, args.waitPid);
#endif

    if (!fs::exists(args.newDir)) {
        logAndStderr(logDir, "New version directory not found: " + toUtf8(args.newDir));
#if defined(_WIN32)
        showErrorDialog(resolvedLog, L"Update failed: new version directory not found.");
#else
        showErrorDialog(resolvedLog, "Update failed: new version directory not found:\n" + toUtf8(args.newDir));
#endif
        return 1;
    }

    appendLog(logDir, "Replacing app files.");
    const auto log = [&logDir](const std::string &message) { appendLog(logDir, message); };
    const AppFileSwap::Result result = AppFileSwap::replaceAppFiles(args.appDir, args.newDir, log);
    if (result != AppFileSwap::Result::Installed) {
        logAndStderr(logDir, "Failed to replace the app files.");
        std::string message = "The update could not be installed, so TrenchKit was not changed.\n"
                              "Close every TrenchKit window and try again.";
        if (result == AppFileSwap::Result::Broken) {
            message = "The update failed and some old files could not be put back.\n"
                      "Please reinstall TrenchKit. The old files are in the folder "
                      + std::string(AppFileSwap::BackupDirName) + " next to the app.";
        }
#if defined(_WIN32)
        showErrorDialog(resolvedLog, fs::path(message).wstring());
#else
        showErrorDialog(resolvedLog, message);
#endif
        return 1;
    }

#if defined(_WIN32)
    if (!launchApp(args.appDir, args.exeName)) {
        const fs::path exePath = args.appDir / args.exeName;
        logAndStderr(logDir, "Failed to relaunch application.");
        const std::wstring message = L"Update applied, but TrenchKit failed to relaunch.\n"
                                     L"Please start it manually from:\n" + exePath.wstring();
        showErrorDialog(resolvedLog, message);
        return 1;
    }
#else
    const fs::path exePath = args.appDir / args.exeName;

    // fs::copy_file does not preserve execute bits — set them explicitly.
    {
        std::error_code permEc;
        fs::permissions(exePath,
            fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
            fs::perm_options::add, permEc);
        if (permEc) {
            logAndStderr(logDir, "Warning: failed to set executable permissions: " + permEc.message(),
                         LogLevel::Warn);
        }
    }

    // Also restore exec bit on the newly copied updater binary (sibling of the main exe).
    const fs::path updaterPath = exePath.parent_path() / "TrenchKitUpdater";
    if (fs::exists(updaterPath)) {
        std::error_code updPermEc;
        fs::permissions(updaterPath,
            fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec,
            fs::perm_options::add, updPermEc);
        if (updPermEc) {
            logAndStderr(logDir, "Warning: failed to set updater permissions: " + updPermEc.message(),
                         LogLevel::Warn);
        }
    }

    appendLog(logDir, "Relaunching application: " + exePath.string());
    pid_t pid = fork();
    if (pid == 0) {
        execl(exePath.c_str(), exePath.filename().c_str(), nullptr);
        _exit(1);
    } else if (pid < 0) {
        logAndStderr(logDir, "Failed to fork for relaunch.");
        showErrorDialog(resolvedLog, "Update applied, but TrenchKit failed to relaunch.\nPlease start it manually.");
        return 1;
    }
#endif

    appendLog(logDir, "Update completed successfully.");
    return 0;
}
