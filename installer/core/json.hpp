// Small JSON reader and string writer for the desktop installer (catalog, install records, launcher files,
// messages to and from the window). UTF-8 in, UTF-8 out. No dependencies.
#pragma once
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace na::json {

struct Value {
    enum Type { Null, Bool, Num, Str, Arr, Obj } type = Null;
    bool b = false;
    double n = 0;
    std::string s;
    std::vector<Value> a;
    std::vector<std::pair<std::string, Value>> o;

    const Value* get(std::string_view key) const;
    std::string str(std::string_view key, std::string_view fallback = {}) const;
    bool boolean(std::string_view key, bool fallback = false) const;
    bool has(std::string_view key) const { return get(key) != nullptr; }
};

// False when the text is not JSON. A leading byte-order mark is skipped.
bool parse(std::string_view text, Value& out);
// The text as a JSON string, quotes included.
std::string quote(std::string_view text);

} // namespace na::json
