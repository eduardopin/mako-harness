#include "harness/agent_loop.hpp"
#include "harness/loop_guard.hpp"
#include "harness/lsp_client.hpp"
#include "harness/mcp_runtime.hpp"
#include "harness/sha256.hpp"
#include "harness/worktree_subagent.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <iterator>
#include <mutex>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace wh {

namespace {

std::string trim_ws_copy(const std::string& s) {
    size_t a = 0;
    while (a < s.size() && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    size_t b = s.size();
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string to_lower_ascii_copy(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

// Map common weak-model tool name hallucinations to exact MAKO canonical tool names.
std::string canonicalize_tool_name(const std::string& raw) {
    const std::string t = trim_ws_copy(raw);
    if (t.empty()) return {};
    const std::string low = to_lower_ascii_copy(t);
    if (low == "read_file" || low == "edit_file" || low == "write_file" ||
        low == "run_command" || low == "grep_search" || low == "list_files" ||
        low == "read_file_hashline" || low == "edit_file_hashline" ||
        low == "read_artifact" || low == "tool_search" || low == "load_skill" ||
        low == "update_steps" || low == "invoke_subagent" || low == "record_lesson") {
        return low;
    }
    if (low == "bash" || low == "shell" || low == "terminal" || low == "exec" ||
        low == "execute" || low == "execute_command" || low == "run_shell" ||
        low == "run_bash" || low == "cmd" || low == "sh") {
        return "run_command";
    }
    if (low == "create_file" || low == "save_file" || low == "write" ||
        low == "file_write" || low == "make_file" || low == "write_to_file") {
        return "write_file";
    }
    if (low == "read" || low == "open_file" || low == "view_file" ||
        low == "cat_file" || low == "file_read" || low == "get_file") {
        return "read_file";
    }
    if (low == "edit" || low == "patch_file" || low == "replace_in_file" ||
        low == "modify_file" || low == "str_replace" || low == "replace_file_content") {
        return "edit_file";
    }
    if (low == "ls" || low == "list_dir" || low == "list_directory" ||
        low == "dir" || low == "find_files" || low == "glob") {
        return "list_files";
    }
    if (low == "grep" || low == "search" || low == "search_files" ||
        low == "ripgrep" || low == "rg" || low == "find_in_files") {
        return "grep_search";
    }
    if (low == "skill" || low == "use_skill" || low == "get_skill" || low == "read_skill") {
        return "load_skill";
    }
    if (low == "subagent" || low == "delegate" || low == "spawn_agent" || low == "call_agent") {
        return "invoke_subagent";
    }
    return t;
}

bool is_known_mako_tool_or_alias(const std::string& raw) {
    const std::string c = canonicalize_tool_name(raw);
    if (c == "read_file" || c == "edit_file" || c == "write_file" ||
        c == "run_command" || c == "grep_search" || c == "list_files" ||
        c == "read_file_hashline" || c == "edit_file_hashline" ||
        c == "read_artifact" || c == "tool_search" || c == "load_skill" ||
        c == "update_steps" || c == "invoke_subagent" || c == "record_lesson" ||
        c == "memory_save" || c == "memory_recall" || c == "repo_map" ||
        c == "lsp_diagnostics" || c == "lsp_definition" || c == "lsp_symbols") {
        return true;
    }
    return c.rfind("mcp_", 0) == 0 || c.rfind("mcp__", 0) == 0;
}

// Repair common weak-model JSON defects (trailing commas before }/], raw newlines inside string literals).
bool try_parse_relaxed_json_object(const std::string& raw, Json& out) {
    if (Json::try_parse(raw, out) && out.is_object()) return true;
    std::string repaired;
    repaired.reserve(raw.size() + 16u);
    bool in_str = false;
    bool esc = false;
    for (size_t i = 0; i < raw.size(); ++i) {
        char c = raw[i];
        if (in_str) {
            if (esc) {
                repaired.push_back(c);
                esc = false;
            } else if (c == '\\') {
                repaired.push_back(c);
                esc = true;
            } else if (c == '"') {
                repaired.push_back(c);
                in_str = false;
            } else if (c == '\n') {
                repaired += "\\n";
            } else if (c == '\r') {
                repaired += "\\r";
            } else if (c == '\t') {
                repaired += "\\t";
            } else {
                repaired.push_back(c);
            }
        } else {
            if (c == '"') {
                in_str = true;
                repaired.push_back(c);
            } else if (c == ',') {
                size_t j = i + 1;
                while (j < raw.size() && std::isspace(static_cast<unsigned char>(raw[j]))) ++j;
                if (j < raw.size() && (raw[j] == '}' || raw[j] == ']')) {
                    continue;
                }
                repaired.push_back(c);
            } else {
                repaired.push_back(c);
            }
        }
    }
    return Json::try_parse(repaired, out) && out.is_object();
}

bool parse_tool_call_from_json_object(const Json& parsed,
                                      bool require_known_name,
                                      uint32_t turn_index,
                                      int round,
                                      int& call_seq,
                                      ToolCall& out_tc) {
    if (!parsed.is_object()) return false;
    std::string raw_name;
    if (parsed.get("name").is_string()) raw_name = parsed.get("name").as_str();
    else if (parsed.get("tool").is_string()) raw_name = parsed.get("tool").as_str();
    else if (parsed.get("function").is_string()) raw_name = parsed.get("function").as_str();
    else if (parsed.get("function").is_object() && parsed.get("function").get("name").is_string()) {
        raw_name = parsed.get("function").get("name").as_str();
    }
    raw_name = trim_ws_copy(raw_name);
    if (raw_name.empty()) return false;
    if (require_known_name && !is_known_mako_tool_or_alias(raw_name)) return false;

    const std::string canon_name = canonicalize_tool_name(raw_name);
    out_tc.name = canon_name;
    out_tc.id = (parsed.has("id") && parsed.get("id").is_string() && !parsed.get("id").as_str().empty())
                    ? parsed.get("id").as_str()
                    : ("harness_call_" + std::to_string(turn_index) + "_" +
                       std::to_string(round) + "_" + std::to_string(++call_seq));

    const Json* args_node = nullptr;
    if (parsed.has("arguments"))       args_node = &parsed.get("arguments");
    else if (parsed.has("parameters")) args_node = &parsed.get("parameters");
    else if (parsed.has("args"))       args_node = &parsed.get("args");
    else if (parsed.has("input"))      args_node = &parsed.get("input");
    else if (parsed.get("function").is_object() && parsed.get("function").has("arguments")) {
        args_node = &parsed.get("function").get("arguments");
    }

    if (args_node == nullptr || args_node->is_null()) {
        Json flat = Json::object();
        for (const auto& [k, v] : parsed.as_obj()) {
            if (k == "name" || k == "tool" || k == "function" || k == "id" || k == "type") continue;
            flat[k] = v;
        }
        out_tc.arguments_json = flat.dump();
        return true;
    }
    if (args_node->is_object()) {
        out_tc.arguments_json = args_node->dump();
        return true;
    }
    if (args_node->is_string()) {
        const std::string raw_args = trim_ws_copy(args_node->as_str());
        Json arg_check;
        if (raw_args.empty()) {
            out_tc.arguments_json = "{}";
            return true;
        }
        if (try_parse_relaxed_json_object(raw_args, arg_check)) {
            out_tc.arguments_json = arg_check.dump();
            return true;
        }
    }
    return false;
}

bool parse_xml_function_params_block(const std::string& inner,
                                     uint32_t turn_index,
                                     int round,
                                     int& call_seq,
                                     ToolCall& out_tc) {
    size_t fn_pos = inner.find("<function=");
    bool invoke_style = false;
    if (fn_pos == std::string::npos) {
        fn_pos = inner.find("<invoke");
        invoke_style = (fn_pos != std::string::npos);
    }
    if (fn_pos == std::string::npos) return false;

    const size_t open_gt = inner.find('>', fn_pos);
    if (open_gt == std::string::npos) return false;

    std::string raw_name;
    if (!invoke_style) {
        raw_name = trim_ws_copy(inner.substr(fn_pos + 10, open_gt - (fn_pos + 10)));
    } else {
        const std::string hdr = inner.substr(fn_pos, open_gt - fn_pos);
        const size_t np = hdr.find("name=");
        if (np == std::string::npos) return false;
        size_t vs = np + 5;
        char q = (vs < hdr.size() && (hdr[vs] == '"' || hdr[vs] == '\'')) ? hdr[vs++] : '\0';
        size_t ve = vs;
        while (ve < hdr.size() && (q ? hdr[ve] != q : !std::isspace(static_cast<unsigned char>(hdr[ve])))) ++ve;
        raw_name = trim_ws_copy(hdr.substr(vs, ve - vs));
    }
    if (raw_name.empty()) return false;

    const char* close_tag = invoke_style ? "</invoke>" : "</function>";
    const size_t fn_end = inner.find(close_tag, open_gt + 1);
    const std::string body = (fn_end == std::string::npos)
                                 ? inner.substr(open_gt + 1)
                                 : inner.substr(open_gt + 1, fn_end - (open_gt + 1));

    Json args = Json::object();
    size_t cur = 0;
    while (cur < body.size()) {
        size_t p_start = body.find("<parameter=", cur);
        bool attr_param = false;
        if (p_start == std::string::npos) {
            p_start = body.find("<parameter ", cur);
            attr_param = (p_start != std::string::npos);
        }
        if (p_start == std::string::npos) break;
        const size_t p_gt = body.find('>', p_start);
        if (p_gt == std::string::npos) break;

        std::string pname;
        if (!attr_param) {
            pname = trim_ws_copy(body.substr(p_start + 11, p_gt - (p_start + 11)));
        } else {
            const std::string phdr = body.substr(p_start, p_gt - p_start);
            const size_t np = phdr.find("name=");
            if (np != std::string::npos) {
                size_t vs = np + 5;
                char q = (vs < phdr.size() && (phdr[vs] == '"' || phdr[vs] == '\'')) ? phdr[vs++] : '\0';
                size_t ve = vs;
                while (ve < phdr.size() && (q ? phdr[ve] != q : !std::isspace(static_cast<unsigned char>(phdr[ve])))) ++ve;
                pname = trim_ws_copy(phdr.substr(vs, ve - vs));
            }
        }
        const size_t p_close = body.find("</parameter>", p_gt + 1);
        if (p_close == std::string::npos) break;
        std::string pval = body.substr(p_gt + 1, p_close - (p_gt + 1));
        if (!pval.empty() && pval.front() == '\n') pval.erase(0, 1);
        if (!pval.empty() && pval.back() == '\n') pval.pop_back();
        if (!pname.empty()) {
            args[pname] = pval;
        }
        cur = p_close + 12;
    }

    out_tc.name = canonicalize_tool_name(raw_name);
    out_tc.id = "xmlfn_call_" + std::to_string(turn_index) + "_" +
                std::to_string(round) + "_" + std::to_string(++call_seq);
    out_tc.arguments_json = args.dump();
    return true;
}

// Multi-format Harness Tool-Call Extractor (empowers weak tool-calling models when native tool_calls is empty).
void extract_xml_tool_calls(std::string& content,
                            std::vector<ToolCall>& out_calls,
                            uint32_t turn_index,
                            int round) {
    struct TagPair {
        const char* open;
        const char* close;
        bool        allow_unclosed_eof;
    };
    static constexpr TagPair kTagPairs[] = {
        {"<tool_call>",     "</tool_call>",     true},
        {"<function_call>", "</function_call>", true},
        {"[TOOL_CALL]",     "[/TOOL_CALL]",     true},
        {"[tool_call]",     "[/tool_call]",     true},
    };

    int call_seq = 0;
    bool extracted_any = false;

    for (const auto& tp : kTagPairs) {
        if (content.find(tp.open) == std::string::npos) continue;
        const size_t open_len  = std::strlen(tp.open);
        const size_t close_len = std::strlen(tp.close);
        std::string cleaned;
        cleaned.reserve(content.size());
        size_t cursor = 0;
        bool pass_extracted = false;

        while (cursor < content.size()) {
            const size_t open_pos = content.find(tp.open, cursor);
            if (open_pos == std::string::npos) {
                cleaned.append(content, cursor, content.size() - cursor);
                break;
            }
            size_t close_pos = content.find(tp.close, open_pos + open_len);
            size_t block_end = (close_pos == std::string::npos) ? content.size() : (close_pos + close_len);
            if (close_pos == std::string::npos && !tp.allow_unclosed_eof) {
                cleaned.append(content, cursor, content.size() - cursor);
                break;
            }

            std::string inner = trim_ws_copy(content.substr(
                open_pos + open_len,
                (close_pos == std::string::npos ? content.size() : close_pos) - (open_pos + open_len)));
            if (inner.rfind("```", 0) == 0) {
                const size_t nl = inner.find('\n');
                if (nl != std::string::npos) {
                    inner = inner.substr(nl + 1);
                    const size_t end_fence = inner.rfind("```");
                    if (end_fence != std::string::npos) {
                        inner = trim_ws_copy(inner.substr(0, end_fence));
                    }
                }
            }

            ToolCall tc;
            bool valid = false;
            Json parsed;
            if (try_parse_relaxed_json_object(inner, parsed)) {
                valid = parse_tool_call_from_json_object(parsed, /*require_known_name=*/false,
                                                         turn_index, round, call_seq, tc);
            } else if (inner.find("<function=") != std::string::npos ||
                       inner.find("<invoke") != std::string::npos) {
                valid = parse_xml_function_params_block(inner, turn_index, round, call_seq, tc);
            }

            if (valid) {
                cleaned.append(content, cursor, open_pos - cursor);
                out_calls.push_back(std::move(tc));
                pass_extracted = true;
                extracted_any = true;
            } else {
                cleaned.append(content, cursor, block_end - cursor);
            }
            cursor = block_end;
        }
        if (pass_extracted) {
            content = trim_ws_copy(cleaned);
        }
    }

    // Pass 2: Bare <function=name>...</function> or <invoke name="...">...</invoke>
    if (out_calls.empty() &&
        (content.find("<function=") != std::string::npos || content.find("<invoke ") != std::string::npos)) {
        const bool is_inv = (content.find("<function=") == std::string::npos);
        const char* open_s  = is_inv ? "<invoke " : "<function=";
        const char* close_s = is_inv ? "</invoke>" : "</function>";
        const size_t close_len = std::strlen(close_s);
        std::string cleaned;
        size_t cursor = 0;
        bool pass_extracted = false;
        while (cursor < content.size()) {
            const size_t op = content.find(open_s, cursor);
            if (op == std::string::npos) {
                cleaned.append(content, cursor, content.size() - cursor);
                break;
            }
            const size_t cp = content.find(close_s, op);
            if (cp == std::string::npos) {
                cleaned.append(content, cursor, content.size() - cursor);
                break;
            }
            ToolCall tc;
            const std::string blk = content.substr(op, (cp + close_len) - op);
            if (parse_xml_function_params_block(blk, turn_index, round, call_seq, tc) &&
                is_known_mako_tool_or_alias(tc.name)) {
                cleaned.append(content, cursor, op - cursor);
                out_calls.push_back(std::move(tc));
                pass_extracted = true;
                extracted_any = true;
            } else {
                cleaned.append(content, cursor, (cp + close_len) - cursor);
            }
            cursor = cp + close_len;
        }
        if (pass_extracted) content = trim_ws_copy(cleaned);
    }

    // Pass 3: Markdown fenced ```tool_call or ```json blocks naming a known MAKO tool (or alias)
    if (out_calls.empty() && content.find("```") != std::string::npos) {
        std::string cleaned;
        cleaned.reserve(content.size());
        size_t cursor = 0;
        bool pass_extracted = false;
        while (cursor < content.size()) {
            const size_t fstart = content.find("```", cursor);
            if (fstart == std::string::npos) {
                cleaned.append(content, cursor, content.size() - cursor);
                break;
            }
            const size_t nl = content.find('\n', fstart + 3);
            if (nl == std::string::npos) {
                cleaned.append(content, cursor, content.size() - cursor);
                break;
            }
            const std::string lang = to_lower_ascii_copy(trim_ws_copy(content.substr(fstart + 3, nl - (fstart + 3))));
            const size_t fend = content.find("```", nl + 1);
            if (fend == std::string::npos) {
                cleaned.append(content, cursor, content.size() - cursor);
                break;
            }
            const bool cand_lang = (lang == "tool_call" || lang == "tool" || lang == "json" || lang.empty());
            bool parsed_ok = false;
            if (cand_lang) {
                const std::string inner = trim_ws_copy(content.substr(nl + 1, fend - (nl + 1)));
                Json parsed;
                if (try_parse_relaxed_json_object(inner, parsed)) {
                    ToolCall tc;
                    if (parse_tool_call_from_json_object(parsed, /*require_known_name=*/true,
                                                         turn_index, round, call_seq, tc)) {
                        cleaned.append(content, cursor, fstart - cursor);
                        out_calls.push_back(std::move(tc));
                        parsed_ok = true;
                        pass_extracted = true;
                        extracted_any = true;
                    }
                }
            }
            if (!parsed_ok) {
                cleaned.append(content, cursor, (fend + 3) - cursor);
            }
            cursor = fend + 3;
        }
        if (pass_extracted) content = trim_ws_copy(cleaned);
    }

    if (extracted_any) {
        content = trim_ws_copy(content);
    }
}

bool prompt_requires_tool_action(const std::string& prompt, AgentExecutionMode mode) {
    if (prompt.size() < 8u) return false;
    const std::string low = to_lower_ascii_copy(prompt);

    const bool has_read_action =
        low.find("leia ") != std::string::npos || low.find("ler ") != std::string::npos ||
        low.find("read ") != std::string::npos || low.find("liste ") != std::string::npos ||
        low.find("listar ") != std::string::npos || low.find("list ") != std::string::npos ||
        low.find("inspecion") != std::string::npos || low.find("analise o arquivo") != std::string::npos ||
        low.find("analise o codigo") != std::string::npos || low.find("analise o código") != std::string::npos ||
        low.find("procure ") != std::string::npos || low.find("busque ") != std::string::npos ||
        low.find("grep ") != std::string::npos || low.find("git status") != std::string::npos ||
        low.find("git diff") != std::string::npos || low.find("git log") != std::string::npos ||
        low.find("use a skill") != std::string::npos || low.find("carregue a skill") != std::string::npos ||
        low.find("load_skill") != std::string::npos;

    const bool has_write_or_exec_action =
        low.find("crie ") != std::string::npos || low.find("criar ") != std::string::npos ||
        low.find("create ") != std::string::npos || low.find("gere ") != std::string::npos ||
        low.find("gerar ") != std::string::npos || low.find("generate ") != std::string::npos ||
        low.find("implemente") != std::string::npos || low.find("implement ") != std::string::npos ||
        low.find("corrija") != std::string::npos || low.find("fix ") != std::string::npos ||
        low.find("edite") != std::string::npos || low.find("edit ") != std::string::npos ||
        low.find("altere") != std::string::npos || low.find("modifique") != std::string::npos ||
        low.find("refatore") != std::string::npos || low.find("refactor ") != std::string::npos ||
        low.find("escreva ") != std::string::npos || low.find("write ") != std::string::npos ||
        low.find("construa") != std::string::npos || low.find("build ") != std::string::npos ||
        low.find("desenvolva") != std::string::npos || low.find("rode ") != std::string::npos ||
        low.find("rodar ") != std::string::npos || low.find("execute ") != std::string::npos ||
        low.find("run ") != std::string::npos || low.find("compile") != std::string::npos ||
        low.find("compil") != std::string::npos || low.find("make test") != std::string::npos ||
        low.find("testar o ") != std::string::npos || low.find("testar a ") != std::string::npos ||
        low.find("teste o ") != std::string::npos || low.find("teste a ") != std::string::npos;

    if (mode == AgentExecutionMode::Plan) {
        return has_read_action;
    }
    return has_read_action || has_write_or_exec_action;
}

bool assistant_claimed_action_without_tools(const std::string& content) {
    if (content.size() < 16u) return false;
    const std::string low = to_lower_ascii_copy(content);
    static constexpr const char* kClaims[] = {
        "criei o arquivo", "arquivo criado", "salvei em", "salvei o arquivo",
        "escrevi o arquivo", "editei o arquivo", "alterei o arquivo", "atualizei o arquivo",
        "executei os testes", "rodei os testes", "compilei o", "implementei em",
        "i created ", "i wrote ", "i have created ", "i have updated ",
        "file has been created", "saved to ", "updated the file"
    };
    for (const char* c : kClaims) {
        if (low.find(c) != std::string::npos) return true;
    }
    if (content.find("```") != std::string::npos) {
        size_t lines = 0;
        for (char ch : content) {
            if (ch == '\n') ++lines;
        }
        if (lines >= 18u) return true;
    }
    return false;
}

// One-line command/target shown next to the tool name in the chat (never sent to the model).
std::string summarize_tool_target(const ToolCall& tc) {
    Json args;
    if (!Json::try_parse(tc.arguments_json, args) || !args.is_object()) return {};
    for (const char* key : {"cmd", "command", "path", "file_path", "file", "pattern", "query", "name", "id"}) {
        if (!args.has(key) || !args.get(key).is_string()) continue;
        std::string v = args.get(key).as_str();
        for (char& c : v) {
            if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        }
        if (v.size() > 200u) {
            size_t cut = 200u;
            while (cut > 0 && (static_cast<unsigned char>(v[cut]) & 0xC0u) == 0x80u) --cut;
            v.resize(cut);
        }
        return v;
    }
    return {};
}

bool is_parallel_read_only_tool(const std::string& name) {
    return name == "read_file" ||
           name == "read_file_hashline" ||
           name == "list_files" ||
           name == "search_files" ||
           name == "grep_files" ||
           name == "grep_search" ||
           name == "find_files" ||
           name == "read_artifact" ||
           name == "tool_search" ||
           name == "load_skill" ||
           name == "memory_recall" ||
           name == "repo_map" ||
           name == "lsp_diagnostics" ||
           name == "lsp_definition" ||
           name == "lsp_symbols";
}

bool is_verification_shell_command(const std::string& raw_cmd) {
    const std::string trimmed = trim_ws_copy(raw_cmd);
    if (trimmed.empty()) return false;

    auto lower_ascii = [](std::string_view s) {
        std::string out;
        out.reserve(s.size());
        for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        return out;
    };
    auto basename_of = [](const std::string& tok) {
        const size_t slash = tok.find_last_of("/\\");
        return slash == std::string::npos ? tok : tok.substr(slash + 1);
    };

    // Split into shell segments on unquoted ;, &&, ||, |, \n.
    // Reject commands containing unquoted `||` (e.g. `true || pytest` skips pytest; `pytest || true`
    // masks failure) or pipes/trailing commands that can hide the test exit code (`pytest ; true`).
    std::vector<std::string> segments;
    std::string cur;
    char quote = 0;
    bool esc = false;
    for (size_t i = 0; i < trimmed.size(); ++i) {
        const char c = trimmed[i];
        if (esc) { cur.push_back(c); esc = false; continue; }
        if (c == '\\' && quote != '\'') { cur.push_back(c); esc = true; continue; }
        if (quote) {
            if (c == quote) quote = 0;
            cur.push_back(c);
            continue;
        }
        if (c == '\'' || c == '"') { quote = c; cur.push_back(c); continue; }
        if (c == '|') {
            // Both `||` (short-circuit/masking) and `|` (POSIX /bin/sh returns rightmost status without pipefail)
            // can hide a failed or skipped test command.
            return false;
        }
        if (c == ';' || c == '\n' || (c == '&' && i + 1 < trimmed.size() && trimmed[i + 1] == '&')) {
            segments.push_back(cur);
            cur.clear();
            if (c == '&') ++i;
            continue;
        }
        cur.push_back(c);
    }
    if (!cur.empty()) segments.push_back(cur);
    if (segments.empty()) return false;

    auto segment_is_verify = [&](const std::string& seg) -> bool {
        // Tokenize preserving quoted chunks as single arguments (never promoting arg text to argv[0]).
        std::vector<std::string> toks;
        std::string tok;
        char q = 0;
        bool e = false;
        for (char c : seg) {
            if (e) { tok.push_back(c); e = false; continue; }
            if (c == '\\' && q != '\'') { e = true; continue; }
            if (q) { if (c == q) q = 0; else tok.push_back(c); continue; }
            if (c == '\'' || c == '"') { q = c; continue; }
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!tok.empty()) { toks.push_back(std::move(tok)); tok.clear(); }
            } else {
                tok.push_back(c);
            }
        }
        if (!tok.empty()) toks.push_back(std::move(tok));

        // Skip leading env assignments (FOO=bar) and benign wrapper prefixes (env, time, nice, timeout N).
        size_t i = 0;
        while (i < toks.size()) {
            const std::string& t = toks[i];
            if (t.find('=') != std::string::npos && !t.empty() &&
                (std::isalpha(static_cast<unsigned char>(t[0])) || t[0] == '_')) {
                ++i;
                continue;
            }
            const std::string b = lower_ascii(basename_of(t));
            if (b == "env" || b == "time" || b == "nice") {
                ++i;
                while (i < toks.size() && !toks[i].empty() && toks[i][0] == '-') ++i;
                continue;
            }
            if (b == "timeout") {
                ++i;
                while (i < toks.size() && !toks[i].empty() && toks[i][0] == '-') ++i;
                if (i < toks.size()) ++i; // duration operand
                continue;
            }
            break;
        }
        if (i >= toks.size()) return false;

        const std::string cmd0 = lower_ascii(basename_of(toks[i]));
        // Direct verification / test runner binaries (argv[0] only).
        static constexpr const char* kDirectRunners[] = {
            "test", "[", "ctest", "pytest", "py.test", "nosetests",
            "jest", "vitest", "mocha", "ava", "tap", "playwright",
            "phpunit", "rspec", "verify_bundle.sh"
        };
        for (const char* r : kDirectRunners) {
            if (cmd0 == r) return true;
        }
        if (cmd0.starts_with("test_")) return true;

        // Runner + subcommand / script verification.
        if (cmd0 == "make" || cmd0 == "gmake" || cmd0 == "ninja") {
            for (size_t k = i + 1; k < toks.size(); ++k) {
                const std::string a = lower_ascii(toks[k]);
                if (a == "test" || a == "check" || a.starts_with("test-") || a.starts_with("test_")) return true;
            }
            return false;
        }
        if (cmd0 == "cmake") {
            for (size_t k = i + 1; k < toks.size(); ++k) {
                if (toks[k] == "--build") return true;
            }
            return false;
        }
        if (cmd0 == "cargo" && i + 1 < toks.size()) {
            const std::string sub = lower_ascii(toks[i + 1]);
            return sub == "test" || sub == "check" || sub == "clippy";
        }
        if (cmd0 == "go" && i + 1 < toks.size()) {
            const std::string sub = lower_ascii(toks[i + 1]);
            return sub == "test" || sub == "vet";
        }
        if ((cmd0 == "npm" || cmd0 == "pnpm" || cmd0 == "yarn" || cmd0 == "bun") && i + 1 < toks.size()) {
            const std::string sub = lower_ascii(toks[i + 1]);
            if (sub == "test") return true;
            if (sub == "run" && i + 2 < toks.size()) {
                const std::string sc = lower_ascii(toks[i + 2]);
                return sc == "test" || sc.starts_with("test:") || sc.starts_with("test-");
            }
            return false;
        }
        if ((cmd0 == "mix" || cmd0 == "dotnet" || cmd0 == "mvn" || cmd0 == "gradle" ||
             cmd0 == "gradlew" || cmd0 == "bazel") && i + 1 < toks.size()) {
            const std::string sub = lower_ascii(toks[i + 1]);
            return sub == "test" || sub == "check";
        }
        if (cmd0 == "bash" || cmd0 == "sh") {
            for (size_t k = i + 1; k < toks.size(); ++k) {
                if (!toks[k].empty() && toks[k][0] == '-') return false; // `bash -c ...` is not a test script
                const std::string b = lower_ascii(basename_of(toks[k]));
                return b.starts_with("test_") || b == "verify_bundle.sh";
            }
            return false;
        }
        if (cmd0 == "python" || cmd0 == "python3" || cmd0.starts_with("python3.")) {
            for (size_t k = i + 1; k < toks.size(); ++k) {
                if (toks[k] == "-m" && k + 1 < toks.size()) {
                    const std::string mod = lower_ascii(toks[k + 1]);
                    return mod == "unittest" || mod == "pytest";
                }
                if (toks[k] == "-c" && k + 1 < toks.size()) {
                    return lower_ascii(toks[k + 1]).find("assert") != std::string::npos;
                }
                if (!toks[k].empty() && toks[k][0] != '-') {
                    const std::string b = lower_ascii(basename_of(toks[k]));
                    return b.starts_with("test_") || b.ends_with("_test.py");
                }
            }
            return false;
        }
        return false;
    };

    // Only the final executed segment determines the shell exit code in `/bin/sh` (`cd dir && pytest` passes;
    // `pytest ; true` does NOT).
    return segment_is_verify(segments.back());
}

void record_supervisor_result(supervisor::SupervisorTurnEvent& event, const ToolCall& tc,
                              const ToolResult& tr, const FileDiff& diff, bool preview_edits) {
    auto& rec = event.tool_calls.emplace_back();
    rec.tool_name = tc.name;
    rec.raw_args = tc.arguments_json;
    rec.has_exit_code = true;
    rec.exit_code = tr.exit_code;
    Json args;
    rec.is_json_malformed = !tc.arguments_json.empty() &&
                            (!Json::try_parse(tc.arguments_json, args) || !args.is_object());
    for (const char* key : {"path", "file_path", "file", "dir"}) {
        rec.target_path = args.get(key).as_str();
        if (!rec.target_path.empty()) break;
    }
    rec.is_read = is_parallel_read_only_tool(tc.name);
    rec.is_write = !preview_edits && tr.exit_code == 0 &&
                   (tc.name == "write_file" || tc.name == "edit_file" || tc.name == "edit_file_hashline");
    auto& evidence = event.evidence;
    if (rec.is_write) {
        if (diff.applied) rec.content_hash = Sha256::hash_hex(diff.after_content, 32);
        evidence.git_tree_changed = true;
        ++evidence.edits_since_start;
        if (!rec.target_path.empty()) evidence.touched_files.push_back(rec.target_path);
        // Keep the exit code for diagnostics, but the earlier green result no longer verifies this tree.
        evidence.last_test_after_last_edit = false;
    } else if (tc.name == "run_command") {
        // command_hint is only set on dispatch. L1 still inspects denied commands via raw_args.
        rec.command = tr.command_hint;
        rec.is_read = is_inspection_shell_command(rec.command);
        // Only genuine test/verification commands can clear or validate an edit; any non-zero exit
        // still records failure evidence so L5 catches claims of success after a failed command.
        const bool is_verify = is_verification_shell_command(rec.command);
        rec.is_test = is_verify || (tr.exit_code != 0 && !trim_ws_copy(rec.command).empty());
        if (rec.is_test) {
            evidence.has_test_run = true;
            ++evidence.tests_run_since_start;
            evidence.last_test_exit_code = tr.exit_code;
            evidence.last_test_after_last_edit = (tr.exit_code == 0 && is_verify);
        }
    }
}

thread_local int g_mako_subagent_depth = 0;

struct SubagentDepthGuard {
    SubagentDepthGuard() { ++g_mako_subagent_depth; }
    ~SubagentDepthGuard() { --g_mako_subagent_depth; }
};

bool prompt_likely_needs_harness2_tools(const std::string& prompt) {
    if (prompt.empty()) return false;
    std::string low;
    low.reserve(prompt.size());
    for (char c : prompt) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    static constexpr const char* kH2Hints[] = {
        "subagent", "sub-agent", "subagente", "especialista", "specialist",
        "deleg", "paralel", "parallel", "research", "architect", "verifier",
        "studio3d", "studio 3d", "letsmarketing", "warpgrid", "squad", "agenfk",
        "harness2", "experience.md", "record_lesson", "licao", "lição", "lesson",
        "jogo", "game", "sistema", "aplicativo", "plataforma", "dashboard", "multi-arquivo"
    };
    for (const char* kw : kH2Hints) {
        if (low.find(kw) != std::string::npos) return true;
    }
    return !Harness2Manager::build_deterministic_decomposition_plan(prompt, true).empty();
}

std::string truncate_bounded(const std::string& s, size_t max_bytes) {
    if (s.size() <= max_bytes) return s;
    return s.substr(0, max_bytes) + "\n... [truncado em " + std::to_string(max_bytes) + " B]";
}

} // namespace

AgentEngine::AgentEngine(HarnessConfig cfg, std::shared_ptr<LlmProvider> provider)
    : cfg_(std::move(cfg)),
      cockpit_(cfg_),
      guardian_(cfg_.block_alignment, cfg_.strict_freeze),
      compactor_(cfg_.workspace_dir, cfg_.harness_dir),
      policy_(cfg_),
      hooks_(cfg_),
      tools_(cfg_),
      provider_(std::move(provider)),
      default_max_tool_rounds_(std::max(1, cfg_.max_tool_rounds)),
      execution_mode_(cfg_.execution_mode) {
    cfg_.max_tool_rounds = default_max_tool_rounds_;
    if (!provider_) {
        if (cfg_.provider == "mock") {
            provider_ = std::make_shared<MockProvider>();
        } else {
            provider_ = std::make_shared<OpenAICompatProvider>();
        }
    }
    if (!cfg_.gguf_path.empty()) {
        (void)tokenizer_.load_gguf_vocab(cfg_.gguf_path);
    }
    (void)ledger_.open(cfg_.workspace_dir, cfg_.harness_dir);
    (void)memory_.open(cfg_.workspace_dir);
    harness2_.configure(cfg_.workspace_dir, home_directory());
    // Sprint P1: attach lazy MCP stdio runtime manager (0 child processes until explicitly invoked)
    {
        auto mcp_mgr = std::make_shared<McpRuntimeManager>();
        (void)mcp_mgr->discover_servers(cfg_.workspace_dir);
        tools_.attach_mcp_manager(std::move(mcp_mgr));
    }
    // Sprint P2: attach lazy on-demand LSP stdio manager (0 child processes at startup)
    {
        auto lsp_mgr = std::make_shared<LspManager>(cfg_.workspace_dir);
        tools_.attach_lsp_manager(std::move(lsp_mgr));
    }
    cockpit_.set_platform_name(platform_kind_name(detect_platform()));
    // MachineHealth /proc & PSI polling stays OFF by default (0% background CPU until user opens AgentCenter Mini).
    freeze_default_prefix();
}

namespace {

bool is_live_local_warpgrid(const HarnessConfig& cfg, const std::shared_ptr<LlmProvider>& prov) {
    if (!prov || dynamic_cast<const MockProvider*>(prov.get()) != nullptr) return false;
    return cfg.provider == "warpgrid" ||
           cfg.endpoint.find("127.0.0.1") != std::string::npos ||
           cfg.endpoint.find("localhost") != std::string::npos;
}

bool prompt_likely_needs_tools(const std::string& prompt) {
    if (prompt.empty()) return false;
    if (prompt.find('/') != std::string::npos || prompt.find('\\') != std::string::npos) return true;
    std::string low;
    low.reserve(prompt.size());
    for (char c : prompt) low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    static constexpr const char* kHints[] = {
        "arquivo", "file", "pasta", "dir", "codigo", "code", "git", "branch", "commit", "diff",
        "build", "compil", "make", "test", "bug", "erro", "error", "corrig", "fix", "edit",
        "crie", "criar", "create", "gere", "gerar", "generate", "faca", "faça", "monte", "construa", "desenvolv",
        "escrev", "write", "leia", "ler", "read", "abre", "abrir", "open",
        "rode", "rodar", "exec", "run ", "cmd", "shell", "bash", "grep", "busc", "search", "find",
        "liste", "listar", "list ", "ls ", "analis", "audit", "refator", "implement", "inspec",
        "jogo", "game", "html", "svg", "canvas", "webgl", "three", "3d", "app", "site", "pagina", "script", "programa",
        "skill", "mcp", "tool", "plugin", "lsp", "memoria", "memory", "lembr", "projeto", "repo",
        ".cpp", ".hpp", ".py", ".ts", ".js", ".json", ".toml", ".md", ".sh", ".rs", ".go"
    };
    for (const char* kw : kHints) {
        if (low.find(kw) != std::string::npos) return true;
    }
    return false;
}

} // namespace

void AgentEngine::freeze_static_prefix(const std::string& system_prompt) {
    system_prompt_ = system_prompt;
    // Fix B1 (Deferred Tool Index): freeze ONLY a compact deterministic sorted 1-line tool index
    // in Zone 1 instead of duplicating full JSON tool schemas that are sent via native req["tools"]
    // or loaded on-demand via tool_search (saves 1.5K-4K+ tokens per session with zero duplication).
    const bool slim_local = is_live_local_warpgrid(cfg_, provider_);
    auto compact_idx = tools_.get_compact_tool_index(/*include_extended=*/!slim_local);
    if (!slim_local) {
        compact_idx.emplace_back("memory_forget", "Soft-delete an obsolete memory entry by ID");
        compact_idx.emplace_back("memory_recall", "Search sovereign memory store for prior facts/decisions");
        compact_idx.emplace_back("memory_store", "Persist a verified fact, rule, or decision in memory");
        compact_idx.emplace_back("memory_supersede", "Replace an existing memory entry with updated truth");
    }

    auto fr = guardian_.freeze_static_prefix_indexed(system_prompt_, compact_idx, tokenizer_);
    frozen_prefix_ = fr.aligned_prefix;
    cockpit_.record_prefix_state(
        fr.token_count, fr.num_blocks,
        guardian_.mutation_count(), guardian_.last_mutation_block(), guardian_.last_mutation_reason());
    refresh_context_count();
}

TokenBudgetPlan AgentEngine::apply_model_token_budget(uint32_t user_hard_override, uint32_t user_eff_override) {
    auto plan = compute_optimal_token_budget(cfg_.model_name, user_hard_override, user_eff_override);
    cfg_.ctx_hard_limit             = plan.hard_ctx;
    cfg_.ctx_effective_limit        = plan.effective_ctx;
    cfg_.prune_threshold_tokens     = plan.prune_threshold;
    cfg_.auto_handoff_effective_pct = plan.auto_handoff_pct;
    cockpit_.set_limits(cfg_.ctx_hard_limit, cfg_.ctx_effective_limit);
    return plan;
}

void AgentEngine::set_workspace_dir(const std::string& new_dir) {
    const std::string dir = new_dir.empty() ? std::string(".") : new_dir;
    cfg_.workspace_dir = dir;
    tools_.set_workspace_dir(dir);
    if (auto* lsp = tools_.lsp_manager()) {
        lsp->set_workspace_dir(dir);
    }
    policy_.set_workspace_dir(dir);
    hooks_.set_cwd(dir);
    compactor_.configure(dir, cfg_.harness_dir);
    (void)ledger_.open(dir, cfg_.harness_dir);
    (void)memory_.open(dir);
    harness2_.configure(dir, home_directory());
    skills_ = discover_skills(dir, home_directory());
    tools_.set_discovered_skills(skills_);
}

void AgentEngine::poll_warpgrid_status(bool collect_machine_metrics, warpgrid::WarpGridSnapshot* snapshot) {
    if (collect_machine_metrics) {
        cockpit_.update_machine_health(sample_machine_health());
        auto hage = handoff_index_.lookup(cfg_.workspace_dir);
        cockpit_.set_handoff_age(hage.age_min, is_handoff_due(cockpit_.snapshot(), hage));
    }
    if (snapshot) snapshot->online = false;
    if (!provider_) return;
    std::string status_json;
    if (provider_->poll_status(cfg_, status_json) && !status_json.empty()) {
        // Normalize both flat v1 and nested WarpGrid SPEC-15A /status payloads so live_tok_per_sec
        // is preferred over historical decode_tok_per_sec and flat keys also populate CockpitSnapshot.
        Json root;
        if (Json::try_parse(status_json, root) && root.is_object()) {
            // Sync real server max_seq_len in BOTH directions (up or down) whenever user changes context!
            if (root.has("max_seq_len") && root.get("max_seq_len").is_number()) {
                const uint32_t srv_max = static_cast<uint32_t>(std::max<int64_t>(0, root.get("max_seq_len").as_int(0)));
                if (srv_max >= 2048u && cfg_.ctx_hard_limit != srv_max) {
                    cfg_.ctx_hard_limit = srv_max;
                    const uint32_t eff_cap = std::max<uint32_t>(2048u, (srv_max * 3u) / 4u);
                    cfg_.ctx_effective_limit = eff_cap;
                    cockpit_.set_limits(cfg_.ctx_hard_limit, cfg_.ctx_effective_limit);
                }
            }
            if (!root.has("kv_cache") || !root.get("kv_cache").is_object()) {
                if (root.has("kv_blocks_used") || root.has("kv_blocks_total")) {
                    Json kv = Json::object();
                    if (root.has("kv_blocks_used"))  kv["blocks_used"]  = root.get("kv_blocks_used");
                    if (root.has("kv_blocks_total")) kv["blocks_total"] = root.get("kv_blocks_total");
                    root["kv_cache"] = std::move(kv);
                }
            }
            if (root.has("latency") && root.get("latency").is_object()) {
                Json lat = root.get("latency");
                if (lat.has("live_tok_per_sec") && lat.get("live_tok_per_sec").is_number() &&
                    lat.get("live_tok_per_sec").as_num(0.0) > 0.0) {
                    lat["decode_tok_per_sec"] = lat.get("live_tok_per_sec");
                    root["latency"] = std::move(lat);
                }
            } else if (root.has("decode_tps") || root.has("decode_tok_s")) {
                Json lat = Json::object();
                if (root.has("decode_tps"))        lat["decode_tok_per_sec"] = root.get("decode_tps");
                else if (root.has("decode_tok_s")) lat["decode_tok_per_sec"] = root.get("decode_tok_s");
                root["latency"] = std::move(lat);
            }
            if (!root.has("backend") && root.has("runtime_profile") && root.get("runtime_profile").is_object()) {
                const Json& rp = root.get("runtime_profile");
                if (rp.has("weight_format") && rp.get("weight_format").is_string()) {
                    root["backend"] = rp.get("weight_format").as_str();
                }
            }
            if (snapshot) (void)warpgrid::parse_warpgrid_snapshot(root, *snapshot);
            cockpit_.update_from_warpgrid_status(root.dump());
            // Mirror tightened HiCache safe ceiling back into cfg_.ctx_effective_limit
            const auto hsnap = cockpit_.snapshot();
            if (hsnap.hicache_safe_token_limit >= 2048u &&
                (cfg_.ctx_effective_limit == 0 || hsnap.hicache_safe_token_limit < cfg_.ctx_effective_limit)) {
                cfg_.ctx_effective_limit = hsnap.hicache_safe_token_limit;
            }
            // WarpGrid reports vision_enabled=false when the loaded checkpoint has no vision encoder.
            const int vis = parse_status_vision_enabled(root);
            if (vis >= 0) set_vision_input_disabled(vis == 0);
        } else {
            cockpit_.update_from_warpgrid_status(status_json);
        }
    }
    cockpit_.set_mcp_ok(static_cast<uint32_t>(tools_.mcp_server_count()));
}

namespace {

std::string vision_capability_key(const HarnessConfig& c) {
    return c.endpoint + "\n" + c.model_name;
}

bool history_has_vision_refs(const std::vector<Message>& history) {
    for (const auto& m : history) {
        if (m.role != Role::User) continue;
        for (const auto& r : extract_media_refs_from_text(m.content)) {
            if (r.kind == "image" || r.kind == "video") return true;
        }
    }
    return false;
}

} // namespace

bool AgentEngine::vision_input_known_disabled() const {
    return !vision_disabled_key_.empty() && vision_disabled_key_ == vision_capability_key(cfg_);
}

void AgentEngine::set_vision_input_disabled(bool disabled) {
    vision_disabled_key_ = disabled ? vision_capability_key(cfg_) : std::string();
}

size_t AgentEngine::sanitize_history_vision_media() {
    size_t total = 0;
    for (auto& m : history_) {
        if (m.role != Role::User) continue;
        size_t n = 0;
        std::string clean = strip_vision_media_from_text(m.content, &n);
        if (n == 0) continue;
        m.content     = std::move(clean);
        m.token_count = tokenizer_.count_message_tokens(m);
        total += n;
    }
    if (total > 0) refresh_context_count();
    return total;
}

bool AgentEngine::is_diff_applied(size_t idx) const {
    return idx < pending_diffs_.size() && pending_diffs_[idx].applied;
}

bool AgentEngine::is_diff_accepted(size_t idx) const {
    if (idx >= pending_diffs_.size()) return false;
    if (is_diff_applied(idx)) return true;
    const auto& hunks = pending_diffs_[idx].hunks;
    if (hunks.empty()) return false;
    for (const auto& h : hunks) {
        if (h.decision != HunkDecision::Accepted) return false;
    }
    return true;
}

bool AgentEngine::accept_diff(size_t idx, std::string* err_out) {
    if (idx >= pending_diffs_.size()) {
        if (err_out) *err_out = "diff index out of range";
        return false;
    }

    FileDiff& diff = pending_diffs_[idx];
    if (diff.applied) {
        // Idempotent no-op: already written to disk; mark accepted without clobbering newer edits.
        for (auto& h : diff.hunks) {
            if (h.decision == HunkDecision::Pending) {
                h.decision = HunkDecision::Accepted;
            }
        }
        return true;
    }

    // Save prior decisions in case apply_diff fails (e.g. TOCTOU conflict).
    std::vector<HunkDecision> prev_decisions;
    prev_decisions.reserve(diff.hunks.size());
    for (auto& h : diff.hunks) {
        prev_decisions.push_back(h.decision);
        if (h.decision == HunkDecision::Pending) {
            h.decision = HunkDecision::Accepted;
        }
    }

    if (!tools_.apply_diff(diff, err_out)) {
        for (size_t i = 0; i < prev_decisions.size(); ++i) {
            diff.hunks[i].decision = prev_decisions[i];
        }
        return false;
    }

    diff.applied = true;
    int start_l = diff.hunks.empty() ? 1 : diff.hunks.front().new_start;
    int end_l   = diff.hunks.empty() ? 1 : (diff.hunks.back().new_start + diff.hunks.back().new_count);
    ledger_.record_edited_file(diff.path, start_l, end_l, "accepted diff");
    return true;
}

size_t AgentEngine::accept_all_diffs(std::string* err_out) {
    size_t applied_count = 0;
    std::string combined_err;
    for (size_t i = 0; i < pending_diffs_.size(); ++i) {
        if (pending_diffs_[i].applied) {
            // Already on disk: ensure hunks reflect accepted without touching disk.
            for (auto& h : pending_diffs_[i].hunks) {
                if (h.decision == HunkDecision::Pending) h.decision = HunkDecision::Accepted;
            }
            continue;
        }
        // Skip diffs where every hunk was explicitly rejected.
        bool any_non_rejected = pending_diffs_[i].hunks.empty();
        for (const auto& h : pending_diffs_[i].hunks) {
            if (h.decision != HunkDecision::Rejected) {
                any_non_rejected = true;
                break;
            }
        }
        if (!any_non_rejected) continue;

        std::string single_err;
        if (accept_diff(i, &single_err)) {
            ++applied_count;
        } else if (!single_err.empty()) {
            if (!combined_err.empty()) combined_err += "; ";
            combined_err += single_err;
        }
    }
    if (err_out && !combined_err.empty()) {
        *err_out = combined_err;
    }
    return applied_count;
}

bool AgentEngine::reject_diff(size_t idx, std::string* err_out) {
    if (idx >= pending_diffs_.size()) {
        if (err_out) *err_out = "diff index out of range";
        return false;
    }
    if (pending_diffs_[idx].applied) {
        if (err_out) {
            *err_out = "diff already applied to disk (use restore_checkpoint to revert): " +
                       pending_diffs_[idx].path;
        }
        return false;
    }
    for (auto& h : pending_diffs_[idx].hunks) {
        h.decision = HunkDecision::Rejected;
    }
    return true;
}

bool AgentEngine::discard_diff(size_t idx) {
    if (idx >= pending_diffs_.size()) return false;
    pending_diffs_.erase(pending_diffs_.begin() + static_cast<std::ptrdiff_t>(idx));
    return true;
}

void AgentEngine::restore_history(const std::vector<Message>& prior_msgs) {
    // Keep Zone 1 System prefix intact, clear any stale post-system turns, then append restored turns.
    std::vector<Message> preserved_sys;
    for (const auto& m : history_) {
        if (m.role == Role::System) {
            preserved_sys.push_back(m);
        } else {
            break;
        }
    }
    history_ = std::move(preserved_sys);
    uint32_t max_turn = 0;
    for (const auto& src : prior_msgs) {
        if (src.role == Role::System) continue;
        Message m = src;
        if (m.timestamp_ms == 0) m.timestamp_ms = now_ms();
        if (m.token_count == 0) m.token_count = tokenizer_.count_message_tokens(m);
        if (m.turn_index > max_turn) max_turn = m.turn_index;
        history_.push_back(std::move(m));
    }
    if (max_turn >= turn_index_) turn_index_ = max_turn;
    refresh_context_count();
}

bool AgentEngine::apply_pending_diff(const std::string& path, std::string* err_out) {
    for (size_t i = 0; i < pending_diffs_.size(); ++i) {
        if (pending_diffs_[i].path != path) continue;

        if (pending_diffs_[i].applied) {
            // Already written to disk (e.g. preview_edits=false): idempotent no-op without clobbering.
            pending_diffs_.erase(pending_diffs_.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }

        auto& diff = pending_diffs_[i];
        bool any_decided = false;
        for (const auto& h : diff.hunks) {
            if (h.decision != HunkDecision::Pending) {
                any_decided = true;
                break;
            }
        }
        std::vector<HunkDecision> prev_decisions;
        if (!any_decided) {
            // Caller invoked apply_pending_diff without pre-marking individual hunks on
            // AgentEngine's live diff (e.g. TUI copy): accept all pending hunks so we write
            // after_content instead of silently overwriting with before_content!
            prev_decisions.reserve(diff.hunks.size());
            for (auto& h : diff.hunks) {
                prev_decisions.push_back(h.decision);
                h.decision = HunkDecision::Accepted;
            }
        }

        if (!tools_.apply_diff(diff, err_out)) {
            if (!prev_decisions.empty()) {
                for (size_t k = 0; k < prev_decisions.size(); ++k) {
                    diff.hunks[k].decision = prev_decisions[k];
                }
            }
            return false;
        }

        diff.applied = true;
        int start_l = diff.hunks.empty() ? 1 : diff.hunks.front().new_start;
        int end_l   = diff.hunks.empty() ? 1 : (diff.hunks.back().new_start + diff.hunks.back().new_count);
        ledger_.record_edited_file(path, start_l, end_l, "accepted hunk diff");
        pending_diffs_.erase(pending_diffs_.begin() + static_cast<std::ptrdiff_t>(i));
        return true;
    }
    if (err_out) *err_out = "no pending diff for " + path;
    return false;
}

HandoffPacket AgentEngine::trigger_handoff(const TurnCallbacks& cb, bool due_to_hicache) {
    auto count_fn = [this](const std::string& s) { return tokenizer_.count_tokens(s); };
    auto smol_fn  = [this](const std::string& prompt) -> std::string {
        if (!provider_) return "";
        std::string err;
        return provider_->complete_smol(prompt, cfg_, err);
    };
    HandoffPacket pkt;
    (void)memory_.consolidate_from_ledger(ledger_, cfg_.model_name);
    auto note = compactor_.perform_seamless_compaction(
        history_, ledger_, guardian_.frozen_token_count(), count_fn, smol_fn, 4, &pkt, cfg_);
    if (pkt.prev_ctx_tokens > pkt.new_ctx_tokens) {
        cockpit_.record_compaction_savings(static_cast<uint64_t>(pkt.prev_ctx_tokens - pkt.new_ctx_tokens));
    }
    cockpit_.record_handoff(due_to_hicache);
    (void)hooks_.run_on_handoff(pkt);
    refresh_context_count();
    if (cb.on_log && !note.banner_text.empty()) cb.on_log(note.banner_text);
    if (cb.on_auto_handoff) cb.on_auto_handoff(pkt);
    if (cb.on_cockpit_update) cb.on_cockpit_update(cockpit_.snapshot());
    return pkt;
}

PickupResult AgentEngine::auto_pickup_latest_handoff(bool inject_into_history) {
    auto count_fn = [this](const std::string& s) { return tokenizer_.count_tokens(s); };
    PickupResult pk = ThreeTierCompactor::auto_pickup_latest(cfg_.workspace_dir, ledger_, count_fn);
    if (pk.found && inject_into_history && !pk.pickup_message.empty()) {
        Message pm;
        pm.role         = Role::User;
        pm.content      = pk.pickup_message;
        pm.turn_index   = turn_index_;
        pm.timestamp_ms = now_ms();
        pm.token_count  = tokenizer_.count_message_tokens(pm);
        history_.push_back(std::move(pm));
        refresh_context_count();
    }
    return pk;
}

const char* turn_stop_reason_name(TurnStopReason reason) noexcept {
    switch (reason) {
        case TurnStopReason::Completed:       return "Completed";
        case TurnStopReason::MaxToolRounds:   return "MaxToolRounds";
        case TurnStopReason::LoopGuardWrapup: return "LoopGuardWrapup";
        case TurnStopReason::Cancelled:       return "Cancelled";
        case TurnStopReason::Error:           return "Error";
    }
    return "Error";
}

AgentEngine::TurnResult AgentEngine::run_turn(const std::string& user_prompt,
                                              const TurnCallbacks& cb,
                                              int max_tool_rounds,
                                              bool preview_edits) {
    std::error_code ec;
    const auto root = std::filesystem::weakly_canonical(cfg_.workspace_dir.empty() ? "." : cfg_.workspace_dir, ec);
    const std::string workspace = ec ? cfg_.workspace_dir : root.string();
    const std::string session_id = cfg_.resume_session_id.empty()
        ? "workspace-" + Sha256::hash_hex(workspace, 16) : cfg_.resume_session_id;
    const auto& ctx = supervisor_funnel_.context();
    if (ctx.session_id != session_id || ctx.workspace_root != workspace) {
        supervisor::SessionContextMeta meta;
        meta.session_id = meta.trajectory_id = session_id;
        meta.workspace_root = workspace;
        meta.allowed_scope_paths.push_back(workspace);
        meta.objective_text = user_prompt;
        supervisor_funnel_.begin_session(std::move(meta));
        supervisor_start_ = std::chrono::steady_clock::now();
    }

    // One exit for supervision, including cancellation, provider errors and forced wrap-ups.
    const auto before = cockpit_.snapshot();
    supervisor::SupervisorTurnEvent ev;
    auto res = run_tool_rounds(user_prompt, cb, max_tool_rounds, preview_edits, ev);
    if (!res.ok) {
        res.stop_reason = cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)
                            ? TurnStopReason::Cancelled : TurnStopReason::Error;
    }
    ev.turn_index = turn_index_;
    ev.elapsed_wall_sec = std::chrono::duration<double>(std::chrono::steady_clock::now() - supervisor_start_).count();
    ev.input_tokens = res.cockpit.total_reread_tokens - before.total_reread_tokens;
    ev.cache_read_tokens = res.cockpit.total_cached_tokens - before.total_cached_tokens;
    ev.output_tokens = res.cockpit.total_output_tokens - before.total_output_tokens;
    ev.cumulative_cost_usd = res.cockpit.session_cost_usd;
    ev.assistant_text = res.assistant_text;
    ev.just_compacted = res.handoff_triggered;
    if (res.ok && ev.tool_calls.empty() && ev.assistant_text.size() >= 80) ev.delta_progress = 0.6;
    ev.has_warpgrid = ev.warpgrid.online;
    res.last_test_passed_after_edit = ev.evidence.last_test_after_last_edit && ev.evidence.last_test_exit_code == 0;
    res.supervisor_verdict = supervisor_funnel_.evaluate(ev);
    const auto& dec = res.supervisor_verdict;
    const auto& l5 = dec.layers[4];
    if (dec.is_alert() || l5.triggered) {
        res.supervisor_alert = "[⚠ Supervisor " + std::string(supervisor::layer_name(dec.triggered_layer)) +
                               "] " + dec.reason;
        // L7 selects only the highest score. Preserve an independent L5 mismatch as well.
        if (l5.triggered && dec.triggered_layer != l5.layer) res.supervisor_alert += " | " + l5.reason;
        if (cb.on_log) cb.on_log("[supervisor] " + std::string(supervisor::action_name(dec.action)) +
                                 " " + dec.signal_code + " " + res.supervisor_alert);
    }
    return res;
}

AgentEngine::TurnResult AgentEngine::run_tool_rounds(const std::string& user_prompt,
                                                     const TurnCallbacks& cb,
                                                     int max_tool_rounds,
                                                     bool preview_edits,
                                                     supervisor::SupervisorTurnEvent& event) {
    TurnResult res;
    ++turn_index_;

    // Append user message to append-only history (Zone 2).
    Message um;
    um.role         = Role::User;
    um.content      = user_prompt;
    um.turn_index   = turn_index_;
    um.timestamp_ms = now_ms();
    um.token_count  = tokenizer_.count_message_tokens(um);
    history_.push_back(std::move(um));
    refresh_context_count();

    auto count_fn = [this](const std::string& s) { return tokenizer_.count_tokens(s); };
    const bool slim_local_turn = is_live_local_warpgrid(cfg_, provider_);
    if (slim_local_turn) {
        // Refresh live WarpGrid HiCache telemetry BEFORE deciding compaction/handoff
        poll_warpgrid_status(false, &event.warpgrid);
    }
    // Pre-flight vision guard: the active checkpoint is known to be text-only, so image attachments
    // become a short text notice in history (never sent as image_url, never re-sent later).
    if (vision_input_known_disabled()) {
        const size_t omitted = sanitize_history_vision_media();
        if (omitted > 0 && cb.on_log) {
            cb.on_log("[vision] Modelo ativo sem encoder de visao (vision_enabled=false): " +
                      std::to_string(omitted) +
                      " imagem(ns) omitida(s) do envio; o texto do pedido segue normalmente.");
        }
    }
    const std::string turn_recall_block = memory_.build_dynamic_recall_block(
        RecallQuery{user_prompt, {}, "", true, true, false, 5}, 1800);
    const std::string turn_experience_block = harness2_.build_situational_experience_block(
        user_prompt, 3u, slim_local_turn ? 600u : 1200u);

    // Deterministic sticky session cache key (WarpGrid RadixPrefixCache + OpenAI/OpenRouter prompt_cache_key)
    std::string session_cache_key;
    {
        Sha256 h;
        h.update("mako-v4-session-cache\n");
        h.update(cfg_.model_name);
        h.update("\n");
        h.update(frozen_prefix_);
        session_cache_key = "mako-" + Sha256::hex(h.finalize(), 24);
    }

    const int configured_rounds =
        (cfg_.max_tool_rounds > 0) ? cfg_.max_tool_rounds : default_max_tool_rounds_;
    const int effective_max_rounds =
        (max_tool_rounds < 0) ? std::max(1, configured_rounds) : std::max(0, max_tool_rounds);
    int tool_batches_executed = 0;
    int trunc_recoveries = 0;
    int loop_recoveries = 0;
    int overflow_recoveries = 0;
    int vision_recoveries = 0;
    static constexpr int kMaxVisionRecoveries   = 1;
    static constexpr int kMaxTruncRecoveries    = 2;
    static constexpr int kMaxLoopRecoveries     = 2;
    static constexpr int kMaxOverflowRecoveries = 2;
    static constexpr int kMaxToolForceRetries   = 2;
    int tool_force_retries = 0;
    uint32_t round_max_output = (cfg_.max_output_tokens > 0) ? cfg_.max_output_tokens : 8192u;
    float round_temp_override = -1.0f;
    float round_dry_override = -1.0f;
    int   round_think_budget_override = 0;
    int   round_reserve_answer_override = 0;
    std::string trunc_recovery_nudge;
    bool force_tools_next_round = false;
    bool force_tool_choice_required = false;
    bool prev_round_emitted_text = false;
    char last_emitted_char = '\0';
    std::string accumulated_assistant_text;

    // Deterministic Zero-Token Skill Auto-Loader (only on top-level turns — never pollute focused sub-agents!)
    std::vector<std::string> auto_activated_skills;
    const std::string turn_auto_skills_block =
        (g_mako_subagent_depth == 0)
            ? build_auto_loaded_skills_block(
                  skills_, user_prompt,
                  /*max_skills=*/2u,
                  /*max_bytes_per_skill=*/slim_local_turn ? 2400u : 3200u,
                  &auto_activated_skills)
            : std::string{};
    if (!auto_activated_skills.empty() && cb.on_log) {
        std::string names;
        for (size_t i = 0; i < auto_activated_skills.size(); ++i) {
            if (i > 0) names += ", ";
            names += auto_activated_skills[i];
        }
        cb.on_log("[skills] auto-ativadas " + std::to_string(auto_activated_skills.size()) +
                  " skill(s) (de " + std::to_string(skills_.size()) + " carregadas): " + names);
    }

    // Automatic Squad Multi-Agent Orchestration (Arquiteto -> Builder -> Verificador)
    // Activates on complex multi-file missions in live sessions (never inside nested subagents or MockProvider unit tests).
    const bool is_mock_turn =
        (cfg_.provider == "mock") || (dynamic_cast<const MockProvider*>(provider_.get()) != nullptr);
    const std::string initial_decomp_plan =
        Harness2Manager::build_deterministic_decomposition_plan(user_prompt, slim_local_turn);
    const bool explicit_squad =
        (user_prompt.rfind("/squad", 0) == 0 || user_prompt.rfind("[SQUAD]", 0) == 0);
    const bool squad_mission_active =
        (g_mako_subagent_depth == 0) &&
        !is_mock_turn &&
        (execution_mode_ != AgentExecutionMode::Plan) &&
        (effective_max_rounds >= 6) &&
        (!initial_decomp_plan.empty() || explicit_squad);

    std::string squad_architect_blueprint;
    if (squad_mission_active && !(cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed))) {
        const uint32_t ctx_k = ((cfg_.ctx_hard_limit > 0) ? cfg_.ctx_hard_limit : 131072u) / 1024u;
        if (cb.on_log) {
            cb.on_log("[squad] Missao Squad ativada (ctx " + std::to_string(ctx_k) +
                      "K) — dividindo em 3 sub-sessoes: Arquiteto -> Builder -> Verificador");
            cb.on_log("[agente:architect] Sub-sessao isolada iniciada: desenhando modulos, arquivos e contratos...");
        }
        ledger_.set_plan_steps({
            PlanStep{"squad-1", "Arquiteto: desenhar arquitetura e contratos", StepStatus::InProgress},
            PlanStep{"squad-2", "Builder: implementar modulos no workspace", StepStatus::Pending},
            PlanStep{"squad-3", "Verificador: auditar arquivos e sintaxe", StepStatus::Pending},
        });
        const std::string arch_prompt =
            "Voce e o Arquiteto da Missao Squad. NAO escreva codigo completo ainda. "
            "Em no maximo 12 linhas objetivas, defina:\n"
            "1) Pasta destino e lista exata de arquivos a criar (4 a 6 arquivos modulares)\n"
            "2) Responsabilidade e contrato (funcoes/globais exportadas) de cada arquivo\n"
            "3) Ordem de criacao e checagem final.\n\nPedido do usuario:\n" + user_prompt;
        auto arch_res = run_specialist_subagent("architect", arch_prompt, /*force_read_only=*/true, cb);
        if (arch_res.ok && !arch_res.output.empty()) {
            squad_architect_blueprint = truncate_bounded(arch_res.output, 1600u);
            if (cb.on_log) {
                cb.on_log("[agente:architect] Blueprint aprovado em sub-sessao isolada (" +
                          std::to_string(squad_architect_blueprint.size()) + " B) · +25 XP");
            }
        } else if (cb.on_log) {
            cb.on_log("[agente:architect] Seguindo direto para o Builder com decomposicao deterministica.");
        }
        ledger_.set_plan_steps({
            PlanStep{"squad-1", "Arquiteto: desenhar arquitetura e contratos", StepStatus::Done},
            PlanStep{"squad-2", "Builder: implementar modulos no workspace", StepStatus::InProgress},
            PlanStep{"squad-3", "Verificador: auditar arquivos e sintaxe", StepStatus::Pending},
        });
        if (cb.on_log) {
            cb.on_log("[agente:builder] Iniciando construcao dos modulos no workspace...");
        }
    }

