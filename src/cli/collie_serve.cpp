#include "harness/collie_serve.hpp"
#include "cli_internal.hpp"

#include "harness/cli_providers.hpp"
#include "harness/context_mode.hpp"
#include "harness/ledger.hpp"
#include "harness/platform.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <random>
#include <set>
#include <sstream>
#include <utility>

#if !defined(_WIN32)
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace wh {

namespace {

int64_t steady_ms_now() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string canonical_dir(const std::string& raw) {
    std::string expanded = expand_user_path(raw.empty() ? "." : raw);
    std::error_code ec;
    auto p = std::filesystem::weakly_canonical(std::filesystem::path(expanded), ec);
    if (ec || p.empty()) {
        p = std::filesystem::absolute(std::filesystem::path(expanded), ec);
    }
    return p.empty() ? expanded : p.string();
}

std::string dir_display_name(const std::string& dir) {
    std::error_code ec;
    auto p = std::filesystem::weakly_canonical(std::filesystem::path(dir), ec);
    if (ec || p.empty()) p = std::filesystem::absolute(std::filesystem::path(dir), ec);
    std::string fn = p.filename().string();
    if (fn.empty() || fn == ".") fn = p.parent_path().filename().string();
    return fn.empty() ? "workspace" : fn;
}

bool is_unix_socket_live_probe(const std::string& sock_path) {
#if defined(_WIN32)
    (void)sock_path;
    return false;
#else
    if (sock_path.empty()) return false;
    struct stat st{};
    if (::lstat(sock_path.c_str(), &st) != 0) return false;
    if (!S_ISSOCK(st.st_mode)) return false;

    struct sockaddr_un addr{};
    if (sock_path.size() >= sizeof(addr.sun_path)) return false;

    int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return false;
    int fl = ::fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)::fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    int fdfl = ::fcntl(fd, F_GETFD, 0);
    if (fdfl >= 0) (void)::fcntl(fd, F_SETFD, fdfl | FD_CLOEXEC);

    addr.sun_family = AF_UNIX;
    std::memcpy(addr.sun_path, sock_path.c_str(), sock_path.size() + 1);

    int rc = ::connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr));
    bool live = false;
    if (rc == 0) {
        live = true;
    } else if (errno == EINPROGRESS || errno == EAGAIN) {
        struct pollfd pfd{};
        pfd.fd = fd;
        pfd.events = POLLOUT;
        if (::poll(&pfd, 1, 50) > 0) {
            int so_err = 0;
            socklen_t slen = sizeof(so_err);
            if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &slen) == 0 && so_err == 0) {
                live = true;
            }
        }
    }
    ::close(fd);
    return live;
#endif
}

bool parse_host_port_spec(const std::string& spec, std::string& host, int& port) {
    size_t colon = spec.rfind(':');
    if (colon == std::string::npos || colon + 1 >= spec.size()) return false;
    host = spec.substr(0, colon);
    if (host.empty()) host = "127.0.0.1";
    try {
        port = std::stoi(spec.substr(colon + 1));
    } catch (...) {
        return false;
    }
    return port >= 0 && port <= 65535;
}

bool parse_offset_cursor(const std::string& cursor, size_t& offset_out) {
    offset_out = 0;
    if (cursor.empty()) return true;
    if (cursor.size() < 3 || cursor.compare(0, 2, "c:") != 0) return false;
    size_t val = 0;
    for (size_t i = 2; i < cursor.size(); ++i) {
        char c = cursor[i];
        if (c < '0' || c > '9') return false;
        size_t d = static_cast<size_t>(c - '0');
        if (val > (SIZE_MAX - d) / 10u) return false;
        val = val * 10u + d;
    }
    offset_out = val;
    return true;
}

std::string summarize_tool_call(const ToolCall& tc) {
    Json parsed;
    if (!tc.arguments_json.empty() && Json::try_parse(tc.arguments_json, parsed) && parsed.is_object()) {
        for (const char* k : {"command", "cmd", "path", "file_path", "file", "query", "pattern", "url"}) {
            if (parsed.has(k) && parsed.get(k).is_string()) {
                std::string v = collie_detail::sanitize_singleline(parsed.get(k).as_str());
                if (!v.empty()) {
                    return collie_detail::utf8_truncate(tc.name + ": " + v, 240, true);
                }
            }
        }
    }
    std::string raw = collie_detail::sanitize_singleline(tc.arguments_json);
    if (raw.empty() || raw == "{}") return tc.name;
    return collie_detail::utf8_truncate(tc.name + " " + raw, 240, true);
}

std::string generate_runtime_nonce8() {
#if !defined(_WIN32)
    uint8_t bytes[4]{};
    int fd = ::open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        size_t got = 0;
        while (got < sizeof(bytes)) {
            ssize_t n = ::read(fd, bytes + got, sizeof(bytes) - got);
            if (n <= 0) {
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            got += static_cast<size_t>(n);
        }
        ::close(fd);
        if (got == sizeof(bytes)) {
            static constexpr char kHex[] = "0123456789abcdef";
            std::string out;
            out.reserve(8);
            for (uint8_t b : bytes) {
                out.push_back(kHex[b >> 4]);
                out.push_back(kHex[b & 0x0Fu]);
            }
            return out;
        }
    }
#endif
    std::random_device rd;
    uint64_t seed[3] = {
        static_cast<uint64_t>(rd()) | (static_cast<uint64_t>(rd()) << 32),
        static_cast<uint64_t>(steady_ms_now()),
        static_cast<uint64_t>(::getpid())
    };
    return Sha256::hash_hex(seed, sizeof(seed), 8);
}

std::string format_approval_reason(const ApprovalRequest& req, bool& was_cleaned) {
    was_cleaned = false;
    std::string out;
    if (!req.target.empty()) {
        out += "Target: " + req.target;
    }
    if (!req.reason.empty()) {
        if (!out.empty()) out += "\n";
        out += "Reason: " + req.reason;
    }
    if (!req.mode_label.empty()) {
        if (!out.empty()) out += "\n";
        out += "Mode: " + req.mode_label;
    }
    if (!req.arguments_json.empty() && req.arguments_json != "{}") {
        if (!out.empty()) out += "\n";
        std::string trunc_args = collie_detail::utf8_truncate(req.arguments_json, 768, true);
        if (trunc_args != req.arguments_json) {
            was_cleaned = true;
        }
        out += "Args: " + trunc_args;
    }
    const std::string sanitized = collie_detail::sanitize_multiline(out);
    if (sanitized != out) {
        was_cleaned = true;
    }
    return sanitized;
}

ApprovalDecision map_answer_to_decision(const std::string& option_id,
                                        const std::string& effect,
                                        const std::string& resolved_text) {
    auto low = [](std::string s) {
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    const std::string eff = low(effect);
    const std::string oid = low(option_id);
    if (eff == "allow-always" || oid == "allow_always" || oid == "allow-always") {
        return ApprovalDecision::AllowSessionTool;
    }
    if (eff == "allow" || oid == "allow") {
        return ApprovalDecision::AllowOnce;
    }
    if (eff == "deny" || eff == "cancel" || oid == "deny" || oid == "cancel") {
        return ApprovalDecision::Deny;
    }
    const std::string txt = low(collie_detail::sanitize_singleline(resolved_text));
    if (txt == "always allow" || txt == "allow_always" || txt == "allow-always" ||
        txt == "permitir na sessao" || txt == "permitir na sessão") {
        return ApprovalDecision::AllowSessionTool;
    }
    if (txt == "allow" || txt == "allow once" || txt == "permitir 1x" || txt == "permitir" || txt == "yes") {
        return ApprovalDecision::AllowOnce;
    }
    return ApprovalDecision::Deny;
}

Json build_item_from_turn(const storage::TurnRecord& t, size_t idx) {
    Json item = Json::object();
    const std::string iid = is_valid_wire_id(t.id) ? t.id : ("turn-" + std::to_string(idx + 1));
    item["id"] = iid;
    item["ts"] = format_iso8601_utc(t.created_ms);

    const std::string clean = collie_detail::sanitize_multiline(t.content);
    if (t.role == "user") {
        item["kind"] = "user";
        item["text"] = collie_detail::utf8_truncate(clean, 65536u, true);
    } else if (t.role == "assistant") {
        const bool md = collie_detail::has_markdown_syntax(clean);
        item["kind"] = md ? "markdown" : "reply";
        item["text"] = collie_detail::utf8_truncate(clean, md ? 32768u : 65536u, true);
    } else if (t.role == "tool") {
        item["kind"] = "tool";
        Json tc = Json::object();
        tc["kind"]    = "other";
        tc["name"]    = collie_detail::utf8_truncate(
            collie_detail::sanitize_singleline(t.tool_name.empty() ? "tool" : t.tool_name), 128, true);
        tc["summary"] = collie_detail::utf8_truncate(
            collie_detail::sanitize_singleline(t.tool_name.empty() ? "tool" : t.tool_name), 256, true);
        if (!clean.empty()) {
            tc["output"] = collie_detail::utf8_truncate(clean, 16384u, true);
        }
        item["tool"]   = std::move(tc);
        item["status"] = "done";
    } else {
        item["kind"] = "notice";
        item["text"] = collie_detail::utf8_truncate(clean, 65536u, true);
    }
    return item;
}

std::vector<Message> turns_to_messages(const std::vector<storage::TurnRecord>& turns) {
    std::vector<Message> msgs;
    msgs.reserve(turns.size());
    for (const auto& tr : turns) {
        if (tr.role != "user" && tr.role != "assistant") continue;
        if (tr.content.empty()) continue;
        Message m;
        m.role         = (tr.role == "user") ? Role::User : Role::Assistant;
        m.content      = tr.content;
        m.timestamp_ms = tr.created_ms;
        msgs.push_back(std::move(m));
    }
    return msgs;
}

bool is_loopback_endpoint(const std::string& ep) {
    std::string low = ep;
    for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return low.find("127.0.0.1") != std::string::npos ||
           low.find("localhost") != std::string::npos ||
           low.find("[::1]") != std::string::npos;
}

#if !defined(_WIN32)
int g_signal_pipe_write_fd = -1;
volatile sig_atomic_t g_signal_received = 0;

void collie_serve_signal_handler(int signo) {
    g_signal_received = signo;
    if (g_signal_pipe_write_fd >= 0) {
        const char b = static_cast<char>(signo & 0xFF);
        ssize_t r = ::write(g_signal_pipe_write_fd, &b, 1);
        (void)r;
    }
}
#endif

} // namespace

