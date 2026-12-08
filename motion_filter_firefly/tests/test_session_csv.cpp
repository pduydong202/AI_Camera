#include "session_csv.hpp"
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace fs = std::filesystem;

static std::string contents(const fs::path& path) {
    std::ifstream input(path, std::ios::binary);
    assert(input.is_open());
    return {std::istreambuf_iterator<char>{input}, std::istreambuf_iterator<char>{}};
}

int main(int argc, char** argv) {
    assert(argc == 2);
    const auto base = fs::path(argv[1]) / "events.csv";
    SessionCsv csv(base, "id\n", 6);
    for (int i = 10; i < 18; ++i)
        csv.append(std::to_string(i) + "\n", true);
    assert(contents(base) == "id\n17\n");
    for (int i = 1; i <= 3; ++i)
        assert(contents(base.string() + "." + std::to_string(i)) ==
               "id\n" + std::to_string(17 - i) + "\n");
    assert(!fs::exists(base.string() + ".4"));
    fs::remove(base.string() + ".1");
    fs::remove(base.string() + ".3");
    csv.append("18\n", true);
    assert(contents(base) == "id\n18\n");
    assert(contents(base.string() + ".1") == "id\n17\n");
    assert(contents(base.string() + ".3") == "id\n15\n");

    const auto directPath = fs::path(argv[1]) / "direct.csv";
    SessionCsv direct(directPath, "id\n", 0);
    direct.append("1000000\n", true);
    assert(contents(directPath) == "id\n1000000\n");
    assert(!fs::exists(directPath.string() + ".1"));
}