    auto is_warpgrid_loop_note = [](const std::string& txt) -> bool {
        size_t s = 0;
        while (s < txt.size() && std::isspace(static_cast<unsigned char>(txt[s]))) ++s;
        std::string low;
        low.reserve(std::min<size_t>(txt.size() - s, 80u));
        for (size_t i = s; i < txt.size() && low.size() < 80u; ++i) {
            low.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(txt[i]))));
        }
        return low.rfind("[warpgrid] stopped a repetition loop", 0) == 0 ||
               low.rfind("[warpgrid] stopped repetition loop", 0) == 0 ||
               low.rfind("[warpgrid] loop detected", 0) == 0;
    };

    auto is_context_overflow_error = [](const std::string& e) -> bool {
        std::string low = e;
        for (char& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return low.find("context") != std::string::npos ||
               low.find("max_seq_len") != std::string::npos ||
               low.find("too many tokens") != std::string::npos ||
               low.find("prompt is too long") != std::string::npos ||
               low.find("sequence length") != std::string::npos ||
               low.find("n_ctx") != std::string::npos ||
               low.find("kv cache") != std::string::npos;
    };

    // Build turn-stable context suffix ONCE before round 0 (skills + architect blueprint + decomposition + protocol)
    // and keep it byte-identical across ALL tool rounds (0..N) of this turn so WarpGrid RadixPrefixCache hits
    // ~95%+ on round 0 -> round 1 -> ... -> round N (instead of busting cache when an ephemeral round-0 tail vanishes!).
    std::string turn_stable_tail;
    {
        auto gs = ledger_.capture_git_state();
        if (gs.is_git_repo) {
            turn_stable_tail = "[live_git branch=" + gs.branch + " head=" + gs.head_sha +
                               " mod=" + std::to_string(gs.modified_files.size()) + "]";
        }
        if (!turn_recall_block.empty()) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail += turn_recall_block;
        }
        if (!turn_experience_block.empty()) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail += turn_experience_block;
        }
        if (!turn_auto_skills_block.empty()) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail += turn_auto_skills_block;
        }
        if (!squad_architect_blueprint.empty()) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail += "[SQUAD:ARCHITECT_BLUEPRINT]\n"
                                "Siga exatamente este blueprint definido pela sub-sessao Arquiteto (crie todos os arquivos listados com write_file):\n" +
                                squad_architect_blueprint;
        }
        if (!initial_decomp_plan.empty() && g_mako_subagent_depth == 0) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail += initial_decomp_plan;
        }
        if (slim_local_turn && g_mako_subagent_depth == 0 &&
            prompt_requires_tool_action(user_prompt, execution_mode_)) {
            if (!turn_stable_tail.empty()) turn_stable_tail += "\n\n";
            turn_stable_tail +=
                "[HARNESS:TOOL_PROTOCOL]\n"
                "Use tools reais (write_file, edit_file, read_file, run_command, grep_search, list_files, load_skill, invoke_subagent) "
                "para executar a tarefa no workspace. NAO cole codigo no chat no lugar de chamar write_file/edit_file. "
                "Pense de forma ultra-concisa (max 4 linhas) e chame write_file imediatamente — NUNCA rascunhe codigo inteiro dentro do pensamento. "
                "Se necessario, voce tambem pode emitir: <tool_call>{\"name\":\"write_file\",\"arguments\":{\"path\":\"...\",\"content\":\"...\"}}</tool_call>";
        }
    }
    // Keep the tail on the message itself: the guardian re-appends it on every later turn, so this
    // user message's wire bytes never change and the warm prefix after it survives turn 2..N.
    if (!turn_stable_tail.empty() && !history_.empty() && history_.back().role == Role::User) {
        history_.back().wire_suffix = std::move(turn_stable_tail);
        history_.back().token_count = tokenizer_.count_message_tokens(history_.back());
        refresh_context_count();
    }
    LoopGuard loop_guard;
    bool force_final_wrapup = false; // sticky: once set, the rest of the turn runs without tools
    // Server-reported context plus what was appended since. 0 = not known yet. A compaction rewrites the
    // cockpit value, so ctx_is_from_server() turns false until the next usage report.
    uint32_t server_ctx_tokens = 0;
    auto ctx_is_from_server = [&]() {
        return server_ctx_tokens > 0 && cockpit_.snapshot().ctx_used_tokens == server_ctx_tokens;
    };
    std::string last_failed_tool_sig;
    int consecutive_same_failed_tool = 0;

    for (int round = 0; round <= effective_max_rounds; ++round) {
        const uint32_t hard_ctx_limit = (cfg_.ctx_hard_limit > 0) ? cfg_.ctx_hard_limit : 65536u;

        // Fix B2 + Append-Only Prefix Cache Preservation:
        // NEVER mutate the middle of history_ on every tool round — mutating even 1 old message
        // busts WarpGrid's RadixPrefixCache and forces a full 15K+ token re-prefill on every single turn!
        // Only prune in a SINGLE batch when real context/HiCache pressure hits (>= 65% effective or HiCache >= 70%).
        const auto pre_snap = cockpit_.snapshot();
        const bool hicache_compact_due = cockpit_.should_hicache_compact(cfg_.hicache_compact_pct);
        const bool pressure =
            (pre_snap.effective_ctx_pct >= 65.0f) ||
            (hard_ctx_limit > 8192u && pre_snap.ctx_used_tokens + 12288u >= hard_ctx_limit) ||
            hicache_compact_due;
        ThreeTierCompactor::MicrocompactDecision mc_dec;
        auto pr = compactor_.run_payback_gated_microcompact(
            history_, turn_index_, cfg_, count_fn, 4.0, pressure, &mc_dec);
        if (pr.pruned_count > 0) {
            cockpit_.record_pruned(pr.pruned_count);
            cockpit_.record_compaction_savings(pr.tokens_saved);
            refresh_context_count();
            if (cb.on_log) {
                cb.on_log("[N0-microcompact] externalized " + std::to_string(pr.pruned_count) +
                          " tool output(s), saved ~" + std::to_string(pr.tokens_saved) +
                          " tok (" + mc_dec.reason + ")");
            }
        }

        // Batch-only intra-turn pruning ONLY under real pressure (keeps history_ strictly append-only
        // with ~95%+ RadixPrefixCache hit rate during normal multi-round tool loops!).
        if (round >= 2 && pressure && history_.size() > 4u) {
            auto ipr = compactor_.prune_intra_turn_tool_outputs(history_, /*keep_recent_messages=*/4u, cfg_, count_fn);
            if (ipr.pruned_count > 0) {
                cockpit_.record_pruned(ipr.pruned_count);
                cockpit_.record_compaction_savings(ipr.tokens_saved);
                refresh_context_count();
                if (cb.on_log) {
                    cb.on_log("[N0-intraturn] batch-pruned " + std::to_string(ipr.pruned_count) +
                              " oversized tool output(s), saved ~" + std::to_string(ipr.tokens_saved) + " tok");
                }
            }
        }

        // Level 2 silent auto-handoff if effective_ctx_pct >= threshold (default 75%)
        // OR WarpGrid HiCache >= hicache_handoff_pct (default 80%) or safe slot token ceiling!
        const auto hc_snap = cockpit_.snapshot();
        const bool due_to_hicache =
            hc_snap.warpgrid_connected && hc_snap.kv_blocks_total > 0 &&
            (hc_snap.hicache_usage_pct >= cfg_.hicache_handoff_pct ||
             (hc_snap.hicache_safe_token_limit > 0 && hc_snap.ctx_used_tokens >= hc_snap.hicache_safe_token_limit));
        if (!history_.empty() &&
            cockpit_.should_auto_handoff(cfg_.auto_handoff_effective_pct, cfg_.hicache_handoff_pct)) {
            auto pkt = trigger_handoff(cb, due_to_hicache);
            res.handoff_triggered = true;
            event.post_compaction_summary = pkt.smol_summary;
            if (cb.on_log) {
                if (due_to_hicache) {
                    cb.on_log("[HiCache-N2] KV " + std::to_string(static_cast<int>(hc_snap.hicache_usage_pct + 0.5f)) +
                              "% (" + std::to_string(hc_snap.kv_blocks_used) + "/" +
                              std::to_string(hc_snap.kv_blocks_total) + " blk · " +
                              (hc_snap.hicache_tier.empty() ? "HiCache" : hc_snap.hicache_tier) +
                              ") — auto-handoff #" + std::to_string(pkt.seq) + " compactou " +
                              std::to_string(pkt.prev_ctx_tokens) + " -> " +
                              std::to_string(pkt.new_ctx_tokens) + " tok (Zone 1 preservada)");
                } else {
                    cb.on_log("[N2-handoff] #" + std::to_string(pkt.seq) + " compacted " +
                              std::to_string(pkt.prev_ctx_tokens) + " -> " +
                              std::to_string(pkt.new_ctx_tokens) + " tok (prefix preserved)");
                }
            }
        }

        // Build 3-zone guarded prompt (Zone 1 frozen 64-tok prefix | Zone 2 history | Zone 3 dynamic tail).
        // The guardian appends each message's immutable wire_suffix, so rounds and turns share one prefix.
        std::string dyn_tail;
        if (!trunc_recovery_nudge.empty() &&
            (history_.empty() || history_.back().role != Role::Tool)) {
            dyn_tail = trunc_recovery_nudge;
            trunc_recovery_nudge.clear();
        }
        const bool at_round_cap = !force_final_wrapup && tool_batches_executed > 0 && round == effective_max_rounds;
        const bool wrapup_round = force_final_wrapup || at_round_cap;
        if (wrapup_round) {
            res.stop_reason = force_final_wrapup ? TurnStopReason::LoopGuardWrapup : TurnStopReason::MaxToolRounds;
            dyn_tail = std::string("[MAKO:WRAP_UP] ") +
                       (at_round_cap ? "Limite de rodadas de tools atingido. "
                                     : "Inspecao repetitiva sem progresso: tools encerradas neste turno. ") +
                       "NAO chame mais tools. Responda agora, em texto curto: (1) o que foi concluido; "
                       "(2) o que falta e os proximos passos.";
        }
        PrefixCacheGuardian::VerifyResult vr;
        auto wire_msgs = guardian_.build_guarded_messages(frozen_prefix_, history_, dyn_tail, tokenizer_, &vr);
        cockpit_.record_prefix_state(
            guardian_.frozen_token_count(), guardian_.frozen_block_count(),
            guardian_.mutation_count(), guardian_.last_mutation_block(), guardian_.last_mutation_reason());

        // Compute schemas BEFORE pre-flight check so tool-schema token overhead is included in the ceiling!
        std::vector<std::pair<std::string, std::string>> schemas;
        const bool slim_local = is_live_local_warpgrid(cfg_, provider_);
        const bool is_mock_provider =
            (cfg_.provider == "mock") || (dynamic_cast<const MockProvider*>(provider_.get()) != nullptr);
        if (slim_local) {
            const bool need_h2 = prompt_likely_needs_harness2_tools(user_prompt);
            const bool need_tools = sticky_local_tools_active_ || (round > 0) || force_tools_next_round ||
                                    need_h2 || prompt_likely_needs_tools(user_prompt) ||
                                    !Harness2Manager::build_deterministic_decomposition_plan(user_prompt, true).empty();
            if (need_tools) {
                // Once tools activate in a local WarpGrid session, keep the exact same sorted schema
                // block across turns so WarpGrid's RadixPrefixCache stays frozen (minimizing TTFT!).
                sticky_local_tools_active_ = true;
                schemas = tools_.get_tool_schemas(/*include_extended=*/false);
                auto ext_schemas = tools_.get_tool_schemas(/*include_extended=*/true);
                auto maybe_add = [&](const char* tname) {
                    for (const auto& kv : schemas) {
                        if (kv.first == tname) return;
                    }
                    for (const auto& kv : ext_schemas) {
                        if (kv.first == tname) {
                            schemas.push_back(kv);
                            return;
                        }
                    }
                };
                maybe_add("write_file");
                maybe_add("load_skill");
                maybe_add("tool_search");
                if (need_h2) {
                    maybe_add("invoke_subagent");
                    maybe_add("update_steps");
                    maybe_add("record_lesson");
                }
            }
        } else if (!is_mock_provider) {
            // Live Frontier Cloud economy (Claude / GPT / Gemini / OpenRouter / DeepInfra):
            // Keep deterministic sorted core+editing+load_skill schemas directly callable!
            auto all_ext = tools_.get_tool_schemas(/*include_extended=*/true);
            for (auto& kv : all_ext) {
                schemas.push_back(std::move(kv));
            }
        } else {
            schemas = tools_.get_tool_schemas(/*include_extended=*/true);
            auto mem_schemas = memory_.tool_schemas_json();
            schemas.insert(schemas.end(),
                           std::make_move_iterator(mem_schemas.begin()),
                           std::make_move_iterator(mem_schemas.end()));
        }

        if (wrapup_round) schemas.clear();

        uint32_t schema_tokens = 0;
        for (const auto& kv : schemas) {
            schema_tokens += tokenizer_.count_tokens(kv.second);
        }
        uint32_t est_prompt_tokens = tokenizer_.count_messages_tokens(wire_msgs) + schema_tokens;

        // Pre-flight hard context & WarpGrid HiCache guard:
        // NEVER let a prompt overflow either server max_seq_len OR WarpGrid HiCache slot capacity!
        const auto pf_snap = cockpit_.snapshot();
        uint32_t effective_ceiling = hard_ctx_limit;
        bool hicache_ceiling_active = false;
        if (pf_snap.warpgrid_connected && pf_snap.hicache_slot_token_budget >= 4096u &&
            pf_snap.hicache_slot_token_budget < effective_ceiling) {
            effective_ceiling = pf_snap.hicache_slot_token_budget;
            hicache_ceiling_active = true;
        }
        const bool exceeds_hicache_safe =
            pf_snap.warpgrid_connected && pf_snap.hicache_safe_token_limit >= 2048u &&
            est_prompt_tokens >= pf_snap.hicache_safe_token_limit;

        if (((effective_ceiling > 4096u && est_prompt_tokens + 4096u >= effective_ceiling) || exceeds_hicache_safe) &&
            !history_.empty()) {
            const bool hc_trigger = hicache_ceiling_active || exceeds_hicache_safe;
            auto pkt = trigger_handoff(cb, hc_trigger);
            res.handoff_triggered = true;
            event.post_compaction_summary = pkt.smol_summary;
            if (cb.on_log) {
                cb.on_log(std::string(hc_trigger ? "[HiCache-preflight] " : "[N2-preflight] ") +
                          "contexto proximo do teto (" + std::to_string(est_prompt_tokens) +
                          "/" + std::to_string(effective_ceiling) + " tok) -> handoff #" + std::to_string(pkt.seq));
            }
            wire_msgs = guardian_.build_guarded_messages(frozen_prefix_, history_, dyn_tail, tokenizer_, &vr);
            est_prompt_tokens = tokenizer_.count_messages_tokens(wire_msgs) + schema_tokens;

            // Escalation: if kept tail STILL puts us near effective_ceiling, force full clean auto-handoff (0 tail).
            if (est_prompt_tokens + 3072u >= effective_ceiling ||
                (pf_snap.warpgrid_connected && pf_snap.hicache_safe_token_limit >= 2048u &&
                 est_prompt_tokens >= pf_snap.hicache_safe_token_limit)) {
                auto full_pkt = compactor_.perform_auto_handoff(
                    history_, ledger_, guardian_.frozen_token_count(), count_fn, nullptr, cfg_);
                if (full_pkt.prev_ctx_tokens > full_pkt.new_ctx_tokens) {
                    cockpit_.record_compaction_savings(
                        static_cast<uint64_t>(full_pkt.prev_ctx_tokens - full_pkt.new_ctx_tokens));
                }
                cockpit_.record_handoff(hc_trigger);
                event.post_compaction_summary = full_pkt.smol_summary;
                (void)hooks_.run_on_handoff(full_pkt);
                refresh_context_count();
                if (cb.on_log) {
                    cb.on_log(std::string(hc_trigger ? "[HiCache-preflight-full] " : "[N2-preflight-full] ") +
                              "compactacao total #" + std::to_string(full_pkt.seq) +
                              " (" + std::to_string(full_pkt.prev_ctx_tokens) + " -> " +
                              std::to_string(full_pkt.new_ctx_tokens) + " tok)");
                }
                wire_msgs = guardian_.build_guarded_messages(frozen_prefix_, history_, dyn_tail, tokenizer_, &vr);
                est_prompt_tokens = tokenizer_.count_messages_tokens(wire_msgs) + schema_tokens;
            }
        }
        if (!ctx_is_from_server()) cockpit_.record_context_tokens(est_prompt_tokens);
        if (cb.on_cockpit_update) cb.on_cockpit_update(cockpit_.snapshot());

        // Dynamically clamp per-round max_output_tokens to fit safely inside remaining context & HiCache budget
        const uint32_t remaining_ctx =
            (effective_ceiling > est_prompt_tokens + 256u) ? (effective_ceiling - est_prompt_tokens - 256u) : 512u;
        HarnessConfig round_cfg = cfg_;
        round_cfg.vision_input_disabled = vision_input_known_disabled();
        round_cfg.max_output_tokens = std::min<uint32_t>(round_max_output, remaining_ctx);
        if (round_temp_override >= 0.0f) {
            round_cfg.temperature = round_temp_override;
        }

        std::string acc_content, acc_reasoning, err;
        std::vector<ToolCall> acc_calls;
        UsageStats last_usage;
        bool got_usage = false;

        // Paperclip budget governance check before sending request
        auto bdec = check_budget_governance(governance_, cockpit_.snapshot().weighted_burn);
        if (!bdec.allowed) {
            res.ok = false;
            res.error = bdec.reason;
            res.cockpit = cockpit_.snapshot();
            return res;
        }
        if (bdec.warning_only && cb.on_log && !bdec.reason.empty()) {
            cb.on_log("[governance] " + bdec.reason);
        }

        const int64_t span_start_ms = now_ms();
        // One span per LLM request, including the ones that fail, are cancelled or get retried.
        auto record_llm_span = [&](bool span_ok, uint32_t est_completion_tokens, const std::string& span_error) {
            if (!trace_exporter_.is_enabled()) return;
            const auto snap = cockpit_.snapshot();
            TraceSpan sp;
            sp.trace_id          = trace_id_.empty() ? (trace_id_ = generate_trace_id()) : trace_id_;
            sp.span_id           = generate_span_id();
            sp.name              = "mako.llm.turn";
            sp.model             = cfg_.model_name;
            sp.profile_id        = snap.active_profile_id;
            sp.start_ms          = span_start_ms;
            sp.end_ms            = now_ms();
            sp.prompt_tokens     = got_usage ? last_usage.prompt_tokens : est_prompt_tokens;
            sp.cached_tokens     = got_usage ? last_usage.cached_tokens : 0;
            sp.completion_tokens = got_usage ? last_usage.completion_tokens : est_completion_tokens;
            sp.verdict           = verdict_name(snap.verdict);
            sp.ok                = span_ok;
            sp.error             = span_error;
            if (!trace_exporter_.record_span(sp) && cb.on_log) {
                cb.on_log("[trace] warning: failed to write span to " + trace_exporter_.output_path());
            }
        };

        if (cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)) {
            res.ok = false;
            res.error = "Cancelled by user";
            res.cockpit = cockpit_.snapshot();
            return res;
        }

        const auto stream_t0 = std::chrono::steady_clock::now();
        bool saw_first_token = false;
        std::chrono::steady_clock::time_point first_tok_t{};
        uint64_t live_reasoning_toks = 0;
        uint64_t live_output_toks    = 0;

        if (cb.on_live_tokens) {
            LiveTokenStats st;
            st.phase = "prefill";
            cb.on_live_tokens(st);
        }

        auto est_chunk_toks = [](const std::string& delta) -> uint64_t {
            if (delta.empty()) return 0;
            return std::max<uint64_t>(1u, static_cast<uint64_t>((delta.size() + 3) / 4));
        };

        bool ok = false;
        bool round_emitted_text = false;
        bool round_truncated = false;
        bool round_loop_stopped = false;
        std::string round_loop_detail;
        const bool can_retry_loop =
            (loop_recoveries < kMaxLoopRecoveries && round < effective_max_rounds);
        {
            StreamCancelScope cancel_scope(cb.cancel_flag);
            CompletionOptions call_opts;
            call_opts.cache_write           = true;
            call_opts.priority              = "interactive";
            call_opts.cache_key             = session_cache_key;
            call_opts.dry_multiplier        = round_dry_override;
            // Disciplined thinking budget on local WarpGrid tool-calling rounds:
            // 512 tok on round 0 (architecture/plan), 256 tok on follow-up tool rounds (round >= 1)
            // so the model doesn't burn 30-40s per file write in hidden <think> before calling write_file.
            int eff_round_think = round_think_budget_override;
            if (eff_round_think == 0 && slim_local && (!schemas.empty() || wrapup_round)) {
                eff_round_think = (round == 0) ? 512 : 256;
            }
            call_opts.thinking_budget       = eff_round_think;
            call_opts.reserve_answer_tokens = round_reserve_answer_override;
            if (force_tool_choice_required && !schemas.empty() && !slim_local) {
                call_opts.tool_choice = "required";
            }
            force_tool_choice_required = false;
            ok = provider_->stream_chat_with_options(
                wire_msgs, schemas, round_cfg, call_opts,
                [&](const ProviderChunk& ch) {
                    if (cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)) {
                        return;
                    }
                    if (ch.finish_reason == "length" ||
                        ch.finish_reason == "max_tokens" ||
                        ch.finish_reason == "MAX_TOKENS") {
                        round_truncated = true;
                    }
                    if (ch.warpgrid_loop_detected) {
                        round_loop_stopped = true;
                        if (!ch.warpgrid_loop_detail.empty()) {
                            round_loop_detail = ch.warpgrid_loop_detail;
                        }
                    }
                    bool emitted_delta = false;
                    std::string cur_phase;
                    if (!ch.reasoning_delta.empty()) {
                        acc_reasoning += ch.reasoning_delta;
                        live_reasoning_toks += est_chunk_toks(ch.reasoning_delta);
                        cur_phase = "thinking";
                        emitted_delta = true;
                        if (cb.on_reasoning_delta) cb.on_reasoning_delta(ch.reasoning_delta);
                    }
                    if (!ch.content_delta.empty()) {
                        const bool suppress_wg_loop_note =
                            can_retry_loop && acc_content.empty() && acc_calls.empty() &&
                            is_warpgrid_loop_note(ch.content_delta);
                        acc_content += ch.content_delta;
                        live_output_toks += est_chunk_toks(ch.content_delta);
                        cur_phase = "generating";
                        emitted_delta = true;
                        if (!suppress_wg_loop_note) {
                            if (!round_emitted_text) {
                                round_emitted_text = true;
                                if (prev_round_emitted_text &&
                                    last_emitted_char != '\n' &&
                                    ch.content_delta.front() != '\n') {
                                    if (cb.on_content_delta) cb.on_content_delta("\n");
                                }
                            }
                            last_emitted_char = ch.content_delta.back();
                            prev_round_emitted_text = true;
                            if (cb.on_content_delta) cb.on_content_delta(ch.content_delta);
                        }
                    }
                    if (emitted_delta && cb.on_live_tokens) {
                        const auto now_tp = std::chrono::steady_clock::now();
                        if (!saw_first_token) {
                            saw_first_token = true;
                            first_tok_t = now_tp;
                        }
                        const int64_t total_elapsed_ms =
                            std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - stream_t0).count();
                        const double decode_s =
                            std::max(0.05, std::chrono::duration<double>(now_tp - first_tok_t).count());
                        const uint64_t total_out = live_reasoning_toks + live_output_toks;
                        LiveTokenStats st;
                        st.phase            = cur_phase;
                        st.reasoning_tokens = live_reasoning_toks;
                        st.output_tokens    = live_output_toks;
                        st.total_tokens     = total_out;
                        st.elapsed_ms       = total_elapsed_ms;
                        st.tok_per_sec      = static_cast<float>(static_cast<double>(total_out) / decode_s);
                        cb.on_live_tokens(st);
                    }
                    for (const auto& tc : ch.tool_calls) acc_calls.push_back(tc);
                    if (ch.has_usage) {
                        last_usage = ch.usage;
                        got_usage = true;
                    }
                },
                err);
        }

        const bool cancelled = cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed);
        if (!ok || cancelled) {
            record_llm_span(false, tokenizer_.count_tokens(acc_reasoning + acc_content),
                            cancelled ? "Cancelled by user" : (err.empty() ? "provider request failed" : err));
        }
        if (!ok) {
            // Universal vision-rejection recovery (any backend, no /status needed): the server refused
            // image input. Strip image refs from EVERY user message in history so the session is never
            // bricked by re-sending the same image_url, remember the capability for this endpoint+model,
            // and retry this turn once as text only.
            if (is_vision_unsupported_error(err) && vision_recoveries < kMaxVisionRecoveries &&
                history_has_vision_refs(history_)) {
                ++vision_recoveries;
                set_vision_input_disabled(true);
                const size_t removed = sanitize_history_vision_media();
                if (cb.on_log) {
                    cb.on_log("[vision] O servidor recusou a imagem (" + err +
                              "): o modelo ativo nao tem encoder de visao. " + std::to_string(removed) +
                              " anexo(s) de imagem removido(s) do historico; reenviando o turno so com texto...");
                }
                // Replay the SAME round (same dyn_tail/tool decisions); bounded by kMaxVisionRecoveries.
                --round;
                continue;
            }
            // Emergency Context-Overflow Recovery: if provider rejected request due to context length,
            // force a clean N2 auto-handoff (0 kept tail) and retry seamlessly instead of aborting!
            if (is_context_overflow_error(err) &&
                overflow_recoveries < kMaxOverflowRecoveries &&
                round < effective_max_rounds && !history_.empty()) {
                ++overflow_recoveries;
                auto full_pkt = compactor_.perform_auto_handoff(
                    history_, ledger_, guardian_.frozen_token_count(), count_fn, nullptr, cfg_);
                cockpit_.record_handoff();
                event.post_compaction_summary = full_pkt.smol_summary;
                (void)hooks_.run_on_handoff(full_pkt);
                refresh_context_count();
                res.handoff_triggered = true;
                if (cb.on_log) {
                    cb.on_log("[N2-emergency] Erro de contexto do servidor (" + err +
                              ") — compactacao total #" + std::to_string(full_pkt.seq) + " (" +
                              std::to_string(full_pkt.prev_ctx_tokens) + " -> " +
                              std::to_string(full_pkt.new_ctx_tokens) + " tok) e retry (" +
                              std::to_string(overflow_recoveries) + "/" +
                              std::to_string(kMaxOverflowRecoveries) + ")...");
                }
                if (cb.on_auto_handoff) cb.on_auto_handoff(full_pkt);
                if (cb.on_cockpit_update) cb.on_cockpit_update(cockpit_.snapshot());
                continue;
            }
            res.ok = false;
            res.error = err.empty() ? "provider request failed" : err;
            res.cockpit = cockpit_.snapshot();
            return res;
        }
        if (cancelled) {
            res.ok = false;
            res.error = "Cancelled by user";
            res.cockpit = cockpit_.snapshot();
            return res;
        }

        // Canonicalize any weak-model alias names on native tool calls (e.g. "bash" -> "run_command", "create_file" -> "write_file").
        for (auto& tc : acc_calls) {
            tc.name = canonicalize_tool_name(tc.name);
        }

        // Multi-format Harness Tool-Call Fallback Extractor (empowers weak tool-calling models).
        if (acc_calls.empty() && !acc_content.empty()) {
            extract_xml_tool_calls(acc_content, acc_calls, turn_index_, round);
            if (!acc_calls.empty() && cb.on_log) {
                cb.on_log("[harness:tool-parser] resgatada(s) " + std::to_string(acc_calls.size()) +
                          " chamada(s) de tool em formato texto (" + acc_calls[0].name + ")");
            }
        }

        const bool synthetic_loop_note_only =
            (acc_calls.empty() && !acc_content.empty() && is_warpgrid_loop_note(acc_content));
        const bool loop_stop_failure =
            (acc_calls.empty() && (synthetic_loop_note_only || (round_loop_stopped && acc_content.empty())));
        const bool empty_truncated_failure =
            (!loop_stop_failure && acc_calls.empty() && round_truncated && acc_content.empty());
        const bool tool_enforcement_failure =
            (!loop_stop_failure && !empty_truncated_failure && !round_truncated &&
             !is_mock_provider && g_mako_subagent_depth == 0 &&
             acc_calls.empty() && tool_batches_executed == 0 &&
             tool_force_retries < kMaxToolForceRetries && round < effective_max_rounds &&
             (prompt_requires_tool_action(user_prompt, execution_mode_) ||
              assistant_claimed_action_without_tools(acc_content)));
        const bool reached_round_cap_before_batch =
            (!force_final_wrapup && !acc_calls.empty() && tool_batches_executed >= effective_max_rounds);
        // A wrap-up round must end in text: ignore stray tool calls and never return an empty answer.
        const bool wrapup_without_answer =
            (wrapup_round && !loop_stop_failure && !empty_truncated_failure &&
             (!acc_calls.empty() || acc_content.find_first_not_of(" \t\r\n") == std::string::npos));
        const bool stop_without_batch = reached_round_cap_before_batch || wrapup_without_answer;

        if (!acc_content.empty() && !loop_stop_failure && !tool_enforcement_failure) {
            if (!accumulated_assistant_text.empty() &&
                accumulated_assistant_text.back() != '\n' &&
                acc_content.front() != '\n') {
                accumulated_assistant_text.push_back('\n');
            }
            accumulated_assistant_text += acc_content;
        }

        uint32_t am_tokens = 0;
        if (stop_without_batch) {
            // H7: Do NOT execute an (N+1)-th tool batch and do NOT leave orphaned tool_calls in history_!
            const std::string limit_note =
                (reached_round_cap_before_batch || at_round_cap)
                    ? "[mako] Reached max tool rounds limit (" + std::to_string(effective_max_rounds) +
                          " rounds, " + std::to_string(res.tool_calls_executed) + " tool call(s) executed)."
                    : "[mako] Loop guard ended the turn: repeated read-only inspection without progress (" +
                          std::to_string(res.tool_calls_executed) + " tool call(s) executed).";
            if (cb.on_content_delta) {
                if (prev_round_emitted_text && last_emitted_char != '\n') {
                    cb.on_content_delta("\n");
                }
                cb.on_content_delta(limit_note);
            }
            if (cb.on_log) cb.on_log(limit_note);

            if (!accumulated_assistant_text.empty()) {
                if (accumulated_assistant_text.back() != '\n') accumulated_assistant_text.push_back('\n');
                accumulated_assistant_text += limit_note;
            } else {
                accumulated_assistant_text = limit_note;
            }

            Message am;
            am.role         = Role::Assistant;
            am.content      = acc_content.empty()
                                  ? limit_note
                                  : (acc_content + (acc_content.back() == '\n' ? "" : "\n") + limit_note);
            am.reasoning    = acc_reasoning;
            am.turn_index   = turn_index_;
            am.timestamp_ms = now_ms();
            am.token_count  = tokenizer_.count_message_tokens(am);
            am_tokens       = am.token_count;
            history_.push_back(std::move(am));
        } else if (!empty_truncated_failure && !loop_stop_failure && !tool_enforcement_failure) {
            Message am;
            am.role         = Role::Assistant;
            am.content      = acc_content;
            am.reasoning    = acc_reasoning;
            am.tool_calls   = acc_calls;
            am.turn_index   = turn_index_;
            am.timestamp_ms = now_ms();
            am.token_count  = tokenizer_.count_message_tokens(am);
            am_tokens       = am.token_count;
            history_.push_back(std::move(am));
        } else {
            am_tokens = tokenizer_.count_tokens(acc_reasoning);
        }

        // Completion usage already includes reasoning. Supply text to L3 without charging L1 twice.
        event.thinking_text += acc_reasoning;
        if (got_usage) {
            if (last_usage.prompt_tokens > 0) {
                tokenizer_.reconcile_usage(est_prompt_tokens, last_usage.prompt_tokens);
            }
            cockpit_.record_turn_usage(last_usage, now_ms());
        } else {
            UsageStats synth;
            synth.prompt_tokens     = est_prompt_tokens;
            synth.cached_tokens     = 0; // the server reported nothing; a frozen prefix is not a cache hit
            synth.measured          = false;
            synth.completion_tokens = am_tokens;
            cockpit_.record_turn_usage(synth, now_ms());
        }
        poll_warpgrid_status(false, &event.warpgrid);
        refresh_context_count();
        // The server's token count is authoritative in both directions (it also drops after compaction).
        if (got_usage && last_usage.prompt_tokens > 0) {
            server_ctx_tokens = last_usage.prompt_tokens + last_usage.completion_tokens;
            cockpit_.record_context_tokens(server_ctx_tokens);
        }
        const auto turn_snap = cockpit_.snapshot();
        record_llm_span(!empty_truncated_failure && !loop_stop_failure, am_tokens,
                        loop_stop_failure         ? "repetition loop stopped by the server"
                        : empty_truncated_failure ? "output truncated before any answer"
                                                  : "");
        if (cb.on_cockpit_update) cb.on_cockpit_update(turn_snap);

        if (loop_stop_failure) {
            if (!cfg_.workspace_dir.empty()) {
                harness2_.record_lesson(
                    "WarpGrid repetition loop on complex generation",
                    "Keep <think> concise, cap thinking_budget, use gentle code-safe DRY (allowed_length>=12) only on loop recovery, and split output into small modular files via write_file.",
                    round_loop_detail.empty() ? "auto-recovered in AgentLoop" : round_loop_detail);
            }
            if (loop_recoveries < kMaxLoopRecoveries && round < effective_max_rounds) {
                ++loop_recoveries;
                round_temp_override = std::clamp(
                    std::max(cfg_.temperature, 0.55f) + 0.15f * static_cast<float>(loop_recoveries),
                    0.65f, 0.90f);
                round_dry_override = 0.35f + 0.15f * static_cast<float>(loop_recoveries);
                round_think_budget_override = (loop_recoveries == 1) ? 1536 : 512;
                round_reserve_answer_override = 4096;
                force_tools_next_round = true;
                trunc_recovery_nudge =
                    "[mako] O servidor interrompeu um loop de repeticao antes da resposta final" +
                    (round_loop_detail.empty() ? std::string("") : (" (" + round_loop_detail + ")")) +
                    ". Mantenha o raciocinio (<think>) muito curto, evite repetir texto ou matrizes literais gigantes, "
                    "e execute agora um passo pequeno e modular (ex.: crie um arquivo por vez via write_file).";
                if (cb.on_log) {
                    cb.on_log("[mako] Loop de repeticao detectado pelo WarpGrid" +
                              (round_loop_detail.empty() ? std::string("") : (" (" + round_loop_detail + ")")) +
                              " — ajustando temp=" + std::to_string(round_temp_override).substr(0, 4) +
                              ", DRY=" + std::to_string(round_dry_override).substr(0, 4) +
                              ", think_budget=" + std::to_string(round_think_budget_override) +
                              " e retomando automaticamente (" + std::to_string(loop_recoveries) +
                              "/" + std::to_string(kMaxLoopRecoveries) + ")...");
                }
                continue;
            }
            if (!accumulated_assistant_text.empty()) {
                res.ok                  = true;
                res.full_assistant_text = accumulated_assistant_text;
                res.assistant_text      = accumulated_assistant_text;
                res.cockpit             = cockpit_.snapshot();
                return res;
            }
            res.ok                  = false;
            res.error               = "WarpGrid repetition loop persisted after " +
                                      std::to_string(loop_recoveries) + " automatic recovery attempt(s)" +
                                      (round_loop_detail.empty() ? std::string("") : (" (" + round_loop_detail + ")"));
            res.full_assistant_text = accumulated_assistant_text;
            res.assistant_text      = accumulated_assistant_text;
            res.cockpit             = cockpit_.snapshot();
            return res;
        }

        if (tool_enforcement_failure) {
            ++tool_force_retries;
            force_tools_next_round = true;
            sticky_local_tools_active_ = true;
            force_tool_choice_required = true;
            trunc_recovery_nudge =
                "[HARNESS:TOOL_REQUIRED] Voce respondeu apenas com texto sem chamar nenhuma tool real. "
                "NAO cole codigo no chat nem descreva o que faria — execute AGORA a primeira chamada de tool real "
                "(write_file, edit_file, read_file, run_command, grep_search, list_files ou load_skill). "
                "Se o tool calling nativo falhar, emita exatamente neste formato:\n"
                "<tool_call>{\"name\":\"write_file\",\"arguments\":{\"path\":\"...\",\"content\":\"...\"}}</tool_call>";
            if (cb.on_log) {
                cb.on_log("[harness:tool-enforce] modelo respondeu sem chamar tools numa tarefa de acao — forcando uso de tools (" +
                          std::to_string(tool_force_retries) + "/" + std::to_string(kMaxToolForceRetries) + ")...");
            }
            continue;
        }

        if (empty_truncated_failure) {
            const bool is_mock_prov = (dynamic_cast<const MockProvider*>(provider_.get()) != nullptr);
            if (!is_mock_prov && trunc_recoveries < kMaxTruncRecoveries && round < effective_max_rounds) {
                ++trunc_recoveries;
                const uint32_t next_max = std::min<uint32_t>(
                    std::max<uint32_t>(round_max_output * 2u, 16384u),
                    std::min<uint32_t>(32768u, remaining_ctx));
                round_max_output = std::max<uint32_t>(round_max_output, next_max);
                force_tools_next_round = true;
                trunc_recovery_nudge =
                    "[mako] Sua geracao anterior atingiu o limite de max_tokens (" +
                    std::to_string(round_cfg.max_output_tokens) +
                    " tok) antes de emitir a resposta final/tool call. "
                    "Mantenha o raciocinio (<think>) curto e entregue agora a resposta objetiva ou crie arquivos modulares menores via write_file.";
                if (cb.on_log) {
                    cb.on_log("[mako] Saida truncada em " + std::to_string(round_cfg.max_output_tokens) +
                              " tok — elevando teto para " + std::to_string(round_max_output) +
                              " tok e retomando automaticamente (" + std::to_string(trunc_recoveries) +
                              "/" + std::to_string(kMaxTruncRecoveries) + ")...");
                }
                continue;
            }
            if (!accumulated_assistant_text.empty()) {
                res.ok                  = true;
                res.full_assistant_text = accumulated_assistant_text;
                res.assistant_text      = accumulated_assistant_text;
                res.cockpit             = cockpit_.snapshot();
                return res;
            }
            res.ok                  = false;
            res.error               = "Model output truncated at max_tokens before completing response/tool call";
            res.full_assistant_text = accumulated_assistant_text;
            res.assistant_text      = accumulated_assistant_text;
            res.cockpit             = cockpit_.snapshot();
            return res;
        }

        if (stop_without_batch) {
            res.hit_max_rounds      = reached_round_cap_before_batch || at_round_cap;
            if (res.hit_max_rounds) res.stop_reason = TurnStopReason::MaxToolRounds;
            res.full_assistant_text = accumulated_assistant_text;
            res.assistant_text      = accumulated_assistant_text;
            res.cockpit             = cockpit_.snapshot();
            return res;
        }

        if (acc_calls.empty()) {
            // Seamless auto-continue if a long text/code response was cut mid-stream at max_tokens!
            if (round_truncated && !acc_content.empty() &&
                trunc_recoveries < kMaxTruncRecoveries && round < effective_max_rounds) {
                ++trunc_recoveries;
                const uint32_t next_max = std::min<uint32_t>(
                    std::max<uint32_t>(round_max_output * 2u, 16384u),
                    std::min<uint32_t>(32768u, remaining_ctx));
                round_max_output = std::max<uint32_t>(round_max_output, next_max);
                trunc_recovery_nudge =
                    "[mako] Sua resposta foi interrompida por max_tokens. Continue exatamente de onde parou, sem repetir o texto anterior.";
                if (cb.on_log) {
                    cb.on_log("[mako] Resposta atingiu max_tokens — continuando automaticamente (" +
                              std::to_string(trunc_recoveries) + "/" + std::to_string(kMaxTruncRecoveries) + ")...");
                }
                continue;
            }
            // Squad Phase 3: Independent Verifier sub-session when a complex multi-file mission wrote files
            if (squad_mission_active && res.tool_calls_executed > 0 &&
                !(cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed))) {
                ledger_.set_plan_steps({
                    PlanStep{"squad-1", "Arquiteto: desenhar arquitetura e contratos", StepStatus::Done},
                    PlanStep{"squad-2", "Builder: implementar modulos no workspace", StepStatus::Done},
                    PlanStep{"squad-3", "Verificador: auditar arquivos e sintaxe", StepStatus::InProgress},
                });
                if (cb.on_log) {
                    cb.on_log("[agente:verifier] Sub-sessao isolada iniciada: auditando arquivos entregues e integridade...");
                }
                std::string ver_prompt =
                    "Voce e o Verificador independente (estritamente read-only) da Missao Squad. "
                    "Use APENAS list_files e read_file (NAO chame run_command, write_file ou edit_file — sao bloqueadas nesta sessao read-only). "
                    "Confira em no maximo 2 rodadas se todos os arquivos pedidos foram criados e se nao ha erros obvios de sintaxe ou referencias quebradas. "
                    "Responda em no maximo 4 linhas curtas com: VEREDITO (APROVADO ou AJUSTE) + lista do que validou.\n\n"
                    "Pedido original:\n" + user_prompt;
                auto ver_res = run_specialist_subagent("verifier", ver_prompt, /*force_read_only=*/true, cb);
                ledger_.set_plan_steps({
                    PlanStep{"squad-1", "Arquiteto: desenhar arquitetura e contratos", StepStatus::Done},
                    PlanStep{"squad-2", "Builder: implementar modulos no workspace", StepStatus::Done},
                    PlanStep{"squad-3", "Verificador: auditar arquivos e sintaxe", ver_res.ok ? StepStatus::Done : StepStatus::Failed},
                });
                if (ver_res.ok && !ver_res.output.empty()) {
                    const std::string ver_block =
                        "\n\n---\n🛡️ **Auditoria Independente (Sub-sessão Verificador):**\n" +
                        truncate_bounded(ver_res.output, 800u);
                    if (cb.on_content_delta) cb.on_content_delta(ver_block);
                    accumulated_assistant_text += ver_block;
                    if (cb.on_log) {
                        cb.on_log("[agente:verifier] Auditoria independente concluida · +35 XP");
                    }
                }
            }
            res.full_assistant_text = accumulated_assistant_text;
            res.assistant_text = !accumulated_assistant_text.empty() ? accumulated_assistant_text : acc_content;
            res.cockpit = cockpit_.snapshot();
            return res;
        }

        if (round_truncated) {
            const uint32_t next_max = std::min<uint32_t>(
                std::max<uint32_t>(round_max_output * 2u, 16384u),
                std::min<uint32_t>(32768u, remaining_ctx));
            round_max_output = std::max<uint32_t>(round_max_output, next_max);
        }

        ++tool_batches_executed;
        const LoopGuard::RoundVerdict loop_verdict = loop_guard.observe_round(acc_calls);
        if (!loop_verdict.warning.empty() && cb.on_log) {
            cb.on_log("[loop-guard] " + std::to_string(loop_guard.consecutive_same_template()) +
                      " comando(s) com a mesma estrutura, " +
                      std::to_string(loop_guard.consecutive_readonly_rounds()) + " rodada(s) so de leitura" +
                      (loop_verdict.force_wrapup ? " — encerrando com resposta final" : ""));
        }
        if (loop_verdict.force_wrapup) force_final_wrapup = true;

        // Execute requested tools with role governance + safety policy + Context Mode compression.
        // Contiguous runs of pure read-only tools execute concurrently (bounded to 4 threads) while
        // preserving exact original acc_calls order in history_ and metrics; all mutating tools run
        // strictly sequentially.
        const ToolRegistry::ApprovalFn* approval_ptr =
            cb.on_approval_request ? &cb.on_approval_request : nullptr;

        auto is_truncated_or_invalid_args = [&](const std::string& raw) -> bool {
            if (raw.rfind("__MAKO_TRUNCATED_TOOL_CALL__:", 0) == 0) return true;
            if (round_truncated) return true;
            if (raw.empty()) return false;
            Json parsed_args;
            return !Json::try_parse(raw, parsed_args) || !parsed_args.is_object();
        };

        auto emit_live_tool_stats = [&](const std::string& tool_name) {
            if (!cb.on_live_tokens) return;
            const auto now_tp = std::chrono::steady_clock::now();
            LiveTokenStats st;
            st.phase            = "tool";
            st.active_tool      = tool_name;
            st.reasoning_tokens = live_reasoning_toks;
            st.output_tokens    = live_output_toks;
            st.total_tokens     = live_reasoning_toks + live_output_toks;
            st.elapsed_ms       = std::chrono::duration_cast<std::chrono::milliseconds>(now_tp - stream_t0).count();
            if (saw_first_token) {
                const double decode_s =
                    std::max(0.05, std::chrono::duration<double>(now_tp - first_tok_t).count());
                st.tok_per_sec = static_cast<float>(static_cast<double>(st.total_tokens) / decode_s);
            }
            cb.on_live_tokens(st);
        };

        auto finalize_tool_result = [&](const ToolCall& tc,
                                        ToolResult& tr,
                                        const FileDiff& diff,
                                        bool has_diff) {
            record_supervisor_result(event, tc, tr, diff, preview_edits);
            const std::string noop_note = loop_guard.observe_result(tc, tr.output, tr.exit_code);
            if (tc.name == "run_command" || tc.name == "grep_search" || tc.name == "list_files") {
                // Context Mode / LeanREA evidence-first output compression (65-92% token savings on both WarpGrid & Frontier!)
                const size_t comp_thresh = (tc.name == "run_command") ? 3600u : 4200u;
                if (!tr.pruned && tr.output.size() > comp_thresh) {
                    const uint32_t pre_tok = tokenizer_.count_tokens(tr.output);
                    auto co = compress_tool_output(tr.output, 3600);
                    if (co.savings_pct >= 15.0f) {
                        const uint32_t post_tok = tokenizer_.count_tokens(co.text);
                        if (pre_tok > post_tok) {
                            cockpit_.record_compaction_savings(static_cast<uint64_t>(pre_tok - post_tok));
                        }
                        tr.output = co.text;
                    }
                }
            }

            // Fix B2 + H2 (Ingestion-time offload): compress/offload oversized raw tool outputs to
            // .mako/artifacts/<sha12>.txt BEFORE appending to Zone 2 history_ (append-only immutable!).
            // Exempt explicit read/inspection tools so content the model just read is NEVER hidden/recursively stubbed!
            const bool exempt_from_ingest_offload =
                (tc.name == "read_file" || tc.name == "read_file_hashline" ||
                 tc.name == "read_artifact" || tc.name == "tool_search" ||
                 tc.name == "load_skill");
            if (!tr.pruned && !exempt_from_ingest_offload) {
                const uint32_t pre_offload_toks = tokenizer_.count_tokens(tr.output);
                auto off = compactor_.offload_tool_output_on_ingest(tc.name, tr.output, cfg_, count_fn);
                if (off.offloaded) {
                    const uint32_t post_offload_toks = tokenizer_.count_tokens(off.content);
                    if (pre_offload_toks > post_offload_toks) {
                        cockpit_.record_compaction_savings(static_cast<uint64_t>(pre_offload_toks - post_offload_toks));
                    }
                    tr.output      = std::move(off.content);
                    tr.artifact_id = std::move(off.artifact_id);
                    tr.pruned      = true;
                    cockpit_.record_pruned(1);
                }
            } else if (!tr.artifact_id.empty()) {
                cockpit_.record_pruned(1);
            }
            // After the offload, so the guard notes always stay visible to the model.
            // L2 identical failing tool-call loop guard: break repeated identical failures on the 2nd strike!
            if (tr.exit_code != 0) {
                const std::string fail_sig = tc.name + "\n" + tc.arguments_json;
                if (fail_sig == last_failed_tool_sig) {
                    ++consecutive_same_failed_tool;
                } else {
                    last_failed_tool_sig = fail_sig;
                    consecutive_same_failed_tool = 1;
                }
                if (consecutive_same_failed_tool >= 2) {
                    tr.output += "\n[MAKO:LOOP_GUARD] Voce acabou de executar exatamente esta mesma chamada (" +
                                 tc.name + ") com os mesmos argumentos e ela falhou novamente (exit=" +
                                 std::to_string(tr.exit_code) +
                                 "). NAO repita a mesma chamada — corrija os argumentos ou use outra ferramenta (ex: read_file / write_file).";
                }
            } else {
                last_failed_tool_sig.clear();
                consecutive_same_failed_tool = 0;
            }
            if (!noop_note.empty()) tr.output += "\n" + noop_note;
            if (!loop_verdict.warning.empty() && &tc == &acc_calls.back()) tr.output += "\n" + loop_verdict.warning;

            tr.token_count = tokenizer_.count_tokens(tr.output);
            if (cb.on_tool_done) cb.on_tool_done(tr);
            if (cb.on_log) {
                cb.on_log("[tool] " + tc.name + " exit=" + std::to_string(tr.exit_code) +
                          " (" + std::to_string(tr.token_count) + " tok)" +
                          (has_diff ? (" diff +" + std::to_string(diff.added) + " -" + std::to_string(diff.removed)) : ""));
            }

            Message tm;
            tm.role         = Role::Tool;
            tm.tool_call_id = tc.id;
            tm.tool_name    = tc.name;
            tm.tool_summary = summarize_tool_target(tc);
            tm.content      = tr.output;
            tm.pruned       = tr.pruned;
            tm.artifact_id  = tr.artifact_id;
            tm.turn_index   = turn_index_;
            tm.timestamp_ms = now_ms();
            tm.token_count  = tokenizer_.count_message_tokens(tm);
            const uint32_t added_tokens = tm.token_count;
            history_.push_back(std::move(tm));
            if (ctx_is_from_server()) {
                server_ctx_tokens += added_tokens;
                cockpit_.record_context_tokens(server_ctx_tokens);
            } else {
                refresh_context_count();
            }
        };

        size_t call_idx = 0;
        while (call_idx < acc_calls.size()) {
            if (cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)) {
                res.ok = false;
                res.error = "Cancelled by user";
                res.cockpit = cockpit_.snapshot();
                return res;
            }

            // Detect contiguous run of pure read-only tool calls eligible for parallel execution.
            size_t run_end = call_idx;
            if (acc_calls.size() > 1) {
                while (run_end < acc_calls.size() &&
                       is_parallel_read_only_tool(acc_calls[run_end].name)) {
                    ++run_end;
                }
            }
            const size_t run_len = run_end - call_idx;

            if (run_len >= 2) {
                // Announce start & record tool calls deterministically on main thread before spawning workers
                for (size_t i = call_idx; i < run_end; ++i) {
                    const auto& tc = acc_calls[i];
                    emit_live_tool_stats(tc.name);
                    ++res.tool_calls_executed;
                    cockpit_.record_tool_call(tc.name, tc.arguments_json);
                    if (cb.on_tool_start) cb.on_tool_start(tc);
                }

                std::vector<ToolResult> batch_results(run_len);
                std::atomic<size_t> next_slot{0};
                std::mutex cb_mu;

                ToolRegistry::ApprovalFn locked_approval;
                const ToolRegistry::ApprovalFn* worker_approval_ptr = nullptr;
                if (approval_ptr != nullptr) {
                    locked_approval = [&](const ApprovalRequest& req) -> ApprovalDecision {
                        std::lock_guard<std::mutex> lk(cb_mu);
                        return (*approval_ptr)(req);
                    };
                    worker_approval_ptr = &locked_approval;
                }

                const size_t worker_count = std::min<size_t>(run_len, 4);
                std::vector<std::future<void>> futures;
                futures.reserve(worker_count);

                for (size_t w = 0; w < worker_count; ++w) {
                    futures.push_back(std::async(std::launch::async, [&]() {
                        while (true) {
                            if (cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)) {
                                break;
                            }
                            const size_t slot = next_slot.fetch_add(1, std::memory_order_relaxed);
                            if (slot >= run_len) break;

                            const ToolCall& tc = acc_calls[call_idx + slot];
                            ToolResult tr;
                            tr.call_id = tc.id;
                            tr.name    = tc.name;

                            auto rdec = check_role_tool_permission(governance_.role, tc.name);
                            if (is_truncated_or_invalid_args(tc.arguments_json)) {
                                tr.exit_code = 1;
                                tr.output = "Error: Invalid/truncated tool arguments JSON. Tool call arguments for '" +
                                            tc.name +
                                            "' were truncated or invalid JSON (increase conciseness or split edits into smaller chunks). Please retry.";
                            } else if (!rdec.allowed) {
                                tr.exit_code = 1;
                                tr.output = "[governance] " + rdec.reason;
                            } else if (tc.name == "memory_recall") {
                                Json args_j = Json::object();
                                if (!tc.arguments_json.empty() &&
                                    (!Json::try_parse(tc.arguments_json, args_j) || !args_j.is_object())) {
                                    tr.exit_code = 1;
                                    tr.output = "Error: Invalid/truncated tool arguments JSON";
                                } else {
                                    tr.output = memory_.execute_memory_tool(tc.name, args_j, cfg_.model_name, "");
                                    Json res_j;
                                    bool ok_mem = Json::try_parse(tr.output, res_j) && res_j.get("ok").as_bool(true);
                                    tr.exit_code = ok_mem ? 0 : 1;
                                }
                            } else if (tc.name == "update_steps") {
                tr.call_id = tc.id;
                tr.name = tc.name;
                Json args = Json::object();
                if (!tc.arguments_json.empty() &&
                    (!Json::try_parse(tc.arguments_json, args) || !args.is_object())) {
                    tr.exit_code = 1;
                    tr.output = "Error: Invalid/truncated tool arguments JSON";
                } else {
                    std::vector<PlanStep> next_steps;
                    if (args.has("steps") && args.get("steps").is_array()) {
                        int idx = 1;
                        for (const auto& item : args.get("steps").as_arr()) {
                            if (!item.is_object()) continue;
                            std::string title = item.get("title").as_str();
                            if (title.empty()) continue;
                            std::string st = item.get("status").as_str("pending");
                            for (char& c : st) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                            PlanStep ps;
                            ps.id = "s" + std::to_string(idx++);
                            ps.title = std::move(title);
                            if (st == "done" || st == "completed") ps.status = StepStatus::Done;
                            else if (st == "in_progress" || st == "running" || st == "active") ps.status = StepStatus::InProgress;
                            else if (st == "failed" || st == "error") ps.status = StepStatus::Failed;
                            else if (st == "skipped") ps.status = StepStatus::Skipped;
                            else ps.status = StepStatus::Pending;
                            next_steps.push_back(std::move(ps));
                            if (next_steps.size() >= 16) break;
                        }
                    }
                    ledger_.set_plan_steps(next_steps);
                    tr.exit_code = 0;
                    tr.output = "Updated " + std::to_string(next_steps.size()) + " step(s) in STEPS checklist.";
                }
            } else if (tc.name == "read_artifact") {
                                Json args = Json::object();
                                if (!tc.arguments_json.empty() &&
                                    (!Json::try_parse(tc.arguments_json, args) || !args.is_object())) {
                                    tr.exit_code = 1;
                                    tr.output = "Error: Invalid/truncated tool arguments JSON";
                                } else {
                                    std::string aid = args.get("id").as_str();
                                    int s = static_cast<int>(args.get("start_line").as_int(1));
                                    int e = static_cast<int>(args.get("end_line").as_int(200));
                                    tr.output = compactor_.read_artifact(aid, s, e);
                                    tr.exit_code = tr.output.empty() ? 1 : 0;
                                }
                            } else {
                                tr = tools_.execute(tc, &policy_, &hooks_, /*preview_edits=*/false, nullptr,
                                                    worker_approval_ptr, nullptr, execution_mode_);
                            }
                            batch_results[slot] = std::move(tr);
                        }
                    }));
                }

                for (auto& fut : futures) {
                    fut.get();
                }

                if (cb.cancel_flag && cb.cancel_flag->load(std::memory_order_relaxed)) {
                    res.ok = false;
                    res.error = "Cancelled by user";
                    res.cockpit = cockpit_.snapshot();
                    return res;
                }

                // Append Role::Tool results and record metrics in EXACT original acc_calls order!
                const FileDiff empty_diff;
                for (size_t slot = 0; slot < run_len; ++slot) {
                    finalize_tool_result(acc_calls[call_idx + slot], batch_results[slot], empty_diff, false);
                }

                call_idx = run_end;
                continue;
            }

            // Strictly sequential execution for mutating tools or single read-only calls.
            const auto& tc = acc_calls[call_idx];
            emit_live_tool_stats(tc.name);

            ++res.tool_calls_executed;
            cockpit_.record_tool_call(tc.name, tc.arguments_json);
            if (cb.on_tool_start) cb.on_tool_start(tc);
            ToolResult tr;
            FileDiff diff;
            bool has_diff = false;

            auto rdec = check_role_tool_permission(governance_.role, tc.name);
            if (is_truncated_or_invalid_args(tc.arguments_json)) {
                tr.call_id = tc.id;
                tr.name = tc.name;
                tr.exit_code = 1;
                tr.output = "Error: Invalid/truncated tool arguments JSON. Tool call arguments for '" +
                            tc.name +
                            "' were truncated or invalid JSON (increase conciseness or split edits into smaller chunks). Please retry.";
            } else if (!rdec.allowed) {
                tr.call_id = tc.id;
                tr.name = tc.name;
                tr.exit_code = 1;
                tr.output = "[governance] " + rdec.reason;
            } else if (tc.name == "memory_recall" || tc.name == "memory_store" ||
                       tc.name == "memory_supersede" || tc.name == "memory_forget") {
                tr.call_id = tc.id;
                tr.name = tc.name;
                bool mem_approved = (tc.name == "memory_recall");
                if (!mem_approved && cfg_.security_mode != SecurityMode::Standard) {
                    HookOutcome sec_out = SecurityModePolicy::evaluate_tool(
                        cfg_.security_mode, tc.name, "", cfg_.workspace_dir);
                    if (sec_out.action == HookDecision::Block) {
                        tr.exit_code = 2;
                        tr.output = "Blocked by security mode: " + sec_out.reason;
                    } else if (sec_out.action == HookDecision::Defer || sec_out.action == HookDecision::Ask) {
                        if (approval_ptr) {
                            ApprovalRequest req{tc.name, tc.name, tc.arguments_json, sec_out.reason, "SAFE-MODE", tc.id};
                            ApprovalDecision dec = (*approval_ptr)(req);
                            if (dec == ApprovalDecision::AllowSessionTool) {
                                session_approved_tools_.insert(tc.name);
                                mem_approved = true;
                            } else if (dec == ApprovalDecision::AllowOnce) {
                                mem_approved = true;
                            } else {
                                tr.exit_code = 3;
                                tr.output = "Denied by user: " + sec_out.reason;
                            }
                        } else {
                            tr.exit_code = 3;
                            tr.output = "Deferred (explicit approval required): " + sec_out.reason;
                        }
                    }
                }
                if (tr.output.empty() && !mem_approved) {
                    if (execution_mode_ == AgentExecutionMode::Plan) {
                        const std::string reason = "Plan mode (read-only) requires approval for tool: " + tc.name;
                        if (approval_ptr) {
                            ApprovalRequest req{tc.name, tc.name, tc.arguments_json, reason, "PLAN", tc.id};
                            ApprovalDecision dec = (*approval_ptr)(req);
                            if (dec == ApprovalDecision::AllowSessionTool) {
                                session_approved_tools_.insert(tc.name);
                                mem_approved = true;
                            } else if (dec == ApprovalDecision::AllowOnce) {
                                mem_approved = true;
                            } else {
                                tr.exit_code = 3;
                                tr.output = "Denied by user: " + reason;
                            }
                        } else {
                            tr.exit_code = 3;
                            tr.output = "Blocked in PLAN mode (read-only): " + tc.name;
                        }
                    } else if (execution_mode_ == AgentExecutionMode::Manual && approval_ptr &&
                               session_approved_tools_.count(tc.name) == 0) {
                        const std::string reason = "Manual mode requires approval for tool: " + tc.name;
                        ApprovalRequest req{tc.name, tc.name, tc.arguments_json, reason, "MANUAL", tc.id};
                        ApprovalDecision dec = (*approval_ptr)(req);
                        if (dec == ApprovalDecision::AllowSessionTool) {
                            session_approved_tools_.insert(tc.name);
                        } else if (dec == ApprovalDecision::Deny) {
                            tr.exit_code = 3;
                            tr.output = "Denied by user: " + reason;
                        }
                    }
                }
                if (tr.output.empty()) {
                    Json args_j = Json::object();
                    if (!tc.arguments_json.empty() &&
                        (!Json::try_parse(tc.arguments_json, args_j) || !args_j.is_object())) {
                        tr.exit_code = 1;
                        tr.output = "Error: Invalid/truncated tool arguments JSON";
                    } else {
                        tr.output = memory_.execute_memory_tool(tc.name, args_j, cfg_.model_name, "");
                        Json res_j;
                        bool ok_mem = Json::try_parse(tr.output, res_j) && res_j.get("ok").as_bool(true);
                        tr.exit_code = ok_mem ? 0 : 1;
                    }
                }
            } else if (tc.name == "update_steps") {
                tr.call_id = tc.id;
                tr.name = tc.name;
                Json args = Json::object();
                if (!tc.arguments_json.empty() &&
                    (!Json::try_parse(tc.arguments_json, args) || !args.is_object())) {
                    tr.exit_code = 1;
                    tr.output = "Error: Invalid/truncated tool arguments JSON";
                } else {
                    std::vector<PlanStep> next_steps;
                    if (args.has("steps") && args.get("steps").is_array()) {
                        int idx = 1;
                        for (const auto& item : args.get("steps").as_arr()) {
                            if (!item.is_object()) continue;
                            std::string title = item.get("title").as_str();
                            if (title.empty()) continue;
                            std::string st = item.get("status").as_str("pending");
                            for (char& c : st) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                            PlanStep ps;
                            ps.id = "s" + std::to_string(idx++);
                            ps.title = std::move(title);
                            if (st == "done" || st == "completed") ps.status = StepStatus::Done;
                            else if (st == "in_progress" || st == "running" || st == "active") ps.status = StepStatus::InProgress;
                            else if (st == "failed" || st == "error") ps.status = StepStatus::Failed;
                            else if (st == "skipped") ps.status = StepStatus::Skipped;
                            else ps.status = StepStatus::Pending;
                            next_steps.push_back(std::move(ps));
                            if (next_steps.size() >= 16) break;
                        }
                    }
                    ledger_.set_plan_steps(next_steps);
                    tr.exit_code = 0;
                    tr.output = "Updated " + std::to_string(next_steps.size()) + " step(s) in STEPS checklist.";
                }
            } else if (tc.name == "record_lesson") {
                tr.call_id = tc.id;
                tr.name = tc.name;
                Json args = Json::object();
                if (!tc.arguments_json.empty() &&
                    (!Json::try_parse(tc.arguments_json, args) || !args.is_object())) {
                    tr.exit_code = 1;
                    tr.output = "Error: Invalid/truncated tool arguments JSON";
                } else {
                    const std::string situation = args.get("situation").as_str();
                    const std::string lesson    = args.get("lesson").as_str();
                    const std::string evidence  = args.get("evidence").as_str();
                    std::string rec_err;
                    if (harness2_.record_lesson(situation, lesson, evidence, &rec_err)) {
                        tr.exit_code = 0;
                        tr.output = "[harness2] Lesson persisted to .mako/harness/EXPERIENCE.md (" +
                                    std::to_string(harness2_.load_lessons().size()) + " total).";
                    } else {
                        tr.exit_code = 1;
                        tr.output = "[harness2] Failed to record lesson: " + rec_err;
                    }
                }
            } else if (tc.name == "invoke_subagent") {
                tr.call_id = tc.id;
                tr.name = tc.name;
                Json args = Json::object();
                if (!tc.arguments_json.empty() &&
                    (!Json::try_parse(tc.arguments_json, args) || !args.is_object())) {
                    tr.exit_code = 1;
                    tr.output = "Error: Invalid/truncated tool arguments JSON";
                } else if (g_mako_subagent_depth >= 1) {
                    tr.exit_code = 1;
                    tr.output = "Error: Nested invoke_subagent recursion is disabled (depth limit = 1). Complete the subtask directly.";
                } else {
                    const std::string role = args.get("role").as_str("research");
                    const std::string sub_task = args.get("task").as_str();
                    const bool force_ro = args.has("read_only") && args.get("read_only").is_bool()
                                              ? args.get("read_only").as_bool(false)
                                              : false;
                    if (sub_task.empty()) {
                        tr.exit_code = 1;
                        tr.output = "Error: invoke_subagent requires non-empty 'task'.";
                    } else {
                        auto sres = run_specialist_subagent(role, sub_task, force_ro, cb);
                        tr.exit_code = sres.ok ? 0 : 1;
                        std::ostringstream oss;
                        oss << "[subagent:" << sres.role
                            << " mode=" << (sres.read_only ? "read-only" : "worktree")
                            << " ok=" << (sres.ok ? "true" : "false")
                            << " tools=" << sres.tool_calls << "]";
                        if (!sres.error.empty()) oss << "\nError: " << sres.error;
                        if (!sres.git_diff_stat.empty()) oss << "\nDiff:\n" << sres.git_diff_stat;
                        if (!sres.patch_path.empty()) oss << "\nPatch: " << sres.patch_path;
                        if (!sres.output.empty()) oss << "\n" << truncate_bounded(sres.output, 3800u);
                        tr.output = oss.str();
                    }
                }
            } else if (tc.name == "read_artifact") {
                tr.call_id = tc.id;
                tr.name = tc.name;
                Json args = Json::object();
                if (!tc.arguments_json.empty() &&
                    (!Json::try_parse(tc.arguments_json, args) || !args.is_object())) {
                    tr.exit_code = 1;
                    tr.output = "Error: Invalid/truncated tool arguments JSON";
                } else {
                    std::string aid = args.get("id").as_str();
                    int s = static_cast<int>(args.get("start_line").as_int(1));
                    int e = static_cast<int>(args.get("end_line").as_int(200));
                    tr.output = compactor_.read_artifact(aid, s, e);
                    tr.exit_code = tr.output.empty() ? 1 : 0;
                }
            } else {
                FileDiff maybe_diff;
                tr = tools_.execute(tc, &policy_, &hooks_, preview_edits, &maybe_diff,
                                    approval_ptr, &session_approved_tools_, execution_mode_);
                if ((tc.name == "edit_file" || tc.name == "edit_file_hashline" || tc.name == "write_file") &&
                    tr.exit_code == 0 && !maybe_diff.hunks.empty()) {
                    diff = std::move(maybe_diff);
                    diff.applied = !preview_edits;
                    has_diff = true;
                    pending_diffs_.push_back(diff);
                    if (!preview_edits) {
                        int start_l = diff.hunks.empty() ? 1 : diff.hunks.front().new_start;
                        int end_l   = diff.hunks.empty() ? 1 : (diff.hunks.back().new_start + diff.hunks.back().new_count);
                        ledger_.record_edited_file(diff.path, start_l, end_l, tc.name);
                    }
                    if (cb.on_pending_diff) cb.on_pending_diff(diff);
                }
                if (tc.name == "run_command") {
                    std::string summary = tr.output.size() > 160 ? tr.output.substr(tr.output.size() - 160) : tr.output;
                    ledger_.record_test_run(tr.command_hint, tr.exit_code, summary);
                }
            }

            finalize_tool_result(tc, tr, diff, has_diff);
            ++call_idx;
        }
        if (loop_guard.identical_wrapup()) {
            force_final_wrapup = true;
            if (cb.on_log) cb.on_log("[loop-guard] " + std::to_string(LoopGuard::kIdenticalForceStrikes) +
                                     " rodadas com chamadas e resultados identicos — encerrando com resposta final");
        }
    }

    // Round limit reached while model was still requesting tools: never return raw Role::Tool
    // stdout as if it were the assistant's final answer.
    const std::string limit_note =
        "[mako] Reached max tool rounds limit (" + std::to_string(effective_max_rounds) +
        " rounds, " + std::to_string(res.tool_calls_executed) + " tool call(s) executed).";
    if (cb.on_content_delta) {
        if (prev_round_emitted_text && last_emitted_char != '\n') {
            cb.on_content_delta("\n");
        }
        cb.on_content_delta(limit_note);
    }
    if (cb.on_log) cb.on_log(limit_note);

    if (!accumulated_assistant_text.empty()) {
        if (accumulated_assistant_text.back() != '\n') accumulated_assistant_text.push_back('\n');
        accumulated_assistant_text += limit_note;
    } else {
        accumulated_assistant_text = limit_note;
    }

    Message lim_msg;
    lim_msg.role         = Role::Assistant;
    lim_msg.content      = limit_note;
    lim_msg.turn_index   = turn_index_;
    lim_msg.timestamp_ms = now_ms();
    lim_msg.token_count  = tokenizer_.count_message_tokens(lim_msg);
    history_.push_back(std::move(lim_msg));
    refresh_context_count();

    res.hit_max_rounds      = true;
    res.stop_reason         = TurnStopReason::MaxToolRounds;
    res.full_assistant_text = accumulated_assistant_text;
    res.assistant_text      = accumulated_assistant_text;
    res.cockpit             = cockpit_.snapshot();
    return res;
}

