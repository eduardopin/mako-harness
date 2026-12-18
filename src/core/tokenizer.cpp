#include "harness/tokenizer.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string_view>

namespace wh {

namespace {

constexpr uint32_t kGgufTypeUint8   = 0;
constexpr uint32_t kGgufTypeInt8    = 1;
constexpr uint32_t kGgufTypeUint16  = 2;
constexpr uint32_t kGgufTypeInt16   = 3;
constexpr uint32_t kGgufTypeUint32  = 4;
constexpr uint32_t kGgufTypeInt32   = 5;
constexpr uint32_t kGgufTypeFloat32 = 6;
constexpr uint32_t kGgufTypeBool    = 7;
constexpr uint32_t kGgufTypeString  = 8;
constexpr uint32_t kGgufTypeArray   = 9;
constexpr uint32_t kGgufTypeUint64  = 10;
constexpr uint32_t kGgufTypeInt64   = 11;
constexpr uint32_t kGgufTypeFloat64 = 12;

template <typename T>
bool read_le(std::ifstream& in, T& out) {
    uint8_t buf[sizeof(T)]{};
    in.read(reinterpret_cast<char*>(buf), sizeof(T));
    if (!in) return false;
    uint64_t val = 0;
    for (size_t i = 0; i < sizeof(T); ++i) {
        val |= (static_cast<uint64_t>(buf[i]) << (i * 8));
    }
    out = static_cast<T>(val);
    return true;
}

bool read_gguf_string(std::ifstream& in, std::string& out) {
    uint64_t len = 0;
    if (!read_le(in, len)) return false;
    if (len > 64ull * 1024ull * 1024ull) return false;
    out.resize(static_cast<size_t>(len));
    if (len > 0) {
        in.read(out.data(), static_cast<std::streamsize>(len));
        if (!in) return false;
    }
    return true;
}

size_t gguf_scalar_size(uint32_t vtype) {
    switch (vtype) {
        case kGgufTypeUint8:
        case kGgufTypeInt8:
        case kGgufTypeBool:    return 1;
        case kGgufTypeUint16:
        case kGgufTypeInt16:   return 2;
        case kGgufTypeUint32:
        case kGgufTypeInt32:
        case kGgufTypeFloat32: return 4;
        case kGgufTypeUint64:
        case kGgufTypeInt64:
        case kGgufTypeFloat64: return 8;
        default:               return 0;
    }
}

bool skip_gguf_value(std::ifstream& in, uint32_t vtype, int depth) {
    if (depth > 8) return false;
    size_t sz = gguf_scalar_size(vtype);
    if (sz > 0) {
        in.seekg(static_cast<std::streamoff>(sz), std::ios::cur);
        return static_cast<bool>(in);
    }
    if (vtype == kGgufTypeString) {
        uint64_t len = 0;
        if (!read_le(in, len) || len > 64ull * 1024ull * 1024ull) return false;
        in.seekg(static_cast<std::streamoff>(len), std::ios::cur);
        return static_cast<bool>(in);
    }
    if (vtype == kGgufTypeArray) {
        uint32_t elem_type = 0;
        uint64_t count = 0;
        if (!read_le(in, elem_type) || !read_le(in, count)) return false;
        if (count > 16000000ull) return false;
        size_t esz = gguf_scalar_size(elem_type);
        if (esz > 0) {
            in.seekg(static_cast<std::streamoff>(count * esz), std::ios::cur);
            return static_cast<bool>(in);
        }
        for (uint64_t i = 0; i < count; ++i) {
            if (!skip_gguf_value(in, elem_type, depth + 1)) return false;
        }
        return true;
    }
    return false;
}

std::string replace_spaces_sp(const std::string& raw) {
    std::string out;
    out.reserve(raw.size() + 16);
    for (char c : raw) {
        if (c == ' ') out += "\xE2\x96\x81";
        else out.push_back(c);
    }
    return out;
}

size_t utf8_char_len(unsigned char c) {
    if ((c & 0x80u) == 0)    return 1;
    if ((c & 0xE0u) == 0xC0u) return 2;
    if ((c & 0xF0u) == 0xE0u) return 3;
    if ((c & 0xF8u) == 0xF0u) return 4;
    return 1;
}

void pretokenize_bpe(const std::string& text, std::vector<std::string>& pieces) {
    size_t i = 0;
    const size_t n = text.size();
    auto is_letter = [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c >= 0x80;
    };
    auto is_digit = [](unsigned char c) { return c >= '0' && c <= '9'; };
    auto is_ws    = [](unsigned char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };

    while (i < n) {
        unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == '\r' || c == '\n') {
            size_t j = i;
            while (j < n && (text[j] == '\r' || text[j] == '\n')) ++j;
            pieces.push_back(text.substr(i, j - i));
            i = j;
        } else if (c == ' ' && i + 1 < n && is_letter(static_cast<unsigned char>(text[i + 1]))) {
            size_t j = i + 1;
            while (j < n && is_letter(static_cast<unsigned char>(text[j]))) ++j;
            pieces.push_back(text.substr(i, j - i));
            i = j;
        } else if (is_letter(c)) {
            size_t j = i + 1;
            while (j < n && is_letter(static_cast<unsigned char>(text[j]))) ++j;
            pieces.push_back(text.substr(i, j - i));
            i = j;
        } else if (is_digit(c)) {
            size_t j = i + 1;
            while (j < n && is_digit(static_cast<unsigned char>(text[j])) && (j - i) < 3) ++j;
            pieces.push_back(text.substr(i, j - i));
            i = j;
        } else if (is_ws(c)) {
            size_t j = i + 1;
            while (j < n && text[j] == text[i] &&
                   !(j + 1 < n && !is_ws(static_cast<unsigned char>(text[j + 1])))) {
                ++j;
            }
            pieces.push_back(text.substr(i, j - i));
            i = j;
        } else {
            size_t j = i + 1;
            while (j < n && !is_letter(static_cast<unsigned char>(text[j])) &&
                   !is_digit(static_cast<unsigned char>(text[j])) &&
                   !is_ws(static_cast<unsigned char>(text[j]))) {
                ++j;
            }
            pieces.push_back(text.substr(i, j - i));
            i = j;
        }
    }
}

int32_t hash_piece(std::string_view piece) {
    uint32_t h = 2166136261u;
    for (unsigned char c : piece) {
        h ^= static_cast<uint32_t>(c);
        h *= 16777619u;
    }
    int32_t id = static_cast<int32_t>(h & 0x7FFFFFFFu);
    return id == 0 ? 1 : id;
}

bool is_two_char_op(char a, char b) {
    if ((a == '=' && b == '=') || (a == '!' && b == '=') ||
        (a == '<' && b == '=') || (a == '>' && b == '=') ||
        (a == '&' && b == '&') || (a == '|' && b == '|') ||
        (a == '-' && b == '>') || (a == ':' && b == ':') ||
        (a == '<' && b == '<') || (a == '>' && b == '>') ||
        (a == '+' && b == '+') || (a == '-' && b == '-') ||
        (a == '+' && b == '=') || (a == '-' && b == '=') ||
        (a == '*' && b == '=') || (a == '/' && b == '=') ||
        (a == '/' && b == '/') || (a == '/' && b == '*') ||
        (a == '*' && b == '/')) {
        return true;
    }
    return false;
}

} // namespace

