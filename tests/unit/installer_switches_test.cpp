// The installer's DLSS and FSR switches once got an (i) button inside their label. A label works its FIRST control unless it
// names one, so every click on a switch pressed the (i) and the switch never moved (dd3a2307). This reads the real page.
#include "test_support.hpp"
#include <fstream>
#include <iterator>
#include <string>

namespace {
std::string Attribute(const std::string& tag, const std::string& name)
{
    const size_t at = tag.find(" " + name + "=\"");
    if (at == std::string::npos) return {};
    const size_t from = at + name.size() + 3;
    return tag.substr(from, tag.find('"', from) - from);
}
std::string Read(const char* path)
{
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
} // namespace

int main() { return test::run({
    {"every switch that shares its label with a button is named by that label", [] {
        const std::string page = Read(NA_INSTALLER_PAGE);
        CHECK(!page.empty());
        unsigned switches = 0;
        for (size_t at = page.find("<label"); at != std::string::npos; at = page.find("<label", at + 1)) {
            const std::string label = page.substr(at, page.find("</label>", at) - at);
            const size_t box = label.find("<input type=\"checkbox\"");
            if (box == std::string::npos) continue;
            ++switches;
            const std::string id = Attribute(label.substr(box, label.find('>', box) - box), "id");
            CHECK(!id.empty());
            if (label.find("<button") < box) CHECK(Attribute(label.substr(0, label.find('>')), "for") == id);
        }
        CHECK(switches >= 2); // DLSS and FSR
    }},
}); }