int64_t AgentEngine::now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::system_clock::now().time_since_epoch())
        .count();
}

void AgentEngine::freeze_default_prefix() {
    const bool slim_local = is_live_local_warpgrid(cfg_, provider_);
    std::string sys =
        "You are mako, an ultra-light deterministic C++20 coding agent and token-saving harness. "
        "Edit surgically, cite real file paths, respect safety hooks, and keep outputs concise.";
    // Lean Zone 1 prefix budgeting: fast local TTFT AND expressive Frontier Cloud token savings!
    auto proj = load_project_instructions(
        cfg_.workspace_dir, slim_local ? std::string{} : home_directory(),
        slim_local ? 1536u : 4096u);
    if (!proj.combined_text.empty()) {
        sys += "\n\n" + proj.combined_text;
    }
    skills_ = discover_skills(cfg_.workspace_dir, home_directory());
    tools_.set_discovered_skills(skills_);
    if (!skills_.empty()) {
        if (slim_local) {
            sys += "\n\nSkills/Plugins (" + std::to_string(skills_.size()) + " loaded: " +
                   format_skills_source_summary(skills_) +
                   "): relevant skills auto-activate per prompt; call `load_skill(name=\"...\")` or `/skill <name>` anytime.";
        } else {
            sys += "\n\n" + render_skills_index_prompt(skills_, 16u);
        }
    }
    const std::string stable_mem = memory_.build_stable_memory_block(slim_local ? 400u : 1600u);
    if (!stable_mem.empty()) {
        sys += "\n\n" + stable_mem;
    }
    const std::string h2_overlay = harness2_.build_frozen_overlay(slim_local ? 1200u : 2000u);
    if (!h2_overlay.empty()) {
        sys += "\n\n" + h2_overlay;
    }
    freeze_static_prefix(sys);
}

