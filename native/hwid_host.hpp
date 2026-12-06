#pragma once
#include <windows.h>
#include <bcrypt.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "../src/launch_log.hpp"

namespace gw2_hwid_host {

inline constexpr DWORD kLaunchGateFailureCode = gw2::launch_log::launchCheckFailureCode;

enum class PrepareSubcode : std::uint32_t {
    none = 0,
    selfPathFailed = 1,
    sourceMissing = 2,
    tempPathFailed = 3,
    rngFailed = 4,
    stagingFailed = 5,
    exception = 6,
};

enum class WaitResult {
    ready,
    process_exited,
    timeout,
    failed,
};

// Loads a 64-bit DLL into a target process and returns true only when LoadLibraryW
// returns a valid module base (>= 0x10000). A DllMain(DLL_PROCESS_ATTACH) that returns
// FALSE causes LoadLibraryW to return NULL and fails immediately with ERROR_MOD_NOT_FOUND.
inline bool loadRemoteModule(HANDLE process, const std::wstring &file, DWORD &errorOut) noexcept {
    errorOut = ERROR_SUCCESS;
    try {
        const auto load = reinterpret_cast<std::uintptr_t>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "LoadLibraryW"));
        if (!load) {
            errorOut = ERROR_PROC_NOT_FOUND;
            return false;
        }
        const auto pathBytes = (file.size() + 1) * sizeof(wchar_t);
        const auto stubAt = (pathBytes + 15) & ~std::size_t{15};
        constexpr std::size_t stubBytes = 64;
        const auto slotAt = (stubAt + stubBytes + 7) & ~std::size_t{7};
        const auto total = slotAt + sizeof(std::uint64_t);
        void *remote = VirtualAllocEx(process, nullptr, total, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
        if (!remote) {
            errorOut = GetLastError();
            return false;
        }
        struct Region {
            HANDLE process;
            void *address;
            bool release{true};
            ~Region() {
                if (release) VirtualFreeEx(process, address, 0, MEM_RELEASE);
            }
        } region{process, remote};
        std::vector<unsigned char> image(total);
        std::memcpy(image.data(), file.c_str(), pathBytes);
        auto *stub = image.data() + stubAt;
        std::size_t n = 0;
        const auto imm = [&](unsigned char op, std::uintptr_t value) {
            stub[n++] = 0x48;
            stub[n++] = op;
            std::memcpy(stub + n, &value, sizeof(value));
            n += sizeof(value);
        };
        stub[n++] = 0x48;
        stub[n++] = 0x83;
        stub[n++] = 0xEC;
        stub[n++] = 0x28;
        imm(0xB9, reinterpret_cast<std::uintptr_t>(remote));
        imm(0xB8, load);
        stub[n++] = 0xFF;
        stub[n++] = 0xD0;
        imm(0xB9, reinterpret_cast<std::uintptr_t>(remote) + slotAt);
        stub[n++] = 0x48;
        stub[n++] = 0x89;
        stub[n++] = 0x01;
        stub[n++] = 0x48;
        stub[n++] = 0x83;
        stub[n++] = 0xC4;
        stub[n++] = 0x28;
        stub[n++] = 0xC3;
        if (n > stubBytes) {
            errorOut = ERROR_INVALID_PARAMETER;
            return false;
        }
        SIZE_T transferred{};
        if (!WriteProcessMemory(process, remote, image.data(), total, &transferred) || transferred != total) {
            errorOut = GetLastError();
            return false;
        }
        HANDLE thread = CreateRemoteThread(process, nullptr, 0,
            reinterpret_cast<LPTHREAD_START_ROUTINE>(static_cast<unsigned char *>(remote) + stubAt), nullptr, 0,
            nullptr);
        if (!thread) {
            errorOut = GetLastError();
            return false;
        }
        region.release = false;
        const HANDLE waits[]{thread, process};
        const auto waited = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        CloseHandle(thread);
        if (waited == WAIT_OBJECT_0 + 1) {
            errorOut = ERROR_PROCESS_ABORTED;
            return false;
        }
        if (waited != WAIT_OBJECT_0) {
            errorOut = GetLastError();
            return false;
        }
        region.release = true;
        std::uint64_t module{};
        if (!ReadProcessMemory(process, static_cast<unsigned char *>(remote) + slotAt, &module, sizeof(module),
                &transferred) ||
            transferred != sizeof(module) || module < 0x10000) {
            errorOut = ERROR_MOD_NOT_FOUND;
            return false;
        }
        return true;
    } catch (...) {
        errorOut = ERROR_NOT_ENOUGH_MEMORY;
        return false;
    }
}

