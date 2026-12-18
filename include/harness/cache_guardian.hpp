#pragma once
// Pure C++20 Prefix Cache Guardian for warp-harness (libharness).
// Enforces 3-zone prompt layout aligned to block_alignment (default 64 tokens,
// matching WarpGrid RadixPrefixCache & --ssd-cache) with per-block SHA-256 verification.
// Zero external / POSIX TTY / UI dependencies.

#include "sha256.hpp"
#include "tokenizer.hpp"
#include "types.hpp"

#include <algorithm>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace wh {

class PrefixCacheGuardian {
public:
    struct FreezeResult {
        std::string              aligned_prefix;
        uint32_t                 token_count = 0;
        uint32_t                 num_blocks  = 0;
        std::vector<std::string> block_hashes;
    };

    struct VerifyResult {
        bool        ok                 = true;
        int32_t     first_broken_block = -1;
        std::string reason;
    };

    explicit PrefixCacheGuardian(uint32_t block_alignment = 64, bool strict_freeze = true)
        : block_alignment_(std::max<uint32_t>(1, block_alignment)),
          strict_freeze_(strict_freeze) {}

    FreezeResult freeze_static_prefix(
        const std::string& system_prompt,
        const std::vector<std::pair<std::string, std::string>>& tools_sorted,
        const FastTokenizer& tok);

    // Fix B1 (Deferred Tool Index): freezes Zone 1 with ONLY a compact deterministic
    // sorted 1-line tool index (name: brief summary) instead of duplicating full JSON schemas
    // that are already passed via native req["tools"] or loaded on-demand via tool_search.
    FreezeResult freeze_static_prefix_indexed(
        const std::string& system_prompt,
        const std::vector<std::pair<std::string, std::string>>& tool_index_sorted,
        const FastTokenizer& tok);

    VerifyResult verify_prefix(const std::string& candidate_prefix,
                               const FastTokenizer& tok,
                               bool strict_block = true);

    std::vector<Message> build_guarded_messages(const std::string& frozen_prefix,
                                                const std::vector<Message>& history,
                                                const std::string& dynamic_tail,
                                                const FastTokenizer& tok,
                                                VerifyResult* out_verify = nullptr);

    uint32_t block_alignment() const { return block_alignment_; }
    bool     strict_freeze() const { return strict_freeze_; }
    bool     is_frozen() const { return is_frozen_; }
    uint32_t frozen_token_count() const { return frozen_token_count_; }
    uint32_t frozen_block_count() const { return static_cast<uint32_t>(frozen_block_hashes_.size()); }
    uint32_t mutation_count() const { return mutation_count_; }
    int32_t  last_mutation_block() const { return last_mutation_block_; }
    const std::string& last_mutation_reason() const { return last_mutation_reason_; }
    const std::string& frozen_prefix() const { return frozen_prefix_; }
    const std::vector<std::string>& frozen_block_hashes() const { return frozen_block_hashes_; }

private:
    uint32_t                 block_alignment_ = 64;
    bool                     strict_freeze_   = true;
    bool                     is_frozen_       = false;
    std::string              frozen_prefix_;
    uint32_t                 frozen_token_count_ = 0;
    std::vector<std::string> frozen_block_hashes_;
    uint32_t                 mutation_count_      = 0;
    int32_t                  last_mutation_block_ = -1;
    std::string              last_mutation_reason_;

    VerifyResult record_mutation(int32_t block_idx, std::string reason);
    static std::string hash_token_block(const std::vector<int32_t>& tokens,
                                        size_t offset,
                                        uint32_t count);
    std::string pad_to_block_alignment(const std::string& base, const FastTokenizer& tok) const;
};

} // namespace wh
