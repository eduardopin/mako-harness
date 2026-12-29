#include "harness/agent_loop.hpp"
#include "harness/goal_runner.hpp"
#include "harness/provider_failover.hpp"
#include "harness/speculative_reads.hpp"
#include "loopback_mock_openai.hpp"
#include "storage/mako_store.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sys/stat.h>
#include <thread>
#ifdef __linux__
#include <sys/inotify.h>
#endif

namespace {
using namespace wh;
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using Emit = std::function<void(const ProviderChunk&)>;
using Fallback = FailoverProvider::Fallback;
int checks = 0, failures = 0;
#define CHECK(expr) do { ++checks; if (!(expr)) { ++failures; \
    std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << ": " #expr "\n"; } } while (0)

const std::string local = "http://127.0.0.1:9002";
const std::string remote = "https://api.example.com";
const ToolCall read_a{"a", "read_file", R"({"path":"a.txt"})"};
const ToolCall read_b{"b", "read_file", R"({"path":"b.txt"})"};
const ToolCall list{"c", "list_files", R"({"dir":"."})"};

HarnessConfig config(const fs::path& ws) {
    fs::create_directories(ws);
    HarnessConfig cfg;
    cfg.workspace_dir = ws.string();
    cfg.provider = "mock";
    cfg.execution_mode = AgentExecutionMode::Auto;
    return cfg;
}

std::vector<Message> tool_history(const AgentEngine& engine) {
    std::vector<Message> tools;
    for (const auto& message : engine.history())
        if (message.role == Role::Tool) tools.push_back(message);
    return tools;
}

class Script : public MockProvider {
public:
    std::function<bool(const HarnessConfig&, const CompletionOptions&, const Emit&, std::string&)> first;
    int requests = 0;
    bool stream_chat_with_options(const std::vector<Message>& messages,
            const std::vector<std::pair<std::string, std::string>>& schemas, const HarnessConfig& cfg,
            const CompletionOptions& opts, const Emit& emit, std::string& error) override {
        if (!requests++) return first(cfg, opts, emit, error);
        return MockProvider::stream_chat(messages, schemas, cfg, emit, error);
    }
};

void settings(const fs::path& ws) {
    HarnessConfig defaults;
    CHECK(defaults.fallback_endpoints.empty() && !defaults.allow_cloud_failover && !defaults.speculative_reads);
    const auto file = ws / "settings.toml";
    std::ofstream(file) << R"([model]
fallback_endpoints = ["http://localhost:7000", # first
                      'https://api.example.com', ]
allow_cloud_failover = true
speculative_reads = true
)";
    const auto trusted = load_harness_config_file(file.string(), false);
    CHECK(trusted.fallback_endpoints == (std::vector<std::string>{"http://localhost:7000", remote}));
    CHECK(trusted.allow_cloud_failover && trusted.speculative_reads);
    const auto untrusted = load_harness_config_file(file.string(), true);
    CHECK(untrusted.fallback_endpoints.empty() && !untrusted.allow_cloud_failover && !untrusted.speculative_reads);
}