AgentEngine::SubagentRunSummary AgentEngine::run_specialist_subagent(const std::string& role_or_id,
                                                                     const std::string& task,
                                                                     bool force_read_only,
                                                                     const TurnCallbacks& cb) {
    SubagentRunSummary summary;
    if (task.empty()) {
        summary.ok = false;
        summary.role = role_or_id.empty() ? "research" : role_or_id;
        summary.error = "empty subagent task";
        return summary;
    }
    if (g_mako_subagent_depth >= 1) {
        summary.ok = false;
        summary.role = role_or_id.empty() ? "research" : role_or_id;
        summary.error = "nested subagent recursion blocked (max depth = 1)";
        return summary;
    }
    SubagentDepthGuard depth_guard;

    SpecialistSubagentSpec spec;
    if (!harness2_.find_subagent(role_or_id, spec)) {
        if (!harness2_.find_subagent("research", spec)) {
            spec.id = role_or_id.empty() ? "research" : role_or_id;
            spec.role = "Specialist (" + spec.id + ")";
            spec.system_prompt = "You are a focused specialist subagent. Inspect targeted files, cite paths/lines, and answer concisely.";
            spec.read_only = true;
            spec.max_rounds = 8;
        } else if (!role_or_id.empty()) {
            spec.role = "Specialist (" + role_or_id + ")";
        }
    }

    const bool is_git_repo = ledger_.capture_git_state().is_git_repo;
    const bool effective_ro =
        force_read_only || spec.read_only || (execution_mode_ == AgentExecutionMode::Plan) || !is_git_repo;

    summary.role = spec.id;
    summary.read_only = effective_ro;

    if (cb.on_log) {
        cb.on_log("[subagent:" + spec.id + "] iniciando sessao isolada (" +
                  std::string(effective_ro ? "read-only/Plan" : "git-worktree") +
                  " · fonte=" + spec.source + ")");
    }

    if (effective_ro) {
        HarnessConfig child_cfg = cfg_;
        child_cfg.execution_mode = AgentExecutionMode::Plan;
        child_cfg.max_tool_rounds = std::clamp(spec.max_rounds, 2, 12);

        AgentEngine child(child_cfg, provider_);
        const bool share_parent_prefix = is_live_local_warpgrid(cfg_, provider_) && !system_prompt_.empty();
        std::string scoped_task = task;
        if (share_parent_prefix) {
            // Share byte-identical Zone-1 frozen prefix with parent session so WarpGrid RadixPrefixCache
            // hits ~100% of Zone 1 (cuts sub-agent cold TTFT from ~20s down to ~1-2s!).
            child.freeze_static_prefix(system_prompt_);
            scoped_task =
                "[SPECIALIST SUB-SESSION: " + spec.id + " — " + spec.role + "]\n" +
                spec.system_prompt +
                "\nRegras da sub-sessao: contexto isolado read-only, resposta objetiva e curta (nao escreva codigo longo no pensamento).\n\n" +
                task;
        } else {
            std::string child_sys =
                "You are MAKO specialist subagent [" + spec.id + " — " + spec.role + "].\n" +
                spec.system_prompt +
                "\nConstraints: Read-only isolated sub-session. Never repeat full files. Cite exact workspace paths and line numbers. Keep final report concise and actionable.";
            const std::string overlay = harness2_.build_frozen_overlay(800u);
            if (!overlay.empty()) {
                child_sys += "\n\n" + overlay;
            }
            child.freeze_static_prefix(child_sys);
        }

        TurnCallbacks child_cb;
        child_cb.cancel_flag = cb.cancel_flag;
        child_cb.on_approval_request = cb.on_approval_request;
        child_cb.on_live_tokens = [&](const LiveTokenStats& st) {
            if (!cb.on_live_tokens) return;
            LiveTokenStats fwd = st;
            fwd.phase = "agente:" + spec.id;
            cb.on_live_tokens(fwd);
        };
        child_cb.on_log = [&](const std::string& line) {
            if (cb.on_log) cb.on_log("[sub:" + spec.id + "] " + line);
        };
        child_cb.on_tool_start = [&](const ToolCall& tc) {
            if (cb.on_log) cb.on_log("[sub:" + spec.id + "] ▶ " + tc.name);
        };

        auto tres = child.run_turn(scoped_task, child_cb, child_cfg.max_tool_rounds, false);
        summary.ok = tres.ok;
        summary.output = truncate_bounded(tres.assistant_text, 4000u);
        summary.tool_calls = tres.tool_calls_executed;
        summary.tokens_used = tres.cockpit.ctx_used_tokens;
        summary.error = tres.error;
        return summary;
    }

    // Write-enabled specialist: isolated git worktree via WorktreeSubagentRunner
    SubagentTask st;
    st.id = spec.id + "_" + std::to_string(now_ms() % 1000000);
    st.prompt = "[SPECIALIST ROLE: " + spec.role + " (" + spec.id + ")]\n" +
                spec.system_prompt + "\n\n[TASK]\n" + task;
    st.max_tool_rounds = std::clamp(spec.max_rounds, 4, 16);
    st.keep_worktree = false;
    st.cancel_flag = cb.cancel_flag;
    st.on_approval_request = cb.on_approval_request;

    HarnessConfig sub_cfg = cfg_;
    sub_cfg.execution_mode = execution_mode_;
    auto wres = WorktreeSubagentRunner::run(st, sub_cfg, provider_, cb);
    summary.ok = wres.ok;
    summary.output = truncate_bounded(wres.assistant_output, 4000u);
    summary.patch_path = wres.patch_path;
    summary.git_diff_stat = wres.git_diff_stat;
    summary.tool_calls = static_cast<uint32_t>(std::max(0, wres.tool_calls));
    summary.error = wres.error;
    return summary;
}

