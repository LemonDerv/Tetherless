#pragma once

#include <cstddef>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <string_view>
#include <unordered_map>

#include "core/result.hpp"

namespace tetherless::core {

// Safe JSON locale repository (compatible with SeamlessCoop/locale/*.json).
// Never aborts on missing keys or mismatched placeholder counts.
class LocaleTable {
public:
    [[nodiscard]] static Result<LocaleTable> parse_json(std::string_view json_text);
    [[nodiscard]] static Result<LocaleTable> load_file(const std::filesystem::path& path);

    [[nodiscard]] std::string get(std::string_view key) const;
    [[nodiscard]] std::string format(std::string_view key,
                                     std::initializer_list<std::string_view> args) const;

    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    [[nodiscard]] bool contains(std::string_view key) const;

private:
    std::unordered_map<std::string, std::string> entries_;
};

}  // namespace tetherless::core
