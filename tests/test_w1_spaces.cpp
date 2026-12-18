// Comprehensive unit tests for Workstream W1 (Multi-Project Spaces + Drill-Down Panes Manager):
//   - Multi-space creation, safe Collie IDs, rename, remove, git metadata
//   - Drill-down expanded/collapsed toggle
//   - Pane lifecycle (add, select, secondary split, cycle, rename, close)
//   - Revision monotonicity (Collie ETag backing)
//   - Event ring buffer cap (2000) + cursor replay & resync boundary conditions
//   - Open asks / answers switching pane state to Waiting and back (single & nested asks)
//   - Cockpit updates, mutate_pane, and spend ranking summary
//   - JSON roundtrip persistence & post-reload ID collision avoidance
//   - Demo spaces population (warpgrid, warp-harness, letsappmeet)
//   - Concurrent thread-safety stress test

#include "harness/spaces.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_tests_run    = 0;
int g_tests_passed = 0;
int g_tests_failed = 0;

#define CHECK(cond)                                                                           \
    do {                                                                                      \
        ++g_tests_run;                                                                        \
        if (cond) {                                                                           \
            ++g_tests_passed;                                                                 \
        } else {                                                                              \
            ++g_tests_failed;                                                                 \
            std::fprintf(stderr, "[FAIL] %s:%d: CHECK(%s) failed\n", __FILE__, __LINE__,      \
                         #cond);                                                              \
        }                                                                                     \
    } while (0)

// ============================================================================
// 1. Multi-space creation, drill-down toggle, rename, remove & revision
// ============================================================================
void test_spaces_crud_and_drilldown() {
    wh::SpaceManager mgr;
    uint64_t r0 = mgr.revision();

    std::string sp1 = mgr.add_space("warpgrid", "/home/pin/projects/warpgrid", "main", true);
    uint64_t r1 = mgr.revision();
    CHECK(!sp1.empty());
    CHECK(wh::is_safe_collie_id(sp1));
    CHECK(r1 > r0);

    std::string sp2 = mgr.add_space("letsappmeet", "/home/pin/projects/letsappmeet", "fix/tls", false);
    uint64_t r2 = mgr.revision();
    CHECK(!sp2.empty());
    CHECK(sp2 != sp1);
    CHECK(wh::is_safe_collie_id(sp2));
    CHECK(r2 > r1);

    auto snap = mgr.snapshot_spaces();
    CHECK(snap.size() == 2);
    CHECK(snap[0].id == sp1 && snap[0].name == "warpgrid" && snap[0].expanded);
    CHECK(snap[1].id == sp2 && snap[1].name == "letsappmeet" && !snap[1].expanded);

    // Drill-down toggle
    CHECK(mgr.toggle_space_expanded(sp1));
    uint64_t r3 = mgr.revision();
    CHECK(r3 > r2);
    wh::Space s1;
    CHECK(mgr.get_space(sp1, s1));
    CHECK(!s1.expanded);

    CHECK(mgr.toggle_space_expanded(sp2));
    wh::Space s2;
    CHECK(mgr.get_space(sp2, s2));
    CHECK(s2.expanded);

    // set_space_expanded no-op does not bump revision; actual change bumps revision
    uint64_t r_before_noop = mgr.revision();
    CHECK(mgr.set_space_expanded(sp2, true));
    CHECK(mgr.revision() == r_before_noop);
    CHECK(mgr.set_space_expanded(sp2, false));
    CHECK(mgr.revision() > r_before_noop);
    CHECK(mgr.get_space(sp2, s2));
    CHECK(!s2.expanded);

    // Rename space
    uint64_t r_ren = mgr.revision();
    CHECK(!mgr.rename_space(sp1, ""));
    CHECK(!mgr.rename_space("sp999", "nope"));
    CHECK(mgr.revision() == r_ren);
    CHECK(mgr.rename_space(sp1, "warpgrid-v2"));
    CHECK(mgr.revision() > r_ren);
    CHECK(mgr.get_space(sp1, s1));
    CHECK(s1.name == "warpgrid-v2");

    // Git counts
    CHECK(mgr.set_space_git_counts(sp1, 5, 2, "feat/vk"));
    CHECK(mgr.get_space(sp1, s1));
    CHECK(s1.modified_count == 5 && s1.added_count == 2 && s1.branch == "feat/vk");

    // Nonexistent operations fail cleanly without bumping revision
    uint64_t r_bad = mgr.revision();
    CHECK(!mgr.toggle_space_expanded("does-not-exist"));
    CHECK(!mgr.set_space_expanded("does-not-exist", true));
    CHECK(!mgr.remove_space("does-not-exist"));
    CHECK(mgr.revision() == r_bad);

    // Remove space
    CHECK(mgr.remove_space(sp2));
    CHECK(mgr.revision() > r_bad);
    CHECK(mgr.snapshot_spaces().size() == 1);
}

// ============================================================================
// 2. Pane lifecycle: add, select, secondary, cycle, rename, close
// ============================================================================
void test_pane_lifecycle_and_cycling() {
    wh::SpaceManager mgr;
    CHECK(mgr.active_pane_id().empty());
    CHECK(mgr.cycle_active_pane(1).empty());

    std::string sp1 = mgr.add_space("warpgrid", "/repo/wg", "main", true);
    std::string sp2 = mgr.add_space("harness", "/repo/wh", "dev", true);

    // Adding to nonexistent space returns empty
    CHECK(mgr.add_pane("sp999", "Ghost").empty());

    // First pane auto-selected as active; inherits space branch if omitted
    std::string p1 = mgr.add_pane(sp1, "Q5_K Vulkan", "warpgrid", "qwen-14b");
    std::string p2 = mgr.add_pane(sp1, "MLA DeepSeek", "claude", "deepseek-v3", "feat/mla");
    std::string p3 = mgr.add_pane(sp2, "TUI Studio", "codex", "gpt-5-codex");

    CHECK(wh::is_safe_collie_id(p1));
    CHECK(wh::is_safe_collie_id(p2));
    CHECK(wh::is_safe_collie_id(p3));
    CHECK(p1.find('/') == std::string::npos && p1.find('?') == std::string::npos &&
          p1.find('#') == std::string::npos);
    CHECK(mgr.active_pane_id() == p1);

    wh::PaneSession ps1, ps2;
    CHECK(mgr.get_pane(p1, ps1));
    CHECK(ps1.branch == "main" && ps1.space_id == sp1 && ps1.model_name == "qwen-14b");
    CHECK(mgr.get_pane(p2, ps2));
    CHECK(ps2.branch == "feat/mla" && ps2.agent_kind == "claude");

    // Rename pane
    uint64_t r_before = mgr.revision();
    CHECK(!mgr.rename_pane(p1, ""));
    CHECK(!mgr.rename_pane("bad:id", "X"));
    CHECK(mgr.revision() == r_before);
    CHECK(mgr.rename_pane(p1, "Q5_K Vulkan Fast"));
    CHECK(mgr.revision() > r_before);
    CHECK(mgr.get_pane(p1, ps1));
    CHECK(ps1.name == "Q5_K Vulkan Fast");

    // Background pane unread count & reset on select_pane
    CHECK(mgr.append_pane_event(p2, "reply", "Done verifying MLA") == 1);
    CHECK(mgr.append_pane_event(p2, "notice", "Check artifacts") == 2);
    CHECK(mgr.get_pane(p2, ps2));
    CHECK(ps2.unread_count == 2);

    // Secondary pane selection for split view
    CHECK(mgr.select_secondary_pane(p3));
    CHECK(mgr.secondary_pane_id() == p3);
    CHECK(!mgr.select_secondary_pane("missing:p1"));

    // Selecting p2 as active clears its unread_count
    CHECK(mgr.select_pane(p2));
    CHECK(mgr.active_pane_id() == p2);
    CHECK(mgr.get_pane(p2, ps2));
    CHECK(ps2.unread_count == 0);

    // Selecting secondary pane as primary clears secondary to avoid duplicate split
    CHECK(mgr.select_pane(p3));
    CHECK(mgr.active_pane_id() == p3);
    CHECK(mgr.secondary_pane_id().empty());

    // Cycling forward and backward with wrap-around
    CHECK(mgr.cycle_active_pane(1) == p1);   // p3 -> p1
    CHECK(mgr.cycle_active_pane(1) == p2);   // p1 -> p2
    CHECK(mgr.cycle_active_pane(1) == p3);   // p2 -> p3
    CHECK(mgr.cycle_active_pane(-1) == p2);  // p3 -> p2
    CHECK(mgr.cycle_active_pane(-2) == p3);  // p2 -> p1 -> p3
    CHECK(mgr.cycle_active_pane(-7) == p2);  // large negative wrap

    // Closing secondary pane clears secondary_pane_id
    CHECK(mgr.select_pane(p1));
    CHECK(mgr.select_secondary_pane(p2));
    CHECK(mgr.close_pane(p2));
    CHECK(mgr.secondary_pane_id().empty());
    CHECK(mgr.active_pane_id() == p1);

    // Closing active pane shifts focus to remaining pane in another space
    CHECK(mgr.close_pane(p1));
    CHECK(mgr.active_pane_id() == p3);

    // Removing space containing active pane clears active_pane_id
    CHECK(mgr.remove_space(sp2));
    CHECK(mgr.active_pane_id().empty());
    CHECK(!mgr.close_pane(p3));
}

// ============================================================================
// 3. Event ring buffer cap (2000) + cursor replay & resync
// ============================================================================
void test_event_ring_buffer_and_cursor_replay() {
    wh::SpaceManager mgr;
    std::string sp = mgr.add_space("collie-test", "/repo/ct");
    std::string p  = mgr.add_pane(sp, "EventStream");

    std::vector<wh::PaneEvent> evs;
    uint64_t latest = 999;
    bool resync = true;

    // Nonexistent pane
    CHECK(!mgr.get_pane_events_after("nope:p1", 0, evs, latest, resync));

    // Empty pane cursor checks
    CHECK(mgr.get_pane_events_after(p, 0, evs, latest, resync));
    CHECK(evs.empty() && latest == 0 && !resync);

    CHECK(mgr.get_pane_events_after(p, 5, evs, latest, resync));
    CHECK(evs.empty() && latest == 0 && resync); // client cursor ahead of server

    // Append 50 events (no eviction yet)
    for (int i = 1; i <= 50; ++i) {
        uint64_t seq = mgr.append_pane_event(p, "reply", "msg-" + std::to_string(i));
        CHECK(seq == static_cast<uint64_t>(i));
    }

    CHECK(mgr.get_pane_events_after(p, 0, evs, latest, resync));
    CHECK(!resync && latest == 50 && evs.size() == 50);
    CHECK(evs.front().seq == 1 && evs.back().seq == 50);

    CHECK(mgr.get_pane_events_after(p, 40, evs, latest, resync));
    CHECK(!resync && latest == 50 && evs.size() == 10);
    CHECK(evs.front().seq == 41 && evs.back().seq == 50);

    CHECK(mgr.get_pane_events_after(p, 50, evs, latest, resync));
    CHECK(!resync && latest == 50 && evs.empty());

    // Client ahead of latest triggers full_resync
    CHECK(mgr.get_pane_events_after(p, 99, evs, latest, resync));
    CHECK(resync && latest == 50 && evs.size() == 50);

    // Push 2000 more events -> total 2050 appended; buffer capped at 2000 [51..2050]
    for (int i = 51; i <= 2050; ++i) {
        uint64_t seq = mgr.append_pane_event(p, "thinking", "step-" + std::to_string(i));
        CHECK(seq == static_cast<uint64_t>(i));
    }

    wh::PaneSession ps;
    CHECK(mgr.get_pane(p, ps));
    CHECK(ps.events.size() == wh::kMaxPaneEvents);
    CHECK(ps.events.front().seq == 51);
    CHECK(ps.events.back().seq == 2050);
    CHECK(ps.next_event_seq == 2051);

    // Exact oldest-1 boundary (after_seq == 50): NO gap, no resync!
    CHECK(mgr.get_pane_events_after(p, 50, evs, latest, resync));
    CHECK(!resync && latest == 2050 && evs.size() == 2000);
    CHECK(evs.front().seq == 51 && evs.back().seq == 2050);

    // Evicted gap (after_seq == 49): event 50 was evicted -> full_resync!
    CHECK(mgr.get_pane_events_after(p, 49, evs, latest, resync));
    CHECK(resync && latest == 2050 && evs.size() == 2000);
    CHECK(evs.front().seq == 51 && evs.back().seq == 2050);

    // Fresh cursor (after_seq == 0) after wrap -> full_resync with tail 2000
    CHECK(mgr.get_pane_events_after(p, 0, evs, latest, resync));
    CHECK(resync && latest == 2050 && evs.size() == 2000);

    // Incremental tail after wrap
    CHECK(mgr.get_pane_events_after(p, 2045, evs, latest, resync));
    CHECK(!resync && latest == 2050 && evs.size() == 5);
    CHECK(evs.front().seq == 2046 && evs.back().seq == 2050);
}

// ============================================================================
// 4. Open asks & answers switching pane state to Waiting and back
// ============================================================================
void test_open_asks_and_state_transitions() {
    wh::SpaceManager mgr;
    std::string sp = mgr.add_space("security", "/repo/sec");
    std::string p  = mgr.add_pane(sp, "DB-TLS-01", "pi", "claude-sonnet-4");

    // Start in Working state
    CHECK(mgr.set_pane_state(p, wh::PaneState::Working));
    wh::PaneSession ps;
    CHECK(mgr.get_pane(p, ps));
    CHECK(ps.state == wh::PaneState::Working);

    // Open ask #1 -> switches to Waiting and records "ask" event
    uint64_t rev_before = mgr.revision();
    std::string ask1 = mgr.open_pane_ask(
        p, "permission", "Run migration?", "Apply TLS 1.3 schema update?", {"Approve", "Reject"});
    CHECK(!ask1.empty());
    CHECK(wh::is_safe_collie_id(ask1));
    CHECK(mgr.revision() > rev_before);

    CHECK(mgr.get_pane(p, ps));
    CHECK(ps.state == wh::PaneState::Waiting);
    CHECK(ps.open_asks.size() == 1);
    CHECK(!ps.open_asks[0].resolved && ps.open_asks[0].revision == 1);
    CHECK(!ps.events.empty() && ps.events.back().kind == "ask" && ps.events.back().ask_id == ask1);

    // Open ask #2 while already Waiting
    std::string ask2 = mgr.open_pane_ask(
        p, "diff", "Accept config diff?", "Update pg_hba.conf", {"Accept", "Discard"});
    CHECK(!ask2.empty() && ask2 != ask1);

    // Answering ask #1 resolves it, records into decided_asks, prunes from open_asks (L1),
    // emits ask-closed, and pane STAYS Waiting (ask #2 open)
    CHECK(mgr.answer_pane_ask(p, ask1, "Approve"));
    CHECK(mgr.get_pane(p, ps));
    CHECK(ps.state == wh::PaneState::Waiting);
    CHECK(ps.open_asks.size() == 1 && ps.open_asks[0].id == ask2 && !ps.open_asks[0].resolved);
    CHECK(ps.decided_asks.size() == 1 && ps.decided_asks[0].ask_id == ask1);
    CHECK(ps.events.back().kind == "ask-closed" && ps.events.back().ask_id == ask1);

    // Re-answering already resolved ask fails without bumping revision
    uint64_t rev_dup = mgr.revision();
    CHECK(!mgr.answer_pane_ask(p, ask1, "Reject"));
    CHECK(!mgr.answer_pane_ask(p, "ask-nonexistent", "Approve"));
    CHECK(mgr.revision() == rev_dup);

    // Answering ask #2 resolves all asks -> open_asks pruned to empty, state transitions back to Working!
    CHECK(mgr.answer_pane_ask(p, ask2, "Accept"));
    CHECK(mgr.get_pane(p, ps));
    CHECK(ps.state == wh::PaneState::Working);
    CHECK(ps.open_asks.empty());
    CHECK(ps.decided_asks.size() == 2 && ps.decided_asks[1].ask_id == ask2);
    CHECK(ps.events.back().kind == "ask-closed" && ps.events.back().ask_id == ask2);

    // Also verify Idle -> Waiting -> Idle restoration
    std::string p_idle = mgr.add_pane(sp, "IdlePane");
    std::string ask3 = mgr.open_pane_ask(p_idle, "choice", "Pick mode", "Fast or Safe?", {"Fast", "Safe"});
    CHECK(mgr.get_pane(p_idle, ps));
    CHECK(ps.state == wh::PaneState::Waiting);
    CHECK(mgr.answer_pane_ask(p_idle, ask3, "Safe"));
    CHECK(mgr.get_pane(p_idle, ps));
    CHECK(ps.state == wh::PaneState::Idle);
}

// ============================================================================
// 5. Cockpit updates, mutate_pane, and spend ranking summary
// ============================================================================
void test_cockpit_and_spend_summary() {
    wh::SpaceManager mgr;
    std::string sp1 = mgr.add_space("alpha", "/repo/a");
    std::string sp2 = mgr.add_space("beta", "/repo/b");

    std::string p1 = mgr.add_pane(sp1, "LowSpend");
    std::string p2 = mgr.add_pane(sp1, "HighSpend");
    std::string p3 = mgr.add_pane(sp2, "MidSpend");
    std::string p4 = mgr.add_pane(sp2, "MidSpendTie");

    CHECK(mgr.set_pane_state(p1, wh::PaneState::Working));
    CHECK(mgr.set_pane_state(p2, wh::PaneState::Working));
    CHECK(mgr.set_pane_state(p3, wh::PaneState::Waiting));
    CHECK(mgr.set_pane_state(p4, wh::PaneState::Done));

    auto set_spend = [&](const std::string& pid, uint64_t spend, float tok_s) {
        wh::CockpitSnapshot snap;
        snap.spend_30m_weighted = spend;
        snap.weighted_burn      = spend;
        snap.decode_tok_s       = tok_s;
        snap.warpgrid_connected = true;
        CHECK(mgr.update_pane_cockpit(pid, snap));
    };

    set_spend(p1, 5000, 40.0f);
    set_spend(p2, 95000, 88.5f);
    set_spend(p3, 30000, 62.0f);
    set_spend(p4, 30000, 60.0f);

    // mutate_pane test
    CHECK(mgr.mutate_pane(p2, [](wh::PaneSession& ps) {
        ps.title = "Heavy kernel tuning";
        ps.steps.push_back({"st1", "Benchmark", wh::StepStatus::InProgress});
        ps.terminal_logs.push_back("make bench: 88.5 tok/s");
    }));
    CHECK(!mgr.mutate_pane("bad:id", [](wh::PaneSession&) {}));

    wh::PaneSession ps2;
    CHECK(mgr.get_pane(p2, ps2));
    CHECK(ps2.title == "Heavy kernel tuning" && ps2.steps.size() == 1 &&
          ps2.terminal_logs.size() == 1);

    wh::SpacesSummary sum = mgr.summarize();
    CHECK(sum.total_spaces == 2);
    CHECK(sum.total_panes == 4);
    CHECK(sum.working_panes == 2);
    CHECK(sum.waiting_panes == 1);
    CHECK(sum.total_spend_30m == 5000 + 95000 + 30000 + 30000);
    CHECK(sum.panes_by_spend_desc.size() == 4);
    CHECK(sum.panes_by_spend_desc[0].first == p2 && sum.panes_by_spend_desc[0].second == 95000);
    // Deterministic tie-break by pane id ascending: sp2:p1 (p3) before sp2:p2 (p4)
    CHECK(sum.panes_by_spend_desc[1].first == p3 && sum.panes_by_spend_desc[1].second == 30000);
    CHECK(sum.panes_by_spend_desc[2].first == p4 && sum.panes_by_spend_desc[2].second == 30000);
    CHECK(sum.panes_by_spend_desc[3].first == p1 && sum.panes_by_spend_desc[3].second == 5000);
}

// ============================================================================
// 6. JSON roundtrip persistence & post-reload ID collision avoidance
// ============================================================================
void test_json_roundtrip_persistence() {
    wh::SpaceManager orig;
    orig.populate_demo_spaces();
    auto orig_spaces = orig.snapshot_spaces();
    CHECK(orig_spaces.size() == 3);

    // Select a secondary pane and add extra state to verify full roundtrip
    std::string p_active    = orig_spaces[0].panes[0].id;
    std::string p_secondary = orig_spaces[1].panes[0].id;
    CHECK(orig.select_pane(p_active));
    CHECK(orig.select_secondary_pane(p_secondary));

    std::string json_str = orig.serialize_spaces_json();
    CHECK(!json_str.empty());

    // Reload into a fresh manager
    wh::SpaceManager reloaded;
    uint64_t r_init = reloaded.revision();
    CHECK(reloaded.load_spaces_json(json_str));
    CHECK(reloaded.revision() > r_init);

    CHECK(reloaded.active_pane_id() == p_active);
    CHECK(reloaded.secondary_pane_id() == p_secondary);

    auto loaded_spaces = reloaded.snapshot_spaces();
    CHECK(loaded_spaces.size() == 3);
    CHECK(loaded_spaces[0].name == "warpgrid" && loaded_spaces[0].expanded);
    CHECK(loaded_spaces[1].name == "warp-harness" && loaded_spaces[1].expanded);
    CHECK(loaded_spaces[2].name == "letsappmeet" && !loaded_spaces[2].expanded);
    CHECK(loaded_spaces[0].modified_count == orig_spaces[0].modified_count);
    CHECK(loaded_spaces[0].panes.size() == 2);
    CHECK(loaded_spaces[1].panes.size() == 2);
    CHECK(loaded_spaces[2].panes.size() == 1);

    // Verify pane details, cockpit, asks, events preserved
    const auto& lp0 = loaded_spaces[0].panes[0];
    CHECK(lp0.name == "Q5_K Vulkan");
    CHECK(lp0.state == wh::PaneState::Working);
    CHECK(lp0.cockpit.spend_30m_weighted == 42500);
    CHECK(lp0.steps.size() == 3);
    CHECK(lp0.events.size() == 3);

    const auto& lp_wait = loaded_spaces[2].panes[0];
    CHECK(lp_wait.name == "DB-TLS-01");
    CHECK(lp_wait.state == wh::PaneState::Waiting);
    CHECK(lp_wait.open_asks.size() == 1);
    CHECK(!lp_wait.open_asks[0].resolved);

    // Answering reloaded ask transitions Waiting -> Working
    CHECK(reloaded.answer_pane_ask(lp_wait.id, lp_wait.open_asks[0].id, "Approve"));
    wh::PaneSession after_ans;
    CHECK(reloaded.get_pane(lp_wait.id, after_ans));
    CHECK(after_ans.state == wh::PaneState::Working);

    // Post-reload new space/pane/ask IDs must never collide with existing IDs
    std::string sp_new   = reloaded.add_space("fresh", "/repo/fresh");
    std::string p_new    = reloaded.add_pane(loaded_spaces[0].id, "ExtraPane");
    std::string ask_new  = reloaded.open_pane_ask(p_new, "choice", "T", "B", {"Y", "N"});
    CHECK(sp_new != loaded_spaces[0].id && sp_new != loaded_spaces[1].id && sp_new != loaded_spaces[2].id);
    CHECK(p_new != loaded_spaces[0].panes[0].id && p_new != loaded_spaces[0].panes[1].id);
    CHECK(ask_new != lp_wait.open_asks[0].id);

    // Invalid JSON fails atomically without corrupting state
    uint64_t rev_ok = reloaded.revision();
    CHECK(!reloaded.load_spaces_json("{not valid json"));
    CHECK(!reloaded.load_spaces_json("{\"spaces\":\"not-an-array\"}"));
    CHECK(!reloaded.load_spaces_json("{\"spaces\":[{\"id\":\"bad/id\"}]}"));
    CHECK(reloaded.revision() == rev_ok);
    CHECK(reloaded.snapshot_spaces().size() == 4);
}

// ============================================================================
// 7. Demo spaces verification
// ============================================================================
void test_populate_demo_spaces() {
    wh::SpaceManager mgr;
    uint64_t r0 = mgr.revision();
    mgr.populate_demo_spaces();
    CHECK(mgr.revision() > r0);

    auto spaces = mgr.snapshot_spaces();
    CHECK(spaces.size() == 3);

    // Space 1: warpgrid [expanded, 2 panes: Q5_K Vulkan working + MLA DeepSeek done]
    CHECK(spaces[0].name == "warpgrid");
    CHECK(spaces[0].expanded);
    CHECK(spaces[0].panes.size() == 2);
    CHECK(spaces[0].panes[0].name == "Q5_K Vulkan" && spaces[0].panes[0].state == wh::PaneState::Working);
    CHECK(spaces[0].panes[1].name == "MLA DeepSeek" && spaces[0].panes[1].state == wh::PaneState::Done);

    // Space 2: warp-harness [expanded, 2 panes: Visual Studio TUI working + Collie Bridge idle]
    CHECK(spaces[1].name == "warp-harness");
    CHECK(spaces[1].expanded);
    CHECK(spaces[1].panes.size() == 2);
    CHECK(spaces[1].panes[0].name == "Visual Studio TUI" && spaces[1].panes[0].state == wh::PaneState::Working);
    CHECK(spaces[1].panes[1].name == "Collie Bridge" && spaces[1].panes[1].state == wh::PaneState::Idle);

    // Space 3: letsappmeet [collapsed, 1 pane: DB-TLS-01 waiting]
    CHECK(spaces[2].name == "letsappmeet");
    CHECK(!spaces[2].expanded);
    CHECK(spaces[2].panes.size() == 1);
    CHECK(spaces[2].panes[0].name == "DB-TLS-01" && spaces[2].panes[0].state == wh::PaneState::Waiting);
    CHECK(!spaces[2].panes[0].open_asks.empty());

    wh::SpacesSummary sum = mgr.summarize();
    CHECK(sum.total_spaces == 3);
    CHECK(sum.total_panes == 5);
    CHECK(sum.working_panes == 2);
    CHECK(sum.waiting_panes == 1);
    CHECK(sum.total_spend_30m > 0);
    CHECK(sum.panes_by_spend_desc.size() == 5);
    for (size_t i = 1; i < sum.panes_by_spend_desc.size(); ++i) {
        CHECK(sum.panes_by_spend_desc[i - 1].second >= sum.panes_by_spend_desc[i].second);
    }
}

// ============================================================================
// 8. Multi-threaded concurrency stress test
// ============================================================================
void test_thread_safety() {
    wh::SpaceManager mgr;
    std::string sp = mgr.add_space("mt-space", "/repo/mt");
    std::string p1 = mgr.add_pane(sp, "Worker-1");
    std::string p2 = mgr.add_pane(sp, "Worker-2");

    std::atomic<bool> start{false};
    std::atomic<bool> monotonic_ok{true};

    std::thread t_events([&]() {
        while (!start.load()) {}
        for (int i = 0; i < 400; ++i) {
            mgr.append_pane_event(p1, "reply", "mt-" + std::to_string(i));
        }
    });

    std::thread t_toggle([&]() {
        while (!start.load()) {}
        for (int i = 0; i < 200; ++i) {
            mgr.toggle_space_expanded(sp);
            wh::CockpitSnapshot snap;
            snap.spend_30m_weighted = static_cast<uint64_t>(i * 10);
            mgr.update_pane_cockpit(p2, snap);
        }
    });

    std::thread t_reader([&]() {
        while (!start.load()) {}
        uint64_t prev_rev = 0;
        for (int i = 0; i < 300; ++i) {
            uint64_t rev = mgr.revision();
            if (rev < prev_rev) monotonic_ok.store(false);
            prev_rev = rev;
            auto s = mgr.snapshot_spaces();
            auto sum = mgr.summarize();
            (void)s;
            (void)sum;
        }
    });

    start.store(true);
    t_events.join();
    t_toggle.join();
    t_reader.join();

    CHECK(monotonic_ok.load());
    wh::PaneSession ps1;
    CHECK(mgr.get_pane(p1, ps1));
    CHECK(ps1.events.size() == 400);
    CHECK(ps1.next_event_seq == 401);
}

// ============================================================================
// 9. Dynamic space path / branch update (Collie-style terminal cd tracking)
// ============================================================================
void test_update_space_path_dynamic() {
    wh::SpaceManager mgr;
    std::string sp = mgr.add_space("~", "/home/pin", "no-git", true);
    std::string p1 = mgr.add_pane(sp, "Term", "terminal", "shell", "no-git");
    uint64_t r0 = mgr.revision();

    CHECK(mgr.update_space_path(sp, "/home/pin/projects/warpgrid", "warpgrid", "main", 3, 1));
    CHECK(mgr.revision() > r0);

    wh::Space s_after;
    CHECK(mgr.get_space(sp, s_after));
    CHECK(s_after.repo_path == "/home/pin/projects/warpgrid");
    CHECK(s_after.name == "warpgrid");
    CHECK(s_after.branch == "main");
    CHECK(s_after.modified_count == 3);
    CHECK(s_after.added_count == 1);

    wh::PaneSession ps;
    CHECK(mgr.get_pane(p1, ps));
    CHECK(ps.branch == "main");

    // No-op update does not bump revision
    uint64_t r1 = mgr.revision();
    CHECK(mgr.update_space_path(sp, "/home/pin/projects/warpgrid", "warpgrid", "main", 3, 1));
    CHECK(mgr.revision() == r1);

    // Invalid inputs rejected cleanly
    CHECK(!mgr.update_space_path("nonexistent", "/tmp", "tmp"));
    CHECK(!mgr.update_space_path(sp, "", "bad"));
}

} // namespace

int main() {
    test_spaces_crud_and_drilldown();
    test_pane_lifecycle_and_cycling();
    test_event_ring_buffer_and_cursor_replay();
    test_open_asks_and_state_transitions();
    test_cockpit_and_spend_summary();
    test_json_roundtrip_persistence();
    test_populate_demo_spaces();
    test_thread_safety();
    test_update_space_path_dynamic();

    std::printf("[test_w1_spaces] %d/%d checks passed (%d failed)\n",
                g_tests_passed, g_tests_run, g_tests_failed);
    return g_tests_failed == 0 ? 0 : 1;
}
