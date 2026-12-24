#include "harness/diagnostics.hpp"

#include <charconv>
#include <map>

namespace wh {
namespace {
using View = std::string_view;
constexpr View header = "[ERROR_DIAGNOSTICS]\n";
constexpr View footer = "[/ERROR_DIAGNOSTICS]\n";

View trim(View s) {
    const auto start = s.find_first_not_of(" \t\r");
    return start == View::npos ? View{} : s.substr(start, s.find_last_not_of(" \t\r") - start + 1);
}

uint32_t number(View& s) {
    uint32_t n = 0;
    if (s.empty()) return 0;
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), n);
    if (ec != std::errc{}) return 0;
    s.remove_prefix(end - s.data());
    return n;
}

struct Location {
    View file;
    uint32_t line = 0, col = 0;
    View rest;
};

// Each attempted numeric parse consumes a disjoint run of digits, including on malformed lines.
Location location(View s) {
    for (size_t i = 1; i < s.size(); ++i) {
        if (s[i] != ':') continue;
        View tail = s.substr(i + 1);
        uint32_t line = number(tail);
        if (!line || (!tail.empty() && tail.front() != ':')) continue;
        uint32_t col = 0;
        if (!tail.empty()) {
            tail.remove_prefix(1);
            View after = tail;
            auto n = number(after);
            if (n && (after.empty() || after.front() == ':')) {
                col = n;
                tail = after.empty() ? after : after.substr(1);
            }
        }
        return {trim(s.substr(0, i)), line, col, trim(tail)};
    }
    return {};
}

std::string render(View file, uint32_t line, View message) {
    std::string row(file);
    if (line) row += ":" + std::to_string(line);
    row += ": ";
    row += message;
    row += '\n';
    return row;
}

// A byte trie gives a bounded (256-way) lookup per byte, even with adversarial keys.
class Seen {
    std::vector<std::map<unsigned char, size_t>> edges_{1};
public:
    bool insert(View file, uint32_t line, View message) {
        size_t node = 0;
        auto step = [&](unsigned char c) {
            const auto [it, fresh] = edges_[node].emplace(c, edges_.size());
            node = it->second;
            if (fresh) edges_.emplace_back();
            return fresh;
        };
        for (unsigned char c : std::to_string(file.size())) step(c);
        step(':');
        for (unsigned char c : file) step(c);
        for (unsigned char c : std::to_string(line)) step(c);
        step(':');
        for (unsigned char c : message) step(c);
        return step('\n');
    }
};

std::string strip_colors(View text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '\033' && text.substr(i + 1).starts_with('[')) {
            i += 2;
            while (i < text.size() && text[i] >= ' ' && text[i] <= '?') ++i;
            if (i == text.size()) break;
            if (text[i] >= '@' && text[i] <= '~') continue;
        }
        out += text[i];
    }
    return out;
}
} // namespace

std::vector<DiagnosticEntry> extract_error_diagnostics(View output, size_t max_items, size_t max_bytes) {
    std::vector<DiagnosticEntry> result;
    if (!max_items || max_bytes <= header.size() + footer.size()) return result;
    max_bytes -= header.size() + footer.size();
    std::string plain;
    if (output.find('\033') != View::npos) {
        plain = strip_colors(output);
        output = plain;
    }
    Seen seen;
    auto add = [&](Location loc, View msg) {
        if (result.size() >= max_items || loc.file.empty() || msg.empty() ||
            loc.file.size() > max_bytes || msg.size() > max_bytes - loc.file.size()) return;
        const size_t bytes = render(loc.file, loc.line, msg).size();
        if (bytes > max_bytes || !seen.insert(loc.file, loc.line, msg)) return;
        result.push_back({std::string(loc.file), loc.line, std::string(msg), loc.col});
        max_bytes -= bytes;
    };

    Location python, frame;
    View rust, suite, js;
    auto flush_suite = [&] {
        if (frame.line && (!suite.empty() || !js.empty())) add(frame, js.empty() ? "FAIL" : js);
        else if (!suite.empty()) add({suite, 0, 0, {}}, js.empty() ? "FAIL" : js);
        suite = js = {};
        frame = {};
    };
    while (!output.empty() && result.size() < max_items && max_bytes > 0) {
        auto end = output.find('\n');
        View raw = output.substr(0, end);
        output.remove_prefix(end == View::npos ? output.size() : end + 1);
        View s = trim(raw);
        if (s.empty()) continue;

        if (s.starts_with("File \"")) {
            const auto quote = s.find("\", line ", 6);
            if (quote != View::npos) {
                View tail = s.substr(quote + 8);
                python = {s.substr(6, quote - 6), number(tail), 0, {}};
            }
            continue;
        }
        auto type = s.substr(0, s.find(':'));
        const bool exception = type.ends_with("Error") || type.ends_with("Exception");
        if (python.line && (exception || (raw.front() != ' ' && raw.front() != '\t'))) {
            add(python, s);
            python = {};
            continue;
        }
        if (s.starts_with("error[") || s.starts_with("error:")) {
            rust = s;
            continue;
        }
        if (s.starts_with("-->") && !rust.empty()) {
            add(location(trim(s.substr(3))), rust);
            rust = {};
            continue;
        }
        if (s.starts_with("FAIL ")) {
            flush_suite();
            suite = trim(s.substr(5));
            continue;
        }
        if (exception && s.size() > type.size() && type.find(' ') == View::npos) {
            js = s;
            if (frame.line) flush_suite();
            continue;
        }
        if (s.starts_with("at ") && (!js.empty() || !suite.empty())) {
            auto path = trim(s.substr(3));
            const auto open = path.rfind('(');
            if (open != View::npos && path.ends_with(')')) path = path.substr(open + 1, path.size() - open - 2);
            if (!frame.line) frame = location(path);
            if (frame.line && !js.empty()) flush_suite();
            continue;
        }
        const auto fail = s.find("[FAIL] ");
        if (fail != View::npos) {
            View body = trim(s.substr(fail + 7));
            const auto open = body.rfind('(');
            if (open != View::npos && body.ends_with(')')) {
                auto loc = location(body.substr(open + 1, body.size() - open - 2));
                if (loc.line) {
                    add(loc, trim(body.substr(0, open)));
                    continue;
                }
            }
            auto loc = location(body);
            add(loc, loc.rest);
            continue;
        }
        auto loc = location(s);
        if (loc.line && (loc.rest.starts_with("error:") || loc.rest.starts_with("fatal error:") ||
                         loc.rest.starts_with("undefined reference") || loc.file.ends_with(".go"))) {
            if (loc.rest.starts_with("undefined reference")) {
                if (auto prefix = loc.file.rfind(": "); prefix != View::npos) loc.file.remove_prefix(prefix + 2);
            }
            add(loc, loc.rest);
        } else if (auto pos = s.find("undefined reference"); pos != View::npos) {
            // GNU ld also emits "object.o:(.text+...): undefined reference ...".
            auto obj = trim(s.substr(0, pos));
            if (auto last = obj.rfind(": "); last != View::npos) obj.remove_prefix(last + 2);
            add({obj.substr(0, obj.find(':')), 0, 0, {}}, s.substr(pos));
        }
    }
    flush_suite();
    return result;
}

std::string format_error_diagnostics_block(const std::vector<DiagnosticEntry>& diags) {
    if (diags.empty()) return {};
    std::string block(header);
    for (const auto& d : diags) block += render(d.file, d.line, d.message);
    block += footer;
    return block;
}
} // namespace wh
