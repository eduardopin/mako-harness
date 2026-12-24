#pragma once
// mako-ipc v1: NDJSON (\n-framed) IPC protocol, LineFramer, and self-contained Base64.
// Built on wh::Json with zero external dependencies (C++20).

#include "harness/json.hpp"
#include "daemon/daemon_rss.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace wh::daemon {

inline constexpr int    kIpcProtocolVersion = 1;
inline constexpr size_t kMaxFrameBytes      = 4u * 1024u * 1024u; // 4 MiB hard cap

// ---------------------------------------------------------------------------
// Self-contained RFC 4648 Base64 encode/decode (zero external deps)
// ---------------------------------------------------------------------------
std::string base64_encode(const uint8_t* data, size_t len);
std::string base64_encode(const std::string& raw);
bool        base64_decode(const std::string& b64, std::string& out);

// ---------------------------------------------------------------------------
// Default private AF_UNIX socket path ($XDG_RUNTIME_DIR/mako/daemon.sock)
// ---------------------------------------------------------------------------
std::string default_socket_path();

// ---------------------------------------------------------------------------
// LineFramer: \n-only NDJSON frame accumulator with partial/coalesced support
// and strict max frame size enforcement (default 4 MiB).
// ---------------------------------------------------------------------------
class LineFramer {
public:
    enum class Status : uint8_t {
        Ok = 0,
        FrameTooLarge = 1,
    };

    explicit LineFramer(size_t max_frame_bytes = kMaxFrameBytes)
        : max_frame_bytes_(max_frame_bytes) {}

    Status feed(const char* data, size_t len, std::vector<std::string>& out_lines);
    Status feed(const std::string& chunk, std::vector<std::string>& out_lines);

    void   reset();
    size_t buffered_bytes() const { return buf_.size(); }
    size_t max_frame_bytes() const { return max_frame_bytes_; }

private:
    size_t      max_frame_bytes_ = kMaxFrameBytes;
    std::string buf_;
};

// ---------------------------------------------------------------------------
// Wire encoding/decoding helpers
// ---------------------------------------------------------------------------
std::string encode_frame(const wh::Json& msg);
bool        decode_frame(const std::string& line, wh::Json& out_msg);

// ---------------------------------------------------------------------------
// mako-ipc v1 Message Builders
// ---------------------------------------------------------------------------
wh::Json make_hello(uint64_t id,
                    const std::string& client_id,
                    uint16_t cols,
                    uint16_t rows);

wh::Json make_welcome(uint64_t id,
                      int daemon_pid,
                      int64_t epoch,
                      uint64_t rev,
                      const wh::Json& spaces,
                      const std::string& active_pane_id);

wh::Json make_space_create(uint64_t id,
                           const std::string& name,
                           const std::string& repo_path,
                           const std::string& branch);

wh::Json make_space_created(uint64_t id, const std::string& space_id);

wh::Json make_pane_create(uint64_t id,
                          const std::string& space_id,
                          const std::string& name,
                          const std::vector<std::string>& cmd,
                          const std::string& cwd,
                          uint16_t cols,
                          uint16_t rows,
                          const std::map<std::string, std::string>& env);

wh::Json make_pane_created(uint64_t id, const std::string& pane_id, int pid);

wh::Json make_pane_input(uint64_t id,
                         const std::string& pane_id,
                         const std::string& raw_bytes);

wh::Json make_pane_resize(uint64_t id,
                          const std::string& pane_id,
                          uint16_t cols,
                          uint16_t rows);

wh::Json make_pane_close(uint64_t id, const std::string& pane_id);
wh::Json make_pane_focus(uint64_t id, const std::string& pane_id);

wh::Json make_pane_scrollback_req(uint64_t id,
                                  const std::string& pane_id,
                                  size_t max_bytes);

wh::Json make_pane_scrollback_res(uint64_t id,
                                  const std::string& pane_id,
                                  const std::string& raw_bytes,
                                  bool alive,
                                  int pid);

wh::Json make_pane_screen_req(uint64_t id, const std::string& pane_id);

wh::Json make_pane_screen_res(uint64_t id,
                              const std::string& pane_id,
                              int cols,
                              int rows,
                              int cursor_x,
                              int cursor_y,
                              bool cursor_visible,
                              bool alt_screen,
                              const std::vector<std::string>& lines);

wh::Json make_store_search_req(uint64_t id,
                               const std::string& query,
                               int limit = 20);

wh::Json make_store_search_res(uint64_t id, const wh::Json& hits);

wh::Json make_status_get(uint64_t id);

wh::Json make_status_res(uint64_t id,
                         int daemon_pid,
                         int64_t uptime_ms,
                         uint32_t clients,
                         uint32_t panes,
                         uint64_t spaces_rev,
                         const DaemonRssSample& rss = {});

wh::Json make_detach(uint64_t id);
wh::Json make_shutdown(uint64_t id);

// Push notifications (Daemon -> clients)
wh::Json make_pane_output(const std::string& pane_id,
                          uint64_t seq,
                          const std::string& raw_bytes);

wh::Json make_pane_exited(const std::string& pane_id, int pid, int exit_code);

wh::Json make_space_delta(uint64_t rev, const wh::Json& spaces);

// Generic ack / error replies
wh::Json make_ok(uint64_t id, const std::string& op = "");
wh::Json make_error(uint64_t id,
                    const std::string& code,
                    const std::string& message);

} // namespace wh::daemon
