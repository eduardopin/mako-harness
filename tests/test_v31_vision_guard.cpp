// Deterministic unit tests for the vision capability guards:
//  (a) pre-flight guard: WarpGrid /status vision_enabled=false => image attachments are never sent
//      as image_url and are replaced by a text notice in history;
//  (b) universal HTTP 400 vision-rejection recovery: a failed image turn strips image refs from
//      history (no permanent poisoning), retries once as text only, and later text turns succeed.
// No network, no WarpGrid: MockProvider + OpenAICompatProvider::build_chat_request_json only.

#include "harness/agent_loop.hpp"
#include "harness/json.hpp"
#include "harness/multimodal.hpp"
#include "harness/provider.hpp"
#include "harness/types.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {

int g_passed = 0;
int g_failed = 0;

#define CHECK(cond)                                                                              \
    do {                                                                                         \
        if (cond) {                                                                              \
            ++g_passed;                                                                          \
        } else {                                                                                 \
            ++g_failed;                                                                          \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " (" << #cond << ")\n";     \
        }                                                                                        \
    } while (0)

namespace fs = std::filesystem;
using namespace wh;

const char* kWarpGridNoVision =
    "HTTP 400: {\"error\":\"loaded model checkpoint has no vision encoder\"}";

struct TempWs {
    fs::path dir;
    TempWs(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = fs::temp_directory_path() / ("mako_v31_" + tag + "_" + std::to_string(stamp));
        fs::create_directories(dir);
    }
    ~TempWs() {
        std::error_code ec;
        fs::remove_all(dir, ec);
    }
};

// Valid 1x1 PNG so build_multimodal_user_content() really emits an image_url part.
std::string write_png(const fs::path& dir, const std::string& name) {
    static const unsigned char kPng[] = {
        0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x48, 0x44, 0x52,
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01, 0x08, 0x06, 0x00, 0x00, 0x00, 0x1F, 0x15, 0xC4,
        0x89, 0x00, 0x00, 0x00, 0x0D, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9C, 0x63, 0xF8, 0xCF, 0xC0, 0xF0,
        0x1F, 0x00, 0x05, 0x00, 0x01, 0xFF, 0x89, 0x99, 0x3D, 0x1D, 0x00, 0x00, 0x00, 0x00, 0x49, 0x45,
        0x4E, 0x44, 0xAE, 0x42, 0x60, 0x82};
    const fs::path p = dir / name;
    std::ofstream out(p, std::ios::binary);
    out.write(reinterpret_cast<const char*>(kPng), sizeof(kPng));
    return p.string();
}

// Same shape as clipboard_drop format_attachments_for_prompt() for one image attachment.
std::string image_prompt(const std::string& png_path, const std::string& user_text) {
    return "[Attachments: 1]\n[Image: clip-1765900000.png | path=" + png_path +
           " | mime=image/png | size=70 B]\n\n" + user_text;
}

bool has_vision_ref(const std::string& text) {
    for (const auto& r : extract_media_refs_from_text(text)) {
        if (r.kind == "image" || r.kind == "video") return true;
    }
    return false;
}

// Serialize exactly as the real OpenAI-compatible/WarpGrid provider would, with vision NOT
// disabled, so the check proves the messages themselves are clean (not just the provider guard).
std::string wire_json(const std::vector<Message>& msgs) {
    HarnessConfig cfg;
    cfg.provider = "warpgrid";
    return OpenAICompatProvider::build_chat_request_json(msgs, {}, cfg, true).dump();
}

bool history_clean(const AgentEngine& eng) {
    for (const auto& m : eng.history()) {
        if (m.role == Role::User && has_vision_ref(m.content)) return false;
    }
    return true;
}

bool any_log_contains(const std::vector<std::string>& logs, const std::string& needle) {
    for (const auto& l : logs) {
        if (l.find(needle) != std::string::npos) return true;
    }
    return false;
}

HarnessConfig mock_cfg(const fs::path& ws) {
    HarnessConfig cfg;
    cfg.workspace_dir = ws.string();
    cfg.provider      = "mock";
    cfg.model_name    = "text-only-local";
    return cfg;
}

