#pragma once
// MAKO Harness v4 — Track F3A: Linear-Time TTSR (Time-Traveling Stream Rules) Engine
//
// Upgrades Oh My Pi's TTSR with a mathematically guaranteed linear-time Thompson NFA +
// L1-cache-compact Lazy DFA simulator (RE2-style):
//   - Supported syntax: literals, '.', '*', '+', '?', '{m}', '{m,}', '{m,n}', '|',
//     '(...)', '(?:...)', '[a-z]', '[^a-z]', '\d', '\D', '\w', '\W', '\s', '\S',
//     '\b', '\B', '^', '$', '(?i)', non-greedy suffixes '*?', '+?', '??', escapes.
//   - Byte equivalence class compression + flat SoA int16_t transition table +
//     mathematically exact ground-state first-byte fast-skip.
//   - 100% immune to catastrophic backtracking / ReDoS: O(N * M) worst-case guaranteed.
//   - Streaming chunk API: feed_chunk(std::string_view) tracks matched rule IDs,
//     fires AT MOST ONCE per rule per session (resets cleanly on handoff).
//   - Performance target: < 5 us per 64-256 B chunk; ReDoS torture < 1 ms.

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace wh::supervisor {

// ---------------------------------------------------------------------------
// Linear-Time Regular Expression (Thompson NFA + Compact Lazy DFA)
// ---------------------------------------------------------------------------

class LinearRegex {
public:
    static constexpr size_t kDefaultMaxDfaStates = 2048;

    struct StreamState {
        int32_t               dfa_state     = 0;
        bool                  matched       = false;
        bool                  nfa_fallback  = false;
        bool                  prev_word     = false;
        bool                  at_start      = true;
        std::vector<uint64_t> nfa_active; // used only if DFA cache cap is exceeded
    };

    LinearRegex() = default;

    bool compile(std::string_view pattern,
                 bool case_insensitive = false,
                 std::string* err = nullptr,
                 size_t max_dfa_states = kDefaultMaxDfaStates);

    bool               valid() const noexcept { return valid_; }
    const std::string& pattern() const noexcept { return pattern_; }
    bool               case_insensitive() const noexcept { return case_insensitive_; }
    size_t             nfa_state_count() const noexcept { return nfa_.size(); }
    size_t             dfa_state_count() const noexcept { return dfa_meta_.size(); }
    size_t             max_dfa_states() const noexcept { return max_dfa_states_; }

    StreamState create_stream() const;

    // Feed a streaming chunk. Returns true on the FIRST chunk that causes a match
    // (or if already matched). If match_offset != nullptr and a match newly occurs,
    // sets *match_offset to the byte offset within `chunk` where the match completed.
    bool feed(StreamState& st, std::string_view chunk, size_t* match_offset = nullptr);

    // Notify end-of-stream (resolves trailing \b, \B, $ assertions).
    bool flush(StreamState& st);

    // Convenience one-shot substring match (linear-time guaranteed).
    bool matches(std::string_view text);

    // Const one-shot match (uses Thompson NFA directly — thread-safe, zero mutation).
    bool matches_const(std::string_view text) const;

private:
    enum class NfaOp : uint8_t {
        ByteClass    = 0,
        Split        = 1,
        WordBoundary = 2, // \b if !negated, \B if negated
        StartAnchor  = 3, // ^
        EndAnchor    = 4, // $
        Accept       = 5,
    };

    struct ByteClassMask {
        std::array<uint64_t, 4> bits{};

        void set(uint8_t b) noexcept {
            bits[b >> 6] |= (uint64_t{1} << (b & 63));
        }
        bool test(uint8_t b) const noexcept {
            return ((bits[b >> 6] >> (b & 63)) & 1u) != 0;
        }
        void invert() noexcept {
            for (auto& w : bits) w = ~w;
        }
        void merge(const ByteClassMask& other) noexcept {
            for (size_t i = 0; i < 4; ++i) bits[i] |= other.bits[i];
        }
    };

    struct NfaNode {
        NfaOp         op      = NfaOp::Accept;
        bool          negated = false;
        int32_t       out1    = -1;
        int32_t       out2    = -1;
        ByteClassMask mask{};
    };

    struct DfaKey {
        std::vector<uint64_t> bits;
        bool                  prev_word = false;
        bool                  at_start  = false;

        bool operator==(const DfaKey& o) const noexcept {
            return prev_word == o.prev_word && at_start == o.at_start && bits == o.bits;
        }
    };

    struct DfaKeyHash {
        size_t operator()(const DfaKey& k) const noexcept;
    };

    // Cold metadata separated from hot flat int16_t transition table (SoA layout).
    struct DfaMeta {
        std::vector<uint64_t> nfa_bits;
        bool                  prev_word     = false;
        bool                  at_start      = false;
        bool                  is_accept     = false;
        bool                  accept_on_eof = false;
    };

    // Reserved fixed DFA state IDs:
    //   0 = ground (prev_word=false, at_start=true)  — initial state
    //   1 = ground (prev_word=false, at_start=false)
    //   2 = ground (prev_word=true,  at_start=false)
    //   3 = sticky Accept state
    static constexpr int16_t kUncomputedState = -1;
    static constexpr int16_t kFallbackState   = -2;
    static constexpr int32_t kGroundStart     = 0;
    static constexpr int32_t kGroundNonWord   = 1;
    static constexpr int32_t kGroundWord      = 2;
    static constexpr int32_t kAcceptState     = 3;

    static bool is_word_byte(uint8_t b) noexcept;

    void set_bit(std::vector<uint64_t>& bits, int32_t idx) const noexcept {
        bits[static_cast<size_t>(idx) >> 6] |= (uint64_t{1} << (idx & 63));
    }
    bool test_bit(const std::vector<uint64_t>& bits, int32_t idx) const noexcept {
        return ((bits[static_cast<size_t>(idx) >> 6] >> (idx & 63)) & 1u) != 0;
    }

    void build_byte_classes();
    void compute_first_byte_fast_skip();

    // Expand all epsilon transitions including \b, \B, ^, $ for given context.
    // Returns true if Accept is reached.
    bool expand_conditional(const std::vector<uint64_t>& base,
                            bool inject_start,
                            bool prev_word,
                            bool curr_word,
                            bool at_start,
                            bool at_end,
                            std::vector<uint64_t>& out_pre) const;

    // Step ByteClass nodes on byte `b`, then expand unconditional splits.
    // Returns true if Accept is reached.
    bool step_byte_nfa(const std::vector<uint64_t>& pre,
                       uint8_t b,
                       std::vector<uint64_t>& out_post) const;

    int32_t compute_dfa_transition(int32_t state_id, uint8_t b, uint8_t cls);
    bool    step_nfa_fallback(StreamState& st, uint8_t b) const;

    std::string pattern_;
    bool        case_insensitive_ = false;
    bool        valid_            = false;
    bool        matches_empty_    = false;
    size_t      max_dfa_states_   = kDefaultMaxDfaStates;
    size_t      bit_words_        = 0;

    int32_t              nfa_start_  = -1;
    int32_t              nfa_accept_ = -1;
    std::vector<NfaNode> nfa_;

    // Byte equivalence classes & hot flat SoA transition table
    std::array<uint8_t, 256> byte_class_{};
    uint32_t                 num_classes_  = 256;
    uint32_t                 class_stride_ = 256;
    uint32_t                 class_shift_  = 8;
    std::vector<int16_t>     dfa_next_; // size = dfa_meta_.size() * class_stride_
    std::vector<DfaMeta>     dfa_meta_;
    std::unordered_map<DfaKey, int32_t, DfaKeyHash> dfa_index_;

    // Exact ground-state first-byte fast-skip metadata
    bool          has_fast_skip_     = false;
    uint8_t       fast_skip_mode_    = 0; // 0=mask, 1=single byte (memchr), 2=single ASCII letter (ci)
    uint8_t       fast_skip_byte_    = 0;
    ByteClassMask first_byte_mask_{};

    // Reusable scratch buffers
    mutable std::vector<uint64_t> scratch_pre_;
    mutable std::vector<uint64_t> scratch_post_;
};

// ---------------------------------------------------------------------------
// Time-Traveling Stream Rules (TTSR) Engine
// ---------------------------------------------------------------------------

struct TtsrRule {
    std::string id;
    std::string pattern;
    std::string injection_text;
    std::string description;
    bool        case_insensitive = true;
    int         priority         = 0; // higher fires first when multiple trigger on same chunk
    bool        enabled          = true;
};

struct TtsrMatch {
    std::string rule_id;
    std::string injection_text;
    size_t      stream_byte_offset = 0;
    size_t      chunk_byte_offset  = 0;
    int         priority           = 0;
};

class TtsrEngine {
public:
    TtsrEngine() = default;

    bool add_rule(TtsrRule rule, std::string* err = nullptr);
    bool remove_rule(const std::string& rule_id);
    bool set_rule_enabled(const std::string& rule_id, bool enabled);

    // Feed a streaming output chunk. Each matching rule fires AT MOST ONCE per session.
    // Returned matches are sorted by descending priority, then registration order.
    std::vector<TtsrMatch> feed_chunk(std::string_view chunk);

    // Flush end-of-stream boundary checks (\b, $).
    std::vector<TtsrMatch> flush();

    // Full session reset (used on handoff / new session): re-arms all rules and resets stream state.
    void reset_session();

    // Reset only streaming automaton positions without un-firing rules already triggered this session.
    void reset_stream_position();

    bool     has_fired(const std::string& rule_id) const;
    size_t   fired_count() const noexcept { return fired_count_; }
    size_t   rule_count() const noexcept { return entries_.size(); }
    size_t   active_rule_count() const noexcept;
    uint64_t total_bytes_processed() const noexcept { return total_bytes_; }

    // Pre-built factory with high-signal coding-harness TTSR rules.
    static TtsrEngine with_default_rules();

private:
    struct RuleEntry {
        TtsrRule                 rule;
        LinearRegex              regex;
        LinearRegex::StreamState state;
        bool                     fired = false;
    };

    std::vector<RuleEntry> entries_;
    size_t                 fired_count_ = 0;
    uint64_t               total_bytes_ = 0;
};

} // namespace wh::supervisor

namespace wh {
using supervisor::LinearRegex;
using supervisor::TtsrRule;
using supervisor::TtsrMatch;
using supervisor::TtsrEngine;
} // namespace wh
