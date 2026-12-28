#include "tui_wiring_internal.hpp"
#include "harness/cli_providers.hpp"
#include "harness/context_mode.hpp"
#include "harness/lsp_client.hpp"
#include "harness/mcp_runtime.hpp"
#include "harness/multimodal.hpp"
#include "harness/sandbox_otel.hpp"
#include "harness/skills_agents.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <sstream>

namespace wh::cli {

using tui_wiring_detail::compact_snippet;
using tui_wiring_detail::lower_copy;
using tui_wiring_detail::run_shell_command_portable;

namespace {

std::string strip_ansi_escapes_clean(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(in[i]);
        if (c == 0x1bu) {
            if (i + 1 < in.size()) {
                char n = in[i + 1];
                if (n == '[') {
                    i += 2;
                    while (i < in.size()) {
                        unsigned char fc = static_cast<unsigned char>(in[i]);
                        if (fc >= 0x40u && fc <= 0x7eu) break;
                        ++i;
                    }
                    continue;
                }
                if (n == ']') {
                    i += 2;
                    while (i < in.size()) {
                        if (in[i] == '\a') break;
                        if (in[i] == '\x1b' && i + 1 < in.size() && in[i + 1] == '\\') { ++i; break; }
                        ++i;
                    }
                    continue;
                }
                ++i;
            }
            continue;
        }
        if (c == '\r') continue;
        out.push_back(in[i]);
    }
    return out;
}

bool is_unambiguous_bare_shell_cmd(const std::string& trimmed) {
    if (trimmed.empty() || trimmed.find('\n') != std::string::npos || trimmed.find('\r') != std::string::npos) {
        return false;
    }
    if (trimmed[0] == '/' || trimmed[0] == '!') return false;
    // Reject obvious natural-language questions
    if (trimmed.find('?') != std::string::npos) return false;
    size_t sp = trimmed.find_first_of(" \t");
    std::string w0 = (sp == std::string::npos ? trimmed : trimmed.substr(0, sp));
    for (char& ch : w0) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    if (w0 == "cd") {
        // Bare `cd` or `cd <single_path_arg>`
        if (sp == std::string::npos) return true;
        std::string arg = wh::trim_ws(trimmed.substr(sp + 1));
        return !arg.empty() && arg.find(' ') == std::string::npos;
    }
    // High-confidence shell commands that are NEVER normal Portuguese/English sentences
    static constexpr const char* kUnambiguous[] = {
        "ls", "ll", "la", "pwd", "tree", "df", "du", "uname", "whoami", "uptime",
        "nproc", "ps", "lsblk", "lscpu", "which", "whereis", "realpath", "readlink",
        "free", "cat", "head", "tail", "wc", "stat", "git"
    };
    bool matched = false;
    for (const char* k : kUnambiguous) {
        if (w0 == k) { matched = true; break; }
    }
    if (!matched) return false;
    // For "free" / "cat" / "head" / "tail" / "stat", require either no args or flag/path-like args
    if (w0 == "free" || w0 == "cat" || w0 == "head" || w0 == "tail" || w0 == "stat") {
        if (sp == std::string::npos) return (w0 == "free");
        std::string arg = wh::trim_ws(trimmed.substr(sp + 1));
        if (arg.empty()) return false;
        // Must start with '-' or look like a file/path (dot, slash, or existing token without 4+ words)
        if (arg[0] != '-' && arg.find('/') == std::string::npos && arg.find('.') == std::string::npos) {
            return false;
        }
    }
    return is_readonly_shell_command(trimmed);
}

std::string redact_mcp_target(const std::string& raw) {
    if (raw.empty()) return raw;
    std::string out = raw;
    static const char* kKeys[] = {"api_key=", "apikey=", "token=", "secret=", "password=", "bearer ", "Bearer "};
    for (const char* k : kKeys) {
        const size_t klen = std::strlen(k);
        size_t pos = 0;
        while ((pos = out.find(k, pos)) != std::string::npos) {
            size_t vstart = pos + klen;
            size_t vend = vstart;
            while (vend < out.size() && !std::isspace(static_cast<unsigned char>(out[vend])) &&
                   out[vend] != '&' && out[vend] != '"' && out[vend] != '\'') {
                ++vend;
            }
            if (vend > vstart) {
                out.replace(vstart, vend - vstart, "***");
                pos = vstart + 3;
            } else {
                pos = vstart;
            }
        }
    }
    // Redact common secret prefixes like sk-..., ghp_..., AIza...
    static const char* kPfx[] = {"sk-", "ghp_", "gho_", "AIza", "xoxb-"};
    for (const char* p : kPfx) {
        const size_t plen = std::strlen(p);
        size_t pos = 0;
        while ((pos = out.find(p, pos)) != std::string::npos) {
            size_t end = pos + plen;
            while (end < out.size() && (std::isalnum(static_cast<unsigned char>(out[end])) ||
                                        out[end] == '_' || out[end] == '-')) {
                ++end;
            }
            if (end - pos >= plen + 6) {
                out.replace(pos, end - pos, std::string(p) + "***");
                pos += plen + 3;
            } else {
                pos = end;
            }
        }
    }
    return out;
}

} // namespace