// ============================================================================
// CollieHeadlessHost static helpers
// ============================================================================

std::string CollieHeadlessHost::resolve_default_socket_path(const std::string& explicit_path) {
    if (!explicit_path.empty()) {
        return expand_user_path(explicit_path);
    }
    if (const char* env_sock = std::getenv("COLLIE_DURABLE_SOCKET"); env_sock && env_sock[0] != '\0') {
        return expand_user_path(env_sock);
    }
#if !defined(_WIN32)
    if (const char* xdg_rt = std::getenv("XDG_RUNTIME_DIR"); xdg_rt && xdg_rt[0] != '\0') {
        std::string base = xdg_rt;
        while (base.size() > 1 && base.back() == '/') base.pop_back();
        return base + "/mako/collie.sock";
    }
#endif
    return default_collie_socket_path();
}

std::string CollieHeadlessHost::resolve_default_db_path(const std::string& explicit_path,
                                                        const std::string& fallback_workspace) {
    if (!explicit_path.empty()) {
        return expand_user_path(explicit_path);
    }
    if (const char* xdg = std::getenv("XDG_STATE_HOME"); xdg && xdg[0] != '\0') {
        return (std::filesystem::path(xdg) / "mako" / "mako.db").string();
    }
    if (const char* home = std::getenv("HOME"); home && home[0] != '\0') {
        return (std::filesystem::path(home) / ".local" / "state" / "mako" / "mako.db").string();
    }
    std::string ws = fallback_workspace.empty() ? "." : fallback_workspace;
    return (std::filesystem::path(ws) / ".mako" / "mako.db").string();
}

std::string CollieHeadlessHost::make_space_slug(const std::string& name) {
    std::string slug;
    slug.reserve(32);
    bool prev_dash = false;
    for (unsigned char c : name) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) {
            slug.push_back(static_cast<char>(c));
            prev_dash = false;
        } else if (c >= 'A' && c <= 'Z') {
            slug.push_back(static_cast<char>(c - 'A' + 'a'));
            prev_dash = false;
        } else {
            if (!slug.empty() && !prev_dash) {
                slug.push_back('-');
                prev_dash = true;
            }
        }
        if (slug.size() >= 32u) break;
    }
    while (!slug.empty() && slug.back() == '-') slug.pop_back();
    if (slug.empty()) slug = "workspace";
    return slug;
}

std::string CollieHeadlessHost::canonical_path_hash8(const std::string& workspace_path) {
    return Sha256::hash_hex(canonical_dir(workspace_path), 8);
}

std::string CollieHeadlessHost::make_canonical_space_id(const std::string& name,
                                                        const std::string& workspace_path) {
    return "sp-" + make_space_slug(name) + "-" + canonical_path_hash8(workspace_path);
}

std::string CollieHeadlessHost::make_canonical_pane_id(const std::string& name,
                                                       const std::string& workspace_path) {
    return "mako-" + make_space_slug(name) + "-" + canonical_path_hash8(workspace_path);
}

// ============================================================================
// CollieHeadlessHost lifecycle
// ============================================================================

CollieHeadlessHost::CollieHeadlessHost(CollieServeOptions opts)
    : opts_(std::move(opts)) {
    if (opts_.profile_mgr) {
        profile_mgr_ = opts_.profile_mgr;
    } else {
        owned_profile_mgr_ = std::make_unique<ProfileManager>(opts_.base_cfg);
        profile_mgr_       = owned_profile_mgr_.get();
    }
}

CollieHeadlessHost::~CollieHeadlessHost() {
    stop();
}

bool CollieHeadlessHost::running() const {
    return started_.load(std::memory_order_acquire) && server_.running();
}

std::vector<std::string> CollieHeadlessHost::initial_pane_ids() const {
    return initial_pane_ids_;
}

std::string CollieHeadlessHost::startup_summary() const {
    const size_t ws_n = space_mgr_.snapshot_spaces().size();
    const std::string host = opts_.host_name.empty() ? "mako" : opts_.host_name;
    const std::string model = primary_model_name_.empty() ? opts_.base_cfg.model_name : primary_model_name_;
    char buf[512];
    std::snprintf(buf, sizeof(buf),
                  "[mako-collie] listening on %s (host=%s, workspaces=%zu, model=%s)",
                  bound_address_.c_str(),
                  host.c_str(),
                  ws_n,
                  model.c_str());
    return std::string(buf);
}

bool CollieHeadlessHost::start(std::string& err_out) {
    err_out.clear();
    if (started_.load(std::memory_order_acquire)) {
        return true;
    }
    stopping_.store(false, std::memory_order_release);

    // H4: Per-process random 8-hex-char runtime nonce so live item/ask IDs never collide across restarts.
    runtime_nonce_ = generate_runtime_nonce8();
    space_mgr_.set_runtime_nonce(runtime_nonce_);

    // 1. Normalize workspace list
    std::vector<CollieWorkspaceSpec> ws_list = opts_.workspaces;
    if (ws_list.empty()) {
        std::string ws_dir = canonical_dir(opts_.base_cfg.workspace_dir);
        ws_list.push_back({dir_display_name(ws_dir), ws_dir, opts_.base_cfg.default_profile_id});
    } else {
        for (auto& w : ws_list) {
            w.path = canonical_dir(w.path);
            if (w.name.empty()) w.name = dir_display_name(w.path);
        }
    }

    // 2. Open SQLite MakoStore
    resolved_db_path_ = resolve_default_db_path(opts_.db_path, ws_list.front().path);
    std::string db_err;
    if (!store_.open(resolved_db_path_, &db_err)) {
        err_out = "failed to open MakoStore (" + resolved_db_path_ + "): " + db_err;
        return false;
    }

    // 3. Layout all initial Spaces & deterministic canonical-hash Panes BEFORE marking ready (H10, WIRE.md §8)
    initial_pane_ids_.clear();
    space_profile_by_id_.clear();
    std::set<std::string> used_space_ids;

    for (const auto& ws : ws_list) {
        const std::string base_sp = make_canonical_space_id(ws.name, ws.path);
        const std::string base_pn = make_canonical_pane_id(ws.name, ws.path);
        std::string space_id = base_sp;
        std::string pane_id  = base_pn;
        int suffix = 2;
        while (!used_space_ids.insert(space_id).second) {
            const std::string sfx = "-" + std::to_string(suffix++);
            space_id = base_sp + sfx;
            pane_id  = base_pn + sfx;
        }

        GitState gs = GroundTruthLedger::probe_git_state(ws.path);
        const std::string branch = gs.branch.empty() ? "main" : gs.branch;

        std::string created_sp = space_mgr_.add_space(ws.name, ws.path, branch, true, space_id);
        space_mgr_.set_space_git_counts(created_sp,
                                        static_cast<int>(gs.modified_files.size()),
                                        static_cast<int>(gs.added_files.size() + gs.untracked_files.size()),
                                        branch);
        space_profile_by_id_[created_sp] = ws.profile_id;
        if (!ws.profile_id.empty()) {
            profile_mgr_->bind_space(created_sp, ws.profile_id);
        }

        auto rt = create_pane_runtime(created_sp, pane_id, ws.path, ws.profile_id, branch,
                                      /*restore_from_store=*/true,
                                      /*replay_events_to_space=*/true);
        if (!rt) {
            stop();
            err_out = "failed to initialize AgentEngine for workspace: " + ws.path;
            return false;
        }
        if (primary_model_name_.empty()) {
            primary_model_name_ = rt->engine->config().model_name;
        }
        initial_pane_ids_.push_back(rt->pane_id);
    }

    // 4. Build CollieAdapter wired to SpaceManager + CollieHeadlessHost
    CollieSpaceHooks hooks;
    hooks.supports_steer = false;

    // M2: Reject POST /send cleanly if pane has no live runtime.
    hooks.validate_send_pane = [this](const std::string& pane_id, int& err_status, Json& err_body) -> bool {
        if (!find_pane_runtime(pane_id)) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-pane";
            return false;
        }
        return true;
    };

    // H4: Allocate a unique DB-aligned user itemId so live item.id == MakoStore TurnRecord.id.
    hooks.make_user_item_id = [this](const std::string& /*pane_id*/) -> std::string {
        return "turn-" + runtime_nonce_ + "-" + std::to_string(global_item_seq_.fetch_add(1) + 1);
    };

    hooks.on_remote_send_turn = [this](const std::string& pane_id,
                                       const std::string& text,
                                       bool steer,
                                       const std::string& request_id,
                                       const std::string& input_id,
                                       const std::string& turn_id) {
        auto rt = find_pane_runtime(pane_id);
        if (!rt) return;
        QueuedTurn qt;
        qt.text         = text;
        qt.steer        = steer;
        qt.request_id   = request_id;
        qt.input_id     = input_id;
        qt.turn_id      = turn_id;
        qt.cancel_token = std::make_shared<std::atomic<bool>>(false);
        {
            std::lock_guard<std::mutex> lk(rt->queue_mu);
            rt->queue.push_back(std::move(qt));
        }
        rt->queue_cv.notify_one();
    };

    hooks.on_remote_answer_ex = [this](const std::string& pane_id,
                                       const std::string& ask_id,
                                       const std::string& option_id,
                                       const std::string& effect,
                                       const std::string& resolved_text) {
        auto rt = find_pane_runtime(pane_id);
        if (!rt) return;
        const ApprovalDecision dec = map_answer_to_decision(option_id, effect, resolved_text);
        bool notify = false;
        {
            std::lock_guard<std::mutex> lk(rt->approval_mu);
            if (rt->approval_pending &&
                (rt->pending_ask_id.empty() || rt->pending_ask_id == ask_id)) {
                rt->approval_decision = dec;
                rt->approval_resolved = true;
                rt->approval_pending  = false;
                rt->pending_ask_id.clear();
                notify = true;
            }
        }
        if (notify) {
            rt->approval_cv.notify_all();
        }
    };

    hooks.on_remote_abort = [this](const std::string& pane_id) {
        auto rt = find_pane_runtime(pane_id);
        if (!rt) return;
        std::vector<QueuedTurn> dropped;
        {
            std::lock_guard<std::mutex> lk(rt->queue_mu);
            if (rt->active_cancel) {
                rt->active_cancel->store(true, std::memory_order_release);
            }
            while (!rt->queue.empty()) {
                auto& q = rt->queue.front();
                if (q.cancel_token) {
                    q.cancel_token->store(true, std::memory_order_release);
                }
                dropped.push_back(std::move(q));
                rt->queue.pop_front();
            }
        }
        for (const auto& q : dropped) {
            if (!q.input_id.empty()) {
                space_mgr_.emit_pane_settled(pane_id, "unanswered", "aborted",
                                             /*transition_to_idle=*/false,
                                             q.input_id, q.request_id);
            }
        }
        {
            std::lock_guard<std::mutex> lk(rt->approval_mu);
            if (rt->approval_pending) {
                rt->approval_decision = ApprovalDecision::Deny;
                rt->approval_resolved = true;
                rt->approval_pending  = false;
                rt->pending_ask_id.clear();
            }
        }
        rt->approval_cv.notify_all();
    };

    hooks.on_remote_action = [this](const std::string& pane_id,
                                    const std::string& action_id,
                                    std::string& note) -> bool {
        return handle_remote_action(pane_id, action_id, note);
    };

    const std::string host_name = opts_.host_name.empty() ? "mako" : opts_.host_name;
    base_space_adapter_ = make_collie_space_adapter(space_mgr_, host_name, std::move(hooks));
    CollieAdapter adapter = base_space_adapter_;

    adapter.on_starter = [this](const std::string& starter_id,
                                Json& out,
                                int& err_status,
                                Json& err_body) -> bool {
        return handle_starter(starter_id, out, err_status, err_body);
    };

    adapter.on_close = [this](const std::string& kind,
                              const std::string& target_id,
                              int& err_status,
                              Json& err_body) -> bool {
        return handle_close(kind, target_id, err_status, err_body);
    };

    adapter.list_conversations = [this](const std::string& after_cursor,
                                        uint32_t limit,
                                        Json& out,
                                        int& err_status,
                                        Json& err_body) -> bool {
        return handle_list_conversations(after_cursor, limit, out, err_status, err_body);
    };

    adapter.get_conversation_items = [this](const std::string& conv_id,
                                            const std::string& after_cursor,
                                            uint32_t limit,
                                            Json& out,
                                            int& err_status,
                                            Json& err_body) -> bool {
        return handle_get_conversation_items(conv_id, after_cursor, limit, out, err_status, err_body);
    };

    adapter.on_reopen = [this](const std::string& conv_id,
                               int& err_status,
                               Json& err_body) -> bool {
        return handle_reopen(conv_id, err_status, err_body);
    };

    // 5. Bind transport (HTTP or AF_UNIX)
    bool bound = false;
    if (!opts_.http_bind.empty()) {
        std::string host;
        int port = 0;
        if (!parse_host_port_spec(opts_.http_bind, host, port)) {
            stop();
            err_out = "invalid --collie-http format (expected host:port)";
            return false;
        }
        bound = server_.start_http(host, port, opts_.bearer_token, std::move(adapter), err_out);
        if (bound) {
            bound_address_ = host + ":" + std::to_string(server_.bound_port());
        }
    } else {
        const std::string sock = resolve_default_socket_path(opts_.socket_path);
        if (is_unix_socket_live_probe(sock)) {
            stop();
            err_out = "Collie Unix socket is already in use by a live server: " + sock;
            return false;
        }
        bound = server_.start_unix(sock, std::move(adapter), err_out);
        if (bound) {
            bound_address_ = sock;
        }
    }

    if (!bound) {
        stop();
        return false;
    }

    // Update initial cockpit snapshots with bound Collie address now that server is listening
    {
        std::vector<std::shared_ptr<PaneRuntime>> all_rts;
        {
            std::lock_guard<std::mutex> lk(panes_mu_);
            for (const auto& [_, rt] : panes_by_id_) all_rts.push_back(rt);
        }
        for (const auto& rt : all_rts) {
            std::lock_guard<std::mutex> elk(rt->engine_mu);
            enrich_and_push_cockpit(rt, rt->engine->cockpit().snapshot());
        }
    }

    // WIRE.md §8 rule 2: mark ready=true ONLY AFTER spaces, panes, and engines are fully ready!
    server_.set_ready(true);
    started_.store(true, std::memory_order_release);
    return true;
}

