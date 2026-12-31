// [hooks] end to end: the translator binary on a two-function program, one in the main image and
// one in a file loaded from the disc.
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

#include <doctest.h>

namespace {

namespace fs = std::filesystem;

struct Run {
    int status;
    std::string main_cpp, file_cpp;
};

std::string slurp(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

Run translate(const std::string& name, const std::string& hooks) {
    const fs::path dir = fs::temp_directory_path() / ("dream_translator_hooks_" + name);
    fs::remove_all(dir);
    fs::create_directories(dir);
    // rts; nop -- padded so both functions sit at the start of a 32-byte image
    std::string code("\x0B\x00\x09\x00", 4);
    code.resize(32, '\0');
    std::ofstream(dir / "main.bin", std::ios::binary) << code;
    std::ofstream(dir / "OVL.BIN", std::ios::binary) << code;
    std::ofstream(dir / "x.toml") << "[game]\nid = \"x\"\ntitle = \"X\"\n"
                                     "[binary]\npath = \"main.bin\"\nload_address = 0x8C010000\n"
                                     "entry = 0x8C010000\n"
                                     "[[relocations]]\nfile = \"OVL.BIN\"\ndest = 0x8C400000\n"
                                     "entries = [0x8C400000]\n[hooks]\n"
                                  << hooks;
    const std::string cmd = std::string("\"") + DREAM_TRANSLATE + "\" game --config \"" +
                            (dir / "x.toml").string() + "\" --out-dir \"" +
                            (dir / "gen").string() + "\"";
#ifdef _WIN32
    Run r{std::system(("\"" + cmd + "\"").c_str()), {}, {}};  // cmd.exe strips the outer quotes
#else
    Run r{std::system(cmd.c_str()), {}, {}};
#endif
    if (fs::exists(dir / "gen"))
        for (const auto& e : fs::directory_iterator(dir / "gen"))
            if (e.path().extension() == ".cpp")
                (e.path().stem() == "x" ? r.main_cpp : r.file_cpp) += slurp(e.path());
    fs::remove_all(dir);
    return r;
}

bool has(const std::string& text, const char* what) { return text.find(what) != std::string::npos; }

}  // namespace

TEST_CASE("hooks: a file prefix hooks the code loaded from that file only") {
    const Run r = translate("file", "0x8C400000 = \"OVL.BIN:in_file@entry\"\n"
                                    "0x8C010000 = \"in_main@exit\"\n");
    REQUIRE(r.status == 0);
    CHECK(has(r.file_cpp, "dream_hook_entry_in_file"));
    CHECK_FALSE(has(r.file_cpp, "dream_hook_exit_in_file"));
    CHECK_FALSE(has(r.file_cpp, "in_main"));
    CHECK(has(r.main_cpp, "dream_hook_exit_in_main"));
    CHECK_FALSE(has(r.main_cpp, "in_file"));
}

TEST_CASE("hooks: one that could never fire stops the translation") {
    CHECK(translate("unknown", "0x8C400000 = \"NOPE.BIN:h\"\n").status != 0);
    CHECK(translate("noprefix", "0x8C400000 = \"h\"\n").status != 0);
    CHECK(translate("notentry", "0x8C400002 = \"OVL.BIN:h\"\n").status != 0);
}