void failover(const fs::path& ws) {
    auto cfg = config(ws);
    cfg.api_key = "primary-secret";
    auto primary = std::make_shared<MockProvider>();
    primary->enqueue_error("HTTP 503: primary-secret");
    auto secondary = std::make_shared<Script>();
    secondary->first = [&](const HarnessConfig& request, const CompletionOptions& opts,
                            const Emit& emit, std::string&) {
        CHECK(request.endpoint == local && request.api_key.empty());
        CHECK(!opts.cache_key.empty());
        ProviderChunk c;
        c.content_delta = "recovered";
        c.done = true;
        emit(c);
        return true;
    };
    auto provider = std::make_shared<FailoverProvider>(primary, std::vector<Fallback>{{local, secondary}});
    AgentEngine engine(cfg, provider);
    std::string logs;
    AgentTurnCallbacks cb;
    cb.on_log = [&](const std::string& line) { logs += line; };
    const auto result = engine.run_turn("hello", cb);
    CHECK(result.ok && result.assistant_text == "recovered");
    CHECK(result.failover_used && result.provider_endpoint_used == local);
    CHECK(primary->call_count() == 1 && secondary->requests == 1);
    CHECK(logs.find("[failover] primary -> fallback (") != std::string::npos);
    CHECK(logs.find("primary-secret") == std::string::npos);

    std::string error;
    for (const auto& message : {"HTTP 429", "HTTP 500", "HTTP 502", "HTTP 503", "HTTP 504",
                                "connect failed: Connection refused", "recv timed out", "timeout"}) {
        primary->enqueue_error(message);
        CHECK(provider->stream_chat({}, {}, cfg, {}, error));
        CHECK(error.empty());
    }
    const int after_transient = secondary->requests;
    for (const auto& message : {"HTTP 400: timeout", "HTTP 401: HTTP 503", "HTTP 403", "HTTP 501",
                                "HTTP 5030", "TLS verification failed", "Cancelled by user"}) {
        primary->enqueue_error(message);
        CHECK(!provider->stream_chat({}, {}, cfg, {}, error) && error == message);
    }
    CHECK(secondary->requests == after_transient);

    auto unused = std::make_shared<MockProvider>();
    auto failing = std::make_shared<MockProvider>();
    failing->enqueue_error("HTTP 502");
    primary->enqueue_error("HTTP 503");
    FailoverProvider ordered(primary, {{local, failing}, {"http://localhost:9003", unused}});
    CHECK(!ordered.stream_chat({}, {}, cfg, {}, error) && error == "HTTP 502");
    CHECK(failing->call_count() == 1 && unused->call_count() == 0);

    for (const auto& kind : {"content", "tool", "reasoning", "usage"}) {
        auto partial = std::make_shared<Script>();
        partial->first = [&](auto&, auto&, const Emit& emit, auto& err) {
            ProviderChunk chunk;
            if (std::string(kind) == "content") chunk.content_delta = "partial";
            else if (std::string(kind) == "tool") chunk.tool_calls.push_back(read_a);
            else if (std::string(kind) == "usage") {
                chunk.has_usage = true;
                chunk.usage.billed_usd = 0.0;
            } else chunk.reasoning_delta = "thinking";
            emit(chunk);
            err = "connection reset by peer";
            return false;
        };
        FailoverProvider drop(partial, {{local, unused}});
        int emitted = 0;
        CHECK(!drop.stream_chat({}, {}, cfg, [&](auto&) { ++emitted; }, error));
        CHECK(emitted == 1 && unused->call_count() == 0);
    }

    auto stop = std::make_shared<Script>();
    std::atomic<bool> cancel{false};
    stop->first = [&](auto&, auto&, auto&, auto& err) {
        cancel = true;
        err = "HTTP 503";
        return false;
    };
    {
        StreamCancelScope scope(&cancel);
        FailoverProvider cancelled(stop, {{local, unused}});
        CHECK(!cancelled.stream_chat({}, {}, cfg, {}, error) && error == "Cancelled by user");
    }
    stop->requests = 0;
    stop->first = [](auto&, const CompletionOptions& opts, auto&, auto& err) {
        std::this_thread::sleep_until(opts.deadline);
        err = "HTTP 503";
        return false;
    };
    FailoverProvider timed(stop, {{local, unused}});
    CompletionOptions opts;
    opts.deadline = Clock::now() + std::chrono::milliseconds(10);
    CHECK(!timed.stream_chat_with_options({}, {}, cfg, opts, {}, error) && error == "wall_exceeded");
    CHECK(unused->call_count() == 0);
    TurnBudget budget;
    budget.deadline = Clock::now() + std::chrono::milliseconds(20);
    cb.budget = &budget;
    stop->requests = 0;
    AgentEngine limited(cfg, std::make_shared<FailoverProvider>(stop, std::vector<Fallback>{{local, unused}}));
    const auto expired = limited.run_turn("hello", cb);
    CHECK(!expired.ok && expired.stop_reason == TurnStopReason::BudgetExceeded);
    CHECK(!expired.failover_used && unused->call_count() == 0);
}

