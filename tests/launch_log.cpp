#include "../src/launch_log.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

namespace launch_log = gw2::launch_log;
namespace fs = std::filesystem;

void require(bool value, const char *message) {
    if (!value) throw std::runtime_error(message);
}
std::vector<std::string> lines(const fs::path &file) {
    std::ifstream in(file, std::ios::binary);
    std::vector<std::string> out;
    for (std::string line; std::getline(in, line);)
        out.push_back(line);
    return out;
}
int main() {
    const auto folder = fs::temp_directory_path() / ("launch-log-test-" + std::to_string(std::random_device{}()));
    try {
        fs::create_directories(folder);
        require(launch_log::oneLine("Close it,\r\nthen retry.\t ") == "Close it,  then retry.",
            "line breaks and tabs become spaces, trailing blanks go");
        require(launch_log::account("1a2b3c4d-0000-4000-8000-000000000000", 3) == "account 1a2b3c4d (KongZhong)",
            "an account is its short ID and provider");
        require(launch_log::account("1a2b3c4d-0000", -1) == "account 1a2b3c4d", "an unknown provider is left out");
        require(launch_log::installation(true, true, 210362) == "Chinese client (WeGame folder), build 210362",
            "a WeGame install of the Chinese client");
        require(launch_log::installation(false, false, 0) == "global client, build unreadable", "an unread build");
        require(launch_log::status("GW2 updater", "Updated", 8, 0, false) == "GW2 updater: Updated [state 8, ended]",
            "an ended launch");
        require(launch_log::start("account 1a2b3c4d (WeGame)", "Chinese client, build 1", 1, false, true, {"-x"}) ==
                "Starting account 1a2b3c4d (WeGame): Chinese client, build 1; 1 other game running; WeGame starts "
                "the game with its own arguments",
            "WeGame passes no launcher arguments");
        require(launch_log::isLogFile("launcher.log") && launch_log::isLogFile("launcher.1.log"),
            "a settings export leaves both log files out");
        require(!launch_log::isLogFile("addon_debug.log") && !launch_log::isLogFile(fs::path("cache") / "launcher.log"),
            "only the launcher's own log files in the data folder itself");
        require(launch_log::utcOffset(std::chrono::system_clock::now()).starts_with("UTC"), "the clock offset");

        const auto file = folder / "launcher.log";
        launch_log::Log log(file, 200);
        log.write("first\nline");
        auto written = lines(file);
        require(written.size() == 1, "one write is one line");
        require(written[0].size() == 26 + 10 && written[0][0] == '[' && written[0][24] == ']',
            "[YYYY-MM-DD HH:MM:SS.mmm] then the text");
        require(written[0].ends_with(" first line"), "the text is on the same line");
        for (int i = 0; i < 10; ++i)
            log.write("a line long enough to fill the small test limit quickly");
        require(fs::exists(log.previous()) && log.previous().filename() == launch_log::previousFileName,
            "a full log becomes launcher.1.log");
        require(fs::file_size(file) < 200 + 100, "the current file starts again after the limit");
        launch_log::Log missing(folder / "no-such-folder" / "launcher.log");
        missing.write("lost"); // Must not throw.
        fs::remove_all(folder);
        std::cout << "launch log tests passed\n";
        return 0;
    } catch (const std::exception &e) {
        std::error_code ignored;
        fs::remove_all(folder, ignored);
        std::cerr << "launch log test failed: " << e.what() << '\n';
        return 1;
    }
}
