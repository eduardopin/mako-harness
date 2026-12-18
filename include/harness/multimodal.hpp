#pragma once
// v2.8 Multimodal, Live Model Discovery & Easy Secure User Connections Engine for cg-har.
// Pure C++20, zero external dependencies, zero UI/TTY dependencies.

#include "clipboard_drop.hpp"
#include "config.hpp"
#include "http_client.hpp"
#include "json.hpp"
#include "model_catalog.hpp"
#include "platform.hpp"
#include "profiles.hpp"
#include "types.hpp"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace wh {

// ============================================================================
// 1. Base64 & Data URI Utilities (Pure C++20)
// ============================================================================

std::string base64_encode(const uint8_t* data, size_t len);
std::string base64_encode(const std::string& bytes);
bool base64_decode(const std::string& b64, std::string& out_bytes);

namespace multimodal_detail {

std::string to_lower(const std::string& s);
std::string trim(const std::string& s);

} // namespace multimodal_detail

std::string detect_media_mime(const std::string& path);
bool is_image_path(const std::string& path);
bool is_video_path(const std::string& path);
bool is_audio_path(const std::string& path);

bool file_to_data_uri(const std::string& path,
                      std::string& uri_out,
                      std::string* err_out = nullptr,
                      size_t max_bytes = 20u * 1024u * 1024u);

// ============================================================================
// 2. Multimodal Message Content Builder
// ============================================================================

struct MediaAttachmentRef {
    std::string path;
    std::string kind; // "image" | "video" | "audio"
    std::string mime;
};

std::vector<MediaAttachmentRef> extract_media_refs_from_text(const std::string& prompt_text);

Json build_multimodal_user_content(const std::string& text,
                                   const std::vector<MediaAttachmentRef>& media,
                                   bool allow_video_url = true,
                                   size_t max_file_bytes = 20u * 1024u * 1024u);

// ----------------------------------------------------------------------------
// Vision capability guards (text-only checkpoints, e.g. WarpGrid vision_enabled=false)
// ----------------------------------------------------------------------------

inline constexpr const char* kVisionOmittedNotice =
    "[Image omitted: active model has no vision encoder]";

// Replace every image/video reference in `text` that build_multimodal_user_content() would
// turn into an image_url/video_url part ("[Image: ... | path=...]" tags and bare media paths)
// with kVisionOmittedNotice. Audio refs and plain text are untouched. Idempotent.
std::string strip_vision_media_from_text(const std::string& text, size_t* stripped_count = nullptr);

// True when a provider error says the active model cannot accept image input
// (e.g. WarpGrid "HTTP 400: loaded model checkpoint has no vision encoder").
bool is_vision_unsupported_error(const std::string& err);

// Parse WarpGrid /status vision capability. Returns 1 (vision_enabled=true), 0 (false), -1 (unknown).
int parse_status_vision_enabled(const Json& status_root);

// ============================================================================
// 3. Model Modality Classification & Media Generation
// ============================================================================

enum class MediaOutputKind : uint8_t {
    Text  = 0,
    Image = 1,
    Video = 2,
    Audio = 3
};

inline const char* media_output_kind_name(MediaOutputKind k) {
    switch (k) {
        case MediaOutputKind::Text:  return "text";
        case MediaOutputKind::Image: return "image";
        case MediaOutputKind::Video: return "video";
        case MediaOutputKind::Audio: return "audio";
    }
    return "text";
}

MediaOutputKind infer_model_output_kind(const std::string& model_id);

struct MediaGenerationResult {
    bool                     ok = false;
    MediaOutputKind          kind = MediaOutputKind::Image;
    std::vector<std::string> saved_paths;
    std::string              text_reply;
    std::string              job_id;
    std::string              error;
};

Json build_openrouter_image_chat_request(const std::string& model,
                                         const std::string& prompt,
                                         const std::string& aspect_ratio = "");

Json build_openai_images_request(const std::string& model,
                                 const std::string& prompt,
                                 const std::string& size = "1024x1024",
                                 int n = 1);

MediaGenerationResult parse_and_save_image_response(const std::string& response_json,
                                                    const std::string& output_dir,
                                                    const std::string& prefix = "img");

MediaGenerationResult generate_image_via_provider(const AccountProfile& profile,
                                                  const std::string& prompt,
                                                  const std::string& output_dir,
                                                  const std::string& size = "1024x1024",
                                                  int timeout_ms = 120000);

MediaGenerationResult generate_video_via_provider(const AccountProfile& profile,
                                                  const std::string& prompt,
                                                  const std::string& output_dir,
                                                  int poll_timeout_ms = 180000,
                                                  int poll_interval_ms = 2000);

// ============================================================================
// 4. Live Model Discovery (GET /v1/models + Ollama /api/tags fallback)
// ============================================================================

struct DiscoveredRemoteModel {
    std::string     id;
    std::string     provider_profile_id;
    std::string     provider_label;
    uint32_t        context_length = 0;
    MediaOutputKind output_kind = MediaOutputKind::Text;
    bool            supports_vision = false;
    std::string     pricing_hint;
};

struct RemoteServerProbe {
    bool                               ok = false;
    std::string                        normalized_chat_endpoint;
    std::string                        models_endpoint;
    std::string                        detected_engine; // "vllm"|"ollama"|"llamacpp"|"openrouter"|"deepinfra"|"openai-compat"
    std::vector<DiscoveredRemoteModel> models;
    std::string                        error;
};

std::string normalize_server_base_url(const std::string& raw_url);
std::string server_models_url(const std::string& endpoint_or_base);
std::string server_chat_url(const std::string& endpoint_or_base);

RemoteServerProbe probe_remote_models(const std::string& endpoint_or_base,
                                      const std::string& api_key = "",
                                      const std::string& profile_id = "",
                                      const std::string& provider_label = "",
                                      int timeout_ms = 5000);

// ============================================================================
// 5. Easy Secure User Connections Persistence (~/.config/mako/connections.toml, 0600)
// ============================================================================

std::string user_connections_path();
std::vector<AccountProfile> load_user_connection_profiles(const std::string& custom_path = "");
bool save_user_connection_profile(const AccountProfile& prof, const std::string& custom_path = "");
bool save_profile_api_key(const std::string& profile_id,
                          ProfileKind kind,
                          const std::string& label,
                          const std::string& endpoint,
                          const std::string& model,
                          const std::string& api_key,
                          const std::string& custom_path = "");

} // namespace wh