void privacy(const fs::path& ws) {
    auto cfg = config(ws);
    std::string error, logs;
    CompletionOptions opts;
    opts.on_log = [&](auto& line) { logs += line; };
    auto primary = std::make_shared<MockProvider>();
    auto cloud = std::make_shared<MockProvider>();
    for (const auto& from : {"http://127.0.0.1:8000", "https://LOCALHOST/v1", "http://localhost.",
                             "http://127.1:8000", "http://[::1]:9000"}) {
        cfg.endpoint = from;
        for (const std::string& target : {remote, std::string("https://localhost.example.com/?key=secret"),
                                         std::string("https://127.0.0.1@evil.example.com/secret")}) {
            logs.clear();
            primary->enqueue_error("HTTP 503: secret");
            FailoverProvider guarded(primary, {{target, cloud}});
            CHECK(!guarded.stream_chat_with_options({}, {}, cfg, opts, {}, error));
            CHECK(logs.find("[failover] refused local->remote endpoint") != std::string::npos);
            CHECK(logs.find("allow_cloud_failover=true") != std::string::npos);
            CHECK(logs.find("secret") == std::string::npos);
        }
    }
    CHECK(cloud->call_count() == 0);
    auto allowed = std::make_shared<MockProvider>();
    primary->enqueue_error("HTTP 429");
    FailoverProvider skip(primary, {{remote, cloud}, {"http://localhost:8081", allowed}});
    CHECK(skip.stream_chat({}, {}, cfg, {}, error));
    CHECK(allowed->call_count() == 1 && cloud->call_count() == 0);
    cfg.allow_cloud_failover = true;
    primary->enqueue_error("HTTP 503");
    FailoverProvider opted_in(primary, {{remote, cloud}});
    CHECK(opted_in.stream_chat({}, {}, cfg, {}, error));
    CHECK(cloud->call_count() == 1);
}

void live_failover(const fs::path& ws) {
    LoopbackMockOpenAIServer primary, fallback;
    if (!primary.start() || !fallback.start()) { CHECK(false); return; }
    auto cfg = config(ws);
    cfg.provider = "openai";
    cfg.endpoint = primary.base_url();
    cfg.fallback_endpoints = {fallback.base_url()};
    primary.enqueue({"", "", "", "", false, 503, "temporarily unavailable"});
    fallback.enqueue({"fallback via CLI", "", "", ""});
    const auto db_path = (ws / "headless_failover.db").string();
    auto cli = run_process_isolated(fs::absolute("./mako").string(),
        {"--workspace", ws.string(), "--db", db_path, "--model", "local-test", "--endpoint", cfg.endpoint,
         "--api-key", "redacted-key", "--fallback-endpoint", remote, "--fallback-endpoint", fallback.base_url(),
         "--speculative-reads", "--prompt", "hello"}, ws.string(),
        {{"HOME", ws.string()}, {"XDG_STATE_HOME", ws.string()}}, {}, "", nullptr, 15000);
    if (cli.exit_code) std::cerr << cli.stderr_data;
    CHECK(cli.exit_code == 0 && !cli.spawn_failed && !cli.timed_out);
    CHECK(cli.stdout_data.find("fallback via CLI") != std::string::npos);
    CHECK(cli.stderr_data.find("[failover] refused local->remote") != std::string::npos);
    CHECK(cli.stderr_data.find("[failover] primary -> fallback") != std::string::npos);
    CHECK(cli.stderr_data.find("redacted-key") == std::string::npos);
    storage::MakoStore cli_store;
    CHECK(cli_store.open(db_path));
    const auto cli_costs = cli_store.summarize_costs();
    CHECK(cli_costs.per_model.size() == 1);
    if (cli_costs.per_model.size() == 1) {
        CHECK(cli_costs.per_model[0].provider_id == failover_provider_label(fallback.base_url()));
    }
    const auto a = primary.chat_requests(), b = fallback.chat_requests();
    CHECK(a.size() == 1 && a[0].authorization == "Bearer redacted-key");
    CHECK(b.size() == 1 && b[0].authorization.empty());

    primary.enqueue({"", "", "", "", false, 200, "data: {\"choices\":[{\"delta\":{\"content\":\"partial\"}}]}\n\n"});
    AgentEngine engine(cfg);
    AgentTurnCallbacks cb;
    std::string text;
    cb.on_content_delta = [&](auto& delta) { text += delta; };
    auto dropped = engine.run_turn("hello", cb);
    CHECK(!dropped.ok && !dropped.failover_used && text == "partial");
    CHECK(primary.chat_requests().size() == 2 && fallback.chat_requests().size() == 1);
}