FastTokenizer::FastTokenizer() {
    init_gpt2_byte_table();
}

bool FastTokenizer::load_gguf_vocab(const std::string& gguf_path) {
    std::ifstream in(gguf_path, std::ios::binary);
    if (!in.is_open()) return false;

    char magic[4]{};
    in.read(magic, 4);
    if (!in || magic[0] != 'G' || magic[1] != 'G' || magic[2] != 'U' || magic[3] != 'F') {
        return false;
    }

    uint32_t version = 0;
    uint64_t tensor_count = 0;
    uint64_t kv_count = 0;
    if (!read_le(in, version) || (version != 2u && version != 3u)) return false;
    if (!read_le(in, tensor_count)) return false;
    if (!read_le(in, kv_count)) return false;
    if (kv_count > 1000000ull) return false;

    std::vector<std::string> tokens;
    std::vector<std::string> merges;
    std::vector<int32_t>     token_types;
    std::string              gguf_model;
    int32_t                  unk_id = 0;
    bool                     has_unk = false;

    for (uint64_t i = 0; i < kv_count; ++i) {
        std::string key;
        if (!read_gguf_string(in, key)) return false;

        uint32_t vtype = 0;
        if (!read_le(in, vtype)) return false;

        if (key == "tokenizer.ggml.tokens" && vtype == kGgufTypeArray) {
            uint32_t elem_type = 0;
            uint64_t count = 0;
            if (!read_le(in, elem_type) || !read_le(in, count)) return false;
            if (elem_type != kGgufTypeString || count > 2000000ull) return false;
            tokens.resize(static_cast<size_t>(count));
            for (uint64_t k = 0; k < count; ++k) {
                if (!read_gguf_string(in, tokens[static_cast<size_t>(k)])) return false;
            }
        } else if (key == "tokenizer.ggml.merges" && vtype == kGgufTypeArray) {
            uint32_t elem_type = 0;
            uint64_t count = 0;
            if (!read_le(in, elem_type) || !read_le(in, count)) return false;
            if (elem_type != kGgufTypeString || count > 4000000ull) return false;
            merges.resize(static_cast<size_t>(count));
            for (uint64_t k = 0; k < count; ++k) {
                if (!read_gguf_string(in, merges[static_cast<size_t>(k)])) return false;
            }
        } else if (key == "tokenizer.ggml.token_type" && vtype == kGgufTypeArray) {
            uint32_t elem_type = 0;
            uint64_t count = 0;
            if (!read_le(in, elem_type) || !read_le(in, count)) return false;
            if (elem_type != kGgufTypeInt32 || count > 2000000ull) return false;
            token_types.resize(static_cast<size_t>(count));
            for (uint64_t k = 0; k < count; ++k) {
                if (!read_le(in, token_types[static_cast<size_t>(k)])) return false;
            }
        } else if (key == "tokenizer.ggml.model" && vtype == kGgufTypeString) {
            if (!read_gguf_string(in, gguf_model)) return false;
        } else if (key == "tokenizer.ggml.unknown_token_id" &&
                   (vtype == kGgufTypeUint32 || vtype == kGgufTypeInt32)) {
            uint32_t u = 0;
            if (!read_le(in, u)) return false;
            unk_id = static_cast<int32_t>(u);
            has_unk = true;
        } else {
            if (!skip_gguf_value(in, vtype, 0)) return false;
        }
    }

    if (tokens.empty()) return false;

    vocab_.clear();
    vocab_.reserve(tokens.size() * 2);
    id_to_token_ = std::move(tokens);
    merges_.clear();
    special_tokens_.clear();
    max_token_len_ = 0;
    gguf_model_ = std::move(gguf_model);

    for (size_t idx = 0; idx < id_to_token_.size(); ++idx) {
        const std::string& tok = id_to_token_[idx];
        int32_t id = static_cast<int32_t>(idx);
        if (!tok.empty()) {
            vocab_.emplace(tok, id);
            if (tok.size() > max_token_len_) max_token_len_ = tok.size();
        }
        bool is_ctrl = (idx < token_types.size() && token_types[idx] == 3);
        bool looks_special = (tok.size() >= 4 && tok.compare(0, 2, "<|") == 0 &&
                              tok.compare(tok.size() - 2, 2, "|>") == 0);
        if ((is_ctrl || looks_special) && !tok.empty()) {
            special_tokens_.emplace_back(tok, id);
        }
        if (!has_unk && (tok == "<unk>" || tok == "[UNK]" || tok == "<|unk|>")) {
            unk_id = id;
            has_unk = true;
        }
    }

    std::sort(special_tokens_.begin(), special_tokens_.end(),
              [](const auto& a, const auto& b) {
                  if (a.first.size() != b.first.size()) return a.first.size() > b.first.size();
                  return a.first < b.first;
              });

    merges_.reserve(merges.size() * 2);
    for (size_t idx = 0; idx < merges.size(); ++idx) {
        merges_.emplace(merges[idx], static_cast<int32_t>(idx));
    }

    unk_id_ = (unk_id >= 0 && static_cast<size_t>(unk_id) < id_to_token_.size()) ? unk_id : 0;

    bool has_gpt2_space = (vocab_.find("\xC4\xA0") != vocab_.end());
    bool has_sp_space   = (vocab_.find("\xE2\x96\x81") != vocab_.end());
    uses_gpt2_byte_level_ = (gguf_model_ == "gpt2") || (has_gpt2_space && !merges_.empty());
    uses_sentencepiece_   = !uses_gpt2_byte_level_ &&
                            (gguf_model_ == "llama" || (has_sp_space && vocab_.find(" ") == vocab_.end()));

    has_gguf_ = true;
    calibration_scale_.store(1.0, std::memory_order_relaxed);
    return true;
}

