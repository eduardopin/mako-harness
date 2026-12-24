#pragma once
// Deterministic local SSE provider shared by the CLI integration suites.
#include "harness/json.hpp"

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <deque>
#include <mutex>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
struct RecordedHttpRequest {
    std::string method;
    std::string path;
    std::string authorization;
    std::string body;
};

struct ScriptedSseReply {
    std::string content;
    std::string tool_call_id;
    std::string tool_name;
    std::string tool_args_json;
    bool        omit_usage = false;
    int         status = 200;
    std::string raw_body = {};
};

class LoopbackMockOpenAIServer {
public:
    LoopbackMockOpenAIServer() = default;
    ~LoopbackMockOpenAIServer() { stop(); }

    bool start() {
        listen_fd_ = ::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
        if (listen_fd_ < 0) return false;
        int opt = 1;
        ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port        = 0;
        if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        socklen_t len = sizeof(addr);
        if (::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &len) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        port_ = ntohs(addr.sin_port);
        if (::listen(listen_fd_, 16) != 0) {
            ::close(listen_fd_);
            listen_fd_ = -1;
            return false;
        }
        running_.store(true);
        worker_ = std::thread([this]() { serve_loop(); });
        return true;
    }

    void stop() {
        running_.store(false);
        if (listen_fd_ >= 0) ::shutdown(listen_fd_, SHUT_RDWR);
        if (worker_.joinable()) worker_.join();
        if (listen_fd_ >= 0) ::close(listen_fd_);
        listen_fd_ = -1;
    }

    int port() const { return port_; }
    std::string base_url() const { return "http://127.0.0.1:" + std::to_string(port_); }

    void enqueue(ScriptedSseReply r) {
        std::lock_guard<std::mutex> lk(mu_);
        queue_.push_back(std::move(r));
    }

    std::vector<RecordedHttpRequest> chat_requests() const {
        std::lock_guard<std::mutex> lk(mu_);
        return chat_reqs_;
    }

    void clear_requests() {
        std::lock_guard<std::mutex> lk(mu_);
        chat_reqs_.clear();
    }

private:
    static std::string json_escape(const std::string& s) {
        wh::Json j(s);
        return j.dump();
    }

    static std::string build_sse_payload(const ScriptedSseReply& rep) {
        const std::string usage =
            rep.omit_usage ? "}\n\n" : ",\"usage\":{\"prompt_tokens\":64,\"completion_tokens\":12}}\n\n";
        std::ostringstream sse;
        if (!rep.content.empty()) {
            sse << "data: {\"id\":\"chatcmpl-mock\",\"object\":\"chat.completion.chunk\","
                   "\"choices\":[{\"index\":0,\"delta\":{\"content\":"
                << json_escape(rep.content) << "},\"finish_reason\":null}]}\n\n";
        }
        if (!rep.tool_name.empty()) {
            sse << "data: {\"id\":\"chatcmpl-mock\",\"object\":\"chat.completion.chunk\","
                   "\"choices\":[{\"index\":0,\"delta\":{\"tool_calls\":[{\"index\":0,"
                   "\"id\":"
                << json_escape(rep.tool_call_id.empty() ? "call_mock_1" : rep.tool_call_id)
                << ",\"type\":\"function\",\"function\":{\"name\":" << json_escape(rep.tool_name)
                << ",\"arguments\":"
                << json_escape(rep.tool_args_json.empty() ? "{}" : rep.tool_args_json)
                << "}}]},\"finish_reason\":null}]}\n\n";
            sse << "data: {\"id\":\"chatcmpl-mock\",\"object\":\"chat.completion.chunk\","
                   "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"tool_calls\"}]" << usage;
        } else {
            sse << "data: {\"id\":\"chatcmpl-mock\",\"object\":\"chat.completion.chunk\","
                   "\"choices\":[{\"index\":0,\"delta\":{},\"finish_reason\":\"stop\"}]" << usage;
        }
        sse << "data: [DONE]\n\n";
        return sse.str();
    }

