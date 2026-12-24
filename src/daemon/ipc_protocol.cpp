#include "daemon/ipc_protocol.hpp"

#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace wh::daemon {

namespace {

constexpr char kB64Table[65] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

int b64_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

} // namespace

std::string base64_encode(const uint8_t* data, size_t len) {
    if (!data || len == 0) return {};
    std::string out;
    out.reserve(((len + 2) / 3) * 4);
    size_t i = 0;
    while (i + 3 <= len) {
        const uint32_t v = (uint32_t(data[i]) << 16) |
                           (uint32_t(data[i + 1]) << 8) |
                            uint32_t(data[i + 2]);
        out.push_back(kB64Table[(v >> 18) & 0x3Fu]);
        out.push_back(kB64Table[(v >> 12) & 0x3Fu]);
        out.push_back(kB64Table[(v >> 6) & 0x3Fu]);
        out.push_back(kB64Table[v & 0x3Fu]);
        i += 3;
    }
    const size_t rem = len - i;
    if (rem == 1) {
        const uint32_t v = uint32_t(data[i]) << 16;
        out.push_back(kB64Table[(v >> 18) & 0x3Fu]);
        out.push_back(kB64Table[(v >> 12) & 0x3Fu]);
        out.push_back('=');
        out.push_back('=');
    } else if (rem == 2) {
        const uint32_t v = (uint32_t(data[i]) << 16) |
                           (uint32_t(data[i + 1]) << 8);
        out.push_back(kB64Table[(v >> 18) & 0x3Fu]);
        out.push_back(kB64Table[(v >> 12) & 0x3Fu]);
        out.push_back(kB64Table[(v >> 6) & 0x3Fu]);
        out.push_back('=');
    }
    return out;
}

std::string base64_encode(const std::string& raw) {
    return base64_encode(reinterpret_cast<const uint8_t*>(raw.data()), raw.size());
}

bool base64_decode(const std::string& b64, std::string& out) {
    out.clear();
    if (b64.empty()) return true;
    if (b64.size() % 4 != 0) return false;

    out.reserve((b64.size() / 4) * 3);
    for (size_t i = 0; i < b64.size(); i += 4) {
        const unsigned char c0 = static_cast<unsigned char>(b64[i]);
        const unsigned char c1 = static_cast<unsigned char>(b64[i + 1]);
        const unsigned char c2 = static_cast<unsigned char>(b64[i + 2]);
        const unsigned char c3 = static_cast<unsigned char>(b64[i + 3]);

        const int v0 = b64_val(c0);
        const int v1 = b64_val(c1);
        if (v0 < 0 || v1 < 0) return false;

        const bool pad2 = (c2 == '=');
        const bool pad3 = (c3 == '=');
        if (pad2 && !pad3) return false;
        if ((pad2 || pad3) && (i + 4 != b64.size())) return false;

        const int v2 = pad2 ? 0 : b64_val(c2);
        const int v3 = pad3 ? 0 : b64_val(c3);
        if (v2 < 0 || v3 < 0) return false;

        const uint32_t triple = (uint32_t(v0) << 18) |
                                (uint32_t(v1) << 12) |
                                (uint32_t(v2) << 6) |
                                 uint32_t(v3);

        out.push_back(static_cast<char>((triple >> 16) & 0xFFu));
        if (!pad2) out.push_back(static_cast<char>((triple >> 8) & 0xFFu));
        if (!pad3) out.push_back(static_cast<char>(triple & 0xFFu));
    }
    return true;
}

std::string default_socket_path() {
    const char* xdg = std::getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0] == '/') {
        std::string base(xdg);
        while (base.size() > 1 && base.back() == '/') base.pop_back();
        return base + "/mako/daemon.sock";
    }
    return "/tmp/mako-" + std::to_string(static_cast<unsigned long>(::geteuid())) + "/daemon.sock";
}