void pool_tests(const fs::path& ws) {
    auto cfg = config(ws);
    cfg.speculative_reads = true;
    std::ofstream(ws / "a.txt") << "one";
    AgentEngine engine(cfg);
    for (const std::string name : {"read_artifact", "search_files", "grep_search", "run_command", "write_file",
                                   "edit_file", "edit_file_hashline", "mcp__remote__read_file", "memory_recall"}) {
        SpeculativeReadPool pool(engine, {});
        ToolCall invalid{"x", name, "{}"};
        pool.submit(0, invalid);
        pool.submit(1, read_a);
        pool.finish({invalid, read_a});
        CHECK(!pool.take(0, invalid));
        CHECK(!pool.take(1, read_a));
    }
    for (const std::string args : {"", "null", "[]", "{", "{} extra"}) {
        SpeculativeReadPool pool(engine, {});
        ToolCall invalid{"x", "read_file", args};
        pool.submit(0, invalid);
        pool.finish({invalid});
        CHECK(!pool.take(0, invalid));
    }
    SpeculativeReadPool mismatch(engine, {});
    mismatch.submit(0, read_a);
    CHECK(!mismatch.take(0, read_a));
    mismatch.finish({read_b});
    CHECK(!mismatch.take(0, read_a) && !mismatch.take(0, read_b));

    std::vector<ToolCall> many;
    SpeculativeReadPool pool(engine, {});
    for (int i = 0; i < 24; ++i) {
        many.push_back({std::to_string(i), "read_file_hashline", read_a.arguments_json});
        pool.submit(i, many.back());
    }
    pool.finish(many);
    CHECK(!pool.take(1, many[1]));
    for (size_t i = 0; i < many.size(); ++i) {
        auto result = pool.take(i, many[i]);
        CHECK(result && result->call_id == many[i].id && result->output.find("one") != std::string::npos);
    }
    CHECK(tool_history(engine).empty());

    CHECK(::mkfifo((ws / "fifo").c_str(), 0600) == 0);
    for (const std::string name : {"read_file", "read_file_hashline"}) {
        SpeculativeReadPool special(engine, {});
        ToolCall fifo{"fifo", name, R"({"path":"fifo"})"};
        special.submit(0, fifo);
        special.finish({fifo});
        auto result = special.take(0, fifo);
        CHECK(result && result->exit_code != 0);
    }
}

