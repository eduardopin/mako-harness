#pragma once
// Universal Drag-and-Drop, Bracketed Paste, and Cross-Platform Ctrl+V Clipboard
// input subsystem for warp-harness (Linux Wayland/X11, WSL, macOS, Windows).
// Pure C++20, zero external dependencies, zero shell injection.

#include "platform.hpp"
#include "types.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

namespace wh {

enum class AttachmentKind : uint8_t {
    TextSnippet = 0,
    FileCode    = 1,
    Image       = 2,
    Directory   = 3,
    Url         = 4
};

inline const char* attachment_kind_name(AttachmentKind k) {
    switch (k) {
        case AttachmentKind::TextSnippet: return "snippet";
        case AttachmentKind::FileCode:    return "file";
        case AttachmentKind::Image:       return "image";
        case AttachmentKind::Directory:   return "directory";
        case AttachmentKind::Url:         return "url";
    }
    return "snippet";
}

struct Attachment {
    std::string    id;
    AttachmentKind kind         = AttachmentKind::TextSnippet;
    std::string    display_name;
    std::string    path;
    std::string    mime_type;
    std::string    text_content;
    uint64_t       size_bytes   = 0;
    uint32_t       est_tokens   = 0;
};

struct PasteParseResult {
    std::vector<Attachment> attachments;
    std::string             inline_text;
};

struct ClipboardData {
    bool        ok       = false;
    bool        is_image = false;
    std::string text;
    std::string image_path;
    std::string mime_type;
    std::string backend;
    std::string error;
};

using ClipboardBackendFn = std::function<ClipboardData(const std::string& save_dir)>;

namespace clipboard_detail {

std::string next_attachment_id(const char* prefix = "att");
std::string decode_file_uri_if_applicable(const std::string& tok);

} // namespace clipboard_detail

std::vector<std::string> split_dropped_tokens(const std::string& raw);

PasteParseResult classify_drop_or_paste(const std::string& raw,
                                        const std::string& workspace_dir = ".",
                                        const std::string& harness_dir   = ".harness");

std::string format_attachment_chip(const Attachment& a, bool removable = false);

std::string format_attachments_for_prompt(const std::vector<Attachment>& atts,
                                          const std::string& user_text);

ClipboardData read_system_clipboard(const std::string& save_dir = ".harness/attachments",
                                    ClipboardBackendFn backend_override = nullptr);

// Write UTF-8 text to the native OS clipboard (wl-copy / xclip / xsel / pbcopy / clip.exe).
// Redirects child stdout/stderr to /dev/null so Wayland/X11 clipboard daemons never block.
bool write_system_clipboard(std::string_view utf8, std::string* backend_out = nullptr);

} // namespace wh
