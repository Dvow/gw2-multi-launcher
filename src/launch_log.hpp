#pragma once
// The launcher's own log: launcher.log in its data folder, one timestamped line per launch step,
// status change and error the window showed. The window shows a failure once; this keeps it for
// support. Lines carry no secrets: no sign-in names, passwords, account labels or file paths.
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace gw2::launch_log {

// In the launcher's data folder (platform dataRoot()).
inline constexpr const char *fileName = "launcher.log";
// The older file a full log moves to (Log::previous()).
inline constexpr const char *previousFileName = "launcher.1.log";
// Whether a path relative to the data folder is this log: it describes one PC, so a settings
// export leaves it out.
inline bool isLogFile(const std::filesystem::path &relative) {
    return relative == fileName || relative == previousFileName;
}

// One line of text: control characters (an error's line breaks) become spaces, trailing blanks go.
inline std::string oneLine(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (const char c : text)
        out.push_back(static_cast<unsigned char>(c) < 0x20 || c == 0x7F ? ' ' : c);
    while (!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

// "[2026-11-15 21:24:30.472]" in local time, as the game add-on logs write theirs.
inline std::string stamp(std::chrono::system_clock::time_point now) {
    const auto seconds = std::chrono::system_clock::to_time_t(now);
    const auto millis = static_cast<int>(
        std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &seconds);
#else
    localtime_r(&seconds, &local);
#endif
    char text[40]{};
    const auto length = std::strftime(text, sizeof(text), "[%Y-%m-%d %H:%M:%S", &local);
    char tail[8]{};
    std::snprintf(tail, sizeof(tail), ".%03d]", millis < 0 ? 0 : millis);
    return std::string(text, length) + tail;
}

// The local clock's offset from UTC, "UTC+08:00", so lines line up with a player's other logs.
inline std::string utcOffset(std::chrono::system_clock::time_point now) {
    const auto seconds = std::chrono::system_clock::to_time_t(now);
    std::tm local{}, utc{};
#ifdef _WIN32
    localtime_s(&local, &seconds);
    gmtime_s(&utc, &seconds);
#else
    localtime_r(&seconds, &local);
    gmtime_r(&seconds, &utc);
#endif
    local.tm_isdst = utc.tm_isdst = 0;
    const auto minutes = static_cast<long>(std::difftime(std::mktime(&local), std::mktime(&utc)) / 60);
    const auto magnitude = minutes < 0 ? -minutes : minutes;
    char text[16]{};
    std::snprintf(text, sizeof(text), "UTC%c%02ld:%02ld", minutes < 0 ? '-' : '+', magnitude / 60, magnitude % 60);
    return text;
}

// How a log line names a launch. An account is the first 8 characters of its ID (a UUID), never
// its label or sign-in name. `provider` is the accounts module's Provider in declaration order.
inline std::string account(std::string_view id, int provider) {
    constexpr const char *names[]{"ArenaNet", "Steam", "Epic", "KongZhong", "WeGame"};
    auto text = "account " + std::string(id.substr(0, 8));
    if (provider >= 0 && provider < static_cast<int>(std::size(names))) text += std::string(" (") + names[provider] + ")";
    return text;
}
inline std::string normalLaunch(bool wegame) {
    return wegame ? "GW2 (normal launch through WeGame)" : "GW2 (normal launch)";
}
inline std::string updater() { return "GW2 updater"; }
// The flag the updater's run starts GW2 with (native Host Update).
inline std::vector<std::string> updaterFlags() { return {"-image"}; }
// An installation by kind and build, not by path (paths hold the Windows user name). Build 0: unread.
inline std::string installation(bool china, bool wegame, std::uint32_t build) {
    std::string text = china ? (wegame ? "Chinese client (WeGame folder)" : "Chinese client") : "global client";
    return text + ", build " + (build ? std::to_string(build) : std::string("unreadable"));
}

// A launch's status as its row shows it, with the helper state and the game's process ID.
inline std::string status(const std::string &name, std::string_view text, unsigned state, unsigned pid, bool active) {
    auto line = name + ": " + std::string(text) + " [state " + std::to_string(state);
    if (pid) line += ", game process " + std::to_string(pid);
    if (!active) line += ", ended";
    return line + "]";
}

// The start of one launch: what it starts, beside how many running games, and the flags it passes
// (names only: a flag's value can be a name the player chose). WeGame writes its own command line.
inline std::string start(const std::string &name, const std::string &installation, std::size_t others, bool proxy,
    bool wegame, const std::vector<std::string> &flags) {
    auto line = "Starting " + name + ": " + installation;
    line += others ? "; " + std::to_string(others) + (others == 1 ? " other game running" : " other games running")
                   : "; no other game running";
    if (proxy) line += "; account proxy on";
    if (wegame)
        line += "; WeGame starts the game with its own arguments";
    else if (!flags.empty()) {
        line += "; arguments";
        for (const auto &flag : flags)
            line += ' ' + flag;
    }
    return line;
}

// Structured helper-state-18 payload for pre-launch startup checks.
// Bit layout (32-bit detail):
//   bits  0..3 : LaunchCheckKind (0..15)
//   bits  4..11: numeric subcode / status (0..255, clamped)
//   bits 12..27: elapsed milliseconds (0..65535, clamped)
//   bits 28..31: reserved (0)
enum class LaunchCheckKind : std::uint8_t {
    ok = 0,
    prepareFailed = 1,
    loadFailed = 2,
    waitTimeout = 3,
    waitExited = 4,
    waitFailed = 5,
    statusRejected = 6,
};

inline constexpr std::uint32_t launchCheckFailureCode = 1053u;

inline constexpr std::uint32_t packLaunchCheck(LaunchCheckKind kind, std::uint32_t subcode,
    std::uint64_t elapsedMs) noexcept {
    const std::uint32_t k = static_cast<std::uint32_t>(kind) & 0xFu;
    const std::uint32_t sub = subcode > 255u ? 255u : subcode;
    const std::uint32_t ms = elapsedMs > 65535ull ? 65535u : static_cast<std::uint32_t>(elapsedMs);
    return k | (sub << 4) | (ms << 12);
}

inline std::string launchCheck(const std::string &name, std::uint32_t packed) {
    const auto kind = static_cast<LaunchCheckKind>(packed & 0xFu);
    const auto sub = (packed >> 4) & 0xFFu;
    const auto ms = (packed >> 12) & 0xFFFFu;
    switch (kind) {
    case LaunchCheckKind::ok:
        return name + ": launch check ok (prepare=ok, load=ok, wait=ok, status=" + std::to_string(sub) +
            ", outcome=resumed, elapsed=" + std::to_string(ms) + "ms)";
    case LaunchCheckKind::prepareFailed:
        return name + ": launch check failed (code=" + std::to_string(launchCheckFailureCode) +
            ", stage=prepare, prepare=failed, sub=" + std::to_string(sub) +
            ", load=skipped, wait=skipped, outcome=aborted, elapsed=" + std::to_string(ms) + "ms)";
    case LaunchCheckKind::loadFailed:
        return name + ": launch check failed (code=" + std::to_string(launchCheckFailureCode) +
            ", stage=load, prepare=ok, load=failed, sub=" + std::to_string(sub) +
            ", wait=skipped, outcome=terminated, elapsed=" + std::to_string(ms) + "ms)";
    case LaunchCheckKind::waitTimeout:
        return name + ": launch check failed (code=" + std::to_string(launchCheckFailureCode) +
            ", stage=wait, prepare=ok, load=ok, wait=timeout, outcome=terminated, elapsed=" +
            std::to_string(ms) + "ms)";
    case LaunchCheckKind::waitExited:
        return name + ": launch check failed (code=" + std::to_string(launchCheckFailureCode) +
            ", stage=wait, prepare=ok, load=ok, wait=process-exited, outcome=terminated, elapsed=" +
            std::to_string(ms) + "ms)";
    case LaunchCheckKind::waitFailed:
        return name + ": launch check failed (code=" + std::to_string(launchCheckFailureCode) +
            ", stage=wait, prepare=ok, load=ok, wait=failed, outcome=terminated, elapsed=" +
            std::to_string(ms) + "ms)";
    case LaunchCheckKind::statusRejected:
        return name + ": launch check failed (code=" + std::to_string(launchCheckFailureCode) +
            ", stage=status, prepare=ok, load=ok, wait=status-rejected, status=" + std::to_string(sub) +
            ", outcome=terminated, elapsed=" + std::to_string(ms) + "ms)";
    default:
        return name + ": launch check failed (code=" + std::to_string(launchCheckFailureCode) +
            ", stage=unknown, sub=" + std::to_string(sub) +
            ", outcome=terminated, elapsed=" + std::to_string(ms) + "ms)";
    }
}

// Appends lines to `file`. Once the file reaches `limit` bytes it becomes "<name>.1<ext>" (the
// previous one is replaced) and a new file starts, so the log never grows past twice the limit.
// Writing never throws: a log that cannot be written loses its lines, never a launch.
class Log {
    std::filesystem::path file_;
    std::uintmax_t limit_;
    std::mutex mutex_;

  public:
    explicit Log(std::filesystem::path file, std::uintmax_t limit = 1024 * 1024)
        : file_(std::move(file)), limit_(limit) {}
    const std::filesystem::path &file() const { return file_; }
    // "<name>.1<ext>" beside the file: launcher.1.log for launcher.log.
    std::filesystem::path previous() const {
        auto name = file_.stem();
        name += ".1";
        name += file_.extension();
        return file_.parent_path() / name;
    }
    void write(std::string_view text) noexcept {
        try {
            auto line = stamp(std::chrono::system_clock::now()) + ' ' + oneLine(text) + '\n';
            std::lock_guard lock(mutex_);
            std::error_code error;
            const auto size = std::filesystem::file_size(file_, error);
            if (!error && size >= limit_) {
                std::filesystem::rename(file_, previous(), error);
                if (error) std::filesystem::remove(file_, error); // Another program holds the old one.
            }
            std::ofstream out(file_, std::ios::binary | std::ios::app);
            out.write(line.data(), static_cast<std::streamsize>(line.size()));
        } catch (...) {
        }
    }
};

} // namespace gw2::launch_log