void gates(const fs::path& ws) {
    auto cfg = config(ws);
    std::ofstream(ws / "a.txt") << "one";
    for (const std::string gate : {"default", "interactive", "pre_tool", "external", "repo", "*", "path_ask"}) {
        auto guarded = cfg;
        if (gate != "default") guarded.speculative_reads = true;
        if (gate == "path_ask") guarded.policy.path_ask = {"other.txt"};
        auto mock = std::make_shared<MockProvider>();
        mock->enqueue_tool_calls({read_a, list});
        mock->enqueue_text("done");
        AgentEngine engine(guarded, mock);
        AgentTurnCallbacks cb;
        if (gate == "interactive") cb.on_approval_request = [](auto&) { return ApprovalDecision::AllowOnce; };
        if (gate == "pre_tool" || gate == "*")
            engine.hooks().register_inproc_hook(gate, [](auto&, auto&, auto&) { return HookOutcome{}; });
        if (gate == "external") engine.hooks().set_pre_tool_hook("true");
        if (gate == "repo") engine.hooks().set_pre_tool_hook("true", HookOrigin::RepoLocal);
        CHECK(!SpeculativeReadPool(engine, cb).enabled());
        const auto res = engine.run_turn("inspect", cb);
        CHECK(res.ok && res.speculative_reads_executed == 0 && res.tool_calls_executed == 2);
    }
}

void live_reads(const fs::path& ws) {
    LoopbackMockOpenAIServer server;
    if (!server.start()) { CHECK(false); return; }
    auto cfg = config(ws);
    cfg.endpoint = server.base_url();
    cfg.provider = "openai";
    cfg.speculative_reads = true;
    std::ofstream(ws / "a.txt") << "first-value";
    std::ofstream(ws / "b.txt") << "second-value";
    const std::string body = R"(data: {"choices":[{"delta":{"tool_calls":[{"index":0,"id":"a","function":{"name":"read_file","arguments":"{\"path\":"}}]}}]}

data: {"choices":[{"delta":{"tool_calls":[{"index":0,"function":{"arguments":"\"a.txt\"}"}}]}}]}

data: {"choices":[{"delta":{"tool_calls":[{"index":1,"id":"b","function":{"name":"read_file","arguments":{"path":"b.txt"}}}]}}]}

data: {"choices":[{"delta":{"tool_calls":[{"index":2,"id":"c","function":{"name":"list_files","arguments":"{}"}}]}}]}

data: {"choices":[{"delta":{"content":"still streaming"}}]}

data: {"choices":[{"delta":{},"finish_reason":"tool_calls"}]}

data: [DONE]

)";
    server.enqueue({"", "", "", "", false, 200, body});
    server.enqueue({"all done", "", "", ""});
    AgentEngine engine(cfg);
    const auto main_thread = std::this_thread::get_id();
    std::vector<std::string> published, posts;
    engine.hooks().register_inproc_hook("post_tool", [&](auto&, auto&, const Json& payload) {
        CHECK(std::this_thread::get_id() == main_thread);
        posts.push_back(payload.get("call_id").as_str());
        return HookOutcome{};
    });
#ifdef __linux__
    // Block the SSE parser on a later content delta until the first read actually closes.
    // This proves overlap without relying on sleeps or a fast filesystem.
    const int fd = ::inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
    CHECK(fd >= 0 && ::inotify_add_watch(fd, (ws / "a.txt").c_str(), IN_CLOSE_NOWRITE) >= 0);
#endif
    bool observed = false;
    AgentTurnCallbacks cb;
    cb.on_content_delta = [&](const std::string& text) {
        if (text != "still streaming") return;
        observed = true;
        CHECK(tool_history(engine).empty() && published.empty() && posts.empty());
#ifdef __linux__
        pollfd watch{fd, POLLIN, 0};
        CHECK(::poll(&watch, 1, 3000) == 1 && (watch.revents & POLLIN));
        std::ofstream(ws / "a.txt") << "later-value";
#endif
    };
    cb.on_tool_done = [&](const ToolResult& tr) {
        CHECK(std::this_thread::get_id() == main_thread && tr.exit_code == 0);
        published.push_back(tr.call_id);
    };
    const auto res = engine.run_turn("Read a.txt, b.txt and list files", cb);
#ifdef __linux__
    if (fd >= 0) ::close(fd);