bool LiveTuiRuntime::Impl::handle_slash_command(const std::string& active_pid, const std::string& trimmed) {
    if (trimmed.empty() || (trimmed[0] != '/' && trimmed[0] != '!')) return false;
    wh::AgentEngine* eng = active_engine();
    std::string cwd = app.state().workspace_dir.empty() ? cfg.workspace_dir : app.state().workspace_dir;
    if (trimmed[0] == '!' && active_pid != space_mgr.active_pane_id()) {
        // A phone can address a pane that is not on screen: run in that pane's folder, not in this one.
        auto pit = pane_engines.find(active_pid);
        if (pit == pane_engines.end() || !pit->second) {
            append_chat_message(active_pid, wh::Role::Assistant, "[shell bloqueado] Painel sem pasta de trabalho ativa");
            return true;
        }
        cwd = pit->second->config().workspace_dir;
    }

    // Split command word and remainder
    size_t sp = trimmed.find_first_of(" \t");
    std::string cmd_word = lower_copy(sp == std::string::npos ? trimmed : trimmed.substr(0, sp));
    std::string rest     = (sp == std::string::npos) ? "" : wh::trim_ws(trimmed.substr(sp + 1));

    // 1. UI Modals
    if (cmd_word == "/clear" || cmd_word == "/reset" || cmd_word == "/new") {
        if (turn_running_.load(std::memory_order_acquire)) {
            app.state().status_flash = "Aguarde ou pressione Esc para cancelar antes de /clear";
            return true;
        }
        pane_ui_messages[active_pid].clear();
        pane_synced_history_n[active_pid] = 0;
        pane_has_optimistic_user[active_pid] = false;
        if (eng) {
            eng->restore_history({});
        }
        app.state().messages.clear();
        app.state().chat_scroll = 0;
        app.state().status_flash = "✓ Chat limpo (novo contexto iniciado)";
        app.state().terminal_logs.push_back("[mako] /clear — historico do chat limpo (contexto zerado)");
        sync_state();
        return true;
    }
    if (cmd_word == "/logs") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        const auto& logs = app.state().terminal_logs;
        if (logs.empty()) {
            append_chat_message(active_pid, wh::Role::Assistant, "(sem logs internos nesta sessao)");
        } else {
            size_t start = logs.size() > 25 ? (logs.size() - 25) : 0;
            std::ostringstream oss;
            oss << "Logs recentes do MAKO (" << (logs.size() - start) << "/" << logs.size() << "):";
            for (size_t i = start; i < logs.size(); ++i) {
                oss << "\n  " << logs[i];
            }
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        }
        return true;
    }
    if (cmd_word == "/setup") {
        app.open_setup_modal();
        return true;
    }
    if (cmd_word == "/fk" || cmd_word == "/agenfk") {
        refresh_agenfk_board();
        app.open_agenfk_modal();
        return true;
    }
    if (cmd_word == "/memory" || cmd_word == "/mem") {
        refresh_memory_view();
        app.open_memory_modal();
        return true;
    }
    if (cmd_word == "/models" || cmd_word == "/model") {
        refresh_model_picker_items(false);
        if (!rest.empty()) {
            std::string qlow = lower_copy(rest);
            int exact_idx = -1;
            std::vector<int> ready_matches;
            const auto& items = app.state().model_picker_items;
            for (int i = 0; i < static_cast<int>(items.size()); ++i) {
                std::string mlow = lower_copy(items[static_cast<size_t>(i)].model_id);
                if (mlow == qlow) {
                    exact_idx = i;
                    if (items[static_cast<size_t>(i)].ready) break;
                }
                if (items[static_cast<size_t>(i)].ready && mlow.find(qlow) != std::string::npos) {
                    ready_matches.push_back(i);
                }
            }
            int chosen_idx = (exact_idx >= 0) ? exact_idx
                                              : (ready_matches.size() == 1 ? ready_matches.front() : -1);
            if (chosen_idx >= 0 && app.on_open_model_pane) {
                const auto& it = items[static_cast<size_t>(chosen_idx)];
                app.on_open_model_pane(it.profile_id, it.model_id);
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "Modelo alterado para **" + app.state().model_label + "** (" +
                                        it.provider_label + ").");
                return true;
            }
            app.open_model_picker_modal();
            app.state().model_picker_query = rest;
            app.state().model_picker_sel   = 0;
            return true;
        }
        app.open_model_picker_modal();
        return true;
    }
    if (cmd_word == "/connect" || cmd_word == "/server") {
        if (rest.empty()) {
            app.open_add_server_modal();
            return true;
        }
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (app.on_add_remote_server) app.on_add_remote_server(rest);
        append_chat_message(active_pid, wh::Role::Assistant,
                            app.state().status_flash.empty() ? ("[server] configurado: " + rest)
                                                             : app.state().status_flash);
        return true;
    }

    // 2. /mode [plan|manual|auto|full-auto]
    if (cmd_word == "/mode") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (rest.empty()) {
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "Modo atual: [" + std::string(wh::execution_mode_name(current_exec_mode)) + "]\n"
                "  • plan      — somente leitura (planejamento/analise)\n"
                "  • manual    — pede aprovacao antes de editar arquivos ou rodar comandos\n"
                "  • auto      — Full Auto: edita e executa comandos seguros sem perguntar (so pede aprovacao em destrutivos como rm -rf)\n"
                "Atalhos: Shift+Tab · clique em [MANUAL]/[MODO:...] · /mode auto · ou [safety] mode = \"auto\" em warp-harness.toml");
            return true;
        }
        std::string arg = lower_copy(rest);
        int m = -1;
        if (arg == "plan" || arg == "0")                                       m = 0;
        else if (arg == "manual" || arg == "1")                                m = 1;
        else if (arg == "auto" || arg == "full" || arg == "full-auto" || arg == "2") m = 2;
        if (m < 0) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "Modo desconhecido '" + rest + "'. Use: /mode plan | manual | auto");
            return true;
        }
        app.set_execution_mode(m);
        append_chat_message(
            active_pid, wh::Role::Assistant,
            "Modo alterado -> [" + std::string(wh::execution_mode_name(current_exec_mode)) +
                "] · Disciplina: " + gamification.current_identity().icon + " " +
                gamification.current_identity().name +
                (app.state().gamification_badge.empty() ? "" : ("\n" + app.state().gamification_badge)));
        return true;
    }

    // 3. /gamify [off|minimal|full]
    if (cmd_word == "/gamify") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (rest.empty()) {
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "Gamification atual: " +
                    std::string(wh::ecosystem::gamification_mode_name(gamification.mode())) +
                    "\nBadge: " + (app.state().gamification_badge.empty() ? "(off)" : app.state().gamification_badge) +
                    "\nUso: /gamify off | minimal | full");
            return true;
        }
        std::string arg = lower_copy(rest);
        if (arg != "off" && arg != "minimal" && arg != "full") {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "Modo desconhecido '" + rest + "'. Use: /gamify off | minimal | full");
            return true;
        }
        auto gm = wh::ecosystem::parse_gamification_mode(arg);
        {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            gamification.set_mode(gm);
        }
        app.state().gamification_badge = format_gamification_badge_now();
        app.state().status_flash = "Gamification -> " + std::string(wh::ecosystem::gamification_mode_name(gm));
        append_chat_message(
            active_pid, wh::Role::Assistant,
            "Gamification -> " + std::string(wh::ecosystem::gamification_mode_name(gm)) +
                (app.state().gamification_badge.empty() ? " (badge oculto)" : ("\n" + app.state().gamification_badge)));
        return true;
    }

    // 4. /cd [dir]
    if (cmd_word == "/cd") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        std::string dir_arg = rest.empty() ? "~" : rest;
        std::string cerr;
        if (change_active_directory(dir_arg, &cerr)) {
            const auto& st = app.state();
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "cwd -> " + st.workspace_dir + "\nRepo: " + st.repo_name + " [" + st.branch + "] · Remote: " +
                    st.git_remote_label);
        } else {
            append_chat_message(active_pid, wh::Role::Assistant, "[cd] " + cerr);
        }
        return true;
    }

    // 5. /skills | /skill [name [extra]]
    if (cmd_word == "/skills" || (cmd_word == "/skill" && rest.empty())) {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        auto skills = eng ? eng->skills() : wh::discover_skills(cwd);
        std::ostringstream oss;
        oss << "Progressive SKILL.md (" << skills.size() << " descobertas · "
            << wh::format_skills_source_summary(skills) << "):";
        if (skills.empty()) {
            oss << "\n  (nenhuma SKILL.md encontrada em .claude/.codex/.pi/.agents/~/projects/skills)";
        } else {
            for (const auto& s : skills) {
                oss << "\n  • /skill " << s.name << " [" << s.source << "] (~" << s.summary_tokens << " tok) — " << s.description;
            }
        }
        append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        return true;
    }
    if (cmd_word == "/skill" && !rest.empty() && eng) {
        size_t sp2 = rest.find_first_of(" \t");
        std::string sname = (sp2 == std::string::npos) ? rest : rest.substr(0, sp2);
        std::string extra = (sp2 == std::string::npos) ? "" : wh::trim_ws(rest.substr(sp2 + 1));
        if (const auto* sk = wh::find_skill_by_name(eng->skills(), sname)) {
            std::string body = wh::load_skill_body(*sk);
            app.state().terminal_logs.push_back(
                "[skill] carregado '" + sk->name + "' (" + std::to_string(body.size()) + " bytes)");
            std::string full_prompt = "Apply skill '" + sk->name + "':\n" + body;
            if (!extra.empty()) full_prompt += "\n\nUser request:\n" + extra;
            start_async_llm_turn(active_pid, full_prompt);
        } else {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[skill] nao encontrado: '" + sname + "' (use /skills para listar)");
        }
        return true;
    }

    // 6. /mcp | /mcps | /connectors | /conectores | /integracoes
    //    - /mcp (sem args) ou /connectors modal -> abre modal interativo (mesmo do botao [MCP:N] e F7)
    //    - /mcps, /connectors, /conectores, /integracoes, /mcp list -> lista todos os MCPs e conectores Frontier
    if (cmd_word == "/mcp" || cmd_word == "/mcps" ||
        cmd_word == "/connectors" || cmd_word == "/conectores" || cmd_word == "/integracoes") {
        refresh_integrations();
        const bool is_list_alias = (cmd_word != "/mcp");
        if ((cmd_word == "/mcp" && rest.empty()) || rest == "modal" || rest == "ui") {
            app.open_mcp_modal();
            app.state().status_flash = "MCPs & Conectores: clique/Enter p/ conectar · [a] locais · [r] redescobrir · [h] ajuda IA";
            return true;
        }
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if ((is_list_alias && rest.empty()) || rest == "list" || rest == "ls") {
            std::vector<const wh::IntegrationEntry*> stdio_mcps;
            std::vector<const wh::IntegrationEntry*> remote_connectors;
            std::vector<const wh::IntegrationEntry*> other_integs;
            for (const auto& it : app.state().integrations) {
                if (it.kind == "mcp") {
                    const bool is_remote =
                        it.command_or_target.rfind("https://", 0) == 0 ||
                        it.command_or_target.rfind("http://", 0) == 0;
                    if (is_remote) remote_connectors.push_back(&it);
                    else           stdio_mcps.push_back(&it);
                } else {
                    other_integs.push_back(&it);
                }
            }
            std::ostringstream oss;
            oss << "MCPs & Conectores Frontier (" << app.state().integrations.size()
                << " total · " << stdio_mcps.size() << " stdio · "
                << remote_connectors.size() << " HTTP/SSE · "
                << other_integs.size() << " integracoes):";
            if (!remote_connectors.empty()) {
                oss << "\n\n[Conectores Frontier HTTP/SSE/OAuth (" << remote_connectors.size() << ")]";
                for (const auto* it : remote_connectors) {
                    const char* dot = it->connected ? "●" : (it->enabled ? "○" : "✗");
                    oss << "\n  " << dot << " " << it->name << " [" << it->source << "] "
                        << it->status_text << " · " << redact_mcp_target(it->command_or_target);
                }
            }
            if (!stdio_mcps.empty()) {
                oss << "\n\n[Servidores MCP Locais stdio (" << stdio_mcps.size() << ")]";
                for (const auto* it : stdio_mcps) {
                    const char* dot = it->connected ? "●" : (it->enabled ? "○" : "✗");
                    oss << "\n  " << dot << " " << it->name << " [" << it->source << "] "
                        << it->status_text << " · " << redact_mcp_target(it->command_or_target);
                }
            }
            if (!other_integs.empty()) {
                oss << "\n\n[Motores & Integracoes (" << other_integs.size() << ")]";
                for (const auto* it : other_integs) {
                    const char* dot = it->connected ? "●" : (it->enabled ? "○" : "✗");
                    oss << "\n  " << dot << " " << it->name << " [" << it->kind << "] "
                        << it->status_text << " · " << redact_mcp_target(it->command_or_target);
                }
            }
            if (eng) {
                auto mcp_idx = eng->tools().get_mcp_compact_index();
                oss << "\n\nTools MCP conectadas (" << mcp_idx.size() << "):";
                for (const auto& [tname, tsum] : mcp_idx) {
                    oss << "\n  • " << tname << " — " << tsum;
                }
            }
            oss << "\n\nDica: clique em [MCP] no topo (ou digite /mcp / F7) para gerenciar, ou use /mcp connect <nome>.";
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }
        if (rest.rfind("disconnect ", 0) == 0 && eng && eng->tools().mcp_manager()) {
            std::string sname = wh::trim_ws(rest.substr(11));
            eng->tools().mcp_manager()->disconnect_server(sname);
            sync_mcp_runtime_status_into_integrations();
            append_chat_message(active_pid, wh::Role::Assistant, "[mcp] desconectado: '" + sname + "'");
            sync_state();
            return true;
        }
        if (rest.rfind("trust ", 0) == 0 && eng && eng->tools().mcp_manager()) {
            std::string sname = wh::trim_ws(rest.substr(6));
            bool ok = eng->tools().mcp_manager()->set_server_trusted(sname, true);
            append_chat_message(active_pid, wh::Role::Assistant,
                                ok ? ("[mcp] servidor '" + sname + "' marcado como trusted nesta sessao.")
                                   : ("[mcp] servidor nao encontrado: '" + sname + "'"));
            return true;
        }
        if (rest.rfind("connect ", 0) == 0 && eng && eng->tools().mcp_manager()) {
            std::string sname = wh::trim_ws(rest.substr(8));
            std::string merr;
            bool ok = eng->tools().mcp_manager()->connect_server(sname, 5000, &merr);
            if (!ok) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[mcp] falha ao conectar '" + sname + "': " + merr);
            } else {
                auto tools = eng->tools().mcp_manager()->all_discovered_tools();
                std::ostringstream oss;
                oss << "[mcp] conectado a '" << sname << "' — tools disponiveis:";
                for (const auto& t : tools) {
                    if (t.server == sname) {
                        oss << "\n  • " << t.qualified_name << " — " << t.description;
                    }
                }
                append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            }
            return true;
        }
        if (rest.rfind("search ", 0) == 0 || rest == "search") {
            std::string q = (rest.size() > 7) ? wh::trim_ws(rest.substr(7)) : "";
            std::ostringstream oss;
            oss << "MCP Search ('" << q << "'):";
            if (eng) {
                auto tr = eng->tools().tool_search(q);
                oss << "\n" << (tr.output.empty() ? "(sem resultados no registro MCP)" : tr.output);
            }
            int matched_int = 0;
            std::string ql = lower_copy(q);
            for (const auto& it : app.state().integrations) {
                if (ql.empty() || lower_copy(it.name).find(ql) != std::string::npos ||
                    lower_copy(it.kind).find(ql) != std::string::npos) {
                    oss << "\n  [int] " << it.name << " (" << it.status_text << ") · "
                        << redact_mcp_target(it.command_or_target);
                    ++matched_int;
                }
            }
            if (matched_int == 0 && !eng) oss << "\n  (nenhuma correspondencia)";
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }
        if (rest.rfind("call ", 0) == 0 && eng) {
            std::string call_rest = wh::trim_ws(rest.substr(5));
            size_t sp2 = call_rest.find_first_of(" \t");
            std::string tname = (sp2 == std::string::npos) ? call_rest : call_rest.substr(0, sp2);
            std::string targs = (sp2 == std::string::npos) ? "{}" : wh::trim_ws(call_rest.substr(sp2 + 1));
            if (targs.empty()) targs = "{}";
            wh::ToolCall tc{"mcp_slash", tname, targs};
            auto tr = eng->tools().execute(tc, &eng->policy(), &eng->hooks(), false, nullptr,
                                           nullptr, nullptr, current_exec_mode);
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[mcp call " + tname + " · exit=" + std::to_string(tr.exit_code) + "]\n" +
                    (tr.output.empty() ? "(sem saida)" : tr.output));
            return true;
        }
        append_chat_message(active_pid, wh::Role::Assistant,
                            "Uso: /mcp | /mcp connect <srv> | /mcp trust <srv> | /mcp search <query> | /mcp call <tool> [json]");
        return true;
    }

    // 6a. /lsp | /lsp diag <file> | /lsp def <file> <line> <col> | /lsp sym <file|query>
    if (cmd_word == "/lsp") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (!eng || !eng->tools().lsp_manager()) {
            append_chat_message(active_pid, wh::Role::Assistant, "[lsp] gerenciador LSP indisponivel nesta sessao.");
            return true;
        }
        auto* lsp_mgr = eng->tools().lsp_manager();
        if (rest.empty()) {
            auto statuses = lsp_mgr->status();
            std::ostringstream oss;
            oss << "Servidores LSP detectados (" << statuses.size() << ", lazy on-demand):";
            for (const auto& s : statuses) {
                const char* dot = s.running ? "●" : (s.installed ? "○" : "✗");
                oss << "\n  " << dot << " " << s.language_id << " · " << s.binary;
                if (s.running) {
                    oss << " [running pid=" << s.pid << "]";
                } else if (s.installed) {
                    oss << " [installed: " << s.resolved_path << "]";
                } else {
                    oss << " [not installed]";
                }
            }
            oss << "\nUso: /lsp | /lsp diag <file> | /lsp def <file> <line> <col> | /lsp sym <file|query>";
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }

        if (rest.rfind("diag ", 0) == 0) {
            std::string fpath = wh::trim_ws(rest.substr(5));
            wh::Json args = wh::Json::object();
            args["path"] = fpath;
            wh::ToolCall tc{"lsp_slash_diag", "lsp_diagnostics", args.dump()};
            auto tr = eng->tools().execute(tc, &eng->policy(), &eng->hooks(), false, nullptr,
                                           nullptr, nullptr, current_exec_mode);
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[lsp diag " + fpath + " · exit=" + std::to_string(tr.exit_code) + "]\n" +
                    (tr.output.empty() ? "(sem saida)" : tr.output));
            return true;
        }

        if (rest.rfind("def ", 0) == 0) {
            std::istringstream iss(wh::trim_ws(rest.substr(4)));
            std::string fpath;
            int line = 0;
            int col  = 0;
            if (!(iss >> fpath >> line >> col) || fpath.empty() || line < 1 || col < 1) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "Uso: /lsp def <file> <line> <col> (linha e coluna 1-based)");
                return true;
            }
            wh::Json args = wh::Json::object();
            args["path"] = fpath;
            args["line"] = line;
            args["col"]  = col;
            wh::ToolCall tc{"lsp_slash_def", "lsp_definition", args.dump()};
            auto tr = eng->tools().execute(tc, &eng->policy(), &eng->hooks(), false, nullptr,
                                           nullptr, nullptr, current_exec_mode);
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[lsp def " + fpath + ":" + std::to_string(line) + ":" + std::to_string(col) +
                    " · exit=" + std::to_string(tr.exit_code) + "]\n" +
                    (tr.output.empty() ? "(sem saida)" : tr.output));
            return true;
        }

        if (rest.rfind("sym ", 0) == 0 || rest == "sym") {
            std::string arg = (rest.size() > 4) ? wh::trim_ws(rest.substr(4)) : "";
            wh::Json args = wh::Json::object();
            bool is_file = false;
            if (!arg.empty() && wh::SafetyPolicy::is_path_within_workspace(eng->tools().workspace_dir(), arg)) {
                std::error_code ec;
                std::filesystem::path full = std::filesystem::path(arg).is_absolute()
                                                 ? std::filesystem::path(arg)
                                                 : (std::filesystem::path(eng->tools().workspace_dir()) / arg);
                if (std::filesystem::is_regular_file(full, ec)) {
                    is_file = true;
                }
            }
            if (is_file) {
                args["path"] = arg;
            } else {
                args["query"] = arg;
            }
            wh::ToolCall tc{"lsp_slash_sym", "lsp_symbols", args.dump()};
            auto tr = eng->tools().execute(tc, &eng->policy(), &eng->hooks(), false, nullptr,
                                           nullptr, nullptr, current_exec_mode);
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[lsp sym " + arg + " · exit=" + std::to_string(tr.exit_code) + "]\n" +
                    (tr.output.empty() ? "(sem saida)" : tr.output));
            return true;
        }

        append_chat_message(active_pid, wh::Role::Assistant,
                            "Uso: /lsp | /lsp diag <file> | /lsp def <file> <line> <col> | /lsp sym <file|query>");
        return true;
    }

    // 6b. /bg <cmd> | /jobs | /bg-kill <id> (Sprint P1 PTY background shell)
    if (cmd_word == "/bg") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (rest.empty()) {
            append_chat_message(active_pid, wh::Role::Assistant, "Uso: /bg <comando> (ex: /bg make test)");
            return true;
        }
        if (current_exec_mode == wh::AgentExecutionMode::Plan) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[bg] bloqueado no modo PLAN (mude com Shift+Tab para MANUAL ou AUTO)");
            return true;
        }
        std::string ws_dir = eng ? eng->config().workspace_dir : cfg.workspace_dir;
        auto sec_eval = wh::SecurityModePolicy::evaluate_tool(
            cfg.security_mode, "run_command", "", ws_dir);
        if (sec_eval.action != wh::HookDecision::Allow) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[bg] comando bloqueado pelo modo de seguranca (" +
                                    std::string(wh::security_mode_name(cfg.security_mode)) + "): " +
                                    sec_eval.reason);
            return true;
        }
        if (eng && eng->policy().mode() == wh::SafetyMode::ReadOnly) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[bg] comando bloqueado no modo ReadOnly.");
            return true;
        }
        if (is_destructive_shell_command(rest)) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[bg] comando perigoso (destrutivo ou de rede) bloqueado em background: " + rest);
            return true;
        }
        std::string berr;