LineFramer::Status LineFramer::feed(const char* data, size_t len, std::vector<std::string>& out_lines) {
    if (!data || len == 0) return Status::Ok;

    size_t pos = 0;
    while (pos < len) {
        const void* nl_ptr = std::memchr(data + pos, '\n', len - pos);
        if (!nl_ptr) {
            const size_t chunk_len = len - pos;
            if (buf_.size() + chunk_len > max_frame_bytes_) {
                buf_.clear();
                return Status::FrameTooLarge;
            }
            buf_.append(data + pos, chunk_len);
            break;
        }

        const size_t nl_idx = static_cast<size_t>(static_cast<const char*>(nl_ptr) - data);
        const size_t seg_len = nl_idx - pos;
        if (buf_.size() + seg_len > max_frame_bytes_) {
            buf_.clear();
            return Status::FrameTooLarge;
        }

        if (buf_.empty()) {
            if (seg_len > 0) {
                out_lines.emplace_back(data + pos, seg_len);
            }
        } else {
            buf_.append(data + pos, seg_len);
            if (!buf_.empty()) {
                out_lines.push_back(std::move(buf_));
                buf_.clear();
            }
        }
        pos = nl_idx + 1;
    }
    return Status::Ok;
}

LineFramer::Status LineFramer::feed(const std::string& chunk, std::vector<std::string>& out_lines) {
    return feed(chunk.data(), chunk.size(), out_lines);
}

void LineFramer::reset() {
    buf_.clear();
}

std::string encode_frame(const wh::Json& msg) {
    std::string wire = msg.dump();
    wire.push_back('\n');
    return wire;
}

bool decode_frame(const std::string& line, wh::Json& out_msg) {
    if (line.empty() || line.size() > kMaxFrameBytes) return false;
    wh::Json parsed;
    if (!wh::Json::try_parse(line, parsed)) return false;
    if (!parsed.is_object()) return false;
    if (!parsed.has("type") || !parsed.get("type").is_string()) return false;
    out_msg = std::move(parsed);
    return true;
}

static void set_id_if_nonzero(wh::Json& j, uint64_t id) {
    if (id != 0) j["id"] = id;
}

wh::Json make_hello(uint64_t id,
                    const std::string& client_id,
                    uint16_t cols,
                    uint16_t rows) {
    wh::Json j = wh::Json::object();
    j["type"]      = "hello";
    set_id_if_nonzero(j, id);
    j["v"]         = kIpcProtocolVersion;
    j["client_id"] = client_id;
    j["cols"]      = int(cols);
    j["rows"]      = int(rows);
    return j;
}

wh::Json make_welcome(uint64_t id,
                      int daemon_pid,
                      int64_t epoch,
                      uint64_t rev,
                      const wh::Json& spaces,
                      const std::string& active_pane_id) {
    wh::Json j = wh::Json::object();
    j["type"]           = "welcome";
    set_id_if_nonzero(j, id);
    j["v"]              = kIpcProtocolVersion;
    j["daemon_pid"]     = daemon_pid;
    j["epoch"]          = epoch;
    j["rev"]            = rev;
    j["spaces"]         = spaces;
    j["active_pane_id"] = active_pane_id;
    return j;
}

wh::Json make_space_create(uint64_t id,
                           const std::string& name,
                           const std::string& repo_path,
                           const std::string& branch) {
    wh::Json j = wh::Json::object();
    j["type"]      = "space.create";
    set_id_if_nonzero(j, id);
    j["name"]      = name;
    j["repo_path"] = repo_path;
    j["branch"]    = branch;
    return j;
}

wh::Json make_space_created(uint64_t id, const std::string& space_id) {
    wh::Json j = wh::Json::object();
    j["type"]     = "space.created";
    set_id_if_nonzero(j, id);
    j["space_id"] = space_id;
    return j;
}

