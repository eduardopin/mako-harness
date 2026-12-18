// Mandatory Sprint P0 E2E Binary Gate:
// Executes the REAL compiled `./mako` binary against a local loopback fake OpenAI SSE server
// and verifies real file mutations on disk (`edit_file`, `edit_file_hashline`, `write_file`),
// ambiguous edit rejection, strict `--config` precedence (zero cloud env hijack),
// HTTP 429 Retry-After recovery, HTTP 402 JSON error surfacing, and SQLite `--resume`.

#include "harness/json.hpp"
#include "harness/tools.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_pass = 0;
int g_fail = 0;

void check(bool cond, const std::string& msg) {
    if (cond) {
        ++g_pass;
    } else {
        ++g_fail;
        std::fprintf(stderr, "  [FAIL] %s\n", msg.c_str());
    }
}

std::string read_file_str(const fs::path& p) {
    std::ifstream ifs(p, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    return oss.str();
}

void write_file_str(const fs::path& p, const std::string& s) {
    std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
    ofs << s;
}

struct CapturedReq {
    std::string method;
    std::string path;
    std::string body;
};

struct HttpRespSpec {
    int status = 200;
    std::string content_type = "text/event-stream";
    std::string extra_headers;
    std::string body;
};

class LoopbackSseServer {
public:
    using Handler = std::function<HttpRespSpec(const CapturedReq&, int req_idx)>;

    explicit LoopbackSseServer(Handler h) : handler_(std::move(h)) {}
    ~LoopbackSseServer() { stop(); }

    bool start() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (listen_fd_ < 0) return false;
        int yes = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) < 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        port_ = ntohs(addr.sin_port);
        if (::listen(listen_fd_, 16) < 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }

        running_.store(true);
        th_ = std::thread([this]() { serve_loop(); });
        return true;
    }

    void stop() {
        if (!running_.exchange(false)) return;
        if (listen_fd_ >= 0) {
            ::shutdown(listen_fd_, SHUT_RDWR);
            ::close(listen_fd_);
            listen_fd_ = -1;
        }
        if (th_.joinable()) th_.join();
    }

    int port() const { return port_; }
    std::string endpoint() const { return "http://127.0.0.1:" + std::to_string(port_); }

    std::vector<CapturedReq> captured() const {
        std::lock_guard<std::mutex> lk(mu_);
        return reqs_;
    }

private:
    static std::string status_text(int code) {
        switch (code) {
            case 200: return "OK";
            case 400: return "Bad Request";
            case 401: return "Unauthorized";
            case 402: return "Payment Required";
            case 429: return "Too Many Requests";
            case 503: return "Service Unavailable";
            default:  return "Error";
        }
    }

    void serve_loop() {
        while (running_.load()) {
            sockaddr_in cli{};
            socklen_t clen = sizeof(cli);
            int cfd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&cli), &clen);
            if (cfd < 0) continue;

            timeval tv{};
            tv.tv_sec = 5;
            ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

            std::string raw;
            char buf[4096];
            size_t header_end = std::string::npos;
            size_t content_len = 0;
            while (true) {
                ssize_t n = ::recv(cfd, buf, sizeof(buf), 0);
                if (n <= 0) break;
                raw.append(buf, static_cast<size_t>(n));
                if (header_end == std::string::npos) {
                    header_end = raw.find("\r\n\r\n");
                    if (header_end != std::string::npos) {
                        std::string hdrs = raw.substr(0, header_end);
                        std::string lower = hdrs;
                        for (char& c : lower) {
                            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                        }
                        size_t clp = lower.find("content-length:");
                        if (clp != std::string::npos) {
                            clp += 15;
                            while (clp < lower.size() && (lower[clp] == ' ' || lower[clp] == '\t')) ++clp;
                            content_len = static_cast<size_t>(std::strtoull(lower.c_str() + clp, nullptr, 10));
                        }
                    }
                }
                if (header_end != std::string::npos && raw.size() >= header_end + 4 + content_len) {
                    break;
                }
            }

            CapturedReq req;
            if (header_end != std::string::npos) {
                size_t line_end = raw.find("\r\n");
                std::string line = (line_end != std::string::npos) ? raw.substr(0, line_end) : "";
                std::istringstream iss(line);
                iss >> req.method >> req.path;
                req.body = raw.substr(header_end + 4, content_len);
            }

            if (header_end == std::string::npos) { // mako's TCP liveness probe: connects and closes
                ::close(cfd);
                continue;
            }

            int idx = 0;
            {
                std::lock_guard<std::mutex> lk(mu_);
                idx = static_cast<int>(reqs_.size());
                reqs_.push_back(req);
            }

            HttpRespSpec resp = handler_(req, idx);
            std::ostringstream out;
            out << "HTTP/1.1 " << resp.status << " " << status_text(resp.status) << "\r\n"
                << "Content-Type: " << resp.content_type << "\r\n"
                << "Content-Length: " << resp.body.size() << "\r\n"
                << resp.extra_headers
                << "Connection: close\r\n\r\n"
                << resp.body;
            std::string wire = out.str();
            size_t off = 0;
            while (off < wire.size()) {
                ssize_t w = ::send(cfd, wire.data() + off, wire.size() - off, 0);
                if (w <= 0) break;
                off += static_cast<size_t>(w);
            }
            ::close(cfd);
        }
    }

    Handler handler_;
    int listen_fd_ = -1;
    int port_ = 0;
    std::atomic<bool> running_{false};
    std::thread th_;
    mutable std::mutex mu_;
    std::vector<CapturedReq> reqs_;
};