void CollieHeadlessHost::signal_pane_runtime_stop(const std::shared_ptr<PaneRuntime>& rt) {
    if (!rt) return;
    // M1: Always set stop_worker = true under queue_mu before queue_cv.notify_all().
    {
        std::lock_guard<std::mutex> qlk(rt->queue_mu);
        rt->stop_worker.store(true, std::memory_order_release);
        if (rt->active_cancel) {
            rt->active_cancel->store(true, std::memory_order_release);
        }
        for (auto& q : rt->queue) {
            if (q.cancel_token) {
                q.cancel_token->store(true, std::memory_order_release);
            }
        }
        rt->queue.clear();
    }
    {
        std::lock_guard<std::mutex> alk(rt->approval_mu);
        if (rt->approval_pending) {
            rt->approval_decision = ApprovalDecision::Deny;
            rt->approval_resolved = true;
            rt->approval_pending  = false;
            rt->pending_ask_id.clear();
        }
    }
    rt->approval_cv.notify_all();
    rt->queue_cv.notify_all();
}

void CollieHeadlessHost::stop() {
    // H1: FIRST set stopping_ = true, cancel all active turns & wake approval waiters & worker queues,
    // THEN stop HTTP server (joining HTTP workers cleanly without deadlock),
    // THEN join all pane worker threads (live + retired), THEN close SQLite!
    stopping_.store(true, std::memory_order_release);
    started_.store(false, std::memory_order_release);

    // 1. Signal all currently known live & retired runtimes BEFORE stopping server_.
    {
        std::vector<std::shared_ptr<PaneRuntime>> snapshot_rts;
        {
            std::lock_guard<std::mutex> lk(panes_mu_);
            for (const auto& [_, rt] : panes_by_id_) snapshot_rts.push_back(rt);
            for (const auto& rt : retired_runtimes_) snapshot_rts.push_back(rt);
        }
        for (const auto& rt : snapshot_rts) {
            signal_pane_runtime_stop(rt);
        }
    }

    // 2. Stop CollieDurableServer (stops accepting, joins HTTP workers, unlinks AF_UNIX socket cleanly)
    server_.stop();

    // 3. Collect ALL runtimes (including any created just before server_.stop() finished), signal & join
    std::vector<std::shared_ptr<PaneRuntime>> all_rts;
    {
        std::lock_guard<std::mutex> lk(panes_mu_);
        for (auto& [_, rt] : panes_by_id_) {
            all_rts.push_back(std::move(rt));
        }
        panes_by_id_.clear();
        for (auto& rt : retired_runtimes_) {
            all_rts.push_back(std::move(rt));
        }
        retired_runtimes_.clear();
    }

    for (const auto& rt : all_rts) {
        signal_pane_runtime_stop(rt);
    }

    for (auto& rt : all_rts) {
        if (rt && rt->worker.joinable()) {
            rt->worker.join();
        }
    }

    // 4. Close SQLite cleanly
    store_.close();
}

// ============================================================================
// Pane runtime management
// ============================================================================

std::shared_ptr<CollieHeadlessHost::PaneRuntime>
CollieHeadlessHost::find_pane_runtime(const std::string& pane_id) const {
    std::lock_guard<std::mutex> lk(panes_mu_);
    auto it = panes_by_id_.find(pane_id);
    return (it != panes_by_id_.end()) ? it->second : nullptr;
}

std::shared_ptr<CollieHeadlessHost::PaneRuntime>
CollieHeadlessHost::create_pane_runtime(const std::string& space_id,
                                        const std::string& pane_id,
                                        const std::string& workspace_dir,
                                        const std::string& profile_id,
                                        const std::string& branch,
                                        bool restore_from_store,
                                        bool replay_events_to_space) {
    // M2: Never overwrite an already-live PaneRuntime or orphan its worker thread.
    if (auto existing_rt = find_pane_runtime(pane_id)) {
        return existing_rt;
    }

    HarnessConfig pcfg = opts_.base_cfg;
    pcfg.workspace_dir = workspace_dir;

    AccountProfile resolved_prof;
    bool has_profile = false;
    if (!opts_.mock_mode && !opts_.provider_factory) {
        if (!profile_id.empty()) {
            if (const auto* p = profile_mgr_->get(profile_id)) {
                resolved_prof = *p;
                has_profile   = true;
            }
        }
        if (!has_profile) {
            resolved_prof = profile_mgr_->resolve_for_pane(space_id, pane_id);
            has_profile   = !resolved_prof.id.empty();
        }
        if (has_profile && resolved_prof.kind != ProfileKind::Mock) {
            pcfg = ProfileManager::apply_profile_to_config(pcfg, resolved_prof);
            pcfg.workspace_dir = workspace_dir;
        }
    }

    if (opts_.safe_mode) {
        pcfg.security_mode  = SecurityMode::SafeMode;
        pcfg.execution_mode = AgentExecutionMode::Manual;
    } else if (opts_.auto_approve) {
        pcfg.safety_mode    = SafetyMode::AutoWorktree;
        pcfg.execution_mode = AgentExecutionMode::Auto;
    }

    std::shared_ptr<LlmProvider> provider;
    if (opts_.provider_factory) {
        provider = opts_.provider_factory(pcfg);
    } else if (opts_.mock_mode || pcfg.provider == "mock") {
        pcfg.provider = "mock";
        provider = std::make_shared<MockProvider>();
    } else if (has_profile) {
        provider = create_provider_for_profile(resolved_prof);
    }

    pcfg.resume_session_id = pane_id;
    auto engine = std::make_unique<AgentEngine>(pcfg, std::move(provider));
    engine->set_execution_mode(pcfg.execution_mode);
    if (!opts_.trace_path.empty()) engine->trace_exporter().enable(opts_.trace_path);
    engine->apply_model_token_budget();

    if (has_profile) {
        const BillingMode bm =
            (resolved_prof.kind == ProfileKind::WarpGrid || resolved_prof.kind == ProfileKind::Mock)
                ? BillingMode::LocalFree
                : BillingMode::PayPerTokenApi;
        engine->cockpit().set_profile_info(
            resolved_prof.id,
            resolved_prof.label.empty() ? resolved_prof.id : resolved_prof.label,
            bm,
            "",
            profile_kind_name(resolved_prof.kind),
            engine->config().model_name);
    }

    // Create pane in SpaceManager if not already present
    PaneSession existing;
    std::string final_pane_id = pane_id;
    if (!space_mgr_.get_pane(pane_id, existing)) {
        const std::string pane_label = dir_display_name(workspace_dir);
        final_pane_id = space_mgr_.add_pane(space_id,
                                            pane_label,
                                            "mako",
                                            engine->config().model_name,
                                            branch,
                                            pane_id);
        if (final_pane_id.empty()) return nullptr;
    } else {
        space_mgr_.mutate_pane(final_pane_id, [&](PaneSession& ps) {
            ps.agent_kind = "mako";
            if (!engine->config().model_name.empty()) {
                ps.model_name = engine->config().model_name;
            }
            if (!branch.empty()) ps.branch = branch;
        });
    }

    auto rt = std::make_shared<PaneRuntime>();
    rt->pane_id       = final_pane_id;
    rt->space_id      = space_id;
    rt->workspace_dir = workspace_dir;
    rt->profile_id    = has_profile ? resolved_prof.id : profile_id;
    rt->branch        = branch;
    rt->engine        = std::move(engine);

    // H9: Restore NEWEST 500 historical turns from SQLite MakoStore in chronological order
    // so last_store_turn_id always points to the actual latest turn.
    if (restore_from_store && store_.is_open()) {
        auto turns = store_.read_recent_session_turns(final_pane_id, 500);
        if (!turns.empty()) {
            auto prior_msgs = turns_to_messages(turns);
            if (!prior_msgs.empty()) {
                rt->engine->restore_history(prior_msgs);
            }
            rt->last_store_turn_id = turns.back().id;
            if (replay_events_to_space) {
                for (size_t i = 0; i < turns.size(); ++i) {
                    const auto& tr = turns[i];
                    const std::string iid = is_valid_wire_id(tr.id)
                                                ? tr.id
                                                : ("restored-" + std::to_string(i + 1));
                    if (tr.role == "user") {
                        space_mgr_.upsert_pane_item(final_pane_id, iid, "user", tr.content, false);
                    } else if (tr.role == "assistant") {
                        const std::string kind =
                            collie_detail::has_markdown_syntax(tr.content) ? "markdown" : "reply";
                        space_mgr_.upsert_pane_item(final_pane_id, iid, kind, tr.content, false);
                    }
                }
            }
        }
    }

    enrich_and_push_cockpit(rt, rt->engine->cockpit().snapshot());

    {
        std::lock_guard<std::mutex> lk(panes_mu_);
        if (auto it = panes_by_id_.find(final_pane_id); it != panes_by_id_.end() && it->second) {
            return it->second;
        }
        panes_by_id_[final_pane_id] = rt;
    }

    rt->worker = std::thread([this, rt]() {
        worker_loop(rt);
    });
    return rt;
}