inline HANDLE createExclusiveReadyEvent(const wchar_t *name) noexcept {
    if (!name || !*name) return nullptr;
    SetLastError(ERROR_SUCCESS);
    HANDLE event = CreateEventW(nullptr, TRUE, FALSE, name);
    if (!event) return nullptr;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(event);
        SetLastError(ERROR_ALREADY_EXISTS);
        return nullptr;
    }
    return event;
}

inline WaitResult waitForReady(HANDLE readyEvent, HANDLE targetProcess, DWORD timeoutMs) noexcept {
    if (!readyEvent) return WaitResult::failed;
    if (!targetProcess) {
        const auto waited = WaitForSingleObject(readyEvent, timeoutMs);
        if (waited == WAIT_OBJECT_0) return WaitResult::ready;
        if (waited == WAIT_TIMEOUT) return WaitResult::timeout;
        return WaitResult::failed;
    }
    const HANDLE waits[2]{readyEvent, targetProcess};
    const auto waited = WaitForMultipleObjects(2, waits, FALSE, timeoutMs);
    if (waited == WAIT_OBJECT_0) return WaitResult::ready;
    if (waited == WAIT_OBJECT_0 + 1) return WaitResult::process_exited;
    if (waited == WAIT_TIMEOUT) return WaitResult::timeout;
    return WaitResult::failed;
}

inline bool injectAndWait(HANDLE process, const std::wstring &stagedDll, HANDLE readyEvent,
    const void *statusView, DWORD timeoutMs, WaitResult *waitResultOut = nullptr,
    DWORD *loadErrorOut = nullptr, std::uint32_t *statusStateOut = nullptr) noexcept {
    if (loadErrorOut) *loadErrorOut = ERROR_SUCCESS;
    if (statusStateOut) *statusStateOut = 0;
    DWORD loadError{};
    if (!loadRemoteModule(process, stagedDll, loadError)) {
        if (loadErrorOut) *loadErrorOut = loadError;
        if (waitResultOut) *waitResultOut = WaitResult::failed;
        return false;
    }
    const auto waited = waitForReady(readyEvent, process, timeoutMs);
    if (waitResultOut) *waitResultOut = waited;
    if (waited != WaitResult::ready || !statusView) return false;
    std::uint32_t state{};
    std::memcpy(&state, static_cast<const unsigned char *>(statusView) + 4, sizeof(state));
    if (statusStateOut) *statusStateOut = state;
    return state == 1;
}

inline bool isStaleHookFileName(std::wstring_view fileName, std::wstring_view prefix) noexcept {
    constexpr std::wstring_view suffix = L".dll";
    constexpr std::size_t tokenLength = 64;
    if (prefix.empty() || fileName.size() != prefix.size() + tokenLength + suffix.size()) return false;
    if (fileName.find_first_of(L"\\/") != std::wstring_view::npos) return false;
    if (_wcsnicmp(fileName.data(), prefix.data(), prefix.size()) != 0) return false;
    const auto ext = fileName.substr(prefix.size() + tokenLength);
    if (_wcsnicmp(ext.data(), suffix.data(), suffix.size()) != 0) return false;
    const auto token = fileName.substr(prefix.size(), tokenLength);
    for (const wchar_t ch : token) {
        const bool digit = ch >= L'0' && ch <= L'9';
        const bool lowerHex = ch >= L'a' && ch <= L'f';
        if (!digit && !lowerHex) return false;
    }
    return true;
}