std::string FastTokenizer::decode_token(int32_t id) const {
    if (!has_gguf_ || id < 0 || static_cast<size_t>(id) >= id_to_token_.size()) return {};
    return id_to_token_[static_cast<size_t>(id)];
}

std::vector<int32_t> FastTokenizer::encode(const std::string& text) const {
    if (text.empty()) return {};
    if (has_gguf_) {
        return encode_gguf(text);
    }
    return encode_fallback(text);
}

uint32_t FastTokenizer::count_tokens(const std::string& text) const {
    if (text.empty()) return 0;
    uint32_t raw = static_cast<uint32_t>(encode(text).size());
    if (has_gguf_) return raw;
    double scale = calibration_scale_.load(std::memory_order_relaxed);
    double scaled = std::round(static_cast<double>(raw) * scale);
    return scaled < 1.0 ? 1u : static_cast<uint32_t>(scaled);
}

uint32_t FastTokenizer::count_message_tokens(const Message& m) const {
    uint32_t total = 4u;
    total += count_tokens(m.content);
    if (!m.wire_suffix.empty()) {
        total += 1u + count_tokens(m.wire_suffix);
    }
    if (!m.reasoning.empty()) {
        total += 2u + count_tokens(m.reasoning);
    }
    if (!m.tool_name.empty()) {
        total += 1u + count_tokens(m.tool_name);
    }
    if (!m.tool_call_id.empty()) {
        total += 1u + count_tokens(m.tool_call_id);
    }
    for (const auto& tc : m.tool_calls) {
        total += 4u + count_tokens(tc.name) + count_tokens(tc.arguments_json);
    }
    return total;
}