#endif
    CHECK(observed && res.ok && res.speculative_reads_executed == 3 && res.tool_calls_executed == 3);
    CHECK(published == (std::vector<std::string>{"a", "b", "c"}) && posts == published);
    const auto history = tool_history(engine);
    CHECK(history.size() == 3);
    if (history.size() == 3) {
        CHECK(history[0].tool_call_id == "a" && history[0].content.find("first-value") != std::string::npos);
        CHECK(history[1].tool_call_id == "b" && history[1].content.find("second-value") != std::string::npos);
        CHECK(history[2].tool_call_id == "c" && history[2].content.find("a.txt") != std::string::npos);
    }
    const auto requests = server.chat_requests();
    CHECK(requests.size() == 2);
    if (requests.size() == 2) {
        const auto wire = Json::parse(requests[1].body);
        std::vector<std::string> ids;
        for (const auto& message : wire.get("messages").as_arr())
            if (message.get("role").as_str() == "tool") ids.push_back(message.get("tool_call_id").as_str());
        CHECK(ids == published);
    }

    const auto prefix = body.substr(0, body.find("data: {\"choices\":[{\"delta\":{}"));
    server.enqueue({"", "", "", "", false, 200, prefix + "data: {\"error\":{\"message\":\"failed\"}}\n\n"
                                                          "data: [DONE]\n\n"});
    AgentEngine interrupted(cfg);
    auto failed = interrupted.run_turn("Read a.txt and b.txt");
    CHECK(!failed.ok && failed.speculative_reads_executed == 0 && tool_history(interrupted).empty());
}

void prefix_and_containment(const fs::path& ws) {
    auto cfg = config(ws);
    cfg.speculative_reads = true;
    std::ofstream(ws / "a.txt") << "original";
    std::ofstream(ws / "b.txt") << "before";
    auto mock = std::make_shared<MockProvider>();
    ToolCall write{"w", "write_file", R"({"path":"b.txt","content":"after"})"};
    mock->enqueue_tool_calls({read_a, write, read_b});
    mock->enqueue_text("done");
    AgentEngine engine(cfg, mock);
    auto res = engine.run_turn("update");
    CHECK(res.ok && res.speculative_reads_executed == 1 && res.tool_calls_executed == 3);
    auto tools = tool_history(engine);
    CHECK(tools.size() == 3 && tools[0].tool_call_id == "a" && tools[1].tool_call_id == "w" &&
          tools[2].tool_call_id == "b" && tools[2].content.find("after") != std::string::npos);

    std::ofstream(ws.parent_path() / "outside.txt") << "outside-secret";
    std::ofstream(ws / "private.txt") << "policy-secret";
    fs::create_symlink(ws.parent_path() / "outside.txt", ws / "link");
    cfg.policy.path_deny = {"private.txt"};
    mock->enqueue_tool_calls({{"escape", "read_file", R"({"path":"../outside.txt"})"},
                              {"link", "read_file_hashline", R"({"file":"link"})"},
                              {"dir", "list_files", R"({"dir":".."})"},
                              {"policy", "read_file", R"({"file_path":"private.txt"})"}});
    mock->enqueue_text("done");
    AgentEngine blocked(cfg, mock);
    AgentTurnCallbacks cb;
    cb.on_tool_done = [](const ToolResult& tr) {
        CHECK(tr.exit_code == 2 && tr.output.find("secret") == std::string::npos);
    };
    res = blocked.run_turn("inspect", cb);
    CHECK(res.ok && res.speculative_reads_executed == 4);
    tools = tool_history(blocked);
    CHECK(tools.size() == 4 && tools.back().content.find("Blocked by policy") != std::string::npos);
}

