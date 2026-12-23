#pragma once
#include <cctype>
#include <filesystem>
#include <string>
#include <string_view>

namespace wh::lsp_detail {

inline std::string to_lower_ascii(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

inline std::string canonicalize_dir(const std::string& dir) {
    std::string raw = dir.empty() ? "." : dir;
    std::error_code ec;
    std::filesystem::path abs_p = std::filesystem::absolute(std::filesystem::path(raw), ec);
    if (ec) return raw;
    std::filesystem::path canon = std::filesystem::weakly_canonical(abs_p, ec);
    if (ec) canon = abs_p;
    return canon.lexically_normal().generic_string();
}

} // namespace wh::lsp_detail