#ifdef _WIN32
        std::string jid;
        berr = "PTY background jobs requerem Linux/macOS (use !cmd para execucao direta no Windows)";
#else
        std::string jid = pty_shells.start_job(rest, ws_dir, &berr);
#endif
        if (jid.empty()) {
            append_chat_message(active_pid, wh::Role::Assistant, "[bg] falha ao iniciar: " + berr);
        } else {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[bg] iniciado job PTY '" + jid + "': " + rest + " (use /jobs para acompanhar)");
        }
        return true;
    }
    if (cmd_word == "/jobs") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
#ifdef _WIN32
        append_chat_message(active_pid, wh::Role::Assistant, "[jobs] PTY background jobs disponiveis apenas no Linux/macOS.");
        return true;
#else
        auto jobs = pty_shells.list_jobs();
        if (jobs.empty()) {
            append_chat_message(active_pid, wh::Role::Assistant, "[jobs] nenhum job PTY em background.");
            return true;
        }
        std::ostringstream oss;
        oss << "PTY Background Jobs (" << jobs.size() << "):";
        for (const auto& j : jobs) {
            std::string delta;
            bool running = j.running;
            int ec = j.exit_code;
            (void)pty_shells.poll_job(j.job_id, delta, running, ec);
            oss << "\n  • " << j.job_id << " [" << (running ? "running" : ("exit=" + std::to_string(ec)))
                << "] " << j.command;
            if (!delta.empty()) {
                if (delta.size() > 240) delta = delta.substr(delta.size() - 240);
                oss << "\n    ↳ " << delta;
            }
        }
        append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        return true;
