#include "agent_loop_internal.hpp"
#include "harness/loop_guard.hpp"
#include "harness/sha256.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string_view>

namespace wh::agent_detail {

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

} // namespace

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

namespace {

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

} // namespace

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

    // Pass 4: Markdown labeled tool calls such as:
    //   **Tool call: list_files**
    //   ```json
    //   {"path": "..."}
    //   ```
    if (out_calls.empty() && content.find("```") != std::string::npos) {
        std::string cleaned;
        cleaned.reserve(content.size());
        size_t cursor = 0;
        bool pass_extracted = false;
        auto is_valid_tool_ident = [](const std::string& s) -> bool {
            if (s.empty() || s.size() > 96u) return false;
            for (unsigned char ch : s) {
                if (!std::isalnum(ch) && ch != '_' && ch != '-' && ch != '.') return false;
            }
            return true;
        };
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

            // Look back at the non-empty header line right before fstart
            size_t h_end = fstart;
            while (h_end > cursor && (content[h_end - 1] == '\n' || content[h_end - 1] == '\r' ||
                                      content[h_end - 1] == ' '  || content[h_end - 1] == '\t')) {
                --h_end;
            }
            size_t h_start = h_end;
            while (h_start > cursor && content[h_start - 1] != '\n') {
                --h_start;
            }
            const std::string hdr_raw = trim_ws_copy(content.substr(h_start, h_end - h_start));
            std::string hdr_clean = hdr_raw;
            // Strip leading markdown heading/bullets/bold markers
            while (!hdr_clean.empty() && (hdr_clean.front() == '#' || hdr_clean.front() == '*' ||
                                          hdr_clean.front() == '-' || hdr_clean.front() == '`' ||
                                          hdr_clean.front() == ' ')) {
                hdr_clean.erase(0, 1);
            }
            while (!hdr_clean.empty() && (hdr_clean.back() == '*' || hdr_clean.back() == '`' ||
                                          hdr_clean.back() == ':' || hdr_clean.back() == ' ')) {
                hdr_clean.pop_back();
            }
            const std::string hdr_low = to_lower_ascii_copy(hdr_clean);
            std::string candidate_name;
            static constexpr const char* kPrefixes[] = {
                "tool call:", "tool_call:", "tool:", "call tool:", "calling tool:", "function call:"
            };
            for (const char* pfx : kPrefixes) {
                const size_t plen = std::strlen(pfx);
                if (hdr_low.rfind(pfx, 0) == 0) {
                    candidate_name = trim_ws_copy(hdr_clean.substr(plen));
                    while (!candidate_name.empty() &&
                           (candidate_name.front() == '`' || candidate_name.front() == '*')) {
                        candidate_name.erase(0, 1);
                    }
                    while (!candidate_name.empty() &&
                           (candidate_name.back() == '`' || candidate_name.back() == '*')) {
                        candidate_name.pop_back();
                    }
                    break;
                }
            }

            bool parsed_ok = false;
            const bool cand_lang = (lang == "json" || lang == "tool_call" || lang == "tool" || lang.empty());
            if (cand_lang && !candidate_name.empty() && is_valid_tool_ident(candidate_name)) {
                const std::string inner = trim_ws_copy(content.substr(nl + 1, fend - (nl + 1)));
                Json parsed;
                if (try_parse_relaxed_json_object(inner, parsed)) {
                    ToolCall tc;
                    tc.name = canonicalize_tool_name(candidate_name);
                    tc.id = "md_call_" + std::to_string(turn_index) + "_" +
                            std::to_string(round) + "_" + std::to_string(++call_seq);
                    tc.arguments_json = parsed.dump();
                    cleaned.append(content, cursor, h_start - cursor);
                    out_calls.push_back(std::move(tc));
                    parsed_ok = true;
                    pass_extracted = true;
                    extracted_any = true;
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
        low.find("teste o ") != std::string::npos || low.find("teste a ") != std::string::npos ||
        low.find("siga") != std::string::npos || low.find("continue") != std::string::npos ||
        low.find("prossiga") != std::string::npos || low.find("retome") != std::string::npos ||
        low.find("entreg") != std::string::npos || low.find("finalize") != std::string::npos ||
        low.find("conclu") != std::string::npos;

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
        "file has been created", "saved to ", "updated the file",
        "**tool call:", "tool call:"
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

namespace {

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

} // namespace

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

} // namespace wh::agent_detail
