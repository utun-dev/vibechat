#include "../camera_access/rules.h"
#include "../camera_access/workflow.h"

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <sstream>
#include <stdexcept>

namespace {
using namespace CameraAccess;
namespace fs = std::filesystem;

void check(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void rejected(const std::function<void()>& operation, const char* message) {
    try { operation(); }
    catch (const std::exception&) { return; }
    throw std::runtime_error(message);
}

struct TestDirectory {
    fs::path path;
    TestDirectory() {
        auto temporary = (fs::temp_directory_path() / "utun-camera-access.XXXXXX").string();
        if (!mkdtemp(temporary.data())) throw std::runtime_error("mkdtemp a directory for the rules");
        path = temporary;
    }
    ~TestDirectory() {
        std::error_code error;
        fs::remove_all(path, error);
        if (error) std::cerr << "Remove fixture " << path << ": " << error.message() << '\n';
    }
};

std::string read(const fs::path& path) {
    std::ifstream file(path);
    check(bool(file), "Open test rule file");
    return {std::istreambuf_iterator<char>(file), {}};
}

void rules() {
    const TestDirectory directory;
    const auto own = directory.path / RuleFile, foreign = directory.path / "70-vibechat-uvc.rules";
    std::ofstream(foreign) << "# system rules\n";
    const Rule one{0x15aa, 0x1555, {false, "pci-0000:00:14.0-usb-0:1"}, 1000};
    const Rule two{0x15aa, 0x1555, {false, "pci-0000:00:14.0-usb-0:2"}, 1000};
    const Rule serial{0x0bda, 0x5844, {true, "camera-12"}, 1010};
    check(saveRule(directory.path, one), "Save first port ACL");
    const auto old = read(own);
    check(old.starts_with(RuleMarker), "Missing marker");
    check(!saveRule(directory.path, one) && read(own) == old, "Duplicate entry changed the file");
    check(saveRule(directory.path, two) && saveRule(directory.path, serial), "Save additional entries");
    const auto saved = read(own);
    const auto import = saved.find("IMPORT{builtin}=\"path_id\"");
    check(import != std::string::npos && import == saved.rfind("IMPORT{builtin}=\"path_id\""), "More than one port import for the same model");
    check(saved.find(ruleLine(one)) != std::string::npos && saved.find(ruleLine(two)) != std::string::npos, "Both physical ports are required");
    check(ruleLine(one).find("ENV{ID_PATH}==\"pci-0000:00:14.0-usb-0:1\"") != std::string::npos, "Expected exact ID_PATH");
    check(ruleLine(serial).find("ATTR{serial}==\"camera-12\"") != std::string::npos, "Expected exact serial");
    check(ruleLine(serial).ends_with("RUN+=\"/usr/bin/setfacl -m u:1010:rw -- $devnode\""), "Expected named user ACL");
    check(!literal("model?*"), "Wildcard identity accepted");
    auto invalid = one; invalid.selector.value = "abc\",RUN+=\"bad";
    rejected([&] { saveRule(directory.path, invalid); }, "Rule injection accepted");
    invalid = one; invalid.uid = 0;
    rejected([&] { saveRule(directory.path, invalid); }, "Root UID accepted");
    check(saved == read(own), "Rejected rule modified the file");
    check(resetRules(directory.path) && !resetRules(directory.path), "Reset is not idempotent");
    check(!fs::exists(own) && read(foreign) == "# system rules\n", "Reset affected the wrong files");
    std::ofstream(own) << "# admin rules\n";
    rejected([&] { saveRule(directory.path, one); }, "Overwrote unmarked rules");
    rejected([&] { resetRules(directory.path); }, "Removed unmarked rules");
    check(read(own) == "# admin rules\n", "Unmarked contents changed");
    fs::remove(own);
    fs::create_symlink(foreign, own);
    rejected([&] { saveRule(directory.path, one); }, "Overwrote a symlink");
    rejected([&] { resetRules(directory.path); }, "Removed a symlink");
    check(fs::is_symlink(own) && read(foreign) == "# system rules\n", "Foreign symlink contents changed");
}

void workflow(const std::string& answers, bool retry, const std::string& expected) {
    std::istringstream input(answers);
    std::ostringstream output;
    std::string actions;
    bool first = true;
    const Actions fake{
        [&] {
            actions += 's';
            return std::vector<std::string>{"Test camera at port 1", "Test camera at port 2"};
        },
        [&](size_t index) {
            check(index <= 1, "Invalid selected index");
            check(output.str().find("[д/Н]") == std::string::npos, "Prompted for udev before the ACL check");
            actions += char('1' + index);
            if (retry && first) { first = false; return false; }
            return true;
        },
        [&](size_t index) {
            check(output.str().find("[д/Н]") != std::string::npos, "Missing udev prompt");
            actions += char('a' + index);
        }
    };
    check(chooseAndGrant(input, output, fake) == 0, "Interactive run failed");
    check(actions == expected, "Unexpected sequence of scan, grant and persistence");
}
}

int main() {
    try {
        rules();
        workflow("not-a-number\n99\n2\nда\n", false, "s2b");
        workflow("1\n\n", false, "s1");
        workflow("1\n", false, "s1");
        workflow("0\n", false, "s");
        workflow("1\n2\nнет\n", true, "s1s2");
        std::cout << "Camera access rules and interactive workflow passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "Camera access test failed: " << error.what() << '\n';
        return 1;
    }
}