AgentEngine::Harness2EvolutionResult AgentEngine::run_propose_probe_compose(const std::string& task,
                                                                            const TurnCallbacks& cb) {
    Harness2EvolutionResult evo;
    if (task.empty()) {
        evo.ok = false;
        evo.report = "Uso: /harness2 evolve <tarefa-sonda>";
        return evo;
    }

    // Ensure workspace has a Harness² scaffold so EXPERIENCE.md exists
    if (!harness2_.inspect_status().has_experience) {
        (void)harness2_.init_scaffold("auto", false, nullptr);
    }

    if (cb.on_log) cb.on_log("[harness2:evolve] Fase 1/3 PROPOSE -> gerando variante contrastiva...");

    auto run_probe = [&](const std::string& label, const std::string& extra_guidance) -> SubagentRunSummary {
        SubagentDepthGuard depth_guard;
        HarnessConfig pcfg = cfg_;
        pcfg.execution_mode = AgentExecutionMode::Plan;
        pcfg.max_tool_rounds = 6;

        AgentEngine probe(pcfg, provider_);
        std::string sys =
            "You are MAKO Harness² Probe (" + label + ").\n"
            "Analyze the task rigorously in read-only mode. Cite exact file paths, concrete invariants, and verification commands.\n" +
            extra_guidance;
        const std::string overlay = harness2_.build_frozen_overlay(1000u);
        if (!overlay.empty()) sys += "\n\n" + overlay;
        probe.freeze_static_prefix(sys);

        TurnCallbacks pcb;
        pcb.cancel_flag = cb.cancel_flag;
        pcb.on_log = [&](const std::string& line) {
            if (cb.on_log) cb.on_log("[probe:" + label + "] " + line);
        };
        auto tres = probe.run_turn(task, pcb, pcfg.max_tool_rounds, false);
        SubagentRunSummary out;
        out.ok = tres.ok;
        out.role = label;
        out.read_only = true;
        out.output = truncate_bounded(tres.assistant_text, 2400u);
        out.tool_calls = tres.tool_calls_executed;
        out.tokens_used = tres.cockpit.ctx_used_tokens;
        out.error = tres.error;
        return out;
    };

    if (cb.on_log) cb.on_log("[harness2:evolve] Fase 2/3 PROBE A (baseline) vs PROBE B (Harness² sharpened)...");
    auto probe_a = run_probe("baseline",
                             "Use default exploration order and provide a concise answer.");
    auto probe_b = run_probe("proposed-h2",
                             "HARNESS² PROPOSED OVERLAY:\n"
                             "1. Search/grep exact symbol first before reading file slices (never dump whole files).\n"
                             "2. State explicit invariants, failure modes, and exact verification commands.\n"
                             "3. End with 1 reusable situational lesson if a trap or edge case is discovered.");

    evo.baseline_tools  = probe_a.tool_calls;
    evo.proposed_tools  = probe_b.tool_calls;
    evo.baseline_tokens = probe_a.tokens_used;
    evo.proposed_tokens = probe_b.tokens_used;

    // Contrastive scoring without ground-truth labels (Harness² core principle):
    // Prefer successful probe with concrete evidence density & lower tool/token waste.
    auto score_probe = [](const SubagentRunSummary& p) -> int {
        if (!p.ok) return -1000;
        int sc = 100;
        if (!p.output.empty()) sc += std::min<int>(60, static_cast<int>(p.output.size() / 40));
        if (p.output.find('/') != std::string::npos || p.output.find('.') != std::string::npos) sc += 25;
        if (p.tool_calls > 0 && p.tool_calls <= 4) sc += 20;
        sc -= static_cast<int>(p.tool_calls * 4);
        sc -= static_cast<int>(p.tokens_used / 500);
        return sc;
    };
    const int score_a = score_probe(probe_a);
    const int score_b = score_probe(probe_b);
    const bool b_wins = (score_b >= score_a);
    evo.winner = b_wins ? "proposed-h2" : "baseline";
    evo.ok = probe_a.ok || probe_b.ok;

    if (cb.on_log) cb.on_log("[harness2:evolve] Fase 3/3 COMPOSE -> destilando contraste em EXPERIENCE.md...");

    std::string situation = "Harness2 probe (" + harness2_.inspect_status().domain + "): " +
                            truncate_bounded(task, 96u);
    // Flatten newlines for single-line EXPERIENCE.md table entry
    for (char& c : situation) {
        if (c == '\n' || c == '\r' || c == '|') c = ' ';
    }
    std::string lesson = b_wins
        ? "Targeted symbol-first probing + explicit invariant/verification checklist outperformed baseline (score " +
          std::to_string(score_b) + " vs " + std::to_string(score_a) + ")."
        : "Baseline low-overhead guidance outperformed heavy overlay on this task class (score " +
          std::to_string(score_a) + " vs " + std::to_string(score_b) + "); keep prompts minimal.";
    std::string evidence = "probe_a(ok=" + std::string(probe_a.ok ? "1" : "0") +
                           ",tools=" + std::to_string(probe_a.tool_calls) +
                           ",tok=" + std::to_string(probe_a.tokens_used) +
                           ") vs probe_b(ok=" + std::string(probe_b.ok ? "1" : "0") +
                           ",tools=" + std::to_string(probe_b.tool_calls) +
                           ",tok=" + std::to_string(probe_b.tokens_used) + ")";

    if (evo.ok) {
        (void)harness2_.record_lesson(situation, lesson, evidence, nullptr);
        evo.recorded_lesson = lesson;
    }

    std::ostringstream oss;
    oss << "Harness² Propose -> Probe -> Compose [" << evo.winner << " venceu]\n"
        << "  • Probe A (baseline):    ok=" << (probe_a.ok ? "SIM" : "NAO")
        << " · tools=" << probe_a.tool_calls << " · ctx=" << probe_a.tokens_used << " tok · score=" << score_a << "\n"
        << "  • Probe B (proposed-h2): ok=" << (probe_b.ok ? "SIM" : "NAO")
        << " · tools=" << probe_b.tool_calls << " · ctx=" << probe_b.tokens_used << " tok · score=" << score_b << "\n";
    if (!evo.recorded_lesson.empty()) {
        oss << "  • Licao gravada em .mako/harness/EXPERIENCE.md:\n    " << evo.recorded_lesson << "\n";
    }
    const auto& best = b_wins ? probe_b : probe_a;
    if (!best.output.empty()) {
        oss << "\n--- Sintese do vencedor (" << evo.winner << ") ---\n" << best.output;
    } else if (!best.error.empty()) {
        oss << "\nErro: " << best.error;
    }
    evo.report = oss.str();
    return evo;
}

void AgentEngine::refresh_context_count() {
    uint32_t total = guardian_.frozen_token_count();
    for (const auto& m : history_) {
        total += (m.token_count > 0) ? m.token_count : tokenizer_.count_message_tokens(m);
    }
    cockpit_.record_context_tokens(total);
}

} // namespace wh
