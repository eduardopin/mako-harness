// Comprehensive automated test suite for Workstream R1:
// Drag-and-Drop, Bracketed Paste (\x1b[200~...\x1b[201~), Ctrl+V Universal Clipboard,
// Removable Attachment Chip Bar, and Prompt Formatting.
// Compiles cleanly with -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -std=c++20.

#include "harness/clipboard_drop.hpp"
#include "tui/app.hpp"
#include "tui/screen.hpp"
#include "tui/widgets.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if !defined(_WIN32)
#include <unistd.h>
#endif

using namespace wh;

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond, msg)                                                                   \
    do {                                                                                   \
        if (cond) {                                                                        \
            ++g_passed;                                                                    \
        } else {                                                                           \
            ++g_failed;                                                                    \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, (msg));         \
        }                                                                                  \
    } while (0)

struct TempDirGuard {
    std::filesystem::path dir;

    explicit TempDirGuard(const std::string& tag) {
        namespace fs = std::filesystem;
        auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = fs::temp_directory_path() / ("wh_test_r1_" + tag + "_" + std::to_string(now));
        fs::create_directories(dir);
    }

    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

void write_bytes(const std::filesystem::path& p, const std::string& data) {
    std::filesystem::create_directories(p.parent_path());
    std::ofstream ofs(p, std::ios::out | std::ios::binary | std::ios::trunc);
    ofs.write(data.data(), static_cast<std::streamsize>(data.size()));
}

void test_bracketed_paste_and_ctrl_v_decoder() {
    // 1. Ctrl+V (0x16)
    {
        size_t consumed = 0;
        const char b = '\x16';
        InputEvent ev = Terminal::parse_input_bytes(&b, 1, consumed);
        CHECK(ev.key == Key::CtrlV, "0x16 decodes to Key::CtrlV");
        CHECK(consumed == 1, "Ctrl+V consumes exactly 1 byte");
    }

    // 2. Simple bracketed paste
    {
        std::string seq = "\x1b[200~hello pasted world\x1b[201~";
        size_t consumed = 0;
        InputEvent ev = Terminal::parse_input_bytes(seq.data(), seq.size(), consumed);
        CHECK(ev.key == Key::Paste, "bracketed paste decodes to Key::Paste");
        CHECK(ev.text == "hello pasted world", "bracketed paste extracts exact payload");
        CHECK(consumed == seq.size(), "bracketed paste consumes full marker+payload");
    }

    // 3. Multi-file drop inside bracketed paste with trailing keystroke preserved
    {
        std::string payload = "'/workspace/my file.png' '/tmp/a.cpp'";
        std::string stream = "\x1b[200~" + payload + "\x1b[201~x";
        size_t consumed = 0;
        InputEvent ev1 = Terminal::parse_input_bytes(stream.data(), stream.size(), consumed);
        CHECK(ev1.key == Key::Paste, "multi-file bracketed paste decoded");
        CHECK(ev1.text == payload, "multi-file payload exact match");
        CHECK(consumed == stream.size() - 1, "trailing char 'x' left unconsumed");

        size_t c2 = 0;
        InputEvent ev2 = Terminal::parse_input_bytes(stream.data() + consumed, stream.size() - consumed, c2);
        CHECK(ev2.key == Key::Char && ev2.text == "x" && c2 == 1, "trailing char 'x' decoded cleanly next");
    }

    // 4. Incomplete bracketed paste waits for closing \x1b[201~
    {
        std::string partial = "\x1b[200~partial chunk without end";
        size_t consumed = 99;
        InputEvent ev = Terminal::parse_input_bytes(partial.data(), partial.size(), consumed);
        CHECK(ev.key == Key::None && consumed == 0, "incomplete bracketed paste leaves bytes buffered");
    }

    // 5. Real multi-chunk streaming through pipe into Terminal::poll_event_from_fd (16 KiB)
#if !defined(_WIN32)
    {
        int pipefd[2] = {-1, -1};
        CHECK(::pipe(pipefd) == 0, "pipe created for chunked bracketed paste test");
        if (pipefd[0] >= 0) {
            std::string big_payload(16384, 'A');
            for (size_t i = 0; i < big_payload.size(); i += 64) {
                big_payload[i] = '\n';
            }
            std::string full = "\x1b[200~" + big_payload + "\x1b[201~";

            std::thread writer([fd = pipefd[1], &full]() {
                const size_t chunk = 1024;
                for (size_t off = 0; off < full.size(); off += chunk) {
                    size_t n = std::min(chunk, full.size() - off);
                    ssize_t w = ::write(fd, full.data() + off, n);
                    (void)w;
                    std::this_thread::sleep_for(std::chrono::milliseconds(2));
                }
                ::close(fd);
            });

            Terminal term;
            InputEvent ev;
            bool got = term.poll_event_from_fd(pipefd[0], ev, 500);
            writer.join();
            ::close(pipefd[0]);

            CHECK(got, "chunked 16 KiB bracketed paste received via poll_event_from_fd");
            CHECK(ev.key == Key::Paste, "chunked paste yields Key::Paste");
            CHECK(ev.text == big_payload, "chunked 16 KiB paste payload matches byte-for-byte");
        }
    }
#endif
}

void test_split_dropped_tokens() {
    // 1. Single-quoted POSIX paths with spaces
    {
        auto toks = split_dropped_tokens("'/workspace/my file.png' '/tmp/a.cpp'");
        CHECK(toks.size() == 2, "single-quoted multi-path yields 2 tokens");
        CHECK(toks[0] == "/workspace/my file.png", "single-quoted path 0 preserves space");
        CHECK(toks[1] == "/tmp/a.cpp", "single-quoted path 1 exact");
    }

    // 2. Double-quoted Windows path
    {
        auto toks = split_dropped_tokens("\"C:\\Users\\me\\my doc.md\"");
        CHECK(toks.size() == 1, "double-quoted Windows path yields 1 token");
        CHECK(toks[0] == "C:\\Users\\me\\my doc.md", "double-quoted Windows backslashes preserved");
    }

    // 3. Backslash-escaped POSIX paths
    {
        auto toks = split_dropped_tokens("/workspace/my\\ photo\\ \\(1\\).jpg /tmp/hello\\ world.cpp");
        CHECK(toks.size() == 2, "backslash-escaped paths yield 2 tokens");
        CHECK(toks[0] == "/workspace/my photo (1).jpg", "POSIX escaped spaces & parens decoded");
        CHECK(toks[1] == "/tmp/hello world.cpp", "second POSIX escaped path decoded");
    }

    // 4. file:// URI list with %XX percent encoding & CRLF separators
    {
        auto toks = split_dropped_tokens(
            "file:///tmp/my%20file%20name.png\r\nfile://localhost/tmp/code%2B1.cpp\nfile:///C:/Users/me/doc%202.md");
        CHECK(toks.size() == 3, "file:// URI list yields 3 tokens");
        CHECK(toks[0] == "/tmp/my file name.png", "file:/// URI percent-decoded");
        CHECK(toks[1] == "/tmp/code+1.cpp", "file://localhost/ URI percent-decoded");
        CHECK(toks[2] == "C:/Users/me/doc 2.md", "Windows file:///C:/ URI decoded cleanly");
    }
}

void test_classify_drop_or_paste_real_files() {
    TempDirGuard tmp("classify");

    // Create real .cpp file, large >64KiB file, .png image, .webp image, and directory with 35 files
    const auto cpp_path = tmp.dir / "main.cpp";
    std::string cpp_code = "#include <iostream>\nint main() { std::cout << \"hello\"; return 0; }\n";
    write_bytes(cpp_path, cpp_code);

    const auto big_path = tmp.dir / "big_log.txt";
    std::string big_data(70000, 'Z');
    write_bytes(big_path, big_data);

    const auto png_path = tmp.dir / "my screenshot.png";
    // Minimal PNG signature + dummy payload (2048 bytes)
    std::string png_bytes("\x89PNG\r\n\x1a\n", 8);
    png_bytes.append(2040, '\x42');
    write_bytes(png_path, png_bytes);

    const auto webp_path = tmp.dir / "banner.webp";
    write_bytes(webp_path, "RIFF....WEBPdata");

    const auto sub_dir = tmp.dir / "src_dir";
    std::filesystem::create_directories(sub_dir);
    for (int i = 0; i < 35; ++i) {
        char fname[32];
        std::snprintf(fname, sizeof(fname), "file_%02d.hpp", i);
        write_bytes(sub_dir / fname, "// header\n");
    }

    // 1. Drop regular .cpp code file
    {
        auto r = classify_drop_or_paste(cpp_path.string(), tmp.dir.string());
        CHECK(r.attachments.size() == 1 && r.inline_text.empty(), "cpp drop produces 1 attachment");
        const auto& a = r.attachments[0];
        CHECK(a.kind == AttachmentKind::FileCode, "cpp classified as FileCode");
        CHECK(a.display_name == "main.cpp", "cpp display_name is main.cpp");
        CHECK(a.mime_type == "text/x-c++", "cpp mime_type is text/x-c++");
        CHECK(a.text_content == cpp_code, "cpp content read verbatim");
        CHECK(a.size_bytes == cpp_code.size(), "cpp exact size_bytes");
        CHECK(a.est_tokens == static_cast<uint32_t>(cpp_code.size() / 4), "cpp est_tokens = size/4");
    }

    // 2. Drop >64 KiB text file -> cleanly truncated with note
    {
        auto r = classify_drop_or_paste(big_path.string(), tmp.dir.string());
        CHECK(r.attachments.size() == 1, "big file produces 1 attachment");
        const auto& a = r.attachments[0];
        CHECK(a.kind == AttachmentKind::FileCode, "big file classified as FileCode");
        CHECK(a.size_bytes == 70000, "big file records original size_bytes");
        CHECK(a.text_content.find("truncated at 64 KiB") != std::string::npos, "big file includes truncation note");
        CHECK(a.text_content.size() < 66000, "big file truncated near 64 KiB");
    }

    // 3. Drop .png with spaces via file:// URI encoding
    {
        std::string uri = "file://" + tmp.dir.string() + "/my%20screenshot.png";
        auto r = classify_drop_or_paste(uri, tmp.dir.string());
        CHECK(r.attachments.size() == 1, "file:// PNG URI produces 1 attachment");
        const auto& a = r.attachments[0];
        CHECK(a.kind == AttachmentKind::Image, "PNG classified as Image");
        CHECK(a.display_name == "my screenshot.png", "PNG display_name decoded");
        CHECK(a.mime_type == "image/png", "PNG exact MIME image/png");
        CHECK(a.size_bytes == 2048, "PNG exact 2048 bytes");
        CHECK(a.path == png_path.string(), "PNG preserves real disk path");
    }

    // 4. Multi-file drop: single-quoted PNG + plain cpp + webp
    {
        std::string multi = "'" + png_path.string() + "' " + cpp_path.string() + " " + webp_path.string();
        auto r = classify_drop_or_paste(multi, tmp.dir.string());
        CHECK(r.attachments.size() == 3, "multi-file drop attaches all 3 files");
        CHECK(r.attachments[0].kind == AttachmentKind::Image && r.attachments[0].mime_type == "image/png", "item 0 PNG");
        CHECK(r.attachments[1].kind == AttachmentKind::FileCode && r.attachments[1].display_name == "main.cpp", "item 1 cpp");
        CHECK(r.attachments[2].kind == AttachmentKind::Image && r.attachments[2].mime_type == "image/webp", "item 2 webp");
    }

    // 5. Drop directory with 35 entries -> Directory with top 30 preview + overflow note
    {
        auto r = classify_drop_or_paste(sub_dir.string(), tmp.dir.string());
        CHECK(r.attachments.size() == 1, "directory drop produces 1 attachment");
        const auto& a = r.attachments[0];
        CHECK(a.kind == AttachmentKind::Directory, "dir classified as Directory");
        CHECK(a.display_name == "src_dir/", "dir display_name ends with /");
        CHECK(a.mime_type == "inode/directory", "dir mime_type is inode/directory");
        CHECK(a.text_content.find("file_00.hpp") != std::string::npos, "dir preview includes first entry");
        CHECK(a.text_content.find("file_29.hpp") != std::string::npos, "dir preview includes 30th entry");
        CHECK(a.text_content.find("file_30.hpp") == std::string::npos, "dir preview caps at 30 entries");
        CHECK(a.text_content.find("5 more entries") != std::string::npos, "dir preview notes remaining 5 entries");
    }

    // 6. Single-line URL
    {
        auto r = classify_drop_or_paste("  https://example.com/docs/v2/guide  ");
        CHECK(r.attachments.size() == 1 && r.inline_text.empty(), "URL produces 1 attachment");
        CHECK(r.attachments[0].kind == AttachmentKind::Url, "URL classified as Url");
        CHECK(r.attachments[0].path == "https://example.com/docs/v2/guide", "URL trimmed cleanly");
    }

    // 7. Large 20-line text paste -> TextSnippet chip
    {
        std::string lines20;
        for (int i = 1; i <= 20; ++i) {
            lines20 += "line " + std::to_string(i) + ": sample log output\n";
        }
        auto r = classify_drop_or_paste(lines20);
        CHECK(r.attachments.size() == 1 && r.inline_text.empty(), "20-line paste produces TextSnippet attachment");
        CHECK(r.attachments[0].kind == AttachmentKind::TextSnippet, "20-line paste kind is TextSnippet");
        CHECK(r.attachments[0].display_name == "paste 20L", "20-line paste display_name is 'paste 20L'");
        CHECK(format_attachment_chip(r.attachments[0]) == "[📋 paste 20L]", "TextSnippet chip matches [📋 paste 20L]");
    }

    // 8. Large >= 400-byte single-line paste -> TextSnippet chip
    {
        std::string long_line(450, 'x');
        auto r = classify_drop_or_paste(long_line);
        CHECK(r.attachments.size() == 1 && r.attachments[0].kind == AttachmentKind::TextSnippet,
              ">=400-byte paste becomes TextSnippet");
    }

    // 9. Short plain text -> inline_text
    {
        auto r = classify_drop_or_paste("fix memory leak in parser");
        CHECK(r.attachments.empty(), "short plain text produces no attachments");
        CHECK(r.inline_text == "fix memory leak in parser", "short plain text returned in inline_text");
    }
}

void test_chip_and_prompt_formatting() {
    Attachment img;
    img.kind = AttachmentKind::Image;
    img.display_name = "shot.png";
    img.path = "/tmp/shot.png";
    img.mime_type = "image/png";
    img.size_bytes = 42 * 1024;
    CHECK(format_attachment_chip(img) == "[🖼 shot.png 42KB]", "Image chip format");
    CHECK(format_attachment_chip(img, true) == "[🖼 shot.png 42KB ×]", "Removable Image chip format");

    Attachment code;
    code.kind = AttachmentKind::FileCode;
    code.display_name = "main.cpp";
    code.path = "/tmp/main.cpp";
    code.mime_type = "text/x-c++";
    code.text_content = "int main() { return 0; }\n";
    code.size_bytes = 3 * 1024;
    code.est_tokens = 768;
    CHECK(format_attachment_chip(code) == "[📄 main.cpp 3KB]", "FileCode chip format");

    Attachment dir;
    dir.kind = AttachmentKind::Directory;
    dir.display_name = "src/";
    dir.path = "/tmp/src";
    dir.text_content = "main.cpp\n";
    CHECK(format_attachment_chip(dir) == "[📁 src/]", "Directory chip format");

    Attachment url;
    url.kind = AttachmentKind::Url;
    url.display_name = "https://github.com/org/repo";
    url.path = url.display_name;
    CHECK(format_attachment_chip(url).rfind("[🔗 https://", 0) == 0, "Url chip format");

    std::string prompt = format_attachments_for_prompt({img, code}, "Analyze this screenshot and code.");
    CHECK(prompt.find("/tmp/shot.png") != std::string::npos, "prompt cites image path");
    CHECK(prompt.find("image/png") != std::string::npos, "prompt cites image MIME");
    CHECK(prompt.find("/tmp/main.cpp") != std::string::npos, "prompt cites code file path");
    CHECK(prompt.find("text/x-c++") != std::string::npos, "prompt cites code MIME");
    CHECK(prompt.find("int main() { return 0; }") != std::string::npos, "prompt includes code contents");
    CHECK(prompt.find("Analyze this screenshot and code.") != std::string::npos, "prompt includes user text");
}

void test_injectable_clipboard_backend() {
    auto text_mock = [](const std::string&) -> ClipboardData {
        ClipboardData d;
        d.ok = true;
        d.is_image = false;
        d.text = "hello from mock clipboard";
        d.mime_type = "text/plain";
        d.backend = "mock-wl-paste";
        return d;
    };
    ClipboardData r1 = read_system_clipboard(".harness/attachments", text_mock);
    CHECK(r1.ok && !r1.is_image && r1.text == "hello from mock clipboard" && r1.backend == "mock-wl-paste",
          "injectable text clipboard backend works deterministically");

    auto img_mock = [](const std::string& save_dir) -> ClipboardData {
        ClipboardData d;
        d.ok = true;
        d.is_image = true;
        d.image_path = save_dir + "/clip-test.png";
        d.mime_type = "image/png";
        d.backend = "mock-xclip";
        return d;
    };
    ClipboardData r2 = read_system_clipboard("/tmp/att", img_mock);
    CHECK(r2.ok && r2.is_image && r2.image_path == "/tmp/att/clip-test.png" && r2.mime_type == "image/png",
          "injectable image clipboard backend passes save_dir cleanly");
}

void test_tui_app_paste_ctrlv_chips_and_submit() {
    TempDirGuard tmp("tui_app");

    const auto cpp_path = tmp.dir / "widget.cpp";
    write_bytes(cpp_path, "int add(int a, int b) { return a + b; }\n");

    const auto clip_png = tmp.dir / "clip.png";
    std::string png_data(12 * 1024, '\x11');
    write_bytes(clip_png, png_data);

    TuiApp app;
    app.populate_demo_state();
    app.state().workspace_dir = tmp.dir.string();
    app.state().harness_dir   = (tmp.dir / ".harness").string();

    int paste_cb_count = 0;
    std::string submitted_prompt;
    app.on_paste_or_drop = [&](const PasteParseResult&) { ++paste_cb_count; };
    app.on_submit_prompt = [&](const std::string& p) { submitted_prompt = p; };

    // 1. Handle Key::Paste with dropped .cpp file
    app.handle_event(InputEvent{Key::Paste, cpp_path.string(), 0, 0, 0, 0, 0});
    CHECK(app.state().pending_attachments.size() == 1, "Key::Paste adds 1 FileCode attachment");
    CHECK(app.state().pending_attachments[0].display_name == "widget.cpp", "attached file is widget.cpp");
    CHECK(paste_cb_count == 1, "on_paste_or_drop fired on Key::Paste");
    CHECK(app.state().status_flash.find("widget.cpp") != std::string::npos, "status_flash updated on paste");

    // 2. Handle Key::CtrlV with injected mock image clipboard
    app.on_ctrl_v = [&](const std::string&) -> ClipboardData {
        ClipboardData d;
        d.ok         = true;
        d.is_image   = true;
        d.image_path = clip_png.string();
        d.mime_type  = "image/png";
        d.backend    = "mock";
        return d;
    };
    app.handle_event(InputEvent{Key::CtrlV, "", 0, 0, 0, 0, 0});
    CHECK(app.state().pending_attachments.size() == 2, "Key::CtrlV image appends 2nd attachment");
    CHECK(app.state().pending_attachments[1].kind == AttachmentKind::Image, "2nd attachment is Image");
    CHECK(app.state().pending_attachments[1].size_bytes == 12 * 1024, "2nd attachment records 12KB size");
    CHECK(paste_cb_count == 2, "on_paste_or_drop fired on Ctrl+V image");

    // 3. Render plain snapshot & verify removable chip bar right above prompt input
    std::string snap = app.render_plain_snapshot(120, 36);
    CHECK(snap.find("Attach:") != std::string::npos, "render_plain_snapshot displays 'Attach:' chip bar");
    CHECK(snap.find("widget.cpp") != std::string::npos, "chip bar displays widget.cpp chip");
    CHECK(snap.find("clip.png") != std::string::npos, "chip bar displays clip.png chip");
    CHECK(snap.find("12KB") != std::string::npos, "chip bar displays 12KB size");
    CHECK(snap.find("×]") != std::string::npos, "chip bar displays removable × marker");

    WorkbenchLayout L = compute_layout(120, 36, app.state());
    CHECK(!L.attachment_bar_rect.empty(), "attachment_bar_rect allocated in layout");
    CHECK(L.attachment_chip_rects.size() == 2, "layout exposes 2 clickable chip rects");
    CHECK(!L.attachment_chip_rects[0].empty() && !L.attachment_chip_rects[1].empty(),
          "both chip rects have positive hit dimensions");
    CHECK(L.attachment_bar_rect.y == L.center_bottom.y + L.center_bottom.h - 3,
          "attachment bar sits directly above prompt input line");

    // 4. Click first chip -> removes widget.cpp, leaves clip.png
    const Rect chip0 = L.attachment_chip_rects[0];
    app.handle_event(InputEvent{Key::MouseClick, "", chip0.x + 2, chip0.y, 0, 0, 0});
    CHECK(app.state().pending_attachments.size() == 1, "clicking chip 0 removes it");
    CHECK(app.state().pending_attachments[0].display_name == "clip.png", "remaining chip is clip.png");

    // 5. Ctrl+V short inline text -> inserts into input_buffer
    app.on_ctrl_v = [](const std::string&) -> ClipboardData {
        ClipboardData d;
        d.ok = true;
        d.text = "explain this";
        d.backend = "mock";
        return d;
    };
    app.handle_event(InputEvent{Key::CtrlV, "", 0, 0, 0, 0, 0});
    CHECK(app.state().input_buffer == "explain this", "Ctrl+V short text inserts inline into input_buffer");
    CHECK(app.state().pending_attachments.size() == 1, "short text Ctrl+V preserves existing chip");

    // 6. Backspace on non-empty input edits text, NOT attachments
    app.handle_event(InputEvent{Key::Backspace, "", 0, 0, 0, 0, 0});
    CHECK(app.state().input_buffer == "explain thi", "Backspace trims input_buffer first");
    CHECK(app.state().pending_attachments.size() == 1, "Backspace did not remove attachment while input non-empty");

    // 7. Clear input_buffer, then Backspace pops last attachment chip!
    app.state().input_buffer.clear();
    app.handle_event(InputEvent{Key::Backspace, "", 0, 0, 0, 0, 0});
    CHECK(app.state().pending_attachments.empty(), "Backspace on empty input pops last attachment chip");

    // 8. Re-attach cpp file + paste URL + type prompt + press Enter -> submits formatted prompt & clears chips
    app.handle_event(InputEvent{Key::Paste, cpp_path.string(), 0, 0, 0, 0, 0});
    app.handle_event(InputEvent{Key::Paste, "https://example.org/spec", 0, 0, 0, 0, 0});
    CHECK(app.state().pending_attachments.size() == 2, "2 attachments queued before submit");

    // Also test compact bottom bar (terminal hidden via Ctrl+J) renders chips cleanly
    app.toggle_terminal();
    std::string compact_snap = app.render_plain_snapshot(120, 36);
    CHECK(compact_snap.find("widget.cpp") != std::string::npos &&
          compact_snap.find("https://example.org/spec") != std::string::npos,
          "compact prompt bar (terminal hidden) still renders attachment chips above input");
    app.toggle_terminal();

    for (char ch : std::string("review both")) {
        app.handle_event(InputEvent{Key::Char, std::string(1, ch), 0, 0, 0, 0, 0});
    }
    app.handle_event(InputEvent{Key::Enter, "", 0, 0, 0, 0, 0});
    CHECK(app.state().pending_attachments.empty(), "Enter submit clears pending_attachments");
    CHECK(app.state().input_buffer.empty(), "Enter submit clears input_buffer");
    CHECK(submitted_prompt.find("widget.cpp") != std::string::npos, "submitted prompt cites widget.cpp");
    CHECK(submitted_prompt.find("int add(int a, int b)") != std::string::npos, "submitted prompt includes file code");
    CHECK(submitted_prompt.find("https://example.org/spec") != std::string::npos, "submitted prompt cites URL");
    CHECK(submitted_prompt.find("review both") != std::string::npos, "submitted prompt includes user text");
}

} // namespace

int main() {
    test_bracketed_paste_and_ctrl_v_decoder();
    test_split_dropped_tokens();
    test_classify_drop_or_paste_real_files();
    test_chip_and_prompt_formatting();
    test_injectable_clipboard_backend();
    test_tui_app_paste_ctrlv_chips_and_submit();

    std::printf("\n=== Workstream R1 Clipboard & Drag-Drop Tests: %d passed, %d failed ===\n",
                g_passed, g_failed);
    return g_failed == 0 ? 0 : 1;
}