uint32_t FastTokenizer::count_messages_tokens(const std::vector<Message>& msgs) const {
    if (msgs.empty()) return 0;
    uint32_t total = 3u;
    for (const auto& m : msgs) {
        total += count_message_tokens(m);
    }
    return total;
}

void FastTokenizer::reconcile_usage(uint32_t estimated, uint32_t actual) {
    if (has_gguf_ || estimated == 0 || actual == 0) return;
    double cur = calibration_scale_.load(std::memory_order_relaxed);
    double ratio = static_cast<double>(actual) / static_cast<double>(estimated);
    double target = cur * ratio;
    constexpr double kAlpha = 0.5;
    double updated = cur * (1.0 - kAlpha) + target * kAlpha;
    if (updated < 0.25) updated = 0.25;
    if (updated > 4.0)  updated = 4.0;
    calibration_scale_.store(updated, std::memory_order_relaxed);
}

void FastTokenizer::init_gpt2_byte_table() {
    std::vector<int> bs;
    bs.reserve(256);
    for (int b = '!'; b <= '~'; ++b) bs.push_back(b);
    for (int b = 0xA1; b <= 0xAC; ++b) bs.push_back(b);
    for (int b = 0xAE; b <= 0xFF; ++b) bs.push_back(b);
    std::vector<int> cs = bs;
    int n = 0;
    for (int b = 0; b < 256; ++b) {
        if (std::find(bs.begin(), bs.end(), b) == bs.end()) {
            bs.push_back(b);
            cs.push_back(256 + n);
            ++n;
        }
    }
    for (size_t i = 0; i < bs.size(); ++i) {
        int cp = cs[i];
        std::string u8;
        if (cp < 0x80) {
            u8.push_back(static_cast<char>(cp));
        } else {
            u8.push_back(static_cast<char>(0xC0 | (cp >> 6)));
            u8.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
        }
        byte_to_u8_[bs[i]] = std::move(u8);
    }
}

std::string FastTokenizer::bytes_to_bpe_str(const std::string& raw) const {
    std::string out;
    out.reserve(raw.size() * 2);
    for (unsigned char c : raw) out += byte_to_u8_[c];
    return out;
}

