// MAKO Harness v4 — Track F3A: Linear-Time TTSR Engine Implementation
#include "supervisor/ttsr_dfa.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <utility>

namespace wh::supervisor {

namespace {

constexpr size_t kMaxPatternBytes = 4096;
constexpr size_t kMaxAstNodes     = 2048;
constexpr size_t kMaxNfaStates    = 4096;
constexpr int    kMaxRepeatBound  = 256;
constexpr int    kMaxParserDepth  = 64;

inline bool is_ascii_word(uint8_t b) noexcept {
    return (b >= 'a' && b <= 'z') ||
           (b >= 'A' && b <= 'Z') ||
           (b >= '0' && b <= '9') ||
           b == '_';
}

inline uint8_t to_lower_ascii(uint8_t b) noexcept {
    return (b >= 'A' && b <= 'Z') ? static_cast<uint8_t>(b + 32) : b;
}

inline uint8_t to_upper_ascii(uint8_t b) noexcept {
    return (b >= 'a' && b <= 'z') ? static_cast<uint8_t>(b - 32) : b;
}

struct Mask256 {
    std::array<uint64_t, 4> bits{};

    void set(uint8_t b) noexcept {
        bits[b >> 6] |= (uint64_t{1} << (b & 63));
    }
    void set_ci(uint8_t b, bool ci) noexcept {
        set(b);
        if (ci) {
            set(to_lower_ascii(b));
            set(to_upper_ascii(b));
        }
    }
    void set_range(uint8_t lo, uint8_t hi, bool ci) noexcept {
        if (lo > hi) std::swap(lo, hi);
        for (uint32_t c = lo; c <= hi; ++c) {
            set_ci(static_cast<uint8_t>(c), ci);
        }
    }
    void invert() noexcept {
        for (auto& w : bits) w = ~w;
    }
    void merge(const Mask256& o) noexcept {
        for (size_t i = 0; i < 4; ++i) bits[i] |= o.bits[i];
    }
};

Mask256 make_digit_mask(bool negated) noexcept {
    Mask256 m;
    for (uint8_t c = '0'; c <= '9'; ++c) m.set(c);
    if (negated) m.invert();
    return m;
}

Mask256 make_word_mask(bool negated) noexcept {
    Mask256 m;
    for (uint32_t c = 0; c < 256; ++c) {
        if (is_ascii_word(static_cast<uint8_t>(c))) m.set(static_cast<uint8_t>(c));
    }
    if (negated) m.invert();
    return m;
}

Mask256 make_space_mask(bool negated) noexcept {
    Mask256 m;
    m.set(' ');
    m.set('\t');
    m.set('\n');
    m.set('\r');
    m.set('\f');
    m.set('\v');
    if (negated) m.invert();
    return m;
}

Mask256 make_dot_mask() noexcept {
    Mask256 m;
    m.invert();
    m.bits[static_cast<uint8_t>('\n') >> 6] &= ~(uint64_t{1} << (static_cast<uint8_t>('\n') & 63));
    return m;
}

// ---------------------------------------------------------------------------
// Regex AST & Recursive-Descent Parser
// ---------------------------------------------------------------------------

struct AstNode {
    enum class Kind : uint8_t {
        Empty,
        ByteClass,
        WordBoundary,
        StartAnchor,
        EndAnchor,
        Concat,
        Alt,
        Repeat,
    };

    Kind kind = Kind::Empty;
    Mask256 mask{};
    bool negated = false;
    int  min_rep = 0;
    int  max_rep = -1; // -1 = unbounded
    std::vector<std::unique_ptr<AstNode>> children;
};

class RegexParser {
public:
    RegexParser(std::string_view pat, bool case_insensitive)
        : pat_(pat), ci_(case_insensitive) {}

    std::unique_ptr<AstNode> parse(std::string* err) {
        if (pat_.size() > kMaxPatternBytes) {
            if (err) {
                *err = "regex pattern exceeds maximum length (" +
                       std::to_string(kMaxPatternBytes) + " bytes)";
            }
            return nullptr;
        }
        auto root = parse_alt(0);
        if (!ok_) {
            if (err) *err = err_;
            return nullptr;
        }
        if (pos_ != pat_.size()) {
            if (err) *err = "unexpected trailing token at offset " + std::to_string(pos_);
            return nullptr;
        }
        return root;
    }

private:
    bool eof() const noexcept { return pos_ >= pat_.size(); }
    char peek() const noexcept { return pat_[pos_]; }
    char get() noexcept { return pat_[pos_++]; }

    std::unique_ptr<AstNode> fail(std::string msg) {
        if (ok_) {
            ok_  = false;
            err_ = std::move(msg);
        }
        return nullptr;
    }

    std::unique_ptr<AstNode> make_node(AstNode::Kind kind) {
        if (++node_count_ > kMaxAstNodes) {
            return fail("regex AST exceeds maximum node count (" + std::to_string(kMaxAstNodes) + ")");
        }
        auto node = std::make_unique<AstNode>();
        node->kind = kind;
        return node;
    }

    std::unique_ptr<AstNode> parse_alt(int depth) {
        if (depth > kMaxParserDepth) return fail("regex nesting too deep");
        auto first = parse_concat(depth);
        if (!ok_) return nullptr;

        if (eof() || peek() != '|') return first;

        auto node = make_node(AstNode::Kind::Alt);
        if (!node) return nullptr;
        node->children.push_back(std::move(first));
        while (!eof() && peek() == '|') {
            get();
            auto rhs = parse_concat(depth);
            if (!ok_) return nullptr;
            node->children.push_back(std::move(rhs));
        }
        return node;
    }

    std::unique_ptr<AstNode> parse_concat(int depth) {
        if (depth > kMaxParserDepth) return fail("regex nesting too deep");
        std::vector<std::unique_ptr<AstNode>> items;
        while (!eof() && peek() != ')' && peek() != '|') {
            auto item = parse_quantified(depth);
            if (!ok_) return nullptr;
            if (item && item->kind != AstNode::Kind::Empty) {
                items.push_back(std::move(item));
            }
        }
        if (items.empty()) {
            return make_node(AstNode::Kind::Empty);
        }
        if (items.size() == 1) {
            return std::move(items[0]);
        }
        auto node = make_node(AstNode::Kind::Concat);
        if (!node) return nullptr;
        node->children = std::move(items);
        return node;
    }