#endif
    }
    if (cmd_word == "/bg-kill") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
#ifdef _WIN32
        bool ok = false;
#else
        bool ok = !rest.empty() && pty_shells.kill_job(rest);
#endif
        append_chat_message(active_pid, wh::Role::Assistant,
                            ok ? ("[bg] encerrado job '" + rest + "'.")
                               : ("[bg] job nao encontrado: '" + rest + "'"));
        return true;
    }

    // 6b2. /hicache & /savings (0 tokens LLM — WarpGrid HiCache & Frontier savings telemetry)
    if (cmd_word == "/hicache") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (eng) eng->poll_warpgrid_status(false);
        const auto cs = eng ? eng->cockpit().snapshot() : app.state().cockpit;
        std::ostringstream oss;
        oss << "WarpGrid HiCache Guardrail (" << (cs.warpgrid_connected ? "CONECTADO" : "offline") << "):\n";
        if (cs.kv_blocks_total > 0) {
            oss << "  • Tier ativo:     " << (cs.hicache_tier.empty() ? "T1-VRAM" : cs.hicache_tier)
                << " · Formato KV: " << (cs.hicache_kv_format.empty() ? "auto" : cs.hicache_kv_format);
            if (cs.hicache_kv_compression > 0.1f) {
                char cbuf[32];
                std::snprintf(cbuf, sizeof(cbuf), " (%.2fx vs BF16)", cs.hicache_kv_compression);
                oss << cbuf;
            }
            oss << "\n  • Blocos KV:      " << cs.kv_blocks_used << " / " << cs.kv_blocks_total
                << " (" << static_cast<int>(cs.hicache_usage_pct + 0.5f) << "% · "
                << cs.hicache_block_size << " tok/blk)\n"
                << "  • Capacidade KV:  " << cs.hicache_token_capacity << " tok total"
                << " · Slot budget: " << cs.hicache_slot_token_budget << " tok"
                << " (" << cs.hicache_max_slots << " slot)\n"
                << "  • Teto seguro N2: " << cs.hicache_safe_token_limit << " tok"
                << " (compacta @" << static_cast<int>(cfg.hicache_compact_pct)
                << "% · auto-handoff @" << static_cast<int>(cfg.hicache_handoff_pct) << "%)\n"
                << "  • Snapshots:      " << cs.hicache_prefix_snapshots
                << " · KV Mem: " << cs.hicache_kv_total_mib << " MiB"
                << " · SSD Cache: " << (cs.ssd_cache_enabled ? "ON" : "OFF") << "\n"
                << "  • Auto-Handoffs:  " << cs.handoff_count << " total (" << cs.hicache_handoffs << " via HiCache)"
                << " · Cache Hit: " << static_cast<int>(cs.cache_hit_pct + 0.5f) << "%";
        } else {
            oss << "  • Nenhum servidor WarpGrid com HiCache ativo nesta sessao.\n"
                << "  • Protecao ativa via contexto efetivo: " << cs.ctx_used_tokens
                << "/" << cs.ctx_effective_limit << " tok (auto-handoff @"
                << static_cast<int>(cfg.auto_handoff_effective_pct) << "%).";
        }
        append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        return true;
    }
    if (cmd_word == "/savings") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        const auto cs = eng ? eng->cockpit().snapshot() : app.state().cockpit;
        const uint64_t total_saved = cs.tokens_saved_cache + cs.tokens_saved_compaction;
        std::ostringstream oss;
        oss << "MAKO Economia de Tokens & Custo (" << (cs.model_name.empty() ? cfg.model_name : cs.model_name) << "):\n"
            << "  • Prompt/HiCache Hit:    " << static_cast<int>(cs.cache_hit_pct + 0.5f)
            << "% (" << cs.total_cached_tokens << " tok reutilizados · 0 mutacoes Zone 1: "
            << (cs.prefix_mutations == 0 ? "OK" : "BREAK") << ")\n"
            << "  • Economizados (Cache):  " << cs.tokens_saved_cache << " tok efetivos\n"
            << "  • Economizados (N0/N2):  " << cs.tokens_saved_compaction << " tok (pruned="
            << cs.artifacts_pruned << " · handoffs=" << cs.handoff_count << ")\n"
            << "  • Total economizado:     " << total_saved << " tok · Estimativa: "
            << wh::CockpitEngine::format_usd_cost(cs.usd_saved_total) << " salvos\n"
            << "  • Tecnicas ativas:       Zone 1 64-tok freeze + sticky prompt_cache_key + "
            << "Anthropic 3-breakpoints + deferred schemas + ContextMode 70-92% + HiCache N0/N2.";
        append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        return true;
    }

    // 6c. /harness2 [status|init [domain]|learn <sit>|<lesson>[|<evidence>]|evolve <task>]
    if (cmd_word == "/harness2" || cmd_word == "/h2") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (!eng) {
            append_chat_message(active_pid, wh::Role::Assistant, "(nenhum AgentEngine ativo nesta pane)");
            return true;
        }
        std::string sub_cmd = rest;
        std::string sub_arg;
        const size_t sp = rest.find(' ');
        if (sp != std::string::npos) {
            sub_cmd = rest.substr(0, sp);
            sub_arg = wh::trim_ws(rest.substr(sp + 1));
        }
        for (char& c : sub_cmd) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));

        if (sub_cmd.empty() || sub_cmd == "status") {
            append_chat_message(active_pid, wh::Role::Assistant, eng->harness2().format_status_report());
            return true;
        }
        if (sub_cmd == "init") {
            std::string dom = sub_arg.empty() ? "auto" : sub_arg;
            std::string herr;
            if (eng->harness2().init_scaffold(dom, false, &herr)) {
                eng->set_workspace_dir(cwd);
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "[harness2] Scaffold 8-arquivos inicializado em .mako/harness/!\n\n" +
                        eng->harness2().format_status_report());
            } else {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[harness2] Falha ao inicializar scaffold: " + herr);
            }
            return true;
        }
        if (sub_cmd == "learn") {
            const size_t p1 = sub_arg.find('|');
            if (p1 == std::string::npos) {
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "Uso: /harness2 learn <situacao> | <licao> [| <evidencia>]");
                return true;
            }
            std::string sit = wh::trim_ws(sub_arg.substr(0, p1));
            std::string rem = wh::trim_ws(sub_arg.substr(p1 + 1));
            std::string les = rem;
            std::string ev;
            const size_t p2 = rem.find('|');
            if (p2 != std::string::npos) {
                les = wh::trim_ws(rem.substr(0, p2));
                ev  = wh::trim_ws(rem.substr(p2 + 1));
            }
            std::string lerr;
            if (eng->harness2().record_lesson(sit, les, ev, &lerr)) {
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "[harness2] Licao gravada em .mako/harness/EXPERIENCE.md (" +
                        std::to_string(eng->harness2().load_lessons().size()) +
                        " licoes ativas · injecao automatica em Zone 3).");
            } else {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[harness2] Erro ao gravar licao: " + lerr);
            }
            return true;
        }
        if (sub_cmd == "evolve") {
            if (sub_arg.empty()) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "Uso: /harness2 evolve <tarefa-sonda>");
                return true;
            }
            start_async_harness2_evolve(active_pid, eng, sub_arg);
            return true;
        }
        append_chat_message(
            active_pid, wh::Role::Assistant,
            "Subcomandos /harness2:\n"
            "  /harness2 status                                  Estado dos 8 arquivos + EXPERIENCE.md\n"
            "  /harness2 init [auto|warpgrid|studio3d|letsmarketing|mako]\n"
            "  /harness2 learn <situacao> | <licao> [| <evid>]   Registra licao em EXPERIENCE.md\n"
            "  /harness2 evolve <tarefa-sonda>                   Ciclo Propose -> Probe -> Compose");
        return true;
    }

    // 6d. /agents (Antigravity-style specialist subagent roster)
    if (cmd_word == "/agents") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (!eng) {
            append_chat_message(active_pid, wh::Role::Assistant, "(nenhum AgentEngine ativo nesta pane)");
            return true;
        }
        auto specs = eng->harness2().list_subagents();
        std::ostringstream oss;
        oss << "MAKO Specialist Subagents (" << specs.size() << " disponiveis — built-in + .mako/harness + ~/projects/skills/agents):";
        for (const auto& sp : specs) {
            oss << "\n  • " << sp.id << " [" << (sp.read_only ? "read-only" : "worktree")
                << " · " << sp.source << "] — " << sp.description;
        }
        oss << "\n\nUse: /subagent <role> <tarefa>  (ex: /subagent research mapear modulo X)";
        append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        return true;
    }

    // 6e. /subagent [list | <role> <tarefa> | <tarefa>] (Antigravity specialist + Sprint P1 worktree)
    if (cmd_word == "/subagent") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (rest.empty() || !eng) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "Uso: /subagent [role] <tarefa>  (ou /subagent list / /agents para listar especialistas)");
            return true;
        }
        std::string first_tok = rest;
        std::string after_tok;
        const size_t sp = rest.find(' ');
        if (sp != std::string::npos) {
            first_tok = rest.substr(0, sp);
            after_tok = wh::trim_ws(rest.substr(sp + 1));
        }
        std::string low_first = first_tok;
        for (char& c : low_first) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (low_first == "list") {
            auto specs = eng->harness2().list_subagents();
            std::ostringstream oss;
            oss << "Especialistas disponiveis (" << specs.size() << "):";
            for (const auto& s : specs) {
                oss << "\n  • " << s.id << " [" << (s.read_only ? "read-only" : "worktree") << "] — " << s.description;
            }
            append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            return true;
        }

        wh::SpecialistSubagentSpec matched_spec;
        if (!after_tok.empty() && eng->harness2().find_subagent(first_tok, matched_spec)) {
            if (!matched_spec.read_only && current_exec_mode == wh::AgentExecutionMode::Plan) {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[subagent:" + matched_spec.id + "] especialista de escrita bloqueado no modo PLAN "
                                    "(mude com Shift+Tab para MANUAL/AUTO, ou use um especialista read-only como 'research'/'verifier')");
                return true;
            }
            start_async_specialist_subagent(active_pid, eng, matched_spec.id, after_tok, matched_spec.read_only);
            return true;
        }

        if (current_exec_mode == wh::AgentExecutionMode::Plan) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[subagent] bloqueado no modo PLAN (mude com Shift+Tab para MANUAL ou AUTO, ou use /subagent research <tarefa>)");
            return true;
        }
        start_async_subagent_task(active_pid, eng, rest);
        return true;
    }

    // 7. /tools
    if (cmd_word == "/tools") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        std::ostringstream oss;
        if (eng) {
            auto idx = eng->tools().get_compact_tool_index(true);
            auto mem_schemas = eng->memory().tool_schemas_json();
            oss << "MAKO Native Tools (" << (idx.size() + mem_schemas.size())
                << " ativas · modo " << wh::execution_mode_name(current_exec_mode) << "):";
            for (const auto& [name, desc] : idx) {
                oss << "\n  • " << name << " — " << desc;
            }
            for (const auto& [mname, _] : mem_schemas) {
                oss << "\n  • " << mname << " — Sovereign 4-layer memory tool";
            }
        } else {
            oss << "(nenhum AgentEngine ativo nesta pane)";
        }
        append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        return true;
    }

    // 8. /tree (MakoStore DAG)
    if (cmd_word == "/tree") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (!mako_store.is_open()) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[tree] MakoStore indisponivel (workspace somente leitura ou demo).");
            return true;
        }
        std::vector<wh::storage::TurnRecord> branch;
        std::string tip_id;
        {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            tip_id = store_last_turn_id;
        }
        if (!tip_id.empty()) {
            branch = mako_store.get_branch_path(tip_id);
        } else {
            auto page = mako_store.read_session_page(store_session_id, 0, 65536);
            branch = std::move(page.turns);
        }
        std::ostringstream oss;
        oss << "Session DAG (" << store_session_id << " · " << branch.size() << " turns em .mako/mako.db):";
        if (branch.empty()) {
            oss << "\n  (sessao ainda sem turns gravados)";
        } else {
            size_t start = branch.size() > 16 ? (branch.size() - 16) : 0;
            for (size_t i = start; i < branch.size(); ++i) {
                const auto& tr = branch[i];
                oss << "\n  " << (i + 1 == branch.size() ? "● " : "├─") << tr.id
                    << " [" << tr.role << "] " << compact_snippet(tr.content, 68);
            }
        }
        append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        return true;
    }

    // 9. /fork [turn_id]
    if (cmd_word == "/fork") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (!mako_store.is_open()) {
            append_chat_message(active_pid, wh::Role::Assistant, "[fork] MakoStore indisponivel.");
            return true;
        }
        std::string target_id = rest;
        if (target_id.empty()) {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            target_id = store_last_turn_id;
        }
        if (target_id.empty()) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[fork] Nenhum turn anterior para bifurcar (envie um prompt ou passe /fork <turn_id>).");
            return true;
        }
        std::string ferr;
        auto forked = mako_store.fork_from(target_id, "system", "[branch fork from " + target_id + "]",
                                           "", "", &ferr);
        if (!forked) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[fork] Falha ao bifurcar '" + target_id + "': " + ferr);
            return true;
        }
        {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            store_last_turn_id = forked->id;
        }
        append_chat_message(active_pid, wh::Role::Assistant,
                            "[fork] Novo ramo criado: " + forked->id + " (pai: " + target_id + ")");
        return true;
    }

    // 10. /search <query> (FTS5 cross-session search)
    if (cmd_word == "/search") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (!mako_store.is_open()) {
            append_chat_message(active_pid, wh::Role::Assistant, "[search] MakoStore indisponivel.");
            return true;
        }
        if (rest.empty()) {
            append_chat_message(active_pid, wh::Role::Assistant, "Uso: /search <termos FTS5>");
            return true;
        }
        auto hits = mako_store.search_fts(rest, 10);
        std::ostringstream oss;
        oss << "FTS5 Search ('" << rest << "' · " << hits.size() << " resultados):";
        if (hits.empty()) {
            oss << "\n  (nenhum resultado encontrado)";
        } else {
            for (size_t i = 0; i < hits.size(); ++i) {
                oss << "\n  " << (i + 1) << ". [" << hits[i].session_id << "/" << hits[i].turn_id
                    << " · " << hits[i].role << "] " << compact_snippet(hits[i].snippet, 80);
            }
        }
        append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        return true;
    }

    // 10b. /resume [session_id|turn_id] (SQLite MakoStore session restoration — H8 + H9)
    if (cmd_word == "/resume") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (!mako_store.is_open()) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[resume] MakoStore indisponivel (workspace somente leitura ou demo).");
            return true;
        }
        const std::string requested = wh::trim_ws(rest);
        if (!restore_session_into_pane(active_pid, requested, /*is_startup=*/false)) {
            if (requested.empty() || requested == "last" || requested == "latest") {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[resume] No previous session found for this workspace; starting fresh.");
            } else {
                append_chat_message(active_pid, wh::Role::Assistant,
                                    "[resume] Sessao ou turn nao encontrado em .mako/mako.db: " + requested);
            }
        }
        return true;
    }

    // 11. /handoff & /pickup (clear-pickup N2)
    if (cmd_word == "/handoff") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (!eng) {
            append_chat_message(active_pid, wh::Role::Assistant, "[handoff] Nenhum AgentEngine ativo.");
            return true;
        }
        wh::AgentEngine::TurnCallbacks cb;
        cb.on_log = [this](const std::string& l) { app.state().terminal_logs.push_back(l); };
        auto pkt = eng->trigger_handoff(cb);
        ttsr_engine.reset_session();
        if (mako_store.is_open()) {
            wh::storage::HandoffRecord hr;
            hr.session_id    = store_session_id;
            hr.file_path     = pkt.file_path;
            hr.git_branch    = pkt.git.branch;
            hr.git_head      = pkt.git.head_sha;
            hr.tokens_before = static_cast<int64_t>(pkt.prev_ctx_tokens);
            hr.tokens_after  = static_cast<int64_t>(pkt.new_ctx_tokens);
            hr.created_ms    = steady_now_ms();
            (void)mako_store.record_handoff(hr);
        }
        {
            std::lock_guard<std::mutex> mlk(state_meta_mu_);
            gamification.record_verified_milestone(
                wh::ecosystem::MilestoneKind::HandoffClean, true,
                pkt.file_path.empty() ? ("handoff-" + std::to_string(pkt.seq)) : pkt.file_path,
                steady_now_ms());
        }
        sync_state();
        append_chat_message(
            active_pid, wh::Role::Assistant,
            "[handoff N2 #" + std::to_string(pkt.seq) + "] " +
                std::to_string(pkt.prev_ctx_tokens) + " -> " + std::to_string(pkt.new_ctx_tokens) +
                " tok (Zone 1 prefix preservado)\nArquivo: " + pkt.file_path);
        return true;
    }
    if (cmd_word == "/pickup") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        if (!eng) {
            append_chat_message(active_pid, wh::Role::Assistant, "[pickup] Nenhum AgentEngine ativo.");
            return true;
        }
        auto pk = eng->auto_pickup_latest_handoff(true);
        sync_state();
        if (pk.found) {
            append_chat_message(
                active_pid, wh::Role::Assistant,
                "[pickup N2] Retomado: " + pk.handoff_file + " (~" +
                    std::to_string(pk.est_tokens) + " tok injetados em Zone 2 · " +
                    (pk.drift_summary.empty() ? "clean" : pk.drift_summary) + ")");
        } else {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[pickup] Nenhum handoff encontrado em .mako/handoffs ou .harness/handoffs.");
        }
        return true;
    }

    // 11b. /step & /steps [add|done|start|fail|toggle|clear|<titulo>]
    if ((cmd_word == "/step" || cmd_word == "/steps") && eng) {
        return handle_steps_command(active_pid, trimmed, rest, eng);
    }

    // 11c. /copy [code], /copy-mode, /zoom (Herdr ergonomics)
    if (cmd_word == "/copy") {
        std::string sub = rest;
        for (char& c : sub) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        app.copy_last_assistant_reply(sub == "code" || sub == "codigo");
        return true;
    }
    if (cmd_word == "/copy-mode" || cmd_word == "/copy-on-select") {
        app.toggle_copy_on_select();
        return true;
    }
    if (cmd_word == "/zoom") {
        app.toggle_zoom();
        return true;
    }

    // 12. /checkpoint [label] & /restore [id]
    if (cmd_word == "/checkpoint" || cmd_word == "/ckpt") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        std::string label = rest.empty() ? "manual" : rest;
        if (app.on_create_checkpoint) app.on_create_checkpoint(label);
        append_chat_message(active_pid, wh::Role::Assistant,
                            app.state().status_flash.empty() ? ("[ckpt] criado: " + label) : app.state().status_flash);
        return true;
    }
    if (cmd_word == "/restore") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        uint32_t cid = 0;
        if (!rest.empty()) {
            try { cid = static_cast<uint32_t>(std::stoul(rest)); } catch (...) { cid = 0; }
        } else if (!app.state().checkpoints.empty()) {
            cid = app.state().checkpoints.back().id;
        }
        if (cid == 0) {
            append_chat_message(active_pid, wh::Role::Assistant, "[restore] Nenhum checkpoint disponivel.");
            return true;
        }
        if (app.on_restore_checkpoint) app.on_restore_checkpoint(cid);
        append_chat_message(active_pid, wh::Role::Assistant,
                            app.state().status_flash.empty() ? ("[ckpt] restored #" + std::to_string(cid))
                                                             : app.state().status_flash);
        return true;
    }

    // 13. /map, /send, /review, /help
    if (cmd_word == "/map" && eng) {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        auto rm = wh::build_compact_repo_map(eng->config().workspace_dir);
        wh::Attachment ma;
        ma.id = "repo-map";
        ma.kind = wh::AttachmentKind::TextSnippet;
        ma.display_name = "repo-map (" + std::to_string(rm.symbols_extracted) + " sym)";
        ma.text_content = rm.text;
        ma.size_bytes = rm.text.size();
        ma.est_tokens = rm.est_tokens;
        app.state().pending_attachments.push_back(std::move(ma));
        append_chat_message(
            active_pid, wh::Role::Assistant,
            "[map] " + std::to_string(rm.files_scanned) + " arquivos, " +
                std::to_string(rm.symbols_extracted) + " simbolos (~" +
                std::to_string(rm.est_tokens) + " tok anexados ao proximo prompt)");
        return true;
    }
    {
        std::string target_pane, bus_body;
        if (wh::parse_slash_send(trimmed, target_pane, bus_body)) {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            uint64_t mid = agent_bus.send(active_pid, target_pane, "peer", bus_body);
            if (target_pane == "*" || target_pane == "all") {
                for (const auto& [pid, _] : pane_engines) {
                    if (pid != active_pid) space_mgr.append_pane_event(pid, "notice", "[from " + active_pid + "] " + bus_body);
                }
            } else {
                space_mgr.append_pane_event(target_pane, "notice", "[from " + active_pid + "] " + bus_body);
            }
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[bus #" + std::to_string(mid) + "] " + active_pid + " -> " + target_pane + ": " + bus_body);
            return true;
        }
    }
    if (cmd_word == "/review" && eng) {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        auto snap = eng->cockpit().snapshot();
        const wh::AccountProfile* cur = profile_mgr.get(snap.active_profile_id);
        wh::AccountProfile author = cur ? *cur : profile_mgr.resolve_for_pane("", "");
        auto reviewer = wh::select_cross_family_reviewer(author, profile_mgr.list());
        if (!reviewer) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[review] Nenhum perfil de familia diferente pronto (configure outra conta em F4).");
            return true;
        }
        auto gs = eng->ledger().capture_git_state();
        auto diff_res = wh::run_process_isolated("git", {"diff", "HEAD"}, eng->config().workspace_dir, {}, {}, "", nullptr, 8000);
        std::string bprompt = wh::build_blind_review_prompt(diff_res.stdout_data, gs.modified_files);
        append_chat_message(active_pid, wh::Role::Assistant,
                            "[review] Dual-Author blind review via " + reviewer->label +
                                " (" + wh::model_family_of(*reviewer) + " vs " + wh::model_family_of(author) + ")...");
        wh::HarnessConfig rcfg = wh::apply_profile_to_config(eng->config(), *reviewer);
        rcfg.execution_mode = wh::AgentExecutionMode::Plan;
        rcfg.safety_mode    = wh::SafetyMode::ReadOnly;
        auto rprov = opts.mock_mode ? nullptr : wh::create_provider_for_profile(*reviewer);
        wh::AgentEngine reng(rcfg, rprov);
        reng.set_execution_mode(wh::AgentExecutionMode::Plan);
        reng.set_max_tool_rounds(cfg.max_tool_rounds);
        auto rres = reng.run_turn(bprompt, {}, /*max_tool_rounds=*/-1, /*preview_edits=*/true);
        append_chat_message(active_pid, wh::Role::Assistant,
                            rres.ok ? ("[review]\n" + rres.assistant_text) : ("[review error] " + rres.error));
        return true;
    }
    if (cmd_word == "/dash" || cmd_word == "/dashboard") {
        return handle_dashboard_command(active_pid, trimmed, rest, eng);
    }
    if (cmd_word == "/history") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        int limit = 20;
        if (!rest.empty()) {
            try {
                int parsed = std::stoi(rest);
                limit = std::clamp(parsed, 1, static_cast<int>(wh::tui::ComposerState::kMaxHistory));
            } catch (...) {
                limit = 20;
            }
        }
        const auto& hist = app.state().composer.history;
        if (hist.empty()) {
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[history] Historico de entrada vazio.");
            return true;
        }
        const size_t total = hist.size();
        const size_t take  = std::min<size_t>(total, static_cast<size_t>(limit));
        const size_t start = total - take;
        std::ostringstream oss;
        oss << "### Historico de Entrada (" << take << " de " << total << ")\n";
        for (size_t i = start; i < total; ++i) {
            std::string preview;
            preview.reserve(std::min<size_t>(hist[i].size(), 120u) + 8u);
            for (char c : hist[i]) {
                if (c == '\n') preview += " ↵ ";
                else if (c == '\r') continue;
                else preview.push_back(c);
                if (preview.size() >= 110u) {
                    preview += "...";
                    break;
                }
            }
            oss << "- `" << (i + 1) << "` " << preview;
            if (i + 1 < total) oss << "\n";
        }
        append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        return true;
    }
    // 13b. /goal <objetivo> [--verify "<cmd>"] [--max <N>] | /goal status | /goal stop|clear
    if (cmd_word == "/goal") {
        const std::string arg = wh::trim_ws(rest);
        const std::string arg_low = lower_copy(arg);
        if (arg.empty() || arg_low == "status") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            if (!active_goal_.active) {
                append_chat_message(
                    active_pid, wh::Role::Assistant,
                    "[goal] Nenhum objetivo ativo.\n"
                    "Uso:\n"
                    "  /goal <objetivo completo> [--verify \"<cmd>\"] [--max 8]\n"
                    "  /goal status   Mostra objetivo e iteracao atual\n"
                    "  /goal stop     Cancela/limpa o objetivo ativo");
            } else {
                std::ostringstream oss;
                oss << "[goal] ATIVO (pane=" << active_goal_.pane_id
                    << " · iter=" << active_goal_.current_iter << "/" << active_goal_.max_iterations << ")\n"
                    << "  Objetivo: " << active_goal_.objective;
                if (!active_goal_.verify_cmd.empty()) {
                    oss << "\n  Verify:   " << active_goal_.verify_cmd
                        << " (ultimo exit=" << active_goal_.last_verify_exit << ")";
                }
                append_chat_message(active_pid, wh::Role::Assistant, oss.str());
            }
            return true;
        }
        if (arg_low == "stop" || arg_low == "clear" || arg_low == "off") {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            const bool was_active = active_goal_.active;
            if (was_active && mako_store.is_open() && !active_goal_.goal_id.empty()) {
                (void)mako_store.update_goal_status(active_goal_.goal_id, "cancelled");
            }
            active_goal_ = ActiveGoalState{};
            if (turn_running_.load(std::memory_order_acquire)) {
                turn_cancel_.store(true, std::memory_order_release);
            }
            append_chat_message(active_pid, wh::Role::Assistant,
                                was_active ? "[goal] Objetivo ativo encerrado e limpo."
                                           : "[goal] Nenhum objetivo estava ativo.");
            return true;
        }

        // Parse optional --verify <cmd> and --max <N> flags from the goal string
        std::string objective = arg;
        std::string verify_cmd;
        int max_iters = 8;

        auto extract_flag = [&](const std::string& flag, std::string& val_out) -> bool {
            const size_t pos = objective.find(flag);
            if (pos == std::string::npos) return false;
            size_t vs = pos + flag.size();
            while (vs < objective.size() && std::isspace(static_cast<unsigned char>(objective[vs]))) ++vs;
            size_t ve = vs;
            if (vs < objective.size() && (objective[vs] == '"' || objective[vs] == '\'')) {
                const char q = objective[vs++];
                ve = objective.find(q, vs);
                if (ve == std::string::npos) ve = objective.size();
                val_out = objective.substr(vs, ve - vs);
                if (ve < objective.size()) ++ve;
            } else {
                const size_t next_flag = objective.find(" --", vs);
                ve = (next_flag == std::string::npos) ? objective.size() : next_flag;
                val_out = wh::trim_ws(objective.substr(vs, ve - vs));
            }
            std::string before = wh::trim_ws(objective.substr(0, pos));
            std::string after  = (ve < objective.size()) ? wh::trim_ws(objective.substr(ve)) : "";
            objective = before.empty() ? after : (after.empty() ? before : (before + " " + after));
            return true;
        };

        std::string max_str;
        if (extract_flag("--max", max_str)) {
            try {
                max_iters = std::clamp(std::stoi(max_str), 1, 25);
            } catch (...) {}
        }
        (void)extract_flag("--verify", verify_cmd);
        objective = wh::trim_ws(objective);
        if (objective.empty()) {
            append_chat_message(active_pid, wh::Role::User, trimmed);
            append_chat_message(active_pid, wh::Role::Assistant,
                                "[goal] Informe o texto do objetivo antes de --verify/--max.");
            return true;
        }
        start_async_goal_loop(active_pid, objective, verify_cmd, max_iters, /*from_remote=*/false);
        return true;
    }

    if (cmd_word == "/help") {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        append_chat_message(
            active_pid, wh::Role::Assistant,
            "Comandos MAKO (0 tokens LLM):\n"
            "  /goal <obj> [--verify \"<cmd>\"] [--max N]  Loop continuo com objetivo ancorado ate concluir (/goal status|stop)\n"
            "  /mode [plan|manual|auto]   Troca modo de aprovacao (ou Shift+Tab)\n"
            "  /dash [status|tui|gui]     Painel WarpGrid + URL + Collie + Daemon\n"
            "  /history [N]               Lista ultimos prompts enviados (.mako/input_history.txt)\n"
            "  /gamify [off|minimal|full] Alterna badge de eficiencia\n"
            "  /clear                     Limpa o chat e inicia novo contexto (sem conflito com shell)\n"
            "  /mcp  (ou F7 / [MCP:N])    Gerenciador interativo de MCPs e conectores Frontier\n"
            "  /connectors  /mcps         Lista todos os MCPs stdio, conectores HTTP/SSE e integracoes\n"
            "  /cd <pasta>                Muda workspace ativo + sidebar + git\n"
            "  /tools  /skills            Lista tools nativas e SKILL.md\n"
            "  /agents  /subagent [role]  Especialistas isolados (read-only Plan ou git worktree)\n"
            "  /harness2 [init|learn|evolve] Harness² 8-arquivos + EXPERIENCE.md + Propose-Probe-Compose\n"
            "  /lsp [diag|def|sym] ...    Diagnosticos, definicoes e simbolos LSP sob demanda\n"
            "  /tree   /fork   /search    DAG da sessao e busca FTS5 (.mako/mako.db)\n"
            "  /resume [session_id]       Restaura sessao anterior do SQLite (.mako/mako.db)\n"
            "  /handoff  /pickup          Compactacao N2 e retomada\n"
            "  /hicache  /savings         Metricas WarpGrid HiCache + economia de tokens/USD (Frontier & Local)\n"
            "  /server <IP:Porta>         Conectar a WarpGrid/servidor local/LAN (ou F4 -> [a])\n"
            "  /copy [code]  /copy-mode   Copiar resposta/codigo + auto-copia Herdr\n"
            "  /zoom                      Maximizar chat em tela cheia (Alt+Z)\n"
            "  /step [titulo|done|clear]  Checklist vivo na aba STEPS\n"
            "  /checkpoint  /restore      Snapshot 3-way Shadow Git (aba CKPT)\n"
            "  !<cmd>                     Shell direto estilo Claude Code (0 tok; ex: !ls, !cd pasta, !git status, !rm arq)");
        return true;
    }

    // 14. Direct Shell Commands — Claude Code style: ONLY `!` prefix executes shell (zero `/` conflicts!)
    if (trimmed[0] != '!') {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        std::string shell_hint = (cmd_word.size() > 1) ? ("!" + cmd_word.substr(1)) : "!ls";
        if (!rest.empty()) shell_hint += " " + rest;
        append_chat_message(
            active_pid, wh::Role::Assistant,
            "[mako] Comando '" + cmd_word + "' desconhecido.\n"
            "  • Para executar comandos de shell (estilo Claude Code), use '!': " + shell_hint + "\n"
            "  • Para listar comandos do MAKO, use /help.");
        return true;
    }

    auto plan = classify_direct_shell_command(trimmed, current_exec_mode, cfg.security_mode);
    if (plan.action == DirectShellAction::Blocked) {
        append_chat_message(active_pid, wh::Role::User, trimmed);
        append_chat_message(active_pid, wh::Role::Assistant, "[shell bloqueado] " + plan.reason);
        return true;
    }
    if (plan.action == DirectShellAction::RunImmediate) {
        append_chat_message(active_pid, wh::Role::User, "$ " + plan.command);
        const int64_t sh_t0 = steady_now_ms();
        auto res = run_shell_command_portable(plan.command, cwd, 15000);
        const int64_t sh_ms = std::max<int64_t>(0, steady_now_ms() - sh_t0);
        std::string body = strip_ansi_escapes_clean(res.stdout_data);
        if (!res.stderr_data.empty()) {
            if (!body.empty() && body.back() != '\n') body.push_back('\n');
            body += strip_ansi_escapes_clean(res.stderr_data);
        }
        if (body.size() > 8192) body = body.substr(0, 8192) + "\n... [truncado]";
        std::ostringstream oss;
        oss << "$ " << plan.command << "  [" << cwd << "]";
        if (!body.empty()) {
            oss << "\n" << body;
            if (body.back() != '\n') oss << "\n";
        } else {
            oss << "\n";
        }
        oss << "(exit " << res.exit_code << " · " << sh_ms << "ms · 0 tokens LLM)";
        append_chat_message(active_pid, wh::Role::Assistant, oss.str());
        return true;
    }

    const bool need_modal = (plan.action == DirectShellAction::RequireApproval);
    const std::string mode_lbl =
        (cfg.security_mode == wh::SecurityMode::SafeMode)
            ? "SAFE-MODE"
            : std::string(wh::execution_mode_name(current_exec_mode));
    start_async_shell_command(active_pid, plan.command, cwd, need_modal, plan.reason, mode_lbl);
    return true;
}