// ---------------------------------------------------------------------------------------------
void test_helpers() {
    TempWs ws("helpers");
    const std::string png = write_png(ws.dir, "clip-1765900000.png");

    // strip: attachment tag -> notice, user text preserved, idempotent
    const std::string prompt = image_prompt(png, "what is in this picture?");
    CHECK(has_vision_ref(prompt));
    size_t n = 0;
    const std::string clean = strip_vision_media_from_text(prompt, &n);
    CHECK(n == 1u);
    CHECK(!has_vision_ref(clean));
    CHECK(clean.find(kVisionOmittedNotice) != std::string::npos);
    CHECK(clean.find("what is in this picture?") != std::string::npos);
    CHECK(clean.find(png) == std::string::npos);
    size_t n2 = 99;
    CHECK(strip_vision_media_from_text(clean, &n2) == clean);
    CHECK(n2 == 0u);

    // strip: bare dropped path that exists on disk
    size_t nb = 0;
    const std::string bare = strip_vision_media_from_text("describe " + png + " please", &nb);
    CHECK(nb == 1u);
    CHECK(!has_vision_ref(bare));
    CHECK(bare.find("describe ") == 0u);
    CHECK(bare.find(" please") != std::string::npos);

    // strip: text-only untouched
    size_t nt = 7;
    CHECK(strip_vision_media_from_text("Explain RAII in C++20.", &nt) == "Explain RAII in C++20.");
    CHECK(nt == 0u);

    // error classifier
    CHECK(is_vision_unsupported_error(kWarpGridNoVision));
    CHECK(is_vision_unsupported_error("HTTP 400: model does not support vision input"));
    CHECK(is_vision_unsupported_error("HTTP 400: invalid content part type image_url"));
    CHECK(is_vision_unsupported_error("HTTP 422: multimodal input not accepted"));
    CHECK(!is_vision_unsupported_error("HTTP 500: internal server error"));
    CHECK(!is_vision_unsupported_error("HTTP 400: context length exceeded (max_seq_len 8192)"));
    CHECK(!is_vision_unsupported_error("HTTP 503: image_url backend busy"));
    CHECK(!is_vision_unsupported_error(""));

    // /status parser
    Json st;
    CHECK(Json::try_parse(R"({"vision_enabled": false, "max_slots": 1})", st));
    CHECK(parse_status_vision_enabled(st) == 0);
    CHECK(Json::try_parse(R"({"vision_enabled": true})", st));
    CHECK(parse_status_vision_enabled(st) == 1);
    CHECK(Json::try_parse(R"({"model": {"vision_enabled": false}})", st));
    CHECK(parse_status_vision_enabled(st) == 0);
    CHECK(Json::try_parse(R"({"max_slots": 1})", st));
    CHECK(parse_status_vision_enabled(st) == -1);

    // provider-level pre-flight guard
    Message um;
    um.role    = Role::User;
    um.content = prompt;
    HarnessConfig cfg;
    cfg.provider = "warpgrid";
    const std::string with_vision = OpenAICompatProvider::build_chat_request_json({um}, {}, cfg, true).dump();
    CHECK(with_vision.find("image_url") != std::string::npos); // positive control: image really sent
    cfg.vision_input_disabled = true;
    const Json guarded = OpenAICompatProvider::build_chat_request_json({um}, {}, cfg, true);
    const std::string guarded_s = guarded.dump();
    CHECK(guarded_s.find("image_url") == std::string::npos);
    CHECK(guarded_s.find("data:image") == std::string::npos);
    const Json& wire_content = guarded.get("messages").as_arr()[0].get("content");
    CHECK(wire_content.is_string());
    CHECK(wire_content.as_str().find("what is in this picture?") != std::string::npos);
    CHECK(wire_content.as_str().find(kVisionOmittedNotice) != std::string::npos);
}

// ---------------------------------------------------------------------------------------------
// Live bug: image turn -> HTTP 400 "no vision encoder" used to stick in history and brick the session.
void test_history_poisoning_recovery() {
    TempWs ws("poison");
    const std::string png = write_png(ws.dir, "clip-1765900000.png");

    auto mock = std::make_shared<MockProvider>();
    mock->enqueue_error(kWarpGridNoVision);                 // 1st attempt: image rejected
    mock->enqueue_text("I can't see images here, but describe it and I will help.");
    mock->enqueue_text("RAII binds resource lifetime to object scope.");
    AgentEngine eng(mock_cfg(ws.dir), mock);

    std::vector<std::string> logs;
    AgentEngine::TurnCallbacks cb;
    cb.on_log = [&](const std::string& l) { logs.push_back(l); };

    CHECK(!eng.vision_input_known_disabled());
    auto r1 = eng.run_turn(image_prompt(png, "what is in this picture?"), cb);
    CHECK(r1.ok);                                            // retried cleanly as text only
    CHECK(r1.error.empty());
    CHECK(mock->call_count() == 2u);
    CHECK(any_log_contains(logs, "[vision]"));               // clear user notice
    CHECK(eng.vision_input_known_disabled());                // capability learned for endpoint+model

    // First attempt really carried the image; the retry did not.
    CHECK(wire_json(mock->recorded_requests()[0]).find("image_url") != std::string::npos);
    const std::string retry_wire = wire_json(mock->recorded_requests()[1]);
    CHECK(retry_wire.find("image_url") == std::string::npos);
    CHECK(retry_wire.find("what is in this picture?") != std::string::npos);
    CHECK(retry_wire.find(kVisionOmittedNotice) != std::string::npos);

    CHECK(history_clean(eng));

    // Subsequent text-only turn succeeds without ever re-sending image_url.
    auto r2 = eng.run_turn("Now answer in text only: what is RAII?", cb);
    CHECK(r2.ok);
    CHECK(mock->call_count() == 3u);
    CHECK(wire_json(mock->recorded_requests()[2]).find("image_url") == std::string::npos);
    CHECK(history_clean(eng));
}

