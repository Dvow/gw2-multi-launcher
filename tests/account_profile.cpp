#include <SDL3/SDL.h>
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
import data_folder;
import platform;
import accounts;
import session;

namespace {
namespace fs = std::filesystem;
using nlohmann::json;
using namespace gw2;

constexpr auto idA = "0123abcd-0000-0000-0000-000000000001";
constexpr auto idB = "0123abcd-0000-0000-0000-000000000002";

void require(bool condition, const char *message) {
    if (!condition) throw std::runtime_error(message);
}

std::string read(const fs::path &file) {
    std::ifstream input(file, std::ios::binary);
    require(input.good(), "Could not read test catalog");
    return {std::istreambuf_iterator<char>(input), {}};
}

std::string write(const fs::path &file, const json &data) {
    auto text = data.dump(2);
    std::ofstream output(file, std::ios::binary | std::ios::trunc);
    output << text;
    output.close();
    require(output.good(), "Could not write test catalog");
    return text;
}

template<class Operation>
void rejects(Operation operation, std::string_view expected) {
    try {
        operation();
    } catch (const std::runtime_error &error) {
        if (std::string_view(error.what()).find(expected) != std::string_view::npos) return;
        throw;
    }
    throw std::runtime_error("Invalid or unwritable catalog operation unexpectedly succeeded");
}

// Allow readers, but prevent MoveFileEx from replacing the existing file.
class DenyReplace {
    HANDLE file_;
  public:
    explicit DenyReplace(const fs::path &file)
        : file_(CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
              OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {
        require(file_ != INVALID_HANDLE_VALUE, "Could not hold catalog open");
    }
    DenyReplace(const DenyReplace &) = delete;
    DenyReplace &operator=(const DenyReplace &) = delete;
    ~DenyReplace() { CloseHandle(file_); }
};

json legacy(int version) {
    json first{{"Id", idA}, {"Label", "one"}, {"ProtectedCredentials", "YQ=="}};
    if (version == 4) first["Proxy"] = {{"Enabled", true}, {"Host", "127.0.0.1"}};
    json second{{"Id", idB}, {"Label", "two"}, {"ProtectedCredentials", ""}, {"Provider", 4}};
    return {{"Version", version}, {"GamePath", ""}, {"Accounts", json::array({first, second})},
        {"ShowPid", true}};
}

void checkProfile(const json &profile) {
    const auto seed = profile.at("Seed").get<std::string>();
    require(profile.at("Version") == 1, "Unexpected local profile version");
    require(seed.size() == 64 && seed.find_first_not_of("0123456789abcdef") == seed.npos,
        "Profile was not encoded as 64 lowercase hex digits");
}

void migration(const fs::path &file, int version) {
    auto old = legacy(version);
    const auto unavailableGame = utf8(file.parent_path() / "unavailable" / "Gw2-64.exe");
    if (version == 3) old["GamePath"] = unavailableGame;
    write(file, old);
    {
        Store store;
        require(store.catalog().accounts.size() == 2 && store.catalog().showPid,
            "Migration lost catalog data");
        require(store.account(idA).proxy.enabled == (version == 4), "Migration changed proxy settings");
        require(store.account(idA).protectedCredentials == "YQ==" && store.account(idB).provider == Provider::wegame,
            "Migration changed a provider or stored credentials");
        require(store.account(idA).localProfile != store.account(idB).localProfile,
            "Migrated accounts share a profile");
    }
    const auto migrated = read(file);
    const auto disk = json::parse(migrated);
    require(disk.at("Version") == 5, "Migration did not publish catalog v5");
    if (version == 3)
        require(disk.at("GamePath") == unavailableGame && !disk.contains("ChinaGamePath"),
            "Profile migration prevented retrying legacy game path detection");
    for (const auto &account : disk.at("Accounts")) checkProfile(account.at("LocalProfile"));
    {
        Store reopened;
        require(reopened.account(idA).localProfile.has_value() && reopened.account(idB).localProfile.has_value(),
            "Persisted profiles were not reloaded");
        require(read(file) == migrated, "Reopening the migrated catalog rewrote it");
    }
}

void invalidProfiles(const fs::path &file) {
    const auto valid = json::parse(read(file));
    const auto check = [&](auto corrupt, std::string_view expected = "profile") {
        auto broken = valid;
        corrupt(broken["Accounts"]);
        const auto before = write(file, broken);
        rejects([] { Store store; }, expected);
        require(read(file) == before, "Invalid profile was silently changed");
    };
    check([](json &accounts) { accounts[0].erase("LocalProfile"); });
    check([](json &accounts) { accounts[0]["LocalProfile"] = nullptr; });
    check([](json &accounts) { accounts[0]["LocalProfile"].erase("Version"); });
    check([](json &accounts) { accounts[0]["LocalProfile"].erase("Seed"); });
    for (const auto &seed : {json(42), json(""), json(std::string(63, 'a')), json(std::string(65, 'a')),
             json(std::string(64, 'A')), json(std::string(64, 'g'))})
        check([&](json &accounts) { accounts[0]["LocalProfile"]["Seed"] = seed; });
    for (const auto &version : {json(1.0), json("1"), json(2), json(4294967297ULL)})
        check([&](json &accounts) { accounts[0]["LocalProfile"]["Version"] = version; });
    check([](json &accounts) { accounts[1]["LocalProfile"] = accounts[0]["LocalProfile"]; }, "duplicate");
}

void migrationFailure(const fs::path &file) {
    auto old = legacy(4);
    old["Accounts"][1]["Id"] = idA;
    auto before = write(file, old);
    rejects([] { Store store; }, "duplicate account ID");
    require(read(file) == before, "Migration of invalid legacy data changed the catalog");

    before = write(file, legacy(4));
    {
        DenyReplace deny(file);
        rejects([] { Store store; }, "Cannot save the account catalog");
        require(read(file) == before, "Failed migration changed disk state");
    }
    Store retry;
    require(json::parse(read(file)).at("Version") == 5, "Migration did not recover after releasing the file");
}

Secret epicSession(std::string_view token) {
    Secret session;
    textField(session.bytes, "test-epic-id");
    textField(session.bytes, "test-name");
    textField(session.bytes, token);
    return session;
}

void putEpic(Store &store, std::string id, std::string label, std::string_view token) {
    store.put(std::move(id), std::move(label), {}, "-windowed", {}, {}, Secret{}, {},
        Provider::epic, epicSession(token));
}

void restartEdit(const fs::path &root, const std::string &id) {
    const auto executable = utf8(installed("account-profile-tests.exe")), folder = utf8(root);
    const char *args[]{executable.c_str(), "--restart-edit", folder.c_str(), id.c_str(), nullptr};
    auto process = SDL_CreateProcess(args, false);
    require(process != nullptr, "Could not start the fresh-process persistence check");
    int code{};
    const bool exited = SDL_WaitProcess(process, true, &code);
    SDL_DestroyProcess(process);
    require(exited && code == 0, "Fresh-process edit failed");
}

void newAccountAndEdits(const fs::path &root, const fs::path &file) {
    require(fs::remove(file), "Could not reset catalog");
    std::string id, original;
    LocalProfile profile;
    {
        Store store;
        putEpic(store, {}, "first label", "first-test-token");
        const auto &first = store.catalog().accounts.front();
        require(first.localProfile.has_value(), "New account has no local profile");
        id = first.id;
        profile = *first.localProfile;
        original = localProfileDigest(first);
        const auto disk = json::parse(read(file));
        require(disk.at("Version") == 5, "New catalog was not written as v5");
        checkProfile(disk.at("Accounts").at(0).at("LocalProfile"));

        auto noProfile = first;
        noProfile.localProfile.reset();
        Secret serialized, baseline;
        gameRequest(serialized.bytes, store.catalog(), first, {}, true);
        gameRequest(baseline.bytes, store.catalog(), noProfile, {}, true);
        require(serialized.bytes == baseline.bytes, "Local profile changed the game request");

        const auto before = read(file);
        {
            DenyReplace deny(file);
            rejects([&] { putEpic(store, id, "failed edit", "replacement-test-token"); },
                "Cannot save the account catalog");
            rejects([&] {
                store.put({}, "failed new account", {}, {}, {}, {}, Secret{}, {}, Provider::wegame);
            }, "Cannot save the account catalog");
            require(store.catalog().accounts.size() == 1 && store.account(id).localProfile == profile &&
                    store.account(id).label == "first label",
                "Failed write changed in-memory state");
            require(read(file) == before, "Failed write changed disk state");
        }
        store.put({}, "another account", {}, {}, {}, {}, Secret{}, {}, Provider::wegame);
        require(store.catalog().accounts.back().localProfile != profile, "New accounts share a profile");
    }
    restartEdit(root, id);
    {
        Store store;
        require(store.account(id).label == "after restart" && store.account(id).localProfile == profile,
            "Profile did not survive a fresh process and credential replacement");
        require(localProfileDigest(store.account(id)) == original, "Profile digest changed across edit or restart");
        store.updatePending(utf8(root / "Gw2-64.exe"));
        store.automaticUpdates(true);
    }
    Store store;
    require(store.account(id).localProfile == profile, "A settings update changed the profile");
    for (const auto &entry : fs::directory_iterator(root))
        require(entry.path().extension() != ".tmp", "Failed write left a temporary catalog");
}

void fixedVector() {
    Account account;
    account.id = idA;
    account.localProfile.emplace();
    for (std::size_t i = 0; i < account.localProfile->seed.size(); ++i)
        account.localProfile->seed[i] = static_cast<unsigned char>(i);
    const auto digest = localProfileDigest(account);
    require(digest == "52bf21ece0c53e64a4fc06fc21e8204eb377be0956bb8b13f7cb93ec8474a26d",
        "Profile digest differed from the fixed vector");
    account.id = idB;
    require(localProfileDigest(account) != digest, "Profile digest did not include the account ID");
    account.id = idA;
    account.localProfile->seed.back() ^= 1;
    require(localProfileDigest(account) != digest, "Profile digest did not include the seed");
    account.localProfile->version = 2;
    rejects([&] { (void)localProfileDigest(account); }, "unsupported");
}
} // namespace

int main(int argc, char **argv) {
    try {
        if (argc == 4 && std::string_view(argv[1]) == "--restart-edit") {
            gw2ConfigFolder() = argv[2];
            Store store;
            putEpic(store, argv[3], "after restart", "replacement-test-token");
            return 0;
        }
        const auto root = fs::temp_directory_path() / ("kx-account-profile-" + identifier());
        fs::create_directory(root);
        struct Cleanup {
            fs::path root;
            ~Cleanup() { std::error_code error; fs::remove_all(root, error); }
        } cleanup{root};
        const auto name = utf8(root);
        gw2ConfigFolder() = name.c_str(); // Never opens the user's catalog.
        const auto file = root / "accounts.json";
        migration(file, 3);
        migration(file, 4);
        invalidProfiles(file);
        migrationFailure(file);
        newAccountAndEdits(root, file);
        fixedVector();
        std::cout << "Account profile migration, validation, persistence and derivation passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