inline std::size_t removeStaleHookFiles(const std::filesystem::path &directory, std::wstring_view prefix,
    std::wstring_view mappingPrefix = {}, std::wstring_view keepFileName = {}) noexcept {
    if (directory.empty() || prefix.empty()) return 0;
    std::size_t removed = 0;
    try {
        const std::wstring pattern = (directory / (std::wstring(prefix) + L"*.dll")).native();
        const std::wstring keep(keepFileName);
        WIN32_FIND_DATAW entry{};
        HANDLE find = FindFirstFileW(pattern.c_str(), &entry);
        if (find == INVALID_HANDLE_VALUE) return 0;
        struct FindGuard {
            HANDLE handle;
            ~FindGuard() { FindClose(handle); }
        } findGuard{find};
        do {
            if (entry.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
            const std::wstring_view name(entry.cFileName);
            if (!isStaleHookFileName(name, prefix)) continue;
            if (!keep.empty() && _wcsicmp(entry.cFileName, keep.c_str()) == 0) continue;
            if (!mappingPrefix.empty()) {
                const auto token = name.substr(prefix.size(), 64);
                std::wstring readyName(mappingPrefix);
                readyName.append(token);
                readyName.append(L".ready");
                if (HANDLE activeReady = OpenEventW(SYNCHRONIZE, FALSE, readyName.c_str())) {
                    CloseHandle(activeReady);
                    continue;
                }
            }
            const auto fullPath = (directory / name).native();
            if (DeleteFileW(fullPath.c_str())) ++removed;
        } while (FindNextFileW(find, &entry));
    } catch (...) {
    }
    return removed;
}

// Manages per-launch staged DLL artifacts and named handoff objects for early
// suspended-process injection. Fail-closed: when a profile is requested, any
// preparation or attach failure terminates the suspended process, removes the
// staged DLL copy, and returns a packed neutral launch-check diagnostic detail.
class HwidSession {
    struct OwnedHandle {
        HANDLE value{};
        ~OwnedHandle() { reset(); }
        void reset() noexcept {
            if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value);
            value = nullptr;
        }
    };

    std::string profile_;
    std::wstring dllName_, objectPrefix_, sourceDirOverride_, tempDirOverride_;
    DWORD timeoutMs_{20000};
    std::wstring token_, staged_, source_;
    OwnedHandle mapping_, status_, ready_, stagedHold_;
    void *mappingView_{}, *statusView_{};
    bool requested_{}, prepared_{}, injected_{};

    void closeObjects() noexcept {
        if (mappingView_) {
            UnmapViewOfFile(mappingView_);
            mappingView_ = nullptr;
        }
        if (statusView_) {
            UnmapViewOfFile(statusView_);
            statusView_ = nullptr;
        }
        mapping_.reset();
        status_.reset();
        ready_.reset();
        stagedHold_.reset();
    }
    void deleteStaged() noexcept {
        if (!staged_.empty() && DeleteFileW(staged_.c_str())) staged_.clear();
    }
    std::wstring objectName(const wchar_t *suffix) const {
        return std::wstring(L"Local\\") + objectPrefix_ + token_ + suffix;
    }
    static bool randomToken(std::wstring &token) {
        std::array<unsigned char, 32> bytes{};
        if (BCryptGenRandom(nullptr, bytes.data(), static_cast<ULONG>(bytes.size()),
                BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
            return false;
        token.clear();
        for (const auto byte : bytes) {
            token.push_back(L"0123456789abcdef"[byte >> 4]);
            token.push_back(L"0123456789abcdef"[byte & 15]);
        }
        return true;
    }

  public:
    HwidSession(std::string profile, std::wstring dllName, std::wstring objectPrefix,
        std::wstring sourceDirOverride = {}, std::wstring tempDirOverride = {}, DWORD timeoutMs = 20000)
        : profile_(std::move(profile)), dllName_(std::move(dllName)),
          objectPrefix_(std::move(objectPrefix)), sourceDirOverride_(std::move(sourceDirOverride)),
          tempDirOverride_(std::move(tempDirOverride)), timeoutMs_(timeoutMs),
          requested_(!profile_.empty()) {}
    HwidSession(const HwidSession &) = delete;
    HwidSession &operator=(const HwidSession &) = delete;
    ~HwidSession() { cleanup(); }

    bool requested() const noexcept { return requested_; }
    bool prepared() const noexcept { return prepared_; }
    const std::wstring &stagedPath() const noexcept { return staged_; }

    void cleanup() noexcept {
        closeObjects();
        deleteStaged();
    }

    // Locates its configured DLL, removes stale unlocked staged copies, creates the
    // mapping/status/event objects and stages a token-named copy. When requested() is
    // true, returning false is fatal: the caller must fail before CreateProcessW.
    bool prepare(std::uint32_t *subcodeOut = nullptr) noexcept {
        if (subcodeOut) *subcodeOut = static_cast<std::uint32_t>(PrepareSubcode::none);
        if (!requested_ || prepared_) return prepared_;
        const auto fail = [&](PrepareSubcode code) noexcept {
            if (subcodeOut) *subcodeOut = static_cast<std::uint32_t>(code);
            closeObjects();
            deleteStaged();
            return false;
        };
        try {
            std::filesystem::path sourceDir;
            if (!sourceDirOverride_.empty()) {
                sourceDir = std::filesystem::path(sourceDirOverride_);
            } else {
                wchar_t self[32768]{};
                const auto length = GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
                if (!length || length >= std::size(self)) return fail(PrepareSubcode::selfPathFailed);
                sourceDir = std::filesystem::path(self).parent_path();
            }
            source_ = (sourceDir / dllName_).native();
            if (GetFileAttributesW(source_.c_str()) == INVALID_FILE_ATTRIBUTES)
                return fail(PrepareSubcode::sourceMissing);

            std::filesystem::path tempDir;
            if (!tempDirOverride_.empty()) {
                tempDir = std::filesystem::path(tempDirOverride_);
            } else {
                wchar_t temp[4096]{};
                const auto tempLength = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
                if (!tempLength || tempLength >= std::size(temp)) return fail(PrepareSubcode::tempPathFailed);
                tempDir = std::filesystem::path(temp);
            }
            removeStaleHookFiles(tempDir, objectPrefix_, std::wstring(L"Local\\") + objectPrefix_);
            for (unsigned attempt = 0; attempt < 4 && !prepared_; ++attempt) {
                if (!randomToken(token_)) return fail(PrepareSubcode::rngFailed);
                const auto mappingSize = static_cast<DWORD>(profile_.size() + 8);
                SetLastError(ERROR_SUCCESS);
                mapping_.value = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                    mappingSize, objectName(L"").c_str());
                if (!mapping_.value || GetLastError() == ERROR_ALREADY_EXISTS) {
                    closeObjects();
                    continue;
                }
                mappingView_ = MapViewOfFile(mapping_.value, FILE_MAP_WRITE, 0, 0, mappingSize);
                if (!mappingView_) {
                    closeObjects();
                    continue;
                }
                constexpr std::uint32_t magic = 0x3248584B; // 'KXH2'
                std::memcpy(mappingView_, &magic, sizeof(magic));
                const auto profileSize = static_cast<std::uint32_t>(profile_.size());
                std::memcpy(static_cast<unsigned char *>(mappingView_) + 4, &profileSize,
                    sizeof(profileSize));
                std::memcpy(static_cast<unsigned char *>(mappingView_) + 8, profile_.data(), profile_.size());
                SetLastError(ERROR_SUCCESS);
                status_.value = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 16,
                    objectName(L".status").c_str());
                if (!status_.value || GetLastError() == ERROR_ALREADY_EXISTS) {
                    closeObjects();
                    continue;
                }
                statusView_ = MapViewOfFile(status_.value, FILE_MAP_WRITE, 0, 0, 16);
                if (!statusView_) {
                    closeObjects();
                    continue;
                }
                std::memset(statusView_, 0, 16);
                constexpr std::uint32_t statusMagic = 0x5348584B; // 'KXHS'
                std::memcpy(statusView_, &statusMagic, sizeof(statusMagic));
                ready_.value = createExclusiveReadyEvent(objectName(L".ready").c_str());
                if (!ready_.value) {
                    closeObjects();
                    continue;
                }
                const auto staged = (tempDir / (objectPrefix_ + token_ + L".dll")).native();
                if (staged.size() >= 4096) {
                    closeObjects();
                    continue;
                }
                if (!CopyFileW(source_.c_str(), staged.c_str(), TRUE)) {
                    closeObjects();
                    continue;
                }
                staged_ = staged;
                stagedHold_.value = CreateFileW(staged_.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (stagedHold_.value == INVALID_HANDLE_VALUE) {
                    stagedHold_.value = nullptr;
                    closeObjects();
                    deleteStaged();
                    continue;
                }
                prepared_ = true;
            }
            if (!prepared_) return fail(PrepareSubcode::stagingFailed);
            return true;
        } catch (...) {
            return fail(PrepareSubcode::exception);
        }
    }

    // Injects into the suspended target process and waits for validated ready status == 1.
    // Fail-closed: on any failure, terminates the suspended target process, waits briefly
    // for it to release mapped DLL handles, deletes the staged copy, and packs a neutral
    // launch-check diagnostic detail for the caller to report before failing with 1053.
    bool injectOrTerminate(HANDLE process, std::uint32_t &diagnosticDetailOut,
        ULONGLONG startTick) noexcept {
        diagnosticDetailOut = 0;
        if (!prepared_ || injected_) return injected_;
        WaitResult waitResult = WaitResult::failed;
        DWORD loadError{};
        std::uint32_t statusState{};
        const bool ok = injectAndWait(process, staged_, ready_.value, statusView_, timeoutMs_,
            &waitResult, &loadError, &statusState);
        const ULONGLONG now = GetTickCount64();
        const std::uint64_t elapsedMs = now >= startTick ? (now - startTick) : 0;
        closeObjects();
        if (ok) {
            injected_ = true;
            diagnosticDetailOut = gw2::launch_log::packLaunchCheck(
                gw2::launch_log::LaunchCheckKind::ok, statusState, elapsedMs);
            return true;
        }
        if (process) {
            TerminateProcess(process, ERROR_PROCESS_ABORTED);
            WaitForSingleObject(process, 5000);
        }
        deleteStaged();
        gw2::launch_log::LaunchCheckKind kind = gw2::launch_log::LaunchCheckKind::waitFailed;
        std::uint32_t sub = 0;
        if (loadError != ERROR_SUCCESS) {
            kind = gw2::launch_log::LaunchCheckKind::loadFailed;
            sub = loadError;
        } else if (waitResult == WaitResult::timeout) {
            kind = gw2::launch_log::LaunchCheckKind::waitTimeout;
        } else if (waitResult == WaitResult::process_exited) {
            kind = gw2::launch_log::LaunchCheckKind::waitExited;
        } else if (waitResult == WaitResult::ready) {
            kind = gw2::launch_log::LaunchCheckKind::statusRejected;
            sub = statusState;
        }
        diagnosticDetailOut = gw2::launch_log::packLaunchCheck(kind, sub, elapsedMs);
        return false;
    }
};

} // namespace gw2_hwid_host