int32_t FastTokenizer::lookup_or_byte_fallback(const std::string& sym) const {
    auto it = vocab_.find(sym);
    if (it != vocab_.end()) return it->second;
    if (sym.size() == 1) {
        char hex_tok[8];
        std::snprintf(hex_tok, sizeof(hex_tok), "<0x%02X>", static_cast<unsigned char>(sym[0]));
        auto bit = vocab_.find(hex_tok);
        if (bit != vocab_.end()) return bit->second;
    }
    return unk_id_;
}

void FastTokenizer::bpe_encode_piece(const std::string& piece, std::vector<int32_t>& out) const {
    if (piece.empty()) return;
    std::string mapped = uses_gpt2_byte_level_
                             ? bytes_to_bpe_str(piece)
                             : (uses_sentencepiece_ ? replace_spaces_sp(piece) : piece);

    std::vector<std::string> syms;
    for (size_t i = 0; i < mapped.size();) {
        size_t len = utf8_char_len(static_cast<unsigned char>(mapped[i]));
        if (i + len > mapped.size()) len = 1;
        syms.push_back(mapped.substr(i, len));
        i += len;
    }

    while (syms.size() > 1) {
        int32_t best_rank = INT32_MAX;
        size_t best_idx = SIZE_MAX;
        for (size_t i = 0; i + 1 < syms.size(); ++i) {
            std::string pair;
            pair.reserve(syms[i].size() + 1 + syms[i + 1].size());
            pair += syms[i];
            pair.push_back(' ');
            pair += syms[i + 1];
            auto it = merges_.find(pair);
            if (it != merges_.end() && it->second < best_rank) {
                best_rank = it->second;
                best_idx = i;
            }
        }
        if (best_idx == SIZE_MAX) break;
        syms[best_idx] += syms[best_idx + 1];
        syms.erase(syms.begin() + static_cast<std::ptrdiff_t>(best_idx + 1));
    }

    for (const auto& s : syms) {
        out.push_back(lookup_or_byte_fallback(s));
    }
}

void FastTokenizer::longest_match_encode(const std::string& span, std::vector<int32_t>& out) const {
    if (span.empty()) return;
    std::string mapped = uses_gpt2_byte_level_
                             ? bytes_to_bpe_str(span)
                             : (uses_sentencepiece_ ? replace_spaces_sp(span) : span);

    size_t i = 0;
    const size_t n = mapped.size();
    const size_t max_len = std::max<size_t>(1, max_token_len_);
    while (i < n) {
        size_t try_len = std::min(max_len, n - i);
        bool matched = false;
        for (size_t len = try_len; len >= 1; --len) {
            auto it = vocab_.find(mapped.substr(i, len));
            if (it != vocab_.end()) {
                out.push_back(it->second);
                i += len;
                matched = true;
                break;
            }
        }
        if (!matched) {
            size_t clen = utf8_char_len(static_cast<unsigned char>(mapped[i]));
            if (i + clen > n) clen = 1;
            out.push_back(lookup_or_byte_fallback(mapped.substr(i, clen)));
            i += clen;
        }
    }
}

void FastTokenizer::encode_gguf_plain(const std::string& span, std::vector<int32_t>& out) const {
    if (span.empty()) return;
    if (!merges_.empty()) {
        if (uses_gpt2_byte_level_) {
            std::vector<std::string> pieces;
            pretokenize_bpe(span, pieces);
            for (const auto& p : pieces) bpe_encode_piece(p, out);
        } else {
            bpe_encode_piece(span, out);
        }
    } else {
        longest_match_encode(span, out);
    }
}

std::vector<int32_t> FastTokenizer::encode_gguf(const std::string& text) const {
    std::vector<int32_t> out;
    out.reserve(text.size() / 3 + 4);

    if (special_tokens_.empty()) {
        encode_gguf_plain(text, out);
        return out;
    }

    size_t pos = 0;
    const size_t n = text.size();
    while (pos < n) {
        size_t earliest = n;
        size_t match_len = 0;
        int32_t match_id = -1;
        for (const auto& [st, sid] : special_tokens_) {
            size_t found = text.find(st, pos);
            if (found != std::string::npos) {
                if (found < earliest || (found == earliest && st.size() > match_len)) {
                    earliest = found;
                    match_len = st.size();
                    match_id = sid;
                }
            }
        }
        if (earliest > pos) {
            encode_gguf_plain(text.substr(pos, earliest - pos), out);
        }
        if (earliest < n && match_id >= 0) {
            out.push_back(match_id);
            pos = earliest + match_len;
        } else {
            break;
        }
    }
    return out;
}