std::string sse_tool_call(const std::string& id,
                          const std::string& name,
                          const std::string& args_json,
                          const std::string& preamble_text = "") {
    std::ostringstream oss;
    if (!preamble_text.empty()) {
        wh::Json c = wh::Json::object();
        wh::Json choices = wh::Json::array();
        wh::Json ch = wh::Json::object();
        ch["index"] = 0;
        wh::Json delta = wh::Json::object();
        delta["content"] = preamble_text;
        ch["delta"] = delta;
        choices.push(ch);
        c["choices"] = choices;
        oss << "data: " << c.dump() << "\n\n";
    }
    wh::Json c2 = wh::Json::object();
    wh::Json choices2 = wh::Json::array();
    wh::Json ch2 = wh::Json::object();
    ch2["index"] = 0;
    wh::Json delta2 = wh::Json::object();
    wh::Json tcs = wh::Json::array();
    wh::Json tc = wh::Json::object();
    tc["index"] = 0;
    tc["id"] = id;
    tc["type"] = "function";
    wh::Json fn = wh::Json::object();
    fn["name"] = name;
    fn["arguments"] = args_json;
    tc["function"] = fn;
    tcs.push(tc);
    delta2["tool_calls"] = tcs;
    ch2["delta"] = delta2;
    ch2["finish_reason"] = "tool_calls";
    choices2.push(ch2);
    c2["choices"] = choices2;
    oss << "data: " << c2.dump() << "\n\n";
    oss << "data: [DONE]\n\n";
    return oss.str();
}

std::string sse_text(const std::string& text) {
    wh::Json c = wh::Json::object();
    wh::Json choices = wh::Json::array();
    wh::Json ch = wh::Json::object();
    ch["index"] = 0;
    wh::Json delta = wh::Json::object();
    delta["content"] = text;
    ch["delta"] = delta;
    ch["finish_reason"] = "stop";
    choices.push(ch);
    c["choices"] = choices;
    return "data: " + c.dump() + "\n\ndata: [DONE]\n\n";
}

struct ProcResult {
    int exit_code = -1;
    std::string stdout_str;
    std::string stderr_str;
};