// `!<cmd>` typed here or sent from a Collie phone. Both take this path, so the shell classifier
// and its approval always apply and the text never reaches the LLM.
void LiveTuiRuntime::Impl::handle_bang_command(const std::string& pid, const std::string& trimmed) {
    const std::string sh_cmd = wh::trim_ws(trimmed.substr(1));
    if (sh_cmd == "cd" || sh_cmd.rfind("cd ", 0) == 0) {
        const std::string dir = (sh_cmd.size() > 3) ? wh::trim_ws(sh_cmd.substr(3)) : "~";
        append_chat_message(pid, wh::Role::User, trimmed);
        if (pid != space_mgr.active_pane_id()) {
            append_chat_message(pid, wh::Role::Assistant,
                                "[!cd] Este painel nao esta ativo no mako; selecione-o antes de mudar de pasta");
            return;
        }
        std::string cerr;
        if (change_active_directory(dir, &cerr)) {
            const auto& st = app.state();
            append_chat_message(
                pid, wh::Role::Assistant,
                "cwd -> " + st.workspace_dir + "\nRepo: " + st.repo_name + " [" + st.branch +
                    "] · Remote: " + st.git_remote_label);
        } else {
            append_chat_message(pid, wh::Role::Assistant, "[!cd] " + cerr);
        }
        return;
    }
    (void)handle_slash_command(pid, trimmed);
}

} // namespace wh::cli