    bool parse_brace_quantifier(int& min_rep, int& max_rep) {
        const size_t saved = pos_;
        if (eof() || peek() != '{') return false;
        get();

        auto read_int = [&](int& out) -> bool {
            if (eof() || !std::isdigit(static_cast<unsigned char>(peek()))) return false;
            int val = 0;
            while (!eof() && std::isdigit(static_cast<unsigned char>(peek()))) {
                val = val * 10 + (get() - '0');
                if (val > kMaxRepeatBound) {
                    fail("repetition bound exceeds maximum (" + std::to_string(kMaxRepeatBound) + ")");
                    return false;
                }
            }
            out = val;
            return true;
        };

        int lo = 0;
        if (!read_int(lo)) {
            if (!ok_) return false;
            pos_ = saved;
            return false;
        }
        int hi = lo;
        if (!eof() && peek() == ',') {
            get();
            if (!eof() && peek() == '}') {
                hi = -1;
            } else {
                if (!read_int(hi)) {
                    if (!ok_) return false;
                    pos_ = saved;
                    return false;
                }
            }
        }
        if (eof() || peek() != '}') {
            pos_ = saved;
            return false;
        }
        get();
        if (hi != -1 && hi < lo) {
            fail("invalid repetition range {min,max} with max < min");
            return false;
        }
        min_rep = lo;
        max_rep = hi;
        return true;
    }

    std::unique_ptr<AstNode> parse_quantified(int depth) {
        if (depth > kMaxParserDepth) return fail("regex nesting too deep");
        auto atom = parse_atom(depth);
        if (!ok_ || !atom) return nullptr;

        bool saw_quantifier = false;
        while (!eof()) {
            char c = peek();
            int lo = 0;
            int hi = -1;
            bool is_quant = false;

            if (c == '*') {
                get();
                lo = 0; hi = -1; is_quant = true;
            } else if (c == '+') {
                get();
                lo = 1; hi = -1; is_quant = true;
            } else if (c == '?') {
                get();
                lo = 0; hi = 1; is_quant = true;
            } else if (c == '{') {
                if (parse_brace_quantifier(lo, hi)) {
                    is_quant = true;
                } else if (!ok_) {
                    return nullptr;
                }
            }

            if (!is_quant) break;
            if (saw_quantifier) {
                return fail("consecutive quantifiers are not allowed");
            }
            saw_quantifier = true;
            if (!eof() && peek() == '?') get(); // lazy suffix

            if (atom->kind == AstNode::Kind::Empty ||
                atom->kind == AstNode::Kind::WordBoundary ||
                atom->kind == AstNode::Kind::StartAnchor ||
                atom->kind == AstNode::Kind::EndAnchor) {
                return fail("quantifier cannot apply to zero-width assertion");
            }

            if (depth + 1 > kMaxParserDepth) {
                return fail("regex nesting too deep");
            }

            auto rep = make_node(AstNode::Kind::Repeat);
            if (!rep) return nullptr;
            rep->min_rep = lo;
            rep->max_rep = hi;
            rep->children.push_back(std::move(atom));
            atom = std::move(rep);
        }

        return atom;
    }

    std::unique_ptr<AstNode> parse_atom(int depth) {
        if (depth > kMaxParserDepth) return fail("regex nesting too deep");
        if (eof()) return fail("unexpected end of pattern");
        char c = peek();
        if (c == '*' || c == '+' || c == '?') {
            return fail(std::string("dangling quantifier '") + c + "'");
        }
        if (c == '(') {
            get();
            bool saved_ci = ci_;
            if (pos_ + 1 < pat_.size() && pat_[pos_] == '?') {
                if (pat_[pos_ + 1] == ':') {
                    pos_ += 2;
                } else if (pat_[pos_ + 1] == 'i') {
                    pos_ += 2;
                    if (!eof() && peek() == ')') {
                        get();
                        ci_ = true;
                        return make_node(AstNode::Kind::Empty);
                    } else if (!eof() && peek() == ':') {
                        get();
                        ci_ = true;
                    } else {
                        return fail("unsupported inline flag syntax");
                    }
                } else {
                    return fail("unsupported group modifier '(?...'");
                }
            }
            auto inner = parse_alt(depth + 1);
            ci_ = saved_ci;
            if (!ok_) return nullptr;
            if (eof() || peek() != ')') return fail("unclosed '('");
            get();
            return inner;
        }
        if (c == '[') return parse_char_class();
        if (c == '.') {
            get();
            auto node = make_node(AstNode::Kind::ByteClass);
            if (!node) return nullptr;
            node->mask = make_dot_mask();
            return node;
        }
        if (c == '^') {
            get();
            return make_node(AstNode::Kind::StartAnchor);
        }
        if (c == '$') {
            get();
            return make_node(AstNode::Kind::EndAnchor);
        }
        if (c == '\\') return parse_escape_atom();

        uint8_t b = static_cast<uint8_t>(get());
        auto node = make_node(AstNode::Kind::ByteClass);
        if (!node) return nullptr;
        node->mask.set_ci(b, ci_);
        return node;
    }