ProcResult run_mako(const fs::path& cwd,
                    const std::vector<std::string>& args,
                    const std::vector<std::pair<std::string, std::string>>& extra_env = {}) {
    int out_p[2]{-1, -1};
    int err_p[2]{-1, -1};
    if (::pipe(out_p) != 0 || ::pipe(err_p) != 0) return {};

    pid_t pid = ::fork();
    if (pid == 0) {
        ::close(out_p[0]);
        ::close(err_p[0]);
        ::dup2(out_p[1], STDOUT_FILENO);
        ::dup2(err_p[1], STDERR_FILENO);
        ::close(out_p[1]);
        ::close(err_p[1]);

        if (::chdir(cwd.c_str()) != 0) _exit(126);

        // Set fast retry base for tests and inject any extra env
        ::setenv("MAKO_RETRY_BASE_MS", "10", 1);
        for (const auto& kv : extra_env) {
            if (kv.second.empty()) {
                ::unsetenv(kv.first.c_str());
            } else {
                ::setenv(kv.first.c_str(), kv.second.c_str(), 1);
            }
        }

        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
        argv.push_back(nullptr);
        ::execv(args[0].c_str(), argv.data());
        _exit(127);
    }

    ::close(out_p[1]);
    ::close(err_p[1]);

    ProcResult res;
    std::thread t_out([&]() {
        char buf[4096];
        ssize_t n;
        while ((n = ::read(out_p[0], buf, sizeof(buf))) > 0) {
            res.stdout_str.append(buf, static_cast<size_t>(n));
        }
        ::close(out_p[0]);
    });
    std::thread t_err([&]() {
        char buf[4096];
        ssize_t n;
        while ((n = ::read(err_p[0], buf, sizeof(buf))) > 0) {
            res.stderr_str.append(buf, static_cast<size_t>(n));
        }
        ::close(err_p[0]);
    });

    int status = 0;
    ::waitpid(pid, &status, 0);
    t_out.join();
    t_err.join();
    res.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return res;
}

} // namespace