void discard_reads(const fs::path& ws) {
    auto cfg = config(ws);
    cfg.speculative_reads = true;
    std::ofstream(ws / "a.txt") << "never-publish";
    for (const std::string why : {"cancel", "length", "max_tokens", "error", "retry"}) {
        std::atomic<bool> cancel{false};
        auto script = std::make_shared<Script>();
        AgentEngine engine(cfg, script);
        int posts = 0;
        engine.hooks().register_inproc_hook("post_tool", [&](auto&, auto&, auto&) {
            ++posts;
            return HookOutcome{};
        });
        script->first = [&](auto&, auto&, const Emit& emit, std::string& error) {
            ProviderChunk partial;
            partial.tool_calls.push_back(read_a);
            emit(partial);
            CHECK(tool_history(engine).empty());
            if (why == "cancel") cancel = true;
            if (why == "error" || why == "retry") {
                error = why == "error" ? "connection reset" : "HTTP 400: context length exceeded";
                return false;
            }
            ProviderChunk end;
            end.done = true;
            end.finish_reason = why;
            emit(end);
            return true;
        };
        script->enqueue_text("finished");
        AgentTurnCallbacks cb;
        cb.cancel_flag = &cancel;
        const auto res = engine.run_turn("inspect", cb);
        CHECK(res.speculative_reads_executed == 0 && posts == 0);
        for (const auto& message : engine.history())
            CHECK(message.content.find("never-publish") == std::string::npos);
        if (why == "cancel" || why == "error") CHECK(!res.ok && tool_history(engine).empty());
        else if (why == "retry") CHECK(res.ok && script->requests == 2 && tool_history(engine).empty());
        else {
            // Existing truncation recovery sends a JSON error back to the model.
            const auto tools = tool_history(engine);
            CHECK(res.ok && tools.size() == 1 && tools[0].content.find("truncated") != std::string::npos);
        }
    }
}