// Retry is bounded: a second rejection returns the error, but history is left clean so the very
// next text turn succeeds.
void test_recovery_bounded_and_history_left_clean() {
    TempWs ws("bounded");
    const std::string png = write_png(ws.dir, "clip-1765900001.png");

    auto mock = std::make_shared<MockProvider>();
    mock->enqueue_error(kWarpGridNoVision);
    mock->enqueue_error(kWarpGridNoVision);
    mock->enqueue_text("Text turn works.");
    AgentEngine eng(mock_cfg(ws.dir), mock);

    auto r1 = eng.run_turn(image_prompt(png, "look at this"));
    CHECK(!r1.ok);
    CHECK(mock->call_count() == 2u);                         // exactly one retry, no loop
    CHECK(history_clean(eng));

    auto r2 = eng.run_turn("plain text follow-up");
    CHECK(r2.ok);
    CHECK(mock->call_count() == 3u);
    CHECK(wire_json(mock->recorded_requests()[2]).find("image_url") == std::string::npos);
}

// A vision-looking 400 with no image in history is NOT ours: no retry, no capability change.
void test_vision_error_without_images_is_not_retried() {
    TempWs ws("noimg");
    auto mock = std::make_shared<MockProvider>();
    mock->enqueue_error(kWarpGridNoVision);
    AgentEngine eng(mock_cfg(ws.dir), mock);

    auto r = eng.run_turn("Explain RAII in C++20.");
    CHECK(!r.ok);
    CHECK(r.error.find("no vision encoder") != std::string::npos);
    CHECK(mock->call_count() == 1u);
    CHECK(!eng.vision_input_known_disabled());
}

// Pre-flight: /status says vision_enabled=false => image never sent, text prompt still works.
void test_vision_disabled_endpoint_preflight() {
    TempWs ws("preflight");
    const std::string png = write_png(ws.dir, "clip-1765900002.png");

    auto mock = std::make_shared<MockProvider>();
    mock->set_status_json(R"({"vision_enabled": false, "max_slots": 1})");
    mock->enqueue_text("Answer to the text part.");
    AgentEngine eng(mock_cfg(ws.dir), mock);

    eng.poll_warpgrid_status();
    CHECK(eng.vision_input_known_disabled());

    std::vector<std::string> logs;
    AgentEngine::TurnCallbacks cb;
    cb.on_log = [&](const std::string& l) { logs.push_back(l); };

    auto r = eng.run_turn(image_prompt(png, "summarize the diagram and list next steps"), cb);
    CHECK(r.ok);
    CHECK(mock->call_count() == 1u);                         // no failed attempt at all
    CHECK(any_log_contains(logs, "[vision]"));
    const std::string wire = wire_json(mock->recorded_requests()[0]);
    CHECK(wire.find("image_url") == std::string::npos);
    CHECK(wire.find("summarize the diagram and list next steps") != std::string::npos);
    CHECK(wire.find(kVisionOmittedNotice) != std::string::npos);
    CHECK(history_clean(eng));

    // Capability flips back when the server reports a vision encoder again.
    mock->set_status_json(R"({"vision_enabled": true})");
    eng.poll_warpgrid_status();
    CHECK(!eng.vision_input_known_disabled());
}

} // namespace

int main() {
    test_helpers();
    test_history_poisoning_recovery();
    test_recovery_bounded_and_history_left_clean();
    test_vision_error_without_images_is_not_retried();
    test_vision_disabled_endpoint_preflight();

    std::cout << "test_v31_vision_guard: " << g_passed << " passed, " << g_failed << " failed\n";
    return g_failed == 0 ? 0 : 1;
}