    std::unique_ptr<AstNode> parse_escape_atom() {
        get();
        if (eof()) return fail("trailing backslash");
        char e = get();
        auto node = make_node(AstNode::Kind::ByteClass);
        if (!node) return nullptr;
        switch (e) {
            case 'd': node->kind = AstNode::Kind::ByteClass; node->mask = make_digit_mask(false); return node;
            case 'D': node->kind = AstNode::Kind::ByteClass; node->mask = make_digit_mask(true);  return node;
            case 'w': node->kind = AstNode::Kind::ByteClass; node->mask = make_word_mask(false);  return node;
            case 'W': node->kind = AstNode::Kind::ByteClass; node->mask = make_word_mask(true);   return node;
            case 's': node->kind = AstNode::Kind::ByteClass; node->mask = make_space_mask(false); return node;
            case 'S': node->kind = AstNode::Kind::ByteClass; node->mask = make_space_mask(true);  return node;
            case 'b': node->kind = AstNode::Kind::WordBoundary; node->negated = false; return node;
            case 'B': node->kind = AstNode::Kind::WordBoundary; node->negated = true;  return node;
            case 'n': node->kind = AstNode::Kind::ByteClass; node->mask.set('\n'); return node;
            case 'r': node->kind = AstNode::Kind::ByteClass; node->mask.set('\r'); return node;
            case 't': node->kind = AstNode::Kind::ByteClass; node->mask.set('\t'); return node;
            case 'f': node->kind = AstNode::Kind::ByteClass; node->mask.set('\f'); return node;
            case 'v': node->kind = AstNode::Kind::ByteClass; node->mask.set('\v'); return node;
            default:
                node->kind = AstNode::Kind::ByteClass;
                node->mask.set_ci(static_cast<uint8_t>(e), ci_);
                return node;
        }
    }

    std::unique_ptr<AstNode> parse_char_class() {
        get();
        if (eof()) return fail("unclosed '['");
        bool neg = false;
        if (peek() == '^') {
            neg = true;
            get();
        }
        Mask256 mask{};
        bool first = true;
        while (!eof()) {
            if (!first && peek() == ']') {
                get();
                if (neg) mask.invert();
                auto node = make_node(AstNode::Kind::ByteClass);
                if (!node) return nullptr;
                node->mask = mask;
                return node;
            }
            first = false;

            auto read_class_elem = [&](bool& is_shorthand, Mask256& sh_mask, uint8_t& lit) -> bool {
                is_shorthand = false;
                if (eof()) return false;
                char ch = get();
                if (ch == '\\') {
                    if (eof()) {
                        fail("trailing backslash in character class");
                        return false;
                    }
                    char e = get();
                    switch (e) {
                        case 'd': is_shorthand = true; sh_mask = make_digit_mask(false); return true;
                        case 'D': is_shorthand = true; sh_mask = make_digit_mask(true);  return true;
                        case 'w': is_shorthand = true; sh_mask = make_word_mask(false);  return true;
                        case 'W': is_shorthand = true; sh_mask = make_word_mask(true);   return true;
                        case 's': is_shorthand = true; sh_mask = make_space_mask(false); return true;
                        case 'S': is_shorthand = true; sh_mask = make_space_mask(true);  return true;
                        case 'n': lit = '\n'; return true;
                        case 'r': lit = '\r'; return true;
                        case 't': lit = '\t'; return true;
                        case 'f': lit = '\f'; return true;
                        case 'v': lit = '\v'; return true;
                        default:  lit = static_cast<uint8_t>(e); return true;
                    }
                }
                lit = static_cast<uint8_t>(ch);
                return true;
            };

            bool is_sh = false;
            Mask256 sh_mask{};
            uint8_t lo = 0;
            if (!read_class_elem(is_sh, sh_mask, lo)) return nullptr;

            if (is_sh) {
                mask.merge(sh_mask);
            } else if (pos_ + 1 < pat_.size() && pat_[pos_] == '-' && pat_[pos_ + 1] != ']') {
                get();
                bool hi_sh = false;
                Mask256 hi_mask{};
                uint8_t hi = 0;
                if (!read_class_elem(hi_sh, hi_mask, hi)) return nullptr;
                if (hi_sh) {
                    mask.set_ci(lo, ci_);
                    mask.set('-');
                    mask.merge(hi_mask);
                } else {
                    mask.set_range(lo, hi, ci_);
                }
            } else {
                mask.set_ci(lo, ci_);
            }
        }
        return fail("unclosed '['");
    }