void CollieHeadlessHost::reap_exited_runtimes() {
    std::vector<std::shared_ptr<PaneRuntime>> done;
    {
        std::lock_guard<std::mutex> lk(panes_mu_);
        auto it = retired_runtimes_.begin();
        while (it != retired_runtimes_.end()) {
            if (!(*it) || (*it)->worker_exited.load(std::memory_order_acquire)) {
                done.push_back(std::move(*it));
                it = retired_runtimes_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& rt : done) {
        if (rt && rt->worker.joinable()) {
            rt->worker.join();
        }
    }
}

void CollieHeadlessHost::retire_pane_runtime_async(const std::string& pane_id) {
    // M8: Non-blocking retirement on POST /close — move runtime to retired_runtimes_ and signal stop.
    std::shared_ptr<PaneRuntime> rt;
    {
        std::lock_guard<std::mutex> lk(panes_mu_);
        auto it = panes_by_id_.find(pane_id);
        if (it != panes_by_id_.end()) {
            rt = std::move(it->second);
            panes_by_id_.erase(it);
            if (rt) {
                retired_runtimes_.push_back(rt);
            }
        }
    }
    if (rt) {
        signal_pane_runtime_stop(rt);
    }
    reap_exited_runtimes();
}

void CollieHeadlessHost::enrich_and_push_cockpit(const std::shared_ptr<PaneRuntime>& rt,
                                                 CockpitSnapshot snap) {
    if (!rt || !rt->engine) return;
    snap.cwd                = rt->workspace_dir;
    snap.git_branch         = rt->branch;
    snap.approval_mode      = execution_mode_name(rt->engine->execution_mode());
    snap.collie_listening   = server_.running();
    snap.collie_phone_active = server_.is_phone_active();
    snap.collie_socket_path = bound_address_;
    if (snap.model_name.empty()) {
        snap.model_name = rt->engine->config().model_name;
    }
    space_mgr_.update_pane_cockpit(rt->pane_id, snap);

    if (snap.decode_tok_s > 0.05f) {
        char tps_buf[64];
        std::snprintf(tps_buf, sizeof(tps_buf), "%.1f tok/s", static_cast<double>(snap.decode_tok_s));
        space_mgr_.mutate_pane(rt->pane_id, [&](PaneSession& ps) {
            ps.title = tps_buf;
        });
    }
}

// ============================================================================
// Per-pane worker loop & turn execution
// ============================================================================

void CollieHeadlessHost::worker_loop(const std::shared_ptr<PaneRuntime>& rt) {
    struct ExitMarker {
        std::shared_ptr<PaneRuntime> r;
        ~ExitMarker() {
            if (r) r->worker_exited.store(true, std::memory_order_release);
        }
    } marker{rt};

    for (;;) {
        QueuedTurn next_turn;
        {
            std::unique_lock<std::mutex> lk(rt->queue_mu);
            rt->queue_cv.wait(lk, [&]() {
                return !rt->queue.empty() ||
                       rt->stop_worker.load(std::memory_order_acquire) ||
                       stopping_.load(std::memory_order_acquire);
            });
            if (rt->stop_worker.load(std::memory_order_acquire) ||
                stopping_.load(std::memory_order_acquire)) {
                break;
            }
            if (rt->queue.empty()) continue;
            next_turn = std::move(rt->queue.front());
            rt->queue.pop_front();
            if (!next_turn.cancel_token) {
                next_turn.cancel_token = std::make_shared<std::atomic<bool>>(false);
            }
            rt->active_cancel = next_turn.cancel_token;
        }
        run_one_turn(rt, next_turn);
        {
            std::lock_guard<std::mutex> lk(rt->queue_mu);
            if (rt->active_cancel == next_turn.cancel_token) {
                rt->active_cancel.reset();
            }
        }
    }
}

void CollieHeadlessHost::run_one_turn(const std::shared_ptr<PaneRuntime>& rt,
                                      const QueuedTurn& turn) {
    const auto cancel_tok = turn.cancel_token
                                ? turn.cancel_token
                                : std::make_shared<std::atomic<bool>>(false);
    auto is_cancelled = [&]() -> bool {
        return cancel_tok->load(std::memory_order_acquire) ||
               rt->stop_worker.load(std::memory_order_acquire) ||
               stopping_.load(std::memory_order_acquire);
    };

    rt->turn_active.store(true, std::memory_order_release);
    struct ActiveGuard {
        std::atomic<bool>& flag;
        ~ActiveGuard() { flag.store(false, std::memory_order_release); }
    } active_guard{rt->turn_active};

    const std::string& pane_id = rt->pane_id;

    // H2: Activate this QueuedTurn's input_id & turn_id on SpaceManager only when the worker starts executing it.
    if (!rt->stop_worker.load(std::memory_order_acquire)) {
        space_mgr_.activate_pane_turn(pane_id, turn.input_id, turn.request_id, turn.turn_id);
    }

    // 1. Persist user turn to SQLite MakoStore using the exact live item_id (H4)
    if (store_.is_open() && !rt->stop_worker.load(std::memory_order_acquire)) {
        storage::TurnRecord utr;
        if (!turn.input_id.empty()) {
            utr.id = turn.input_id;
        }
        utr.session_id = pane_id;
        utr.parent_id  = rt->last_store_turn_id;
        utr.role       = "user";
        utr.content    = turn.text;
        utr.created_ms = storage::MakoStore::now_ms();
        storage::TurnRecord saved;
        if (store_.append_turn(utr, &saved)) {
            rt->last_store_turn_id = saved.id;
        }
    }

    // Streaming & tool state local to this turn
    std::string think_item_id;
    std::string acc_reasoning;
    bool        think_open = false;
    int64_t     last_think_emit_ms = 0;

    std::string reply_item_id;
    std::string last_reply_item_id;
    std::string acc_content;
    bool        reply_open = false;
    int64_t     last_reply_emit_ms = 0;

    std::mutex  tool_map_mu;
    std::map<std::string, std::string> tool_call_to_item;
    std::map<std::string, std::string> tool_item_summary;
    std::set<std::string>              denied_tool_items;
    std::string                        active_tool_item_id;

    auto next_think_id = [&]() {
        return "th-" + runtime_nonce_ + "-" + std::to_string(rt->item_seq.fetch_add(1) + 1);
    };
    auto next_reply_id = [&]() {
        return "turn-" + runtime_nonce_ + "-" + std::to_string(global_item_seq_.fetch_add(1) + 1);
    };
    auto next_tool_id = [&]() {
        return "tool-" + runtime_nonce_ + "-" + std::to_string(rt->item_seq.fetch_add(1) + 1);
    };
    auto next_notice_id = [&]() {
        return "ev-" + runtime_nonce_ + "-" + std::to_string(rt->item_seq.fetch_add(1) + 1);
    };

    auto finalize_thinking_if_open = [&]() {
        if (think_open && !think_item_id.empty() && !rt->stop_worker.load(std::memory_order_acquire)) {
            space_mgr_.upsert_pane_item(pane_id, think_item_id, "thinking", acc_reasoning, /*partial=*/false);
            think_open = false;
        }
    };

    auto finalize_reply_if_open = [&]() {
        if (reply_open && !reply_item_id.empty() && !rt->stop_worker.load(std::memory_order_acquire)) {
            const std::string kind =
                collie_detail::has_markdown_syntax(acc_content) ? "markdown" : "reply";
            space_mgr_.upsert_pane_item(pane_id, reply_item_id, kind, acc_content, /*partial=*/false);
            last_reply_item_id = reply_item_id;
            reply_open = false;
        }
    };

    AgentEngine::TurnCallbacks cb;
    cb.cancel_flag = cancel_tok.get();

    cb.on_reasoning_delta = [&](const std::string& delta) {
        if (delta.empty() || rt->stop_worker.load(std::memory_order_acquire)) return;
        acc_reasoning += delta;
        if (think_item_id.empty()) {
            think_item_id = next_think_id();
        }
        const int64_t now = steady_ms_now();
        if (!think_open || (now - last_think_emit_ms >= 250)) {
            space_mgr_.upsert_pane_item(pane_id, think_item_id, "thinking", acc_reasoning, /*partial=*/true);
            think_open = true;
            last_think_emit_ms = now;
        }
    };

    cb.on_content_delta = [&](const std::string& delta) {
        if (delta.empty() || rt->stop_worker.load(std::memory_order_acquire)) return;
        finalize_thinking_if_open();
        acc_content += delta;
        if (reply_item_id.empty()) {
            reply_item_id = next_reply_id();
            last_reply_item_id = reply_item_id;
        }
        const int64_t now = steady_ms_now();
        if (!reply_open || (now - last_reply_emit_ms >= 250)) {
            const std::string kind =
                collie_detail::has_markdown_syntax(acc_content) ? "markdown" : "reply";
            space_mgr_.upsert_pane_item(pane_id, reply_item_id, kind, acc_content, /*partial=*/true);
            reply_open = true;
            last_reply_emit_ms = now;
        }
    };

    cb.on_tool_start = [&](const ToolCall& tc) {
        if (rt->stop_worker.load(std::memory_order_acquire)) return;
        finalize_thinking_if_open();
        think_item_id.clear();
        acc_reasoning.clear();
        finalize_reply_if_open();
        reply_item_id.clear();
        acc_content.clear();

        const std::string item_id = next_tool_id();
        const std::string summary = summarize_tool_call(tc);
        {
            std::lock_guard<std::mutex> lk(tool_map_mu);
            if (!tc.id.empty()) tool_call_to_item[tc.id] = item_id;
            tool_call_to_item["name:" + tc.name] = item_id;
            tool_item_summary[item_id] = summary;
            active_tool_item_id = item_id;
        }
        space_mgr_.upsert_pane_tool_item(pane_id, item_id, tc.name, summary, "running", "");
    };

    cb.on_tool_done = [&](const ToolResult& tr) {
        if (rt->stop_worker.load(std::memory_order_acquire)) return;
        std::string item_id;
        std::string summary;
        bool was_denied = false;
        {
            std::lock_guard<std::mutex> lk(tool_map_mu);
            auto it = !tr.call_id.empty() ? tool_call_to_item.find(tr.call_id) : tool_call_to_item.end();
            if (it == tool_call_to_item.end()) {
                it = tool_call_to_item.find("name:" + tr.name);
            }
            if (it != tool_call_to_item.end()) {
                item_id = it->second;
            } else {
                item_id = next_tool_id();
            }
            auto sit = tool_item_summary.find(item_id);
            summary = (sit != tool_item_summary.end())
                          ? sit->second
                          : (!tr.command_hint.empty() ? tr.command_hint : tr.name);
            was_denied = (denied_tool_items.find(item_id) != denied_tool_items.end());
            if (active_tool_item_id == item_id) {
                active_tool_item_id.clear();
            }
        }
        if (!was_denied && tr.exit_code == 3 && tr.output.find("Denied") != std::string::npos) {
            was_denied = true;
        }
        const std::string status = was_denied ? "denied" : (tr.exit_code != 0 ? "failed" : "done");
        space_mgr_.upsert_pane_tool_item(pane_id, item_id, tr.name, summary, status, tr.output);
    };

    cb.on_approval_request = [&](const ApprovalRequest& req) -> ApprovalDecision {
        if (is_cancelled()) {
            return ApprovalDecision::Deny;
        }

        // H4: Derive toolCallId from real req.tool_call_id if non-empty,
        // else <runtime_nonce>-<seq>-<tool_name>-<args_hash> so restart/reopen never collides!
        const uint64_t aseq = rt->approval_seq.fetch_add(1) + 1;
        std::string stable_tc_id;
        if (!req.tool_call_id.empty()) {
            stable_tc_id = is_valid_wire_id(req.tool_call_id)
                               ? req.tool_call_id
                               : ("tc-" + Sha256::hash_hex(req.tool_call_id, 24));
        } else {
            const std::string tool_slug = make_space_slug(req.tool_name);
            const std::string args_hash = Sha256::hash_hex(req.arguments_json, 12);
            stable_tc_id = runtime_nonce_ + "-" + std::to_string(aseq) + "-" + tool_slug + "-" + args_hash;
            if (stable_tc_id.size() > 120u) stable_tc_id.resize(120u);
        }
        const std::string ask_id = Sha256::hash_hex(pane_id + "\n" + stable_tc_id, 32);

        std::string cur_tool_item;
        {
            std::lock_guard<std::mutex> lk(tool_map_mu);
            cur_tool_item = active_tool_item_id;
        }

        // H8: Track truncation/cleaning on title, reason, and tool.summary;
        // when cleaned, mark ask.cleaned = true and omit allow-always per WIRE.md §6 & §7.3.
        bool reason_cleaned = false;
        const std::string raw_title = req.tool_name + " wants to run";
        const std::string clean_title = collie_detail::utf8_truncate(
            collie_detail::sanitize_singleline(raw_title), 256, true);
        const std::string formatted_reason = format_approval_reason(req, reason_cleaned);
        const std::string trunc_reason = collie_detail::utf8_truncate(formatted_reason, 2048, true);
        const std::string raw_summary = !req.target.empty() ? req.target : req.arguments_json;
        const std::string clean_summary = collie_detail::utf8_truncate(
            collie_detail::sanitize_multiline(raw_summary), 1024, true);

        const bool ask_cleaned = reason_cleaned ||
                                 (clean_title != raw_title) ||
                                 (trunc_reason != formatted_reason) ||
                                 (clean_summary != raw_summary);

        PaneAsk ask;
        ask.id           = ask_id;
        ask.revision     = 1;
        ask.kind         = "permission";
        ask.tool_call_id = stable_tc_id;
        ask.item_id      = cur_tool_item.empty() ? ("item-" + ask_id) : cur_tool_item;
        ask.title        = clean_title;
        ask.body         = trunc_reason;
        ask.tool_name    = req.tool_name;
        ask.tool_summary = clean_summary;
        ask.cleaned      = ask_cleaned;
        if (ask_cleaned) {
            ask.structured_options = {
                {"allow", "Allow", "allow"},
                {"deny", "Deny", "deny"},
            };
        } else {
            ask.structured_options = {
                {"allow", "Allow", "allow"},
                {"allow_always", "Always allow", "allow-always"},
                {"deny", "Deny", "deny"},
            };
        }
        ask.push_title   = "MAKO · " + req.tool_name;
        ask.push_line    = ask.title;
        const int timeout_sec = std::max(1, opts_.approval_timeout_sec);
        ask.expires_at_ms = spaces_now_ms() + static_cast<int64_t>(timeout_sec) * 1000LL;

        // Register waiter BEFORE publishing the Ask so a fast phone reply can never race past us.
        {
            std::lock_guard<std::mutex> lk(rt->approval_mu);
            rt->pending_ask_id    = ask_id;
            rt->approval_pending  = true;
            rt->approval_resolved = false;
            rt->approval_decision = ApprovalDecision::Deny;
        }

        const std::string published_id = space_mgr_.open_pane_ask_structured(pane_id, std::move(ask));
        if (published_id.empty()) {
            std::lock_guard<std::mutex> lk(rt->approval_mu);
            rt->approval_pending = false;
            rt->pending_ask_id.clear();
            return ApprovalDecision::Deny;
        }

        ApprovalDecision dec = ApprovalDecision::Deny;
        bool timed_out = false;
        {
            std::unique_lock<std::mutex> lk(rt->approval_mu);
            const bool woken = rt->approval_cv.wait_for(
                lk,
                std::chrono::seconds(timeout_sec),
                [&]() {
                    return rt->approval_resolved || is_cancelled();
                });
            if (!woken) {
                timed_out = true;
            }
            if (rt->approval_resolved && !is_cancelled()) {
                dec = rt->approval_decision;
            } else {
                dec = ApprovalDecision::Deny;
            }
            rt->approval_pending = false;
            rt->pending_ask_id.clear();
        }

        if (!rt->stop_worker.load(std::memory_order_acquire)) {
            if (timed_out) {
                space_mgr_.expire_overdue_asks();
                (void)space_mgr_.answer_pane_ask(pane_id, published_id, "Timeout");
            } else if (is_cancelled()) {
                (void)space_mgr_.answer_pane_ask(pane_id, published_id, "Cancelled");
            }
        }

        if (dec == ApprovalDecision::Deny && !cur_tool_item.empty()) {
            std::lock_guard<std::mutex> lk(tool_map_mu);
            denied_tool_items.insert(cur_tool_item);
        }
        return dec;
    };

    cb.on_log = [&](const std::string& line) {
        if (line.starts_with("[supervisor][mid-turn]") && !rt->stop_worker.load(std::memory_order_acquire)) {
            space_mgr_.upsert_pane_item(pane_id, next_notice_id(), "notice", line, /*partial=*/false);
        }
    };

    cb.on_cockpit_update = [&](const CockpitSnapshot& snap) {
        if (!rt->stop_worker.load(std::memory_order_acquire)) {
            enrich_and_push_cockpit(rt, snap);
        }
    };

    // 2. Run AgentEngine turn (serialized per pane)
    AgentEngine::TurnResult res;
    {
        std::lock_guard<std::mutex> elk(rt->engine_mu);
        const bool preview_edits = (rt->engine->execution_mode() == AgentExecutionMode::Plan);
        res = rt->engine->run_turn(turn.text, cb, /*max_tool_rounds=*/-1, preview_edits);
        if (!rt->stop_worker.load(std::memory_order_acquire)) {
            enrich_and_push_cockpit(rt, res.cockpit);
        }
    }

    if (rt->stop_worker.load(std::memory_order_acquire)) {
        return;
    }

    // 3. Finalize streaming items (no item left partial: true before leaving working!)
    finalize_thinking_if_open();
    if (reply_open || !acc_content.empty()) {
        if (reply_item_id.empty()) {
            reply_item_id = next_reply_id();
        }
        const std::string kind =
            collie_detail::has_markdown_syntax(acc_content) ? "markdown" : "reply";
        space_mgr_.upsert_pane_item(pane_id, reply_item_id, kind, acc_content, /*partial=*/false);
        last_reply_item_id = reply_item_id;
        reply_open = false;
    } else if (res.ok && !res.assistant_text.empty()) {
        const std::string rid = next_reply_id();
        const std::string kind =
            collie_detail::has_markdown_syntax(res.assistant_text) ? "markdown" : "reply";
        space_mgr_.upsert_pane_item(pane_id, rid, kind, res.assistant_text, /*partial=*/false);
        last_reply_item_id = rid;
    } else if (!res.ok && !is_cancelled()) {
        const std::string nid = next_notice_id();
        space_mgr_.upsert_pane_item(pane_id, nid, "notice", "[error] " + res.error, /*partial=*/false);
    }

    // A mid-turn fallback was already published live by on_log.
    if (!res.supervisor_alert.empty() && !res.supervisor_alert.starts_with("[supervisor][mid-turn]")) {
        space_mgr_.upsert_pane_item(pane_id, next_notice_id(), "notice", res.supervisor_alert, /*partial=*/false);
    }

    // 4. Persist assistant turn to SQLite MakoStore using the exact live reply item_id (H4)
    const std::string persisted_assistant =
        !res.full_assistant_text.empty() ? res.full_assistant_text
        : (!res.assistant_text.empty() ? res.assistant_text : acc_content);
    if (store_.is_open() && !persisted_assistant.empty()) {
        storage::TurnRecord atr;
        if (!last_reply_item_id.empty()) {
            atr.id = last_reply_item_id;
        }
        atr.session_id = pane_id;
        atr.parent_id  = rt->last_store_turn_id;
        atr.role       = "assistant";
        atr.content    = persisted_assistant;
        atr.created_ms = storage::MakoStore::now_ms();
        storage::TurnRecord saved;
        if (store_.append_turn(atr, &saved)) {
            rt->last_store_turn_id = saved.id;
        }
    }

    // 5. H2: Emit settled for THIS turn's explicit input_id; stay Working if more turns are queued!
    bool has_more_queued = false;
    {
        std::lock_guard<std::mutex> qlk(rt->queue_mu);
        has_more_queued = !rt->queue.empty();
    }
    const bool cancelled = cancel_tok->load(std::memory_order_acquire);
    space_mgr_.emit_pane_settled(pane_id,
                                 res.ok ? "answered" : "unanswered",
                                 res.ok ? "" : (cancelled ? "aborted" : "error"),
                                 /*transition_to_idle=*/!has_more_queued,
                                 turn.input_id,
                                 turn.request_id);
}

// ============================================================================
// Belt actions, Starters, Close, SQLite History & Reopen
// ============================================================================

bool CollieHeadlessHost::handle_remote_action(const std::string& pane_id,
                                              const std::string& action_id,
                                              std::string& note) {
    auto rt = find_pane_runtime(pane_id);
    if (!rt || !rt->engine) {
        note = "pane has no active engine";
        return false;
    }

    static constexpr const char* kBusyMsg = "Pane ocupado — aguarde o turno terminar";

    if (action_id == "handoff") {
        std::unique_lock<std::mutex> lk(rt->engine_mu, std::try_to_lock);
        if (!lk.owns_lock()) {
            note = kBusyMsg;
            return false;
        }
        auto pkt = rt->engine->trigger_handoff();
        enrich_and_push_cockpit(rt, rt->engine->cockpit().snapshot());
        note = "Handoff #" + std::to_string(pkt.seq) + " (" +
               std::to_string(pkt.prev_ctx_tokens) + " -> " +
               std::to_string(pkt.new_ctx_tokens) + " tok)";
        return true;
    }
    if (action_id == "checkpoint") {
        std::unique_lock<std::mutex> lk(rt->engine_mu, std::try_to_lock);
        if (!lk.owns_lock()) {
            note = kBusyMsg;
            return false;
        }
        auto ck = rt->engine->create_checkpoint("collie-mobile");
        note = "Checkpoint #" + std::to_string(ck.id);
        return true;
    }
    if (action_id == "repo_map") {
        auto rm = build_compact_repo_map(rt->workspace_dir, 40, 2800);
        note = "## Repo Map (" + std::to_string(rm.files_scanned) + " files, " +
               std::to_string(rm.symbols_extracted) + " symbols, ~" +
               std::to_string(rm.est_tokens) + " tok)\n```\n" + rm.text + "```";
        return true;
    }
    if (action_id == "switch_profile") {
        std::unique_lock<std::mutex> lk(rt->engine_mu, std::try_to_lock);
        if (!lk.owns_lock()) {
            note = kBusyMsg;
            return false;
        }
        std::string cur_prof = rt->profile_id;
        if (cur_prof.empty()) {
            cur_prof = rt->engine->cockpit().snapshot().active_profile_id;
        }
        std::string next_id = profile_mgr_->cycle_profile_id(cur_prof);
        const AccountProfile* np = profile_mgr_->get(next_id);
        if (!np) {
            note = "No alternate profile configured";
            return false;
        }
        HarnessConfig updated = ProfileManager::apply_profile_to_config(rt->engine->config(), *np);
        updated.workspace_dir = rt->workspace_dir;
        rt->engine->config() = updated;
        if (!opts_.provider_factory && !opts_.mock_mode) {
            rt->engine->set_provider(create_provider_for_profile(*np));
        }
        rt->engine->apply_model_token_budget();
        const BillingMode bm =
            (np->kind == ProfileKind::WarpGrid || np->kind == ProfileKind::Mock)
                ? BillingMode::LocalFree
                : BillingMode::PayPerTokenApi;
        rt->engine->cockpit().set_profile_info(
            np->id,
            np->label.empty() ? np->id : np->label,
            bm,
            "",
            profile_kind_name(np->kind),
            rt->engine->config().model_name);
        rt->profile_id = np->id;
        space_mgr_.mutate_pane(pane_id, [&](PaneSession& ps) {
            ps.model_name = rt->engine->config().model_name;
        });
        enrich_and_push_cockpit(rt, rt->engine->cockpit().snapshot());
        note = "Profile -> " + (np->label.empty() ? np->id : np->label) +
               " (" + rt->engine->config().model_name + ")";
        return true;
    }
    if (action_id == "cycle_mode") {
        // H7: Refuse cycle_mode over HTTP/TLS; on Unix keep PLAN <-> MANUAL unless --auto-approve was passed!
        const bool is_unix = opts_.http_bind.empty() &&
                             (!base_space_adapter_.transport_is_unix ||
                              base_space_adapter_.transport_is_unix->load(std::memory_order_acquire));
        if (!is_unix) {
            note = "cycle_mode bloqueado sobre HTTP/TLS";
            return false;
        }
        std::unique_lock<std::mutex> lk(rt->engine_mu, std::try_to_lock);
        if (!lk.owns_lock()) {
            note = kBusyMsg;
            return false;
        }
        const auto cur_m = rt->engine->execution_mode();
        AgentExecutionMode next_m = AgentExecutionMode::Manual;
        if (opts_.auto_approve) {
            next_m = static_cast<AgentExecutionMode>((static_cast<int>(cur_m) + 1) % 3);
        } else {
            next_m = (cur_m == AgentExecutionMode::Plan) ? AgentExecutionMode::Manual
                                                         : AgentExecutionMode::Plan;
        }
        rt->engine->set_execution_mode(next_m);
        enrich_and_push_cockpit(rt, rt->engine->cockpit().snapshot());
        note = std::string("Mode -> ") + execution_mode_name(next_m);
        return true;
    }
    if (action_id == "warpgrid_status") {
        std::unique_lock<std::mutex> lk(rt->engine_mu, std::try_to_lock);
        if (!lk.owns_lock()) {
            note = kBusyMsg;
            return false;
        }
        if (is_loopback_endpoint(rt->engine->config().endpoint) && !opts_.mock_mode) {
            rt->engine->poll_warpgrid_status(false);
        }
        auto snap = rt->engine->cockpit().snapshot();
        enrich_and_push_cockpit(rt, snap);
        const float kv_pct =
            (snap.kv_usage_pct > 0.0f)
                ? snap.kv_usage_pct
                : ((snap.kv_blocks_total > 0)
                       ? (100.0f * static_cast<float>(snap.kv_blocks_used) /
                          static_cast<float>(snap.kv_blocks_total))
                       : 0.0f);
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "WarpGrid %s \xC2\xB7 %.1f tok/s \xC2\xB7 VRAM %llu MiB \xC2\xB7 KV %.1f%% (%u/%u) \xC2\xB7 %s",
                      snap.warpgrid_connected ? "ONLINE" : "OFFLINE",
                      static_cast<double>(snap.decode_tok_s),
                      static_cast<unsigned long long>(snap.vram_used_mib),
                      static_cast<double>(kv_pct),
                      snap.kv_blocks_used,
                      snap.kv_blocks_total,
                      rt->engine->config().endpoint.c_str());
        note = buf;
        return true;
    }

    note = "unsupported action: " + action_id;
    return false;
}

bool CollieHeadlessHost::handle_starter(const std::string& starter_id,
                                        Json& out,
                                        int& err_status,
                                        Json& err_body) {
    std::lock_guard<std::mutex> llk(lifecycle_mu_);
    std::string space_id = starter_id;
    if (space_id.rfind("new-", 0) == 0 || space_id.rfind("new:", 0) == 0) {
        space_id = space_id.substr(4);
    }
    Space sp;
    if (!space_mgr_.get_space(space_id, sp)) {
        err_status = 404;
        err_body = Json::object();
        err_body["code"] = "no-such-starter";
        return false;
    }

    const uint64_t seq = starter_seq_.fetch_add(1);
    const std::string slug  = make_space_slug(sp.name);
    const std::string hash8 = canonical_path_hash8(sp.repo_path);
    const std::string pane_id = "mako-" + slug + "-" + hash8 + "-" +
                                std::to_string(seq) + "-" + runtime_nonce_;
    const std::string prof_id =
        (space_profile_by_id_.count(sp.id) ? space_profile_by_id_[sp.id] : opts_.base_cfg.default_profile_id);

    auto rt = create_pane_runtime(sp.id, pane_id, sp.repo_path, prof_id, sp.branch,
                                  /*restore_from_store=*/false,
                                  /*replay_events_to_space=*/false);
    if (!rt) {
        err_status = 422;
        err_body = Json::object();
        err_body["code"]    = "starter-failed";
        err_body["message"] = "failed to spawn pane engine";
        return false;
    }

    out = Json::object();
    out["paneId"] = rt->pane_id;
    return true;
}

bool CollieHeadlessHost::handle_close(const std::string& kind,
                                      const std::string& target_id,
                                      int& err_status,
                                      Json& err_body) {
    // M2 + M8: Serialize lifecycle, remove from SpaceManager immediately, then retire runtime(s)
    // asynchronously without blocking POST /close on in-flight turns!
    std::lock_guard<std::mutex> llk(lifecycle_mu_);
    std::vector<std::string> affected_panes;
    if (kind == "pane") {
        affected_panes.push_back(target_id);
    } else if (kind == "tab" || kind == "workspace") {
        auto spaces = space_mgr_.snapshot_spaces();
        for (const auto& sp : spaces) {
            const bool match = (kind == "workspace" && sp.id == target_id) ||
                               (kind == "tab" && (sp.id + "-main") == target_id);
            if (!match) continue;
            for (const auto& p : sp.panes) {
                affected_panes.push_back(p.id);
            }
        }
    }

    const bool ok = base_space_adapter_.on_close(kind, target_id, err_status, err_body);
    if (ok) {
        for (const auto& pid : affected_panes) {
            retire_pane_runtime_async(pid);
        }
    }
    return ok;
}

bool CollieHeadlessHost::handle_list_conversations(const std::string& after_cursor,
                                                   uint32_t limit,
                                                   Json& out,
                                                   int& err_status,
                                                   Json& err_body) {
    size_t offset = 0;
    if (!parse_offset_cursor(after_cursor, offset)) {
        err_status = 400;
        err_body = Json::object();
        err_body["code"] = "bad-cursor";
        return false;
    }

    struct RowRec {
        int64_t sort_ms = 0;
        Json    row;
    };
    std::vector<RowRec> rows;
    std::set<std::string> seen_ids;

    auto spaces = space_mgr_.snapshot_spaces();
    const std::string default_ws_id = spaces.empty() ? "sp-default" : spaces.front().id;

    // 1. Live open panes from SpaceManager
    for (const auto& sp : spaces) {
        const std::string clean_sp = collie_detail::sanitize_singleline(sp.name);
        for (const auto& p : sp.panes) {
            const std::string cid = p.session_id.empty() ? p.id : p.session_id;
            seen_ids.insert(cid);
            seen_ids.insert(p.id);

            size_t item_count = 0;
            for (const auto& ev : p.events) {
                if (ev.kind == "user" || ev.kind == "reply" || ev.kind == "markdown" ||
                    ev.kind == "thinking" || ev.kind == "notice" || ev.kind == "code" ||
                    ev.kind == "link" || ev.kind == "tool") {
                    ++item_count;
                }
            }

            Json r = Json::object();
            r["id"]          = cid;
            r["title"]       = collie_detail::utf8_truncate(
                clean_sp.empty() ? p.name : (clean_sp + " / " + p.name), 256, true);
            r["workspaceId"] = sp.id;
            r["tabId"]       = sp.id + "-main";
            r["startedAt"]   = format_iso8601_utc(p.created_at_ms > 0 ? p.created_at_ms : p.last_active_ms);
            r["state"]       = "open";
            r["items"]       = static_cast<uint64_t>(item_count);
            if (!p.model_name.empty()) {
                r["subtitle"] = collie_detail::utf8_truncate_chars(
                    collie_detail::sanitize_singleline(p.model_name), 120, true);
            }
            int64_t sort_key = p.last_active_ms > 0 ? p.last_active_ms : p.created_at_ms;
            rows.push_back({sort_key, std::move(r)});
        }
    }

    // 2. Closed in-memory conversations from SpaceManager
    auto closed = space_mgr_.snapshot_closed_conversations();
    for (const auto& cc : closed) {
        const std::string cid = cc.pane.session_id.empty() ? cc.pane.id : cc.pane.session_id;
        if (!seen_ids.insert(cid).second) continue;
        seen_ids.insert(cc.pane.id);

        size_t item_count = 0;
        for (const auto& ev : cc.pane.events) {
            if (ev.kind == "user" || ev.kind == "reply" || ev.kind == "markdown" ||
                ev.kind == "thinking" || ev.kind == "notice" || ev.kind == "code" ||
                ev.kind == "link" || ev.kind == "tool") {
                ++item_count;
            }
        }

        Json r = Json::object();
        r["id"]          = cid;
        r["title"]       = collie_detail::utf8_truncate(
            collie_detail::sanitize_singleline(cc.space_name.empty() ? cc.pane.name
                                                                     : (cc.space_name + " / " + cc.pane.name)),
            256, true);
        r["workspaceId"] = cc.space_id;
        r["tabId"]       = cc.tab_id;
        r["startedAt"]   = format_iso8601_utc(cc.pane.created_at_ms > 0 ? cc.pane.created_at_ms : cc.ended_at_ms);
        r["endedAt"]     = format_iso8601_utc(cc.ended_at_ms);
        r["state"]       = "closed";
        r["items"]       = static_cast<uint64_t>(item_count);
        int64_t sort_key = cc.ended_at_ms > 0 ? cc.ended_at_ms : cc.pane.last_active_ms;
        rows.push_back({sort_key, std::move(r)});
    }

    // 3. M6: Persistent SQLite sessions from MakoStore (paginated dynamically without hardcoded 500 cap)
    bool db_has_more = false;
    if (store_.is_open()) {
        const size_t need = offset + static_cast<size_t>(limit) + seen_ids.size() + 1u;
        const int fetch_lim = static_cast<int>(std::min<size_t>(need, static_cast<size_t>(INT_MAX - 1)));
        auto db_sessions = store_.list_sessions(fetch_lim, 0);
        if (static_cast<int>(db_sessions.size()) == fetch_lim) {
            db_has_more = true;
        }
        for (const auto& s : db_sessions) {
            if (s.session_id.empty() || !is_valid_wire_id(s.session_id)) continue;
            if (!seen_ids.insert(s.session_id).second) continue;

            std::string ws_id = default_ws_id;
            bool matched_ws = false;
            for (const auto& sp : spaces) {
                const std::string canon_pfx = make_canonical_pane_id(sp.name, sp.repo_path);
                if (s.session_id == canon_pfx || s.session_id.rfind(canon_pfx + "-", 0) == 0) {
                    ws_id = sp.id;
                    matched_ws = true;
                    break;
                }
            }
            if (!matched_ws) {
                for (const auto& sp : spaces) {
                    const std::string pfx = "mako-" + make_space_slug(sp.name);
                    if (s.session_id == pfx || s.session_id.rfind(pfx + "-", 0) == 0) {
                        ws_id = sp.id;
                        break;
                    }
                }
            }

            std::string title = collie_detail::utf8_truncate(
                collie_detail::sanitize_singleline(s.first_user_prompt), 120, true);
            if (title.empty()) title = s.session_id;

            Json r = Json::object();
            r["id"]          = s.session_id;
            r["title"]       = std::move(title);
            r["subtitle"]    = "MAKO SQLite (" + std::to_string(s.turn_count) + " turns)";
            r["workspaceId"] = ws_id;
            r["tabId"]       = ws_id + "-main";
            r["startedAt"]   = format_iso8601_utc(s.started_ms);
            r["endedAt"]     = format_iso8601_utc(s.last_ms);
            r["state"]       = "closed";
            r["items"]       = static_cast<uint64_t>(std::max<int64_t>(0, s.turn_count));

            rows.push_back({s.last_ms, std::move(r)});
        }
    }

    std::stable_sort(rows.begin(), rows.end(),
                     [](const RowRec& a, const RowRec& b) { return a.sort_ms > b.sort_ms; });

    if (offset > rows.size()) {
        err_status = 400;
        err_body = Json::object();
        err_body["code"] = "bad-cursor";
        return false;
    }

    const size_t end = std::min(rows.size(), offset + static_cast<size_t>(limit));
    Json items = Json::array();
    for (size_t i = offset; i < end; ++i) {
        items.push(std::move(rows[i].row));
    }

    out = Json::object();
    out["items"] = std::move(items);
    if (end < rows.size() || db_has_more) {
        out["next"] = "c:" + std::to_string(end);
    }
    return true;
}

bool CollieHeadlessHost::handle_get_conversation_items(const std::string& conv_id,
                                                       const std::string& after_cursor,
                                                       uint32_t limit,
                                                       Json& out,
                                                       int& err_status,
                                                       Json& err_body) {
    // Prefer live/in-memory SpaceManager items when present (has rich tool/thinking/streaming items)
    int tmp_status = 0;
    Json tmp_err;
    if (base_space_adapter_.get_conversation_items(conv_id, after_cursor, limit, out, tmp_status, tmp_err)) {
        return true;
    }
    if (tmp_status == 400) {
        err_status = tmp_status;
        err_body   = std::move(tmp_err);
        return false;
    }

    // M6: Fall back to SQLite MakoStore turns using direct LIMIT (limit + 1) OFFSET offset pagination
    size_t offset = 0;
    if (!parse_offset_cursor(after_cursor, offset)) {
        err_status = 400;
        err_body = Json::object();
        err_body["code"] = "bad-cursor";
        return false;
    }

    if (!store_.is_open() || offset > static_cast<size_t>(INT_MAX)) {
        err_status = store_.is_open() ? 400 : 404;
        err_body = Json::object();
        err_body["code"] = store_.is_open() ? "bad-cursor" : "no-such-conversation";
        return false;
    }

    const int req_lim = static_cast<int>(std::max<uint32_t>(1u, std::min<uint32_t>(limit, 1000u)));
    auto turns = store_.read_session_turns(conv_id, req_lim + 1, static_cast<int>(offset));
    if (turns.empty()) {
        if (offset == 0 || store_.read_session_turns(conv_id, 1, 0).empty()) {
            err_status = 404;
            err_body = Json::object();
            err_body["code"] = "no-such-conversation";
            return false;
        }
        if (store_.read_session_turns(conv_id, 1, static_cast<int>(offset - 1)).empty()) {
            err_status = 400;
            err_body = Json::object();
            err_body["code"] = "bad-cursor";
            return false;
        }
        out = Json::object();
        out["items"] = Json::array();
        out["more"]  = false;
        return true;
    }

    static constexpr size_t kMaxHistoryBytes = 7u * 1024u * 1024u + 512u * 1024u;
    Json items = Json::array();
    size_t taken = 0;
    size_t approx_bytes = 64u;
    while (taken < turns.size() && taken < static_cast<size_t>(req_lim)) {
        Json item = build_item_from_turn(turns[taken], offset + taken);
        const size_t sz = item.dump().size() + 2u;
        if (taken > 0 && approx_bytes + sz > kMaxHistoryBytes) break;
        approx_bytes += sz;
        items.push(std::move(item));
        ++taken;
    }

    const bool more = (taken < turns.size());
    out = Json::object();
    out["items"] = std::move(items);
    out["more"]  = more;
    if (more) {
        out["next"] = "c:" + std::to_string(offset + taken);
    }
    return true;
}

bool CollieHeadlessHost::handle_reopen(const std::string& conv_id,
                                       int& err_status,
                                       Json& err_body) {
    // M2: Serialize pane lifecycle so concurrent reopens cannot overwrite a live PaneRuntime!
    std::lock_guard<std::mutex> llk(lifecycle_mu_);

    // 1. Check SpaceManager (already open or in-memory closed conversation)
    auto st = space_mgr_.reopen_conversation(conv_id);
    if (st == ReopenStatus::AlreadyOpen) {
        return true;
    }
    if (st == ReopenStatus::Ok) {
        // Ensure a live PaneRuntime + AgentEngine exists for the reopened pane
        auto spaces = space_mgr_.snapshot_spaces();
        for (const auto& sp : spaces) {
            for (const auto& p : sp.panes) {
                if (p.id == conv_id || p.session_id == conv_id) {
                    if (!find_pane_runtime(p.id)) {
                        const std::string prof_id =
                            space_profile_by_id_.count(sp.id) ? space_profile_by_id_[sp.id] : "";
                        (void)create_pane_runtime(sp.id, p.id, sp.repo_path, prof_id, sp.branch,
                                                  /*restore_from_store=*/true,
                                                  /*replay_events_to_space=*/false);
                    }
                    return true;
                }
            }
        }
        return true;
    }

    // 2. Reopen persisted SQLite session into a live pane + AgentEngine
    if (store_.is_open()) {
        auto probe = store_.read_session_turns(conv_id, 1, 0);
        if (!probe.empty()) {
            auto spaces = space_mgr_.snapshot_spaces();
            if (spaces.empty()) {
                err_status = 404;
                err_body = Json::object();
                err_body["code"] = "no-such-target";
                return false;
            }
            const Space* target_sp = &spaces.front();
            bool matched_ws = false;
            for (const auto& sp : spaces) {
                const std::string canon_pfx = make_canonical_pane_id(sp.name, sp.repo_path);
                if (conv_id == canon_pfx || conv_id.rfind(canon_pfx + "-", 0) == 0) {
                    target_sp = &sp;
                    matched_ws = true;
                    break;
                }
            }
            if (!matched_ws) {
                for (const auto& sp : spaces) {
                    const std::string pfx = "mako-" + make_space_slug(sp.name);
                    if (conv_id == pfx || conv_id.rfind(pfx + "-", 0) == 0) {
                        target_sp = &sp;
                        break;
                    }
                }
            }

            const std::string prof_id =
                space_profile_by_id_.count(target_sp->id) ? space_profile_by_id_[target_sp->id] : "";
            auto rt = create_pane_runtime(target_sp->id, conv_id, target_sp->repo_path, prof_id, target_sp->branch,
                                          /*restore_from_store=*/true,
                                          /*replay_events_to_space=*/true);
            if (!rt) {
                err_status = 500;
                err_body = Json::object();
                err_body["code"] = "internal";
                return false;
            }
            return true;
        }
    }

    err_status = 404;
    err_body = Json::object();
    err_body["code"] = "no-such-target";
    return false;
}

// ============================================================================
// CLI subcommand: `mako collie-serve [options]`
// ============================================================================

namespace cli {

namespace {

void print_collie_serve_help() {
    std::printf(
        "Usage: mako collie-serve [options]\n\n"
        "Run MAKO completely headless as an always-on Collie durable-wire v1 server.\n\n"
        "Options:\n"
        "  --workspace <dir>           Primary workspace directory (default: .)\n"
        "  --space <dir>[:<profile>]   Add another workspace Space (repeatable)\n"
        "  --profile <id>              Select active profile\n"
        "  --config <path>             Load warp-harness.toml\n"
        "  --endpoint <url>            WarpGrid / OpenAI-compatible base URL\n"
        "  --api-key <key>             Explicit API key override\n"
        "  --model <name>              Model name\n"
        "  --collie-socket <path>      AF_UNIX socket path (default: $COLLIE_DURABLE_SOCKET or XDG runtime)\n"
        "  --collie-http <host:port>   Loopback HTTP bind (requires --collie-token)\n"
        "  --collie-token <secret>     Bearer token for --collie-http\n"
        "  --db <path>                 SQLite MakoStore path (default: $XDG_STATE_HOME/mako/mako.db)\n"
        "  --trace <jsonl_path>        Write one JSONL span per LLM request (the directory must exist)\n"
        "  --host-name <name>          Collie host display name (default: mako)\n"
        "  --auto-approve, --yolo      Auto-approve workspace edits & safe shell commands\n"
        "  --safe-mode                 Require explicit mobile approval for mutating tools\n"
        "  --mock                      Use offline MockProvider\n"
        "  -h, --help                  Show this help\n");
}

} // namespace

int run_collie_serve_subcommand(const CliOptions& opts,
                                const HarnessConfig& base_cfg,
                                ProfileManager& profile_mgr) {
    for (const auto& a : opts.subargs) {
        if (a == "-h" || a == "--help") {
            print_collie_serve_help();
            return 0;
        }
        std::fprintf(stderr, "[mako-collie] unknown option: %s (try 'mako collie-serve --help')\n", a.c_str());
        return 1;
    }

    CollieServeOptions sopts;
    sopts.host_name    = opts.collie_host_name.empty() ? "mako" : opts.collie_host_name;
    sopts.socket_path  = !opts.collie_socket.empty() ? opts.collie_socket : base_cfg.collie_socket_path;
    sopts.http_bind    = !opts.collie_http.empty() ? opts.collie_http : base_cfg.collie_http_bind;
    sopts.bearer_token = !opts.collie_token.empty() ? opts.collie_token : base_cfg.collie_bearer_token;
    sopts.db_path      = opts.db_path;
    sopts.trace_path   = opts.trace_path;
    if (!sopts.trace_path.empty()) {
        std::string trace_err;
        if (!JsonlTraceExporter().enable_checked(sopts.trace_path, trace_err)) {
            std::fprintf(stderr, "[mako-collie] --trace: %s\n", trace_err.c_str());
            return 1;
        }
    }
    sopts.base_cfg     = base_cfg;
    sopts.auto_approve = opts.auto_approve;
    sopts.safe_mode    = opts.safe_mode;
    sopts.mock_mode    = opts.mock_mode || (base_cfg.provider == "mock");
    sopts.profile_mgr  = &profile_mgr;

    // Build ordered workspace specs (mirrors main.cpp)
    if (!opts.workspace_explicit && opts.extra_spaces.empty() && !base_cfg.space_bindings.empty()) {
        for (const auto& sb : base_cfg.space_bindings) {
            std::string p = expand_user_path(sb.path.empty() ? "." : sb.path);
            sopts.workspaces.push_back({sb.name.empty() ? space_display_name(p) : sb.name, p, sb.profile_id});
        }
    } else {
        std::string wpath = expand_user_path(base_cfg.workspace_dir);
        sopts.workspaces.push_back({space_display_name(wpath), wpath, opts.profile_arg});
        for (const auto& raw : opts.extra_spaces) {
            if (raw.empty()) continue;
            auto [dir, pid] = parse_space_spec(raw);
            std::string expanded = expand_user_path(dir);
            sopts.workspaces.push_back({space_display_name(expanded), expanded, pid});
        }
    }

    CollieHeadlessHost host(std::move(sopts));
    std::string err;
    if (!host.start(err)) {
        std::fprintf(stderr, "[mako-collie] failed to start: %s\n", err.c_str());
        return 1;
    }

    std::fprintf(stdout, "%s\n", host.startup_summary().c_str());
    std::fflush(stdout);

#if !defined(_WIN32)
    std::signal(SIGPIPE, SIG_IGN);

    int sig_pipe[2] = {-1, -1};
    if (::pipe(sig_pipe) == 0) {
        (void)::fcntl(sig_pipe[0], F_SETFL, O_NONBLOCK);
        (void)::fcntl(sig_pipe[1], F_SETFL, O_NONBLOCK);
        (void)::fcntl(sig_pipe[0], F_SETFD, FD_CLOEXEC);
        (void)::fcntl(sig_pipe[1], F_SETFD, FD_CLOEXEC);
        g_signal_pipe_write_fd = sig_pipe[1];
    }
    g_signal_received = 0;

    struct sigaction sa{};
    sa.sa_handler = collie_serve_signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    struct sigaction old_int{}, old_term{};
    ::sigaction(SIGINT, &sa, &old_int);
    ::sigaction(SIGTERM, &sa, &old_term);

    while (g_signal_received == 0 && host.running()) {
        if (sig_pipe[0] >= 0) {
            struct pollfd pfd{};
            pfd.fd     = sig_pipe[0];
            pfd.events = POLLIN;
            int rc = ::poll(&pfd, 1, 500);
            if (rc > 0 && (pfd.revents & POLLIN)) {
                char buf[32];
                while (::read(sig_pipe[0], buf, sizeof(buf)) > 0) {}
            }
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }

    ::sigaction(SIGINT, &old_int, nullptr);
    ::sigaction(SIGTERM, &old_term, nullptr);
    g_signal_pipe_write_fd = -1;
    if (sig_pipe[0] >= 0) ::close(sig_pipe[0]);
    if (sig_pipe[1] >= 0) ::close(sig_pipe[1]);
#else
    while (host.running()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
#endif

    host.stop();
    std::fprintf(stdout, "[mako-collie] shutdown complete\n");
    std::fflush(stdout);
    return 0;
}

} // namespace cli
} // namespace wh