wh::Json make_pane_create(uint64_t id,
                          const std::string& space_id,
                          const std::string& name,
                          const std::vector<std::string>& cmd,
                          const std::string& cwd,
                          uint16_t cols,
                          uint16_t rows,
                          const std::map<std::string, std::string>& env) {
    wh::Json j = wh::Json::object();
    j["type"]     = "pane.create";
    set_id_if_nonzero(j, id);
    j["space_id"] = space_id;
    j["name"]     = name;
    wh::Json cmd_arr = wh::Json::array();
    for (const auto& arg : cmd) cmd_arr.push(arg);
    j["cmd"]  = std::move(cmd_arr);
    j["cwd"]  = cwd;
    j["cols"] = int(cols);
    j["rows"] = int(rows);
    wh::Json env_obj = wh::Json::object();
    for (const auto& [k, v] : env) env_obj[k] = v;
    j["env"] = std::move(env_obj);
    return j;
}

wh::Json make_pane_created(uint64_t id, const std::string& pane_id, int pid) {
    wh::Json j = wh::Json::object();
    j["type"]    = "pane.created";
    set_id_if_nonzero(j, id);
    j["pane_id"] = pane_id;
    j["pid"]     = pid;
    return j;
}

wh::Json make_pane_input(uint64_t id,
                         const std::string& pane_id,
                         const std::string& raw_bytes) {
    wh::Json j = wh::Json::object();
    j["type"]     = "pane.input";
    set_id_if_nonzero(j, id);
    j["pane_id"]  = pane_id;
    j["data_b64"] = base64_encode(raw_bytes);
    return j;
}

wh::Json make_pane_resize(uint64_t id,
                          const std::string& pane_id,
                          uint16_t cols,
                          uint16_t rows) {
    wh::Json j = wh::Json::object();
    j["type"]    = "pane.resize";
    set_id_if_nonzero(j, id);
    j["pane_id"] = pane_id;
    j["cols"]    = int(cols);
    j["rows"]    = int(rows);
    return j;
}

wh::Json make_pane_close(uint64_t id, const std::string& pane_id) {
    wh::Json j = wh::Json::object();
    j["type"]    = "pane.close";
    set_id_if_nonzero(j, id);
    j["pane_id"] = pane_id;
    return j;
}

wh::Json make_pane_focus(uint64_t id, const std::string& pane_id) {
    wh::Json j = wh::Json::object();
    j["type"]    = "pane.focus";
    set_id_if_nonzero(j, id);
    j["pane_id"] = pane_id;
    return j;
}

wh::Json make_pane_scrollback_req(uint64_t id,
                                  const std::string& pane_id,
                                  size_t max_bytes) {
    wh::Json j = wh::Json::object();
    j["type"]      = "pane.scrollback";
    set_id_if_nonzero(j, id);
    j["pane_id"]   = pane_id;
    j["max_bytes"] = static_cast<uint64_t>(max_bytes);
    return j;
}

wh::Json make_pane_scrollback_res(uint64_t id,
                                  const std::string& pane_id,
                                  const std::string& raw_bytes,
                                  bool alive,
                                  int pid) {
    wh::Json j = wh::Json::object();
    j["type"]     = "pane.scrollback.res";
    set_id_if_nonzero(j, id);
    j["pane_id"]  = pane_id;
    j["data_b64"] = base64_encode(raw_bytes);
    j["alive"]    = alive;
    j["pid"]      = pid;
    return j;
}

wh::Json make_pane_screen_req(uint64_t id, const std::string& pane_id) {
    wh::Json j = wh::Json::object();
    j["type"]    = "pane.screen";
    set_id_if_nonzero(j, id);
    j["pane_id"] = pane_id;
    return j;
}

