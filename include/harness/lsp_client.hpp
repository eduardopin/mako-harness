#pragma once
// MAKO Harness v4 — Sprint P2: Lightweight On-Demand LSP Stdio Client & Manager
//
// Pure C++20, zero external dependencies, zero embedded grammars, zero TTY/UI dependencies.
// Speaks strict LSP JSON-RPC 2.0 (`Content-Length: <bytes>\r\n\r\n<json>` framing) to
// already-installed system LSP servers (`clangd`, `pyright-langserver`, `pylsp`,
// `typescript-language-server`, `rust-analyzer`, `gopls`) and custom registered servers.
//
// Hardening guarantees (reused from Sprint P1 MCP runtime):
//   - pipe2(O_CLOEXEC) + O_NONBLOCK + unified poll(POLLOUT|POLLIN) deadline
//   - 4 MiB bounded frame cap against OOM
//   - Scrubbed child environment (never forwards LD_PRELOAD / LD_LIBRARY_PATH / DYLD_*)
//   - Trusted binary resolution (rejects PATH hijacking / world-writable / foreign-owned dirs)
//   - Deadlock-free stop() with polite shutdown+exit attempt followed by -pgid SIGTERM/SIGKILL + reap

#include "json.hpp"

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <sys/types.h>
#include <vector>

namespace wh {

struct LspServerConfig {
    std::string              language_id;
    std::string              binary;
    std::vector<std::string> args;
    std::vector<std::string> extensions;
};

struct LspDiagnostic {
    std::string rel_path;
    int         line     = 0; // 1-based
    int         col      = 0; // 1-based
    int         severity = 1; // 1=Error, 2=Warning, 3=Info, 4=Hint
    std::string source;
    std::string message;
};

struct LspLocation {
    std::string rel_path;
    int         line = 0; // 1-based
    int         col  = 0; // 1-based
};

struct LspSymbol {
    std::string name;
    std::string kind;
    std::string rel_path;
    int         line = 0; // 1-based
    int         col  = 0; // 1-based
};

struct LspServerStatus {
    std::string language_id;
    std::string binary;
    std::string resolved_path;
    bool        installed = false;
    bool        running   = false;
    pid_t       pid       = -1;
};

// Resolves an LSP server binary safely without PATH hijacking:
// scans ONLY a fixed allowlist of trusted directories (/usr/bin, /bin, /usr/local/bin,
// /opt/homebrew/bin, and user-owned non-group/world-writable $HOME/.cargo/bin,
// $HOME/.local/bin, $HOME/go/bin, $HOME/.nvm/versions/node/*/bin).
// Never scans arbitrary PATH entries, rejects any binary inside workspace_dir or with
// S_IWGRP|S_IWOTH on itself or any parent dir. When allow_explicit_path is true (for
// custom registered servers), an explicit absolute executable path outside workspace_dir
// is also validated and accepted.
std::string resolve_trusted_lsp_binary(const std::string& binary,
                                       const std::string& workspace_dir = "",
                                       bool allow_explicit_path = false);

class LspClient {
    struct OpenDocState {
        std::string uri;
        std::string rel_path;
        std::string content_sha256;
        int         version    = 0;
        bool        diag_fresh = false;
    };

    struct PreparedSyncFile {
        std::string key;
        std::string uri;
        std::string clean_rel;
        std::string content_sha256;
        std::string content;
    };

    LspServerConfig     config_;
    std::string         resolved_binary_;
    std::string         resolved_argv0_;
    std::string         private_cache_dir_;
    bool                allow_explicit_path_ = false;
    mutable std::mutex  ws_mu_;
    mutable std::mutex  rpc_mu_;
    std::atomic<pid_t>  child_pid_{-1};
    std::atomic<bool>   stop_requested_{false};
    int                 to_child_                = -1;
    int                 from_child_              = -1;
    int                 next_id_                 = 1;
    bool                initialized_             = false;
    bool                supports_pull_diag_      = false;
    std::string         workspace_dir_;
    std::string         canon_workspace_;
    std::string         read_buf_;
    std::string         write_buf_;
    size_t              write_offset_            = 0;

    std::map<std::string, OpenDocState>               open_docs_;
    std::map<std::string, std::vector<LspDiagnostic>> diagnostics_by_path_;

    static std::string frame_message(const std::string& json_body);
    void queue_message_unlocked(const std::string& json_body);
    void queue_server_reply_unlocked(const Json& req_id);

    bool spawn_unlocked(const std::string& workspace_dir, std::string* err_out);
    void cleanup_private_cache_dir_unlocked();
    void stop_unlocked(bool polite_shutdown);

    // Extracts one complete Content-Length framed JSON payload from read_buf_.
    // Sets fatal_err=true if framing is corrupt or exceeds the 4 MiB frame cap.
    bool extract_next_frame_unlocked(std::string& frame_out, bool& fatal_err, std::string& err_out);

    // Processes an incoming parsed JSON-RPC object (server request or notification).
    // Returns true if it is a response matching expected_id (and populates *out_resp).
    bool handle_incoming_json_unlocked(const Json& msg,
                                       int expected_id,
                                       Json* out_resp);