    static bool send_all(int fd, const std::string& data) {
        size_t sent = 0;
        while (sent < data.size()) {
            ssize_t n = ::send(fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    static bool read_http_request(int fd, RecordedHttpRequest& out) {
        std::string raw;
        char buf[4096];
        size_t header_end = std::string::npos;
        size_t content_len = 0;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);

        while (std::chrono::steady_clock::now() < deadline) {
            pollfd pfd{fd, POLLIN, 0};
            int pr = ::poll(&pfd, 1, 100);
            if (pr < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (pr == 0) continue;
            ssize_t n = ::recv(fd, buf, sizeof(buf), 0);
            if (n <= 0) break;
            raw.append(buf, static_cast<size_t>(n));

            if (header_end == std::string::npos) {
                header_end = raw.find("\r\n\r\n");
                if (header_end != std::string::npos) {
                    std::string hdrs = raw.substr(0, header_end);
                    std::istringstream hss(hdrs);
                    std::string line;
                    if (std::getline(hss, line)) {
                        std::istringstream rl(line);
                        rl >> out.method >> out.path;
                    }
                    while (std::getline(hss, line)) {
                        std::string low = line;
                        for (char& c : low) {
                            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
                        }
                        if (low.rfind("content-length:", 0) == 0) {
                            std::string val = low.substr(15);
                            try { content_len = static_cast<size_t>(std::stoul(val)); } catch (...) {}
                        } else if (low.rfind("authorization:", 0) == 0) {
                            std::string val = line.substr(14);
                            while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.erase(val.begin());
                            while (!val.empty() && (val.back() == '\r' || val.back() == '\n' || val.back() == ' ')) val.pop_back();
                            out.authorization = val;
                        }
                    }
                }
            }
            if (header_end != std::string::npos && raw.size() >= header_end + 4 + content_len) {
                out.body = raw.substr(header_end + 4, content_len);
                return true;
            }
        }
        if (header_end != std::string::npos) {
            out.body = raw.substr(header_end + 4);
            return true;
        }
        return false;
    }

    void handle_client(int cfd) {
        RecordedHttpRequest req;
        if (!read_http_request(cfd, req)) {
            ::close(cfd);
            return;
        }
        if (req.path.find("/chat/completions") != std::string::npos) {
            ScriptedSseReply rep;
            rep.content = "mock-ok";
            {
                std::lock_guard<std::mutex> lk(mu_);
                chat_reqs_.push_back(req);
                if (!queue_.empty()) {
                    rep = std::move(queue_.front());
                    queue_.pop_front();
                }
            }
            std::string body = rep.raw_body.empty() ? build_sse_payload(rep) : rep.raw_body;
            std::ostringstream resp;
            resp << "HTTP/1.1 " << rep.status << (rep.status == 200 ? " OK" : " Error") << "\r\n"
                 << "Content-Type: text/event-stream\r\n"
                 << "Content-Length: " << body.size() << "\r\n"
                 << "Connection: close\r\n\r\n"
                 << body;
            send_all(cfd, resp.str());
        } else {
            const std::string body = "{\"ok\":false}";
            std::ostringstream resp;
            resp << "HTTP/1.1 404 Not Found\r\n"
                 << "Content-Type: application/json\r\n"
                 << "Content-Length: " << body.size() << "\r\n"
                 << "Connection: close\r\n\r\n"
                 << body;
            send_all(cfd, resp.str());
        }
        ::close(cfd);
    }

    void serve_loop() {
        while (running_.load()) {
            pollfd pfd{listen_fd_, POLLIN, 0};
            int pr = ::poll(&pfd, 1, 50);
            if (pr <= 0) continue;
            int cfd = ::accept(listen_fd_, nullptr, nullptr);
            if (cfd < 0) continue;
            handle_client(cfd);
        }
    }

    int                              listen_fd_ = -1;
    int                              port_      = 0;
    std::atomic<bool>                running_{false};
    std::thread                      worker_;
    mutable std::mutex               mu_;
    std::deque<ScriptedSseReply>     queue_;
    std::vector<RecordedHttpRequest> chat_reqs_;
};

} // namespace
