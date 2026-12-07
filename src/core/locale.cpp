#include "core/locale.hpp"

#include <fstream>
#include <sstream>

#include <nlohmann/json.hpp>

namespace tetherless::core {

Result<LocaleTable> LocaleTable::parse_json(std::string_view json_text) {
    try {
        const auto parsed = nlohmann::json::parse(json_text.begin(), json_text.end());
        if (!parsed.is_object()) {
            return Result<LocaleTable>::err("Expected JSON object in locale file");
        }

        LocaleTable table{};
        table.entries_.reserve(parsed.size());
        for (const auto& [k, v] : parsed.items()) {
            if (!v.is_string()) {
                return Result<LocaleTable>::err("Locale entry '" + k + "' must be a string");
            }
            table.entries_.emplace(k, v.get<std::string>());
        }
        return Result<LocaleTable>::ok(std::move(table));
    } catch (const nlohmann::json::exception& ex) {
        return Result<LocaleTable>::err(std::string("Locale JSON parse error: ") + ex.what());
    }
}

Result<LocaleTable> LocaleTable::load_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return Result<LocaleTable>::err("Failed to open locale file: " + path.string());
    }
    std::ostringstream ss;
    ss << file.rdbuf();
    return parse_json(ss.str());
}

bool LocaleTable::contains(std::string_view key) const {
    return entries_.find(std::string(key)) != entries_.end();
}

std::string LocaleTable::get(std::string_view key) const {
    const auto it = entries_.find(std::string(key));
    if (it == entries_.end()) {
        return "[MISSING:" + std::string(key) + "]";
    }
    return it->second;
}

std::string LocaleTable::format(std::string_view key,
                                std::initializer_list<std::string_view> args) const {
    const std::string tmpl = get(key);
    std::string out;
    out.reserve(tmpl.size() + 32);

    auto arg_it = args.begin();
    std::size_t pos{0};
    while (pos < tmpl.size()) {
        if (pos + 1 < tmpl.size() && tmpl[pos] == '{' && tmpl[pos + 1] == '}' && arg_it != args.end()) {
            out.append(*arg_it);
            ++arg_it;
            pos += 2;
        } else {
            out.push_back(tmpl[pos]);
            ++pos;
        }
    }
    return out;
}

}  // namespace tetherless::core