    // Unified non-blocking poll(POLLOUT|POLLIN) pump until:
    //   - expected_id >= 0: matching response received (after outgoing write_buf_ flushed)
    //   - wait_diag_key non-empty: open_docs_[wait_diag_key].diag_fresh becomes true
    //   - otherwise: write_buf_ fully flushed
    bool pump_io_unlocked(int expected_id,
                          const std::string& wait_diag_key,
                          int64_t deadline_ms,
                          Json* out_resp,
                          std::string& err_out,
                          bool teardown_on_timeout = true);

    bool rpc_call_unlocked(const std::string& method,
                           const Json& params,
                           Json& out_result,
                           std::string& err_out,
                           int timeout_ms,
                           bool teardown_on_timeout = true);

    bool send_notification_unlocked(const std::string& method,
                                    const Json& params,
                                    int64_t deadline_ms,
                                    std::string& err_out);

    std::string current_canon_workspace() const;
    bool prepare_sync_file_no_lock(const std::string& canon_ws,
                                   const std::string& rel_path,
                                   PreparedSyncFile& out,
                                   std::string& err_out) const;
    bool sync_prepared_file_unlocked(const PreparedSyncFile& pf,
                                     std::string& canon_key_out,
                                     std::string& err_out,
                                     int timeout_ms = 3000);

    std::string uri_to_canon_path_unlocked(const std::string& uri) const;
    std::string uri_to_rel_path_unlocked(const std::string& uri) const;

public:
    explicit LspClient(LspServerConfig config = {}, bool allow_explicit_path = false);
    ~LspClient() { stop(); }
    LspClient(const LspClient&) = delete;
    LspClient& operator=(const LspClient&) = delete;

    const LspServerConfig& config() const { return config_; }
    bool is_running() const;
    bool is_initialized() const;
    pid_t child_pid() const;

    bool start_and_initialize(const std::string& workspace_dir,
                              int timeout_ms = 20000,
                              std::string* err = nullptr);

    bool sync_file(const std::string& rel_path, std::string* err = nullptr);

    bool get_diagnostics(const std::string& rel_path,
                         std::vector<LspDiagnostic>& out,
                         int timeout_ms = 3000,
                         std::string* err = nullptr);

    bool goto_definition(const std::string& rel_path,
                         int line_1based,
                         int col_1based,
                         std::vector<LspLocation>& out,
                         int timeout_ms = 3000,
                         std::string* err = nullptr);

    bool document_symbols(const std::string& rel_path,
                          std::vector<LspSymbol>& out,
                          int timeout_ms = 3000,
                          std::string* err = nullptr);

    bool workspace_symbols(const std::string& query,
                           std::vector<LspSymbol>& out,
                           int timeout_ms = 3000,
                           std::string* err = nullptr);

    void stop();
};

class LspManager {
    struct ServerEntry {
        LspServerConfig config;
        std::string     resolved_path;
        bool            allow_explicit_path = false;
    };

    mutable std::mutex                                 mu_;
    std::string                                        workspace_dir_;
    bool                                               workspace_approved_ = false;
    std::map<std::string, ServerEntry>                 servers_;     // keyed by language_id
    std::map<std::string, std::string>                 ext_to_lang_; // ".cpp" -> "cpp"
    std::map<std::string, std::shared_ptr<LspClient>>  clients_;     // keyed by language_id

    void init_default_servers_unlocked();
    std::string language_for_path_unlocked(const std::string& rel_path) const;
    std::string detect_workspace_language_unlocked() const;
    std::shared_ptr<LspClient> get_or_start_client(const std::string& language_id,
                                                   int timeout_ms,
                                                   std::string* err);

public:
    explicit LspManager(std::string workspace_dir = ".");
    ~LspManager() { stop_all(); }
    LspManager(const LspManager&) = delete;
    LspManager& operator=(const LspManager&) = delete;

    // Registers or overrides an LSP server configuration (e.g. custom or test LSP server).
    // Does NOT spawn the server immediately (remains strictly lazy).
    void register_server(LspServerConfig config);

    void set_workspace_dir(const std::string& ws);
    std::string workspace_dir() const;

    bool is_workspace_approved() const;
    void set_workspace_approved(bool approved = true);
    bool is_server_running_for_path(const std::string& rel_path,
                                    const std::string& language_hint = "") const;

    std::vector<LspServerStatus> status() const;
    size_t running_count() const;
    pid_t server_pid(const std::string& language_id) const;
    std::string language_for_path(const std::string& rel_path) const;

    bool get_diagnostics(const std::string& rel_path,
                         std::vector<LspDiagnostic>& out,
                         int timeout_ms = 3000,
                         std::string* err = nullptr);

    bool goto_definition(const std::string& rel_path,
                         int line_1based,
                         int col_1based,
                         std::vector<LspLocation>& out,
                         int timeout_ms = 3000,
                         std::string* err = nullptr);

    bool document_symbols(const std::string& rel_path,
                          std::vector<LspSymbol>& out,
                          int timeout_ms = 3000,
                          std::string* err = nullptr);

    bool workspace_symbols(const std::string& query,
                           std::vector<LspSymbol>& out,
                           const std::string& language_hint = "",
                           int timeout_ms = 3000,
                           std::string* err = nullptr);

    void stop_all();
};

} // namespace wh
