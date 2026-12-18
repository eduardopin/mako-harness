#include "harness/cache_guardian.hpp"

#include <algorithm>
#include <cstdint>

namespace wh {

PrefixCacheGuardian::FreezeResult PrefixCacheGuardian::freeze_static_prefix(
    const std::string& system_prompt,
    const std::vector<std::pair<std::string, std::string>>& tools_sorted,
    const FastTokenizer& tok) {

    std::vector<std::pair<std::string, std::string>> canonical_tools = tools_sorted;
    std::sort(canonical_tools.begin(), canonical_tools.end(),
              [](const auto& a, const auto& b) {
                  if (a.first != b.first) return a.first < b.first;
                  return a.second < b.second;
              });

    std::string base = system_prompt;
    if (!canonical_tools.empty()) {
        if (!base.empty() && base.back() != '\n') base.push_back('\n');
        base += "\n[TOOLS]\n";
        for (const auto& [name, schema] : canonical_tools) {
            base += name;
            base += ": ";
            base += schema;
            base.push_back('\n');
        }
    }

    std::string aligned = base;
    std::vector<int32_t> tokens = tok.encode(aligned);

    if (!tokens.empty() && (tokens.size() % block_alignment_) != 0) {
        aligned = pad_to_block_alignment(base, tok);
        tokens = tok.encode(aligned);
    }

    const uint32_t total_tokens = static_cast<uint32_t>(tokens.size());
    const uint32_t num_blocks   = total_tokens / block_alignment_;

    std::vector<std::string> hashes;
    hashes.reserve(num_blocks);
    for (uint32_t b = 0; b < num_blocks; ++b) {
        hashes.push_back(hash_token_block(tokens, b * block_alignment_, block_alignment_));
    }

    frozen_prefix_       = aligned;
    frozen_token_count_  = total_tokens;
    frozen_block_hashes_ = hashes;
    is_frozen_           = true;

    FreezeResult res;
    res.aligned_prefix = std::move(aligned);
    res.token_count    = total_tokens;
    res.num_blocks     = num_blocks;
    res.block_hashes   = std::move(hashes);
    return res;
}

PrefixCacheGuardian::FreezeResult PrefixCacheGuardian::freeze_static_prefix_indexed(
    const std::string& system_prompt,
    const std::vector<std::pair<std::string, std::string>>& tool_index_sorted,
    const FastTokenizer& tok) {

    std::vector<std::pair<std::string, std::string>> canonical_idx;
    canonical_idx.reserve(tool_index_sorted.size());
    for (const auto& [name, desc] : tool_index_sorted) {
        if (name.empty()) continue;
        // Strip accidental JSON schema bloat and normalize to compact 1-line summary (<= 96 chars).
        std::string brief;
        if (!desc.empty() && desc.front() == '{') {
            brief = "tool (load full schema via native tools or tool_search)";
        } else {
            brief.reserve(std::min<size_t>(desc.size(), 96));
            bool prev_sp = false;
            for (unsigned char c : desc) {
                char ch = (c == '\r' || c == '\n' || c == '\t') ? ' ' : static_cast<char>(c);
                if (ch == ' ') {
                    if (prev_sp || brief.empty()) continue;
                    prev_sp = true;
                } else {
                    prev_sp = false;
                }
                brief.push_back(ch);
                if (brief.size() >= 96) break;
            }
            while (!brief.empty() && brief.back() == ' ') brief.pop_back();
        }
        canonical_idx.emplace_back(name, std::move(brief));
    }

    std::sort(canonical_idx.begin(), canonical_idx.end(),
              [](const auto& a, const auto& b) {
                  if (a.first != b.first) return a.first < b.first;
                  return a.second < b.second;
              });
    canonical_idx.erase(
        std::unique(canonical_idx.begin(), canonical_idx.end(),
                    [](const auto& a, const auto& b) { return a.first == b.first; }),
        canonical_idx.end());

    std::string base = system_prompt;
    if (!canonical_idx.empty()) {
        if (!base.empty() && base.back() != '\n') base.push_back('\n');
        base += "\n[TOOLS_INDEX]\n";
        for (const auto& [name, brief] : canonical_idx) {
            base += "- ";
            base += name;
            if (!brief.empty()) {
                base += ": ";
                base += brief;
            }
            base.push_back('\n');
        }
    }

    std::string aligned = base;
    std::vector<int32_t> tokens = tok.encode(aligned);

    if (!tokens.empty() && (tokens.size() % block_alignment_) != 0) {
        aligned = pad_to_block_alignment(base, tok);
        tokens = tok.encode(aligned);
    }

    const uint32_t total_tokens = static_cast<uint32_t>(tokens.size());
    const uint32_t num_blocks   = total_tokens / block_alignment_;

    std::vector<std::string> hashes;
    hashes.reserve(num_blocks);
    for (uint32_t b = 0; b < num_blocks; ++b) {
        hashes.push_back(hash_token_block(tokens, b * block_alignment_, block_alignment_));
    }

    frozen_prefix_       = aligned;
    frozen_token_count_  = total_tokens;
    frozen_block_hashes_ = hashes;
    is_frozen_           = true;

    FreezeResult res;
    res.aligned_prefix = std::move(aligned);
    res.token_count    = total_tokens;
    res.num_blocks     = num_blocks;
    res.block_hashes   = std::move(hashes);
    return res;
}

PrefixCacheGuardian::VerifyResult PrefixCacheGuardian::verify_prefix(
    const std::string& candidate_prefix,
    const FastTokenizer& tok,
    bool strict_block) {
    if (!is_frozen_) {
        return record_mutation(0, "no frozen prefix has been initialized");
    }

    const std::vector<int32_t> cand_tokens = tok.encode(candidate_prefix);
    const uint32_t frozen_blocks    = static_cast<uint32_t>(frozen_block_hashes_.size());
    const uint32_t cand_full_blocks = static_cast<uint32_t>(cand_tokens.size() / block_alignment_);
    const uint32_t check_blocks     = std::min(frozen_blocks, cand_full_blocks);

    for (uint32_t b = 0; b < check_blocks; ++b) {
        const std::string h = hash_token_block(cand_tokens, b * block_alignment_, block_alignment_);
        if (h != frozen_block_hashes_[b]) {
            return record_mutation(
                static_cast<int32_t>(b),
                "frozen prefix block " + std::to_string(b) + " mutated (SHA-256 mismatch)");
        }
    }

    if (cand_tokens.size() < frozen_token_count_) {
        const int32_t blk = static_cast<int32_t>(cand_full_blocks);
        return record_mutation(
            blk,
            "frozen prefix truncated at block " + std::to_string(blk));
    }

    if (strict_block) {
        if (cand_tokens.size() > frozen_token_count_) {
            const int32_t blk = static_cast<int32_t>(frozen_blocks);
            return record_mutation(
                blk,
                "frozen prefix extended beyond frozen boundary (block " + std::to_string(blk) + ")");
        }
        if (candidate_prefix != frozen_prefix_) {
            size_t diff_pos = 0;
            const size_t min_len = std::min(candidate_prefix.size(), frozen_prefix_.size());
            while (diff_pos < min_len && candidate_prefix[diff_pos] == frozen_prefix_[diff_pos]) {
                ++diff_pos;
            }
            const size_t tok_pos = tok.encode(frozen_prefix_.substr(0, diff_pos)).size();
            int32_t blk = static_cast<int32_t>(tok_pos / block_alignment_);
            if (frozen_blocks > 0 && blk >= static_cast<int32_t>(frozen_blocks)) {
                blk = static_cast<int32_t>(frozen_blocks - 1);
            }
            return record_mutation(
                blk,
                "frozen prefix bytes diverged at block " + std::to_string(blk));
        }
    }

    return VerifyResult{true, -1, ""};
}

std::vector<Message> PrefixCacheGuardian::build_guarded_messages(
    const std::string& frozen_prefix,
    const std::vector<Message>& history,
    const std::string& dynamic_tail,
    const FastTokenizer& tok,
    VerifyResult* out_verify) {
    std::string effective_prefix = frozen_prefix;
    if (is_frozen_) {
        VerifyResult vr = verify_prefix(frozen_prefix, tok, true);
        if (out_verify) *out_verify = vr;
        if (!vr.ok && strict_freeze_) {
            effective_prefix = frozen_prefix_;
        }
    } else if (out_verify) {
        *out_verify = VerifyResult{true, -1, ""};
    }

    std::vector<Message> out;
    out.reserve(history.size() + 2);

    if (!effective_prefix.empty()) {
        Message sys;
        sys.role        = Role::System;
        sys.content     = effective_prefix;
        sys.token_count = tok.count_tokens(effective_prefix);
        out.push_back(std::move(sys));
    }

    for (const auto& m : history) {
        if (m.role == Role::System) continue;
        out.push_back(m);
        // Fold the immutable suffix into the wire copy of EVERY turn, so old messages never change bytes.
        if (!m.wire_suffix.empty()) {
            out.back().content += "\n\n" + m.wire_suffix;
            out.back().wire_suffix.clear();
        }
    }

    if (!dynamic_tail.empty()) {
        // Fix B3: NEVER inject a stray Role::User message immediately after Role::Tool
        // (breaks strict Assistant(tool_call) -> Tool(result) ordering in Anthropic/OpenAI),
        // and avoid consecutive Role::User -> Role::User turns by attaching ephemeral context
        // cleanly as a suffix block on the active wire message without mutating Zone 2 history_.
        if (!out.empty() && (out.back().role == Role::Tool || out.back().role == Role::User)) {
            if (!out.back().content.empty() && out.back().content.back() != '\n') {
                out.back().content.push_back('\n');
            }
            out.back().content += "\n[ephemeral_context]\n" + dynamic_tail;
            out.back().token_count = tok.count_message_tokens(out.back());
        } else {
            Message tail;
            tail.role        = Role::User;
            tail.content     = dynamic_tail;
            tail.token_count = tok.count_tokens(dynamic_tail);
            out.push_back(std::move(tail));
        }
    }

    return out;
}

PrefixCacheGuardian::VerifyResult PrefixCacheGuardian::record_mutation(int32_t block_idx, std::string reason) {
    ++mutation_count_;
    last_mutation_block_  = block_idx;
    last_mutation_reason_ = reason;
    return VerifyResult{false, block_idx, std::move(reason)};
}

std::string PrefixCacheGuardian::hash_token_block(const std::vector<int32_t>& tokens,
                                                  size_t offset,
                                                  uint32_t count) {
    Sha256 h;
    uint8_t buf[4];
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t v = static_cast<uint32_t>(tokens[offset + i]);
        buf[0] = static_cast<uint8_t>(v & 0xFFu);
        buf[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
        buf[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
        buf[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
        h.update(buf, 4);
    }
    return Sha256::hex(h.finalize(), 64);
}

std::string PrefixCacheGuardian::pad_to_block_alignment(const std::string& base, const FastTokenizer& tok) const {
    static const std::string kPadOpen  = "\n<!-- warp-pad:";
    static const std::string kPadClose = " -->";
    static constexpr const char* kAtoms[] = {".", "-", ";", ":", "|", ",", "+", "~", " ", "\n"};
    static constexpr size_t kNumAtoms = sizeof(kAtoms) / sizeof(kAtoms[0]);

    std::string body;
    auto make_candidate = [&](const std::string& b) {
        return base + kPadOpen + b + kPadClose;
    };

    std::string cand = make_candidate(body);
    size_t cur = tok.encode(cand).size();
    if (cur % block_alignment_ == 0) return cand;

    {
        const size_t rem = block_alignment_ - (cur % block_alignment_);
        std::string trial_body;
        trial_body.reserve(rem);
        for (size_t i = 0; i < rem; ++i) {
            trial_body.push_back((i % 2 == 0) ? '.' : '-');
        }
        std::string trial = make_candidate(trial_body);
        size_t trial_len = tok.encode(trial).size();
        if (trial_len % block_alignment_ == 0) {
            return trial;
        }
    }

    const size_t max_steps = static_cast<size_t>(block_alignment_) * 8u;
    for (size_t step = 0; step < max_steps && (cur % block_alignment_) != 0; ++step) {
        bool found_unit = false;
        size_t best_delta = SIZE_MAX;
        std::string best_atom;

        for (size_t k = 0; k < kNumAtoms; ++k) {
            const char* atom = kAtoms[(step + k) % kNumAtoms];
            std::string trial = make_candidate(body + atom);
            size_t next_len = tok.encode(trial).size();
            if (next_len == cur + 1) {
                body += atom;
                cur = next_len;
                found_unit = true;
                break;
            }
            if (next_len > cur && (next_len - cur) < best_delta) {
                best_delta = next_len - cur;
                best_atom = atom;
            }
        }
        if (!found_unit) {
            if (!best_atom.empty()) {
                body += best_atom;
                cur = tok.encode(make_candidate(body)).size();
            } else {
                body.push_back((step % 2 == 0) ? '.' : '-');
                cur = tok.encode(make_candidate(body)).size();
            }
        }
    }

    return make_candidate(body);
}

} // namespace wh
