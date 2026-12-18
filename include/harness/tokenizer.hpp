#pragma once
// Pure C++20 deterministic client-side tokenizer for warp-harness (libharness).
// Zero external / POSIX TTY / UI dependencies.
// Supports:
//   1) Direct GGUF v2/v3 KV header vocabulary & BPE merge loader (via std::ifstream, no mmap)
//   2) Fast deterministic BPE/wordpiece fallback estimator with server usage calibration.

#include "types.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace wh {

class FastTokenizer {
public:
    FastTokenizer();

    // Load tokenizer metadata directly from a GGUF v2/v3 file header (KV section only).
    bool load_gguf_vocab(const std::string& gguf_path);

    bool has_gguf_vocab() const { return has_gguf_; }
    size_t vocab_size() const { return id_to_token_.size(); }

    double calibration_scale() const {
        return calibration_scale_.load(std::memory_order_relaxed);
    }

    bool has_token(const std::string& token) const {
        return has_gguf_ && vocab_.find(token) != vocab_.end();
    }

    std::string decode_token(int32_t id) const;

    std::vector<int32_t> encode(const std::string& text) const;
    uint32_t count_tokens(const std::string& text) const;
    uint32_t count_message_tokens(const Message& m) const;
    uint32_t count_messages_tokens(const std::vector<Message>& msgs) const;

    // Reconcile fallback estimator against server-reported prompt/usage token count.
    void reconcile_usage(uint32_t estimated, uint32_t actual);

private:
    bool has_gguf_             = false;
    bool uses_gpt2_byte_level_ = false;
    bool uses_sentencepiece_   = false;
    int32_t unk_id_            = 0;
    size_t max_token_len_      = 0;
    std::string gguf_model_;
    std::vector<std::string> id_to_token_;
    std::unordered_map<std::string, int32_t> vocab_;
    std::unordered_map<std::string, int32_t> merges_;
    std::vector<std::pair<std::string, int32_t>> special_tokens_;
    std::string byte_to_u8_[256];
    std::atomic<double> calibration_scale_{1.0};

    void init_gpt2_byte_table();
    std::string bytes_to_bpe_str(const std::string& raw) const;
    int32_t lookup_or_byte_fallback(const std::string& sym) const;
    void bpe_encode_piece(const std::string& piece, std::vector<int32_t>& out) const;
    void longest_match_encode(const std::string& span, std::vector<int32_t>& out) const;
    void encode_gguf_plain(const std::string& span, std::vector<int32_t>& out) const;
    std::vector<int32_t> encode_gguf(const std::string& text) const;
    std::vector<int32_t> encode_fallback(const std::string& text) const;
};

} // namespace wh