std::vector<int32_t> FastTokenizer::encode_fallback(const std::string& text) const {
    std::vector<int32_t> out;
    out.reserve(text.size() / 3 + 4);

    auto is_ascii_alpha = [](unsigned char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
    };
    auto is_digit = [](unsigned char c) { return c >= '0' && c <= '9'; };
    auto is_upper = [](unsigned char c) { return c >= 'A' && c <= 'Z'; };
    auto is_lower = [](unsigned char c) { return c >= 'a' && c <= 'z'; };

    const size_t n = text.size();
    size_t i = 0;

    auto emit_word = [&](std::string_view w) {
        const size_t single_limit = (!w.empty() && w[0] == ' ') ? 7u : 6u;
        if (w.size() <= single_limit) {
            out.push_back(hash_piece(w));
            return;
        }
        size_t pos = 0;
        size_t first_chunk = (!w.empty() && w[0] == ' ') ? 5u : 4u;
        while (pos < w.size()) {
            size_t take = (pos == 0) ? first_chunk : 4u;
            if (pos + take > w.size()) take = w.size() - pos;
            out.push_back(hash_piece(w.substr(pos, take)));
            pos += take;
        }
    };

    while (i < n) {
        unsigned char c = static_cast<unsigned char>(text[i]);

        if (c == '\r') {
            size_t take = (i + 1 < n && text[i + 1] == '\n') ? 2u : 1u;
            out.push_back(hash_piece(std::string_view(text.data() + i, take)));
            i += take;
            continue;
        }
        if (c == '\n') {
            out.push_back(hash_piece(std::string_view(text.data() + i, 1)));
            ++i;
            continue;
        }

        if (c == ' ' && i + 1 < n && is_ascii_alpha(static_cast<unsigned char>(text[i + 1]))) {
            size_t j = i + 2;
            while (j < n && is_ascii_alpha(static_cast<unsigned char>(text[j]))) {
                if (is_upper(static_cast<unsigned char>(text[j])) &&
                    is_lower(static_cast<unsigned char>(text[j - 1]))) {
                    break;
                }
                ++j;
            }
            emit_word(std::string_view(text.data() + i, j - i));
            i = j;
            continue;
        }

        if (c == ' ' || c == '\t') {
            size_t j = i + 1;
            while (j < n && text[j] == text[i] && (j - i) < 4u) {
                if (c == ' ' && j + 1 < n && is_ascii_alpha(static_cast<unsigned char>(text[j + 1]))) {
                    break;
                }
                ++j;
            }
            out.push_back(hash_piece(std::string_view(text.data() + i, j - i)));
            i = j;
            continue;
        }

        if (is_ascii_alpha(c)) {
            size_t j = i + 1;
            while (j < n && is_ascii_alpha(static_cast<unsigned char>(text[j]))) {
                if (is_upper(static_cast<unsigned char>(text[j])) &&
                    is_lower(static_cast<unsigned char>(text[j - 1]))) {
                    break;
                }
                ++j;
            }
            emit_word(std::string_view(text.data() + i, j - i));
            i = j;
            continue;
        }

        if (is_digit(c)) {
            size_t j = i + 1;
            while (j < n && is_digit(static_cast<unsigned char>(text[j])) && (j - i) < 3u) {
                ++j;
            }
            out.push_back(hash_piece(std::string_view(text.data() + i, j - i)));
            i = j;
            continue;
        }

        if (c >= 0x80u) {
            size_t clen = utf8_char_len(c);
            if (i + clen > n) clen = 1;
            out.push_back(hash_piece(std::string_view(text.data() + i, clen)));
            i += clen;
            continue;
        }

        if (i + 1 < n && is_two_char_op(text[i], text[i + 1])) {
            out.push_back(hash_piece(std::string_view(text.data() + i, 2)));
            i += 2;
            continue;
        }

        out.push_back(hash_piece(std::string_view(text.data() + i, 1)));
        ++i;
    }

    return out;
}

} // namespace wh