void failover_cost_provenance(const fs::path& ws) {
    CHECK(is_local_endpoint_url("http://127.0.0.1:8080"));
    CHECK(is_local_endpoint_url("http://[::1]:9000/v1"));
    CHECK(!is_local_endpoint_url("https://api.example.com/v1"));
    CHECK(!is_local_endpoint_url("https://user:pass@127.0.0.1:8080/v1"));
    CHECK(failover_provider_label("https://API.Example.COM:8443/v1?k=secret") == "failover:api.example.com:8443");
    CHECK(failover_provider_label("http://127.0.0.1:9002/v1") == "failover:127.0.0.1:9002");
    CHECK(failover_provider_label("https://user:secret@evil.example.com/v1") == "failover:unknown");

    // 1. Local primary opted into cloud failover must charge estimated remote USD and enforce --max-usd.
    {
        auto cfg = config(ws / "cloud");
        cfg.provider = "warpgrid";
        cfg.endpoint = "http://127.0.0.1:8080";
        cfg.model_name = "gpt-4o";
        cfg.allow_cloud_failover = true;
        auto primary = std::make_shared<MockProvider>();
        primary->enqueue_error("HTTP 503");
        auto cloud = std::make_shared<MockProvider>();
        UsageStats u;
        u.prompt_tokens = 20000;
        u.completion_tokens = 10000;
        u.measured = true;
        cloud->enqueue_text("cloud reply", "", u);
        auto provider = std::make_shared<FailoverProvider>(
            primary, std::vector<Fallback>{{"https://api.example.com/v1", cloud}});
        AgentEngine engine(cfg, provider);
        storage::MakoStore store;
        CHECK(store.open(":memory:"));
        GoalOptions opts{"Remote failover cost check", "true"};
        opts.max_usd = 0.01; // 20k input + 10k output on gpt-4o exceeds $0.01
        const auto res = run_goal(engine, store, opts, /*local_provider=*/true);
        CHECK(res.stop_reason == TurnStopReason::BudgetExceeded);
        CHECK(res.reason == "usd_exceeded");
        CHECK(res.usd > 0.01 && !res.unknown_cost);
        const auto summary = store.summarize_costs();
        CHECK(summary.estimated_usd > 0.01 && summary.unknown_cost_tokens == 0);
        CHECK(summary.per_model.size() == 1);
        if (summary.per_model.size() == 1) {
            CHECK(summary.per_model[0].provider_id == "failover:api.example.com");
            CHECK(summary.per_model[0].model == "gpt-4o");
            CHECK(summary.per_model[0].estimated_usd > 0.01);
        }
    }

    // 2. Local-to-local failover keeps local locality and records sanitized failover host label.
    {
        auto cfg = config(ws / "local");
        cfg.provider = "warpgrid";
        cfg.endpoint = "http://127.0.0.1:8080";
        cfg.model_name = "gpt-4o";
        auto primary = std::make_shared<MockProvider>();
        primary->enqueue_error("HTTP 503");
        auto local_fb = std::make_shared<MockProvider>();
        UsageStats u;
        u.prompt_tokens = 1000;
        u.completion_tokens = 500;
        u.measured = true;
        local_fb->enqueue_text("local reply", "", u);
        auto provider = std::make_shared<FailoverProvider>(
            primary, std::vector<Fallback>{{local, local_fb}});
        AgentEngine engine(cfg, provider);
        storage::MakoStore store;
        CHECK(store.open(":memory:"));
        const auto res = run_goal(engine, store, GoalOptions{"Local failover check", "true"}, /*local_provider=*/true);
        CHECK(res.passed());
        const auto summary = store.summarize_costs();
        CHECK(summary.estimated_usd == 0.0 && summary.unknown_cost_tokens == 1500);
        CHECK(summary.per_model.size() == 1);
        if (summary.per_model.size() == 1) {
            CHECK(summary.per_model[0].provider_id == "failover:127.0.0.1:9002");
        }
    }

    // 3. Multi-round turn: round 1 fails over (tool call), round 2 succeeds on primary.
    {
        auto cfg = config(ws / "multi");
        cfg.provider = "warpgrid";
        cfg.endpoint = "http://127.0.0.1:8080";
        cfg.model_name = "gpt-4o";
        cfg.allow_cloud_failover = true;
        std::ofstream(ws / "multi" / "a.txt") << "hello";
        auto primary = std::make_shared<MockProvider>();
        primary->enqueue_error("HTTP 503");
        UsageStats u_primary;
        u_primary.prompt_tokens = 200;
        u_primary.completion_tokens = 100;
        u_primary.measured = true;
        primary->enqueue_text("back on primary", "", u_primary);
        auto cloud = std::make_shared<MockProvider>();
        UsageStats u_cloud;
        u_cloud.prompt_tokens = 400;
        u_cloud.completion_tokens = 50;
        u_cloud.measured = true;
        cloud->enqueue_tool_calls({read_a}, "", "", u_cloud);
        auto provider = std::make_shared<FailoverProvider>(
            primary, std::vector<Fallback>{{"https://api.example.com/v1", cloud}});
        AgentEngine engine(cfg, provider);
        const auto turn = engine.run_turn("read a.txt");
        CHECK(turn.ok && turn.failover_used && turn.round_usage.size() == 2);
        if (turn.round_usage.size() == 2) {
            CHECK(turn.round_usage[0].failover_used);
            CHECK(turn.round_usage[0].provider_endpoint == "https://api.example.com/v1");
            CHECK(!turn.round_usage[1].failover_used);
            CHECK(turn.round_usage[1].provider_endpoint.empty());
        }
    }
}

} // namespace

int main() {
    char tmp[] = "/tmp/mako-wave3-XXXXXX";
    if (!::mkdtemp(tmp)) return 1;
    ::setenv("HOME", tmp, 1);
    const fs::path root(tmp);
    settings(root);
    failover(root / "failover");
    privacy(root / "privacy");
    live_failover(root / "cli");
    failover_cost_provenance(root / "cost");
    pool_tests(root / "pool");
    gates(root / "gates");
    live_reads(root / "live");
    prefix_and_containment(root / "prefix");
    discard_reads(root / "discard");
    fs::remove_all(root);
    std::cout << "Wave 3: " << checks - failures << "/" << checks << " passed, " << failures << " failures\n";
    return failures ? 1 : 0;
}