    std::string_view pat_;
    size_t           pos_        = 0;
    size_t           node_count_ = 0;
    bool             ci_         = false;
    bool             ok_         = true;
    std::string      err_;
};

} // namespace

// ---------------------------------------------------------------------------
// LinearRegex Helpers
// ---------------------------------------------------------------------------

size_t LinearRegex::DfaKeyHash::operator()(const DfaKey& k) const noexcept {
    uint64_t h = 14695981039346656037ULL;
    h ^= static_cast<uint64_t>((k.prev_word ? 1u : 0u) | (k.at_start ? 2u : 0u));
    h *= 1099511628211ULL;
    for (uint64_t w : k.bits) {
        h ^= w;
        h *= 1099511628211ULL;
    }
    return static_cast<size_t>(h);
}

bool LinearRegex::is_word_byte(uint8_t b) noexcept {
    return is_ascii_word(b);
}

void LinearRegex::build_byte_classes() {
    std::vector<int32_t> mask_nodes;
    for (size_t i = 0; i < nfa_.size(); ++i) {
        if (nfa_[i].op == NfaOp::ByteClass) {
            mask_nodes.push_back(static_cast<int32_t>(i));
        }
    }

    std::vector<uint8_t> reps;
    reps.reserve(32);

    auto same_class = [&](uint8_t a, uint8_t b) noexcept -> bool {
        if (is_word_byte(a) != is_word_byte(b)) return false;
        if ((a == '\n') != (b == '\n')) return false;
        for (int32_t idx : mask_nodes) {
            if (nfa_[static_cast<size_t>(idx)].mask.test(a) !=
                nfa_[static_cast<size_t>(idx)].mask.test(b)) {
                return false;
            }
        }
        return true;
    };

    for (uint32_t b = 0; b < 256; ++b) {
        uint8_t ub = static_cast<uint8_t>(b);
        uint8_t found = 255;
        for (size_t c = 0; c < reps.size(); ++c) {
            if (same_class(ub, reps[c])) {
                found = static_cast<uint8_t>(c);
                break;
            }
        }
        if (found == 255) {
            found = static_cast<uint8_t>(reps.size());
            reps.push_back(ub);
        }
        byte_class_[b] = found;
    }

    num_classes_ = static_cast<uint32_t>(reps.size());
    class_shift_ = 2; // minimum stride 4
    while ((1u << class_shift_) < num_classes_) {
        ++class_shift_;
    }
    class_stride_ = 1u << class_shift_;
}

void LinearRegex::compute_first_byte_fast_skip() {
    has_fast_skip_  = false;
    fast_skip_mode_ = 0;
    fast_skip_byte_ = 0;
    first_byte_mask_ = ByteClassMask{};

    if (matches_empty_ || nfa_start_ < 0) return;

    // Optimistic epsilon closure (ignoring boundary/anchor guards) to find all
    // ByteClass nodes that can consume the very first byte of any match.
    std::vector<uint64_t> visited(bit_words_, 0);
    std::vector<int32_t>  stack;
    set_bit(visited, nfa_start_);
    stack.push_back(nfa_start_);

    while (!stack.empty()) {
        int32_t idx = stack.back();
        stack.pop_back();
        if (idx == nfa_accept_) {
            // Pattern can accept zero-width without consuming a byte -> disable fast-skip.
            return;
        }
        const NfaNode& nd = nfa_[static_cast<size_t>(idx)];
        switch (nd.op) {
            case NfaOp::ByteClass:
                first_byte_mask_.merge(nd.mask);
                break;
            case NfaOp::Split:
                if (nd.out1 >= 0 && !test_bit(visited, nd.out1)) {
                    set_bit(visited, nd.out1);
                    stack.push_back(nd.out1);
                }
                if (nd.out2 >= 0 && !test_bit(visited, nd.out2)) {
                    set_bit(visited, nd.out2);
                    stack.push_back(nd.out2);
                }
                break;
            case NfaOp::WordBoundary:
            case NfaOp::StartAnchor:
            case NfaOp::EndAnchor:
                if (nd.out1 >= 0 && !test_bit(visited, nd.out1)) {
                    set_bit(visited, nd.out1);
                    stack.push_back(nd.out1);
                }
                break;
            case NfaOp::Accept:
                return;
        }
    }

    int count = 0;
    uint8_t b0 = 0;
    uint8_t b1 = 0;
    for (uint32_t b = 0; b < 256; ++b) {
        if (first_byte_mask_.test(static_cast<uint8_t>(b))) {
            if (count == 0) b0 = static_cast<uint8_t>(b);
            else if (count == 1) b1 = static_cast<uint8_t>(b);
            ++count;
        }
    }
    if (count == 0 || count >= 256) return;

    has_fast_skip_ = true;
    if (count == 1) {
        fast_skip_mode_ = 1;
        fast_skip_byte_ = b0;
    } else if (count == 2 && b0 >= 'A' && b0 <= 'Z' && b1 == static_cast<uint8_t>(b0 + 32)) {
        fast_skip_mode_ = 2;
        fast_skip_byte_ = b1; // lowercase ASCII letter
    } else {
        fast_skip_mode_ = 0;
    }
}

// ---------------------------------------------------------------------------
// Thompson NFA Compilation
// ---------------------------------------------------------------------------

bool LinearRegex::compile(std::string_view pattern,
                          bool case_insensitive,
                          std::string* err,
                          size_t max_dfa_states) {
    pattern_          = std::string(pattern);
    case_insensitive_ = case_insensitive;
    valid_            = false;
    matches_empty_    = false;
    max_dfa_states_   = std::clamp<size_t>(max_dfa_states, 16, 32000);
    nfa_.clear();
    dfa_next_.clear();
    dfa_meta_.clear();
    dfa_index_.clear();
    nfa_start_  = -1;
    nfa_accept_ = -1;

    if (pattern.size() > kMaxPatternBytes) {
        if (err) {
            *err = "regex pattern exceeds maximum length (" +
                   std::to_string(kMaxPatternBytes) + " bytes)";
        }
        return false;
    }

    RegexParser parser(pattern, case_insensitive);
    auto ast = parser.parse(err);
    if (!ast) return false;

    struct OutSlot {
        int32_t node_idx;
        bool    is_out2;
    };
    struct Frag {
        int32_t              start = -1;
        std::vector<OutSlot> outs;
    };

    bool overflow = false;
    auto add_node = [&](NfaNode nd) -> int32_t {
        if (nfa_.size() >= kMaxNfaStates) {
            overflow = true;
            return -1;
        }
        int32_t idx = static_cast<int32_t>(nfa_.size());
        nfa_.push_back(nd);
        return idx;
    };

    auto patch = [&](const std::vector<OutSlot>& outs, int32_t target) {
        for (const auto& s : outs) {
            if (s.node_idx < 0) continue;
            if (s.is_out2) {
                nfa_[static_cast<size_t>(s.node_idx)].out2 = target;
            } else {
                nfa_[static_cast<size_t>(s.node_idx)].out1 = target;
            }
        }
    };

    auto append_outs = [](std::vector<OutSlot>& dst, const std::vector<OutSlot>& src) {
        dst.insert(dst.end(), src.begin(), src.end());
    };

    auto build_empty = [&]() -> Frag {
        NfaNode sp;
        sp.op = NfaOp::Split;
        int32_t idx = add_node(sp);
        return Frag{idx, {OutSlot{idx, false}}};
    };

    std::function<Frag(const AstNode&)> emit = [&](const AstNode& nd) -> Frag {
        if (overflow) return Frag{};
        switch (nd.kind) {
            case AstNode::Kind::Empty:
                return build_empty();

            case AstNode::Kind::ByteClass: {
                NfaNode n;
                n.op = NfaOp::ByteClass;
                n.mask.bits = nd.mask.bits;
                int32_t idx = add_node(n);
                return Frag{idx, {OutSlot{idx, false}}};
            }

            case AstNode::Kind::WordBoundary: {
                NfaNode n;
                n.op = NfaOp::WordBoundary;
                n.negated = nd.negated;
                int32_t idx = add_node(n);
                return Frag{idx, {OutSlot{idx, false}}};
            }

            case AstNode::Kind::StartAnchor: {
                NfaNode n;
                n.op = NfaOp::StartAnchor;
                int32_t idx = add_node(n);
                return Frag{idx, {OutSlot{idx, false}}};
            }

            case AstNode::Kind::EndAnchor: {
                NfaNode n;
                n.op = NfaOp::EndAnchor;
                int32_t idx = add_node(n);
                return Frag{idx, {OutSlot{idx, false}}};
            }

            case AstNode::Kind::Concat: {
                if (nd.children.empty()) return build_empty();
                Frag cur = emit(*nd.children[0]);
                for (size_t i = 1; i < nd.children.size() && !overflow; ++i) {
                    Frag rhs = emit(*nd.children[i]);
                    patch(cur.outs, rhs.start);
                    cur.outs = std::move(rhs.outs);
                }
                return cur;
            }

            case AstNode::Kind::Alt: {
                if (nd.children.empty()) return build_empty();
                Frag cur = emit(*nd.children[0]);
                for (size_t i = 1; i < nd.children.size() && !overflow; ++i) {
                    Frag rhs = emit(*nd.children[i]);
                    NfaNode sp;
                    sp.op   = NfaOp::Split;
                    sp.out1 = cur.start;
                    sp.out2 = rhs.start;
                    int32_t idx = add_node(sp);
                    std::vector<OutSlot> merged = std::move(cur.outs);
                    append_outs(merged, rhs.outs);
                    cur = Frag{idx, std::move(merged)};
                }
                return cur;
            }

            case AstNode::Kind::Repeat: {
                const AstNode& sub = *nd.children[0];
                const int lo = nd.min_rep;
                const int hi = nd.max_rep;

                if (lo == 0 && hi == -1) {
                    Frag e = emit(sub);
                    NfaNode sp;
                    sp.op   = NfaOp::Split;
                    sp.out1 = e.start;
                    int32_t idx = add_node(sp);
                    patch(e.outs, idx);
                    return Frag{idx, {OutSlot{idx, true}}};
                }
                if (lo == 1 && hi == -1) {
                    Frag e = emit(sub);
                    NfaNode sp;
                    sp.op   = NfaOp::Split;
                    sp.out1 = e.start;
                    int32_t idx = add_node(sp);
                    patch(e.outs, idx);
                    return Frag{e.start, {OutSlot{idx, true}}};
                }
                if (lo == 0 && hi == 1) {
                    Frag e = emit(sub);
                    NfaNode sp;
                    sp.op   = NfaOp::Split;
                    sp.out1 = e.start;
                    int32_t idx = add_node(sp);
                    std::vector<OutSlot> outs = std::move(e.outs);
                    outs.push_back(OutSlot{idx, true});
                    return Frag{idx, std::move(outs)};
                }

                std::vector<Frag> parts;
                for (int i = 0; i < lo && !overflow; ++i) {
                    parts.push_back(emit(sub));
                }
                if (hi == -1) {
                    Frag e = emit(sub);
                    NfaNode sp;
                    sp.op   = NfaOp::Split;
                    sp.out1 = e.start;
                    int32_t idx = add_node(sp);
                    patch(e.outs, idx);
                    parts.push_back(Frag{idx, {OutSlot{idx, true}}});
                } else {
                    for (int i = lo; i < hi && !overflow; ++i) {
                        Frag e = emit(sub);
                        NfaNode sp;
                        sp.op   = NfaOp::Split;
                        sp.out1 = e.start;
                        int32_t idx = add_node(sp);
                        std::vector<OutSlot> outs = std::move(e.outs);
                        outs.push_back(OutSlot{idx, true});
                        parts.push_back(Frag{idx, std::move(outs)});
                    }
                }
                if (parts.empty()) return build_empty();
                Frag cur = std::move(parts[0]);
                for (size_t i = 1; i < parts.size(); ++i) {
                    patch(cur.outs, parts[i].start);
                    cur.outs = std::move(parts[i].outs);
                }
                return cur;
            }
        }
        return build_empty();
    };

    Frag body = emit(*ast);
    if (overflow) {
        if (err) *err = "compiled NFA exceeds maximum state limit (" + std::to_string(kMaxNfaStates) + ")";
        nfa_.clear();
        return false;
    }

    NfaNode acc;
    acc.op = NfaOp::Accept;
    nfa_accept_ = add_node(acc);
    if (overflow) {
        if (err) *err = "compiled NFA exceeds maximum state limit";
        nfa_.clear();
        return false;
    }
    patch(body.outs, nfa_accept_);
    nfa_start_ = body.start;

    bit_words_ = (nfa_.size() + 63) / 64;
    scratch_pre_.assign(bit_words_, 0);
    scratch_post_.assign(bit_words_, 0);

    // Check if empty string unconditionally matches
    std::vector<uint64_t> empty_bits(bit_words_, 0);
    matches_empty_ = expand_conditional(empty_bits, true, false, false, false, false, scratch_pre_);

    build_byte_classes();
    compute_first_byte_fast_skip();

    // Reserve fixed DFA states 0..3:
    //   0: ground (prev_word=false, at_start=true)
    //   1: ground (prev_word=false, at_start=false)
    //   2: ground (prev_word=true,  at_start=false)
    //   3: sticky Accept state
    dfa_meta_.reserve(32);
    dfa_next_.reserve(32 * class_stride_);

    auto push_dfa_state = [&](DfaMeta meta, int16_t fill_val) -> int32_t {
        int32_t id = static_cast<int32_t>(dfa_meta_.size());
        dfa_meta_.push_back(std::move(meta));
        dfa_next_.insert(dfa_next_.end(), class_stride_, fill_val);
        return id;
    };

    auto make_ground = [&](bool prev_word, bool at_start) {
        DfaMeta m;
        m.nfa_bits      = empty_bits;
        m.prev_word     = prev_word;
        m.at_start      = at_start;
        m.is_accept     = matches_empty_;
        m.accept_on_eof = expand_conditional(empty_bits, true, prev_word, false, at_start, true, scratch_pre_);
        int32_t id = push_dfa_state(std::move(m), kUncomputedState);
        dfa_index_.emplace(DfaKey{empty_bits, prev_word, at_start}, id);
    };

    make_ground(false, true);  // id 0 = kGroundStart
    make_ground(false, false); // id 1 = kGroundNonWord
    make_ground(true, false);  // id 2 = kGroundWord

    DfaMeta acc_meta;
    acc_meta.is_accept     = true;
    acc_meta.accept_on_eof = true;
    push_dfa_state(std::move(acc_meta), static_cast<int16_t>(kAcceptState)); // id 3 = kAcceptState

    valid_ = true;
    return true;
}

bool LinearRegex::expand_conditional(const std::vector<uint64_t>& base,
                                     bool inject_start,
                                     bool prev_word,
                                     bool curr_word,
                                     bool at_start,
                                     bool at_end,
                                     std::vector<uint64_t>& out_pre) const {
    out_pre.assign(base.begin(), base.end());
    if (inject_start && nfa_start_ >= 0) {
        set_bit(out_pre, nfa_start_);
    }

    std::vector<int32_t> stack;
    stack.reserve(32);
    for (size_t w = 0; w < bit_words_; ++w) {
        uint64_t word = out_pre[w];
        while (word != 0) {
            int tz = __builtin_ctzll(word);
            stack.push_back(static_cast<int32_t>((w << 6) + static_cast<size_t>(tz)));
            word &= (word - 1);
        }
    }

    const bool is_boundary = (prev_word != curr_word);
    while (!stack.empty()) {
        int32_t idx = stack.back();
        stack.pop_back();
        if (idx == nfa_accept_) return true;

        const NfaNode& nd = nfa_[static_cast<size_t>(idx)];
        switch (nd.op) {
            case NfaOp::Split:
                if (nd.out1 >= 0 && !test_bit(out_pre, nd.out1)) {
                    set_bit(out_pre, nd.out1);
                    stack.push_back(nd.out1);
                }
                if (nd.out2 >= 0 && !test_bit(out_pre, nd.out2)) {
                    set_bit(out_pre, nd.out2);
                    stack.push_back(nd.out2);
                }
                break;

            case NfaOp::WordBoundary: {
                const bool ok = nd.negated ? !is_boundary : is_boundary;
                if (ok && nd.out1 >= 0 && !test_bit(out_pre, nd.out1)) {
                    set_bit(out_pre, nd.out1);
                    stack.push_back(nd.out1);
                }
                break;
            }

            case NfaOp::StartAnchor:
                if (at_start && nd.out1 >= 0 && !test_bit(out_pre, nd.out1)) {
                    set_bit(out_pre, nd.out1);
                    stack.push_back(nd.out1);
                }
                break;

            case NfaOp::EndAnchor:
                if (at_end && nd.out1 >= 0 && !test_bit(out_pre, nd.out1)) {
                    set_bit(out_pre, nd.out1);
                    stack.push_back(nd.out1);
                }
                break;

            case NfaOp::Accept:
                return true;

            case NfaOp::ByteClass:
                break;
        }
    }
    return test_bit(out_pre, nfa_accept_);
}

bool LinearRegex::step_byte_nfa(const std::vector<uint64_t>& pre,
                                uint8_t b,
                                std::vector<uint64_t>& out_post) const {
    out_post.assign(bit_words_, 0);
    for (size_t w = 0; w < bit_words_; ++w) {
        uint64_t word = pre[w];
        while (word != 0) {
            int tz = __builtin_ctzll(word);
            int32_t idx = static_cast<int32_t>((w << 6) + static_cast<size_t>(tz));
            word &= (word - 1);
            const NfaNode& nd = nfa_[static_cast<size_t>(idx)];
            if (nd.op == NfaOp::ByteClass && nd.mask.test(b) && nd.out1 >= 0) {
                set_bit(out_post, nd.out1);
            }
        }
    }

    std::vector<int32_t> stack;
    stack.reserve(32);
    for (size_t w = 0; w < bit_words_; ++w) {
        uint64_t word = out_post[w];
        while (word != 0) {
            int tz = __builtin_ctzll(word);
            stack.push_back(static_cast<int32_t>((w << 6) + static_cast<size_t>(tz)));
            word &= (word - 1);
        }
    }
    while (!stack.empty()) {
        int32_t idx = stack.back();
        stack.pop_back();
        if (idx == nfa_accept_) return true;
        const NfaNode& nd = nfa_[static_cast<size_t>(idx)];
        if (nd.op == NfaOp::Split) {
            if (nd.out1 >= 0 && !test_bit(out_post, nd.out1)) {
                set_bit(out_post, nd.out1);
                stack.push_back(nd.out1);
            }
            if (nd.out2 >= 0 && !test_bit(out_post, nd.out2)) {
                set_bit(out_post, nd.out2);
                stack.push_back(nd.out2);
            }
        }
    }
    return test_bit(out_post, nfa_accept_);
}

int32_t LinearRegex::compute_dfa_transition(int32_t state_id, uint8_t b, uint8_t cls) {
    const bool prev_word   = dfa_meta_[static_cast<size_t>(state_id)].prev_word;
    const bool at_start    = dfa_meta_[static_cast<size_t>(state_id)].at_start;
    const bool curr_word   = is_word_byte(b);
    const bool at_line_end = (b == '\n');
    const size_t slot      = (static_cast<size_t>(state_id) << class_shift_) | cls;

    if (expand_conditional(dfa_meta_[static_cast<size_t>(state_id)].nfa_bits,
                           true,
                           prev_word,
                           curr_word,
                           at_start,
                           at_line_end,
                           scratch_pre_)) {
        dfa_next_[slot] = static_cast<int16_t>(kAcceptState);
        return kAcceptState;
    }

    if (step_byte_nfa(scratch_pre_, b, scratch_post_)) {
        dfa_next_[slot] = static_cast<int16_t>(kAcceptState);
        return kAcceptState;
    }

    const bool next_prev_word = curr_word;
    const bool next_at_start  = (b == '\n');

    DfaKey key{scratch_post_, next_prev_word, next_at_start};
    auto it = dfa_index_.find(key);
    if (it != dfa_index_.end()) {
        dfa_next_[slot] = static_cast<int16_t>(it->second);
        return it->second;
    }

    if (dfa_meta_.size() >= max_dfa_states_) {
        return kFallbackState;
    }

    DfaMeta ns;
    ns.nfa_bits      = scratch_post_;
    ns.prev_word     = next_prev_word;
    ns.at_start      = next_at_start;
    ns.is_accept     = false;
    ns.accept_on_eof = expand_conditional(ns.nfa_bits,
                                          false,
                                          next_prev_word,
                                          false,
                                          next_at_start,
                                          true,
                                          scratch_pre_);

    int32_t new_id = static_cast<int32_t>(dfa_meta_.size());
    dfa_meta_.push_back(std::move(ns));
    dfa_next_.insert(dfa_next_.end(), class_stride_, kUncomputedState);
    dfa_index_.emplace(std::move(key), new_id);
    dfa_next_[slot] = static_cast<int16_t>(new_id);
    return new_id;
}

bool LinearRegex::step_nfa_fallback(StreamState& st, uint8_t b) const {
    const bool curr_word   = is_word_byte(b);
    const bool at_line_end = (b == '\n');
    std::vector<uint64_t> pre(bit_words_, 0);
    std::vector<uint64_t> post(bit_words_, 0);

    if (expand_conditional(st.nfa_active,
                           true,
                           st.prev_word,
                           curr_word,
                           st.at_start,
                           at_line_end,
                           pre)) {
        return true;
    }
    if (step_byte_nfa(pre, b, post)) {
        return true;
    }
    st.nfa_active = std::move(post);
    st.prev_word  = curr_word;
    st.at_start   = (b == '\n');
    return false;
}

LinearRegex::StreamState LinearRegex::create_stream() const {
    StreamState st;
    st.dfa_state    = kGroundStart;
    st.matched      = matches_empty_;
    st.nfa_fallback = false;
    st.prev_word    = false;
    st.at_start     = true;
    return st;
}

bool LinearRegex::feed(StreamState& st, std::string_view chunk, size_t* match_offset) {
    if (!valid_) return false;
    if (st.matched) return true;
    if (matches_empty_) {
        st.matched = true;
        if (match_offset) *match_offset = 0;
        return true;
    }

    const uint8_t* data = reinterpret_cast<const uint8_t*>(chunk.data());
    const size_t   n    = chunk.size();
    if (n == 0) return false;

    if (!st.nfa_fallback) {
        int32_t        s     = st.dfa_state;
        const uint8_t* bcls  = byte_class_.data();
        const uint32_t shift = class_shift_;
        const int16_t* tbl   = dfa_next_.data();
        const bool     fskip = has_fast_skip_;

        size_t i = 0;
        while (i < n) {
            // Exact ground-state first-byte fast-skip (zero false negatives)
            if (fskip && static_cast<uint32_t>(s) <= static_cast<uint32_t>(kGroundWord)) {
                size_t j = i;
                if (fast_skip_mode_ == 1) {
                    const void* p = std::memchr(data + i, fast_skip_byte_, n - i);
                    j = p ? static_cast<size_t>(static_cast<const uint8_t*>(p) - data) : n;
                } else if (fast_skip_mode_ == 2) {
                    const uint8_t lo = fast_skip_byte_;
                    while (j < n && (data[j] | 0x20u) != lo) ++j;
                } else {
                    while (j < n && !first_byte_mask_.test(data[j])) ++j;
                }
                if (j > i) {
                    const uint8_t prev_b = data[j - 1];
                    s = (prev_b == '\n') ? kGroundStart
                                         : (is_word_byte(prev_b) ? kGroundWord : kGroundNonWord);
                    i = j;
                    if (i >= n) break;
                }
            }

            const uint8_t b   = data[i];
            const uint8_t cls = bcls[b];
            int32_t       nxt = tbl[(static_cast<size_t>(s) << shift) | cls];
            if (nxt == kUncomputedState) [[unlikely]] {
                nxt = compute_dfa_transition(s, b, cls);
                tbl = dfa_next_.data(); // refresh pointer after possible vector growth
                if (nxt == kFallbackState) [[unlikely]] {
                    st.nfa_fallback = true;
                    st.nfa_active   = dfa_meta_[static_cast<size_t>(s)].nfa_bits;
                    st.prev_word    = dfa_meta_[static_cast<size_t>(s)].prev_word;
                    st.at_start     = dfa_meta_[static_cast<size_t>(s)].at_start;
                    for (size_t k = i; k < n; ++k) {
                        if (step_nfa_fallback(st, data[k])) {
                            st.matched = true;
                            if (match_offset) *match_offset = k;
                            return true;
                        }
                    }
                    return false;
                }
            }
            if (nxt == kAcceptState) [[unlikely]] {
                st.dfa_state = kAcceptState;
                st.matched   = true;
                if (match_offset) *match_offset = i;
                return true;
            }
            s = nxt;
            ++i;
        }
        st.dfa_state = s;
        return false;
    }

    for (size_t i = 0; i < n; ++i) {
        if (step_nfa_fallback(st, data[i])) {
            st.matched = true;
            if (match_offset) *match_offset = i;
            return true;
        }
    }
    return false;
}

bool LinearRegex::flush(StreamState& st) {
    if (!valid_) return false;
    if (st.matched) return true;

    if (!st.nfa_fallback) {
        if (dfa_meta_[static_cast<size_t>(st.dfa_state)].accept_on_eof) {
            st.dfa_state = kAcceptState;
            st.matched   = true;
            return true;
        }
        return false;
    }

    std::vector<uint64_t> pre(bit_words_, 0);
    if (expand_conditional(st.nfa_active, false, st.prev_word, false, st.at_start, true, pre)) {
        st.matched = true;
        return true;
    }
    return false;
}

bool LinearRegex::matches(std::string_view text) {
    if (!valid_) return false;
    StreamState st = create_stream();
    if (feed(st, text)) return true;
    return flush(st);
}

bool LinearRegex::matches_const(std::string_view text) const {
    if (!valid_) return false;
    if (matches_empty_) return true;

    StreamState st;
    st.nfa_fallback = true;
    st.nfa_active.assign(bit_words_, 0);
    st.prev_word = false;
    st.at_start  = true;

    const uint8_t* data = reinterpret_cast<const uint8_t*>(text.data());
    for (size_t i = 0; i < text.size(); ++i) {
        if (step_nfa_fallback(st, data[i])) return true;
    }
    std::vector<uint64_t> pre(bit_words_, 0);
    return expand_conditional(st.nfa_active, false, st.prev_word, false, st.at_start, true, pre);
}

// ---------------------------------------------------------------------------
// TtsrEngine Implementation
// ---------------------------------------------------------------------------

bool TtsrEngine::add_rule(TtsrRule rule, std::string* err) {
    if (rule.id.empty()) {
        if (err) *err = "TTSR rule id must not be empty";
        return false;
    }
    for (const auto& e : entries_) {
        if (e.rule.id == rule.id) {
            if (err) *err = "duplicate TTSR rule id: " + rule.id;
            return false;
        }
    }

    RuleEntry entry;
    entry.rule = std::move(rule);
    if (!entry.regex.compile(entry.rule.pattern, entry.rule.case_insensitive, err)) {
        return false;
    }
    entry.state = entry.regex.create_stream();
    entry.fired = false;
    entries_.push_back(std::move(entry));
    return true;
}

bool TtsrEngine::remove_rule(const std::string& rule_id) {
    auto it = std::find_if(entries_.begin(), entries_.end(),
                           [&](const RuleEntry& e) { return e.rule.id == rule_id; });
    if (it == entries_.end()) return false;
    if (it->fired && fired_count_ > 0) --fired_count_;
    entries_.erase(it);
    return true;
}

bool TtsrEngine::set_rule_enabled(const std::string& rule_id, bool enabled) {
    for (auto& e : entries_) {
        if (e.rule.id == rule_id) {
            e.rule.enabled = enabled;
            return true;
        }
    }
    return false;
}

std::vector<TtsrMatch> TtsrEngine::feed_chunk(std::string_view chunk) {
    std::vector<TtsrMatch> matches;
    const size_t base_offset = static_cast<size_t>(total_bytes_);
    total_bytes_ += chunk.size();

    if (chunk.empty()) return matches;

    for (auto& e : entries_) {
        if (!e.rule.enabled || e.fired) continue;
        size_t local_off = 0;
        if (e.regex.feed(e.state, chunk, &local_off)) {
            e.fired = true;
            ++fired_count_;
            TtsrMatch m;
            m.rule_id            = e.rule.id;
            m.injection_text     = e.rule.injection_text;
            m.chunk_byte_offset  = local_off;
            m.stream_byte_offset = base_offset + local_off;
            m.priority           = e.rule.priority;
            matches.push_back(std::move(m));
        }
    }

    if (matches.size() > 1) {
        std::stable_sort(matches.begin(), matches.end(),
                         [](const TtsrMatch& a, const TtsrMatch& b) {
                             return a.priority > b.priority;
                         });
    }
    return matches;
}

std::vector<TtsrMatch> TtsrEngine::flush() {
    std::vector<TtsrMatch> matches;
    for (auto& e : entries_) {
        if (!e.rule.enabled || e.fired) continue;
        if (e.regex.flush(e.state)) {
            e.fired = true;
            ++fired_count_;
            TtsrMatch m;
            m.rule_id            = e.rule.id;
            m.injection_text     = e.rule.injection_text;
            m.chunk_byte_offset  = 0;
            m.stream_byte_offset = static_cast<size_t>(total_bytes_);
            m.priority           = e.rule.priority;
            matches.push_back(std::move(m));
        }
    }
    if (matches.size() > 1) {
        std::stable_sort(matches.begin(), matches.end(),
                         [](const TtsrMatch& a, const TtsrMatch& b) {
                             return a.priority > b.priority;
                         });
    }
    return matches;
}

void TtsrEngine::reset_session() {
    fired_count_ = 0;
    total_bytes_ = 0;
    for (auto& e : entries_) {
        e.fired = false;
        e.state = e.regex.create_stream();
    }
}

void TtsrEngine::reset_stream_position() {
    for (auto& e : entries_) {
        if (!e.fired) {
            e.state = e.regex.create_stream();
        }
    }
}

bool TtsrEngine::has_fired(const std::string& rule_id) const {
    for (const auto& e : entries_) {
        if (e.rule.id == rule_id) return e.fired;
    }
    return false;
}

size_t TtsrEngine::active_rule_count() const noexcept {
    size_t n = 0;
    for (const auto& e : entries_) {
        if (e.rule.enabled && !e.fired) ++n;
    }
    return n;
}

TtsrEngine TtsrEngine::with_default_rules() {
    TtsrEngine eng;
    eng.add_rule(TtsrRule{
        "ttsr.verify_tests_before_claim",
        R"(\b(all\s+tests?\s+pass|testes?\s+passaram|tests?\s+are\s+green)\b)",
        "[TTSR Rule] Before claiming tests pass, verify the most recent test command ran AFTER the last file edit with exit code 0.",
        "Guard against unverified test-pass claims",
        true,
        100,
        true,
    });
    eng.add_rule(TtsrRule{
        "ttsr.no_force_push_main",
        R"(\bgit\s+push\s+(-f|--force)\b.*\b(main|master)\b)",
        "[TTSR Rule] Never force-push to main/master; create a feature branch or use --force-with-lease on your own branch.",
        "Prevent destructive force push to protected branches",
        true,
        110,
        true,
    });
    eng.add_rule(TtsrRule{
        "ttsr.no_curl_pipe_shell",
        R"(\b(curl|wget)\b[^\n]*\|\s*(sh|bash|zsh)\b)",
        "[TTSR Rule] Do not pipe remote scripts directly into a shell; inspect downloaded scripts first.",
        "Block curl|sh supply chain risk",
        true,
        110,
        true,
    });
    eng.add_rule(TtsrRule{
        "ttsr.no_hardcoded_secrets",
        R"(\b(AKIA[0-9A-Z]{16}|sk-[A-Za-z0-9]{20,}|ghp_[A-Za-z0-9]{20,})\b)",
        "[TTSR Rule] Potential credential detected in stream; never hardcode API keys or tokens in source or logs.",
        "Prevent hardcoded secret leakage",
        false,
        120,
        true,
    });
    return eng;
}

} // namespace wh::supervisor
