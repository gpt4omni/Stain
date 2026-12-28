#include "keyring.h"

#include <cassert>
#include <cstdlib>
#include <string_view>

int main(int argc, char** argv) {
    using namespace stain::keyring;
    if (argc != 2 || !std::getenv("STAIN_TEST_BUS")) return 2;
    std::string_view mode(argv[1]);
    const std::string a = "stain-test-a", b = "stain-test-b";
    const std::string data = R"({"example":"☀"})";
    std::string out = "stale";
    if (mode == "save") {
        assert(load(a, out) == Result::missing && out.empty());
        assert(save(a, "{}") && save(a, data));
        assert(load(b, out) == Result::missing);
        assert(save(b, "{}"));
        assert(!save(a, std::string(128 * 1024 + 1, 'a')));
        assert(!save(a, std::string("a\0b", 3)));
    } else if (mode == "restore") {
        assert(load(a, out) == Result::ok && out == data);
        assert(erase(a) && erase(a));
        assert(load(a, out) == Result::missing && out.empty());
        assert(load(b, out) == Result::ok && out == "{}");
    } else if (mode == "unavailable") {
        assert(load(b, out) == Result::unavailable && out.empty());
        assert(!save(a, data) && !erase(b));
    } else {
        return 2;
    }
}