wh::Json make_pane_screen_res(uint64_t id,
                              const std::string& pane_id,
                              int cols,
                              int rows,
                              int cursor_x,
                              int cursor_y,
                              bool cursor_visible,
                              bool alt_screen,
                              const std::vector<std::string>& lines) {
    wh::Json j = wh::Json::object();
    j["type"]           = "pane.screen.res";
    set_id_if_nonzero(j, id);
    j["pane_id"]        = pane_id;
    j["cols"]           = cols;
    j["rows"]           = rows;
    j["cursor_x"]       = cursor_x;
    j["cursor_y"]       = cursor_y;
    j["cursor_visible"] = cursor_visible;
    j["alt_screen"]     = alt_screen;
    wh::Json arr = wh::Json::array();
    for (const auto& line : lines) arr.push(line);
    j["lines"] = std::move(arr);
    return j;
}

wh::Json make_store_search_req(uint64_t id,
                               const std::string& query,
                               int limit) {
    wh::Json j = wh::Json::object();
    j["type"]  = "store.search";
    set_id_if_nonzero(j, id);
    j["query"] = query;
    j["limit"] = limit;
    return j;
}

wh::Json make_store_search_res(uint64_t id, const wh::Json& hits) {
    wh::Json j = wh::Json::object();
    j["type"] = "store.search.res";
    set_id_if_nonzero(j, id);
    j["hits"] = hits;
    return j;
}

wh::Json make_status_get(uint64_t id) {
    wh::Json j = wh::Json::object();
    j["type"] = "status.get";
    set_id_if_nonzero(j, id);
    return j;
}

wh::Json make_status_res(uint64_t id,
                         int daemon_pid,
                         int64_t uptime_ms,
                         uint32_t clients,
                         uint32_t panes,
                         uint64_t spaces_rev,
                         const DaemonRssSample& rss) {
    wh::Json j = wh::Json::object();
    j["type"]       = "status.res";
    set_id_if_nonzero(j, id);
    j["daemon_pid"] = daemon_pid;
    j["uptime_ms"]  = uptime_ms;
    j["clients"]    = clients;
    j["panes"]      = panes;
    j["spaces_rev"] = spaces_rev;
    j["rss_available"] = rss.available;
    j["daemon_rss_kib"] = rss.daemon_rss_kib;
    j["children_rss_kib"] = rss.children_rss_kib;
    j["rss_per_pane_kib"] = panes ? rss.total_rss_kib / panes : 0;
    return j;
}

wh::Json make_detach(uint64_t id) {
    wh::Json j = wh::Json::object();
    j["type"] = "detach";
    set_id_if_nonzero(j, id);
    return j;
}

wh::Json make_shutdown(uint64_t id) {
    wh::Json j = wh::Json::object();
    j["type"] = "shutdown";
    set_id_if_nonzero(j, id);
    return j;
}

wh::Json make_pane_output(const std::string& pane_id,
                          uint64_t seq,
                          const std::string& raw_bytes) {
    wh::Json j = wh::Json::object();
    j["type"]     = "pane.output";
    j["pane_id"]  = pane_id;
    j["seq"]      = seq;
    j["data_b64"] = base64_encode(raw_bytes);
    return j;
}

wh::Json make_pane_exited(const std::string& pane_id, int pid, int exit_code) {
    wh::Json j = wh::Json::object();
    j["type"]      = "pane.exited";
    j["pane_id"]   = pane_id;
    j["pid"]       = pid;
    j["exit_code"] = exit_code;
    return j;
}

wh::Json make_space_delta(uint64_t rev, const wh::Json& spaces) {
    wh::Json j = wh::Json::object();
    j["type"]   = "space.delta";
    j["rev"]    = rev;
    j["spaces"] = spaces;
    return j;
}

wh::Json make_ok(uint64_t id, const std::string& op) {
    wh::Json j = wh::Json::object();
    j["type"] = "ok";
    set_id_if_nonzero(j, id);
    if (!op.empty()) j["op"] = op;
    return j;
}

wh::Json make_error(uint64_t id,
                    const std::string& code,
                    const std::string& message) {
    wh::Json j = wh::Json::object();
    j["type"]    = "error";
    set_id_if_nonzero(j, id);
    j["code"]    = code;
    j["message"] = message;
    return j;
}

} // namespace wh::daemon