int main() {
    const fs::path mako_bin = fs::canonical("./mako");
    const fs::path tmp_root = fs::temp_directory_path() /
                              ("mako_p0_e2e_gate_" + std::to_string(::getpid()));
    fs::remove_all(tmp_root);
    fs::create_directories(tmp_root);

    // -------------------------------------------------------------------------
    // GATE 1: Real ./mako binary -> edit_file + ambiguous rejection +
    //         edit_file_hashline + write_file + zero cloud env hijack + \n sep
    // -------------------------------------------------------------------------
    {
        const fs::path ws = tmp_root / "ws_disk";
        fs::create_directories(ws);
        write_file_str(ws / "calc.py",
                       "def total_with_tax(price, tax_rate):\n"
                       "    return price * (1.0 - tax_rate)\n");
        write_file_str(ws / "dup.txt",
                       "alpha\n"
                       "dup_line\n"
                       "beta\n"
                       "dup_line\n");
        const std::string hl_orig =
            "line_one\n"
            "line_two_old\n"
            "line_three\n";
        write_file_str(ws / "hl.txt", hl_orig);
        const std::string hl_line2_tag = "2#" + wh::compute_line_hash("line_two_old");

        std::string saw_ambiguous_err;
        std::atomic<int> chat_turns{0};
        LoopbackSseServer srv([&](const CapturedReq& req, int /*idx*/) -> HttpRespSpec {
            HttpRespSpec r;
            if (req.method == "GET") {
                r.content_type = "application/json";
                if (req.path.find("/models") != std::string::npos) {
                    r.body = R"({"data":[{"id":"fake-local-qwen"}]})";
                } else {
                    r.status = 404;
                    r.body = R"({"error":"not found"})";
                }
                return r;
            }
            const int turn = chat_turns.fetch_add(1);
            if (turn == 0) {
                // Round 0: edit_file on calc.py (real disk fix!)
                wh::Json args = wh::Json::object();
                args["path"] = "calc.py";
                args["target"] = "    return price * (1.0 - tax_rate)";
                args["replacement"] = "    return price * (1.0 + tax_rate)";
                r.body = sse_tool_call("call_edit_1", "edit_file", args.dump(), "Fixing calc.py.");
            } else if (turn == 1) {
                // Round 1: ambiguous edit_file on dup.txt -> MUST fail without modifying disk
                wh::Json args = wh::Json::object();
                args["path"] = "dup.txt";
                args["target"] = "dup_line";
                args["replacement"] = "SHOULD_NOT_APPLY";
                r.body = sse_tool_call("call_dup_2", "edit_file", args.dump());
            } else if (turn == 2) {
                // Capture tool error returned for ambiguous edit
                if (req.body.find("Ambiguous") != std::string::npos ||
                    req.body.find("ambiguous") != std::string::npos) {
                    saw_ambiguous_err = "yes";
                }
                // Round 2: edit_file_hashline on hl.txt (real disk edit!)
                wh::Json args = wh::Json::object();
                args["path"] = "hl.txt";
                wh::Json ops = wh::Json::array();
                wh::Json op = wh::Json::object();
                op["op"] = "replace";
                op["anchor"] = hl_line2_tag;
                op["content"] = "line_two_new";
                ops.push(op);
                args["edits"] = ops;
                r.body = sse_tool_call("call_hl_3", "edit_file_hashline", args.dump());
            } else if (turn == 3) {
                // Round 3: write_file creating brand-new file on disk!
                wh::Json args = wh::Json::object();
                args["path"] = "created_by_mako.txt";
                args["content"] = "hello_from_mako_p0_e2e\n";
                r.body = sse_tool_call("call_wf_4", "write_file", args.dump());
            } else {
                r.body = sse_text("All 3 disk tools applied cleanly.");
            }
            return r;
        });
        check(srv.start(), "Gate1: fake OpenAI SSE server started");

        write_file_str(ws / "warp-harness.toml",
                       "[model]\n"
                       "endpoint = \"" + srv.endpoint() + "\"\n"
                       "name = \"fake-local-qwen\"\n"
                       "ctx_hard_limit = 32768\n"
                       "max_output_tokens = 4096\n");

        const fs::path db_path = tmp_root / "gate1.db";
        // Poison env with cloud keys to PROVE --config wins and NEVER leaks to cloud!
        auto pr = run_mako(
            ws,
            {mako_bin.string(),
             "--config", (ws / "warp-harness.toml").string(),
             "--db", db_path.string(),
             "--auto-approve",
             "--max-tool-rounds", "5", // under 6 rounds Squad stays off, so the scripted turns line up
             "--prompt", "Fix calc.py, try dup.txt, update hl.txt, create created_by_mako.txt"},
            {{"GEMINI_API_KEY", "AIzaFakeShouldNotHijack"},
             {"DEEPINFRA_API_KEY", "di_fake_should_not_hijack"},
             {"OPENROUTER_API_KEY", "sk-or-fake-should-not-hijack"}});

        check(pr.exit_code == 0, "Gate1: ./mako exited 0 (stderr=" + pr.stderr_str + ")");
        check(chat_turns.load() == 5,
              "Gate1: 100% of 5 chat turns hit loopback server despite cloud API keys in env (got " +
                  std::to_string(chat_turns.load()) + ")");
        check(read_file_str(ws / "calc.py").find("1.0 + tax_rate") != std::string::npos,
              "Gate1: edit_file ACTUALLY persisted '1.0 + tax_rate' to calc.py on disk!");
        check(saw_ambiguous_err == "yes",
              "Gate1: ambiguous edit_file returned explicit Ambiguous error to LLM");
        check(read_file_str(ws / "dup.txt").find("SHOULD_NOT_APPLY") == std::string::npos,
              "Gate1: ambiguous edit_file left dup.txt untouched on disk!");
        check(read_file_str(ws / "hl.txt") == "line_one\nline_two_new\nline_three\n",
              "Gate1: edit_file_hashline ACTUALLY persisted 'line_two_new' to hl.txt on disk!");
        check(read_file_str(ws / "created_by_mako.txt") == "hello_from_mako_p0_e2e\n",
              "Gate1: write_file ACTUALLY created created_by_mako.txt on disk!");
        check(pr.stdout_str.find("Fixing calc.py.\nAll 3 disk tools applied cleanly.") != std::string::npos,
              "Gate1: stdout separates multi-round speech with newline (got: " + pr.stdout_str + ")");

        // GATE 1B: --resume restores Turn 1 from SQLite and sends it in Turn 2!
        std::string resumed_req_body;
        LoopbackSseServer srv_resume([&](const CapturedReq& req, int /*idx*/) -> HttpRespSpec {
            HttpRespSpec r;
            if (req.method == "GET") {
                r.content_type = "application/json";
                r.body = R"({"data":[{"id":"fake-local-qwen"}]})";
                return r;
            }
            resumed_req_body = req.body;
            r.body = sse_text("Resumed OK.");
            return r;
        });
        check(srv_resume.start(), "Gate1B: resume server started");
        write_file_str(ws / "warp-harness.toml",
                       "[model]\n"
                       "endpoint = \"" + srv_resume.endpoint() + "\"\n"
                       "name = \"fake-local-qwen\"\n");
        auto pr_res = run_mako(
            ws,
            {mako_bin.string(),
             "--config", (ws / "warp-harness.toml").string(),
             "--db", db_path.string(),
             "--resume",
             "--prompt", "Follow-up after resume"},
            {{"GEMINI_API_KEY", "AIzaFakeShouldNotHijack"}});
        check(pr_res.exit_code == 0, "Gate1B: ./mako --resume exited 0");
        check(resumed_req_body.find("Fix calc.py") != std::string::npos &&
                  resumed_req_body.find("All 3 disk tools applied cleanly.") != std::string::npos,
              "Gate1B: --resume sent prior SQLite session turns to the model");
    }

    // -------------------------------------------------------------------------
    // GATE 2: HTTP 429 + Retry-After recovery AND HTTP 402 JSON error body
    // -------------------------------------------------------------------------
    {
        const fs::path ws = tmp_root / "ws_http";
        fs::create_directories(ws);

        std::atomic<int> attempts_429{0};
        LoopbackSseServer srv_429([&](const CapturedReq& req, int /*idx*/) -> HttpRespSpec {
            HttpRespSpec r;
            if (req.method == "GET") {
                r.content_type = "application/json";
                r.body = R"({"data":[{"id":"fake-retry"}]})";
                return r;
            }
            const int attempt = attempts_429.fetch_add(1);
            if (attempt < 2) {
                r.status = 429;
                r.content_type = "application/json";
                r.extra_headers = "Retry-After: 0\r\n";
                r.body = R"({"error":{"message":"Rate limit exceeded, retry soon"}})";
            } else {
                r.body = sse_text("Recovered after 429!");
            }
            return r;
        });
        check(srv_429.start(), "Gate2A: 429 mock server started");
        auto pr_429 = run_mako(
            ws,
            {mako_bin.string(),
             "--endpoint", srv_429.endpoint(),
             "--model", "fake-retry",
             "--db", (tmp_root / "gate2a.db").string(),
             "--prompt", "Say hi"});
        check(pr_429.exit_code == 0, "Gate2A: ./mako recovered from two HTTP 429s");
        check(attempts_429 == 3, "Gate2A: server received exactly 3 attempts (2 retries)");
        check(pr_429.stdout_str.find("Recovered after 429!") != std::string::npos,
              "Gate2A: final recovered output printed");

        LoopbackSseServer srv_402([](const CapturedReq& req, int) -> HttpRespSpec {
            HttpRespSpec r;
            if (req.method == "GET") {
                r.content_type = "application/json";
                r.body = R"({"data":[{"id":"fake-402"}]})";
                return r;
            }
            r.status = 402;
            r.content_type = "application/json";
            r.body = R"({"error":{"message":"Insufficient credits: need 1000 tokens"}})";
            return r;
        });
        check(srv_402.start(), "Gate2B: 402 mock server started");
        auto pr_402 = run_mako(
            ws,
            {mako_bin.string(),
             "--endpoint", srv_402.endpoint(),
             "--model", "fake-402",
             "--db", (tmp_root / "gate2b.db").string(),
             "--prompt", "Say hi"});
        const std::string combined_402 = pr_402.stdout_str + "\n" + pr_402.stderr_str;
        check(combined_402.find("Insufficient credits") != std::string::npos,
              "Gate2B: HTTP 402 surfaced real JSON error message (got: " + combined_402 + ")");
        check(combined_402.find("curl exited with code 22") == std::string::npos,
              "Gate2B: HTTP 402 did NOT mask error with 'curl exited with code 22'");
    }

    fs::remove_all(tmp_root);
    std::printf("[P0-E2E-Disk-Gate] %d passed, %d failed\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
