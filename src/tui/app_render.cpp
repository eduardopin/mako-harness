#include "tui/app.hpp"

#include <chrono>

namespace wh::tui {

std::string TuiApp::render_single_frame(int width, int height) {
    if (screen_.width() != width || screen_.height() != height) {
        screen_.resize(width, height);
    }
    last_layout_ = render_workbench(screen_, state_);
    return screen_.flush_diff();
}

std::string TuiApp::render_plain_snapshot(int width, int height) {
    if (screen_.width() != width || screen_.height() != height) {
        screen_.resize(width, height);
    }
    last_layout_ = render_workbench(screen_, state_);
    return screen_.render_plain_text();
}

int TuiApp::run_interactive() {
    Terminal term;
    if (!term.enter_raw_mode()) {
        std::string snap = render_plain_snapshot(120, 36);
        term.write_all(snap + "\n");
        return 0;
    }

    auto [w, h] = term.get_size();
    screen_.resize(w, h);
    running_ = true;

    auto last_anim_tick = std::chrono::steady_clock::now();

    while (running_) {
        if (state_.live.active) {
            auto now = std::chrono::steady_clock::now();
            auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_anim_tick).count();
            if (elapsed_ms >= 120) {
                ++state_.live.anim_frame;
                last_anim_tick = now;
            }
        } else {
            last_anim_tick = std::chrono::steady_clock::now();
        }

        if (on_poll_tick) on_poll_tick(state_);
        if (!state_.toast_text.empty() && state_.toast_expires_ms > 0) {
            const int64_t now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count();
            if (now_ms >= state_.toast_expires_ms) {
                state_.toast_text.clear();
                state_.toast_expires_ms = 0;
            }
        }
        if (!state_.pending_osc52_payload.empty()) {
            term.write_all(Terminal::format_osc52_copy(state_.pending_osc52_payload));
            state_.pending_osc52_payload.clear();
        }
        last_layout_ = render_workbench(screen_, state_);
        std::string diff = screen_.flush_diff();
        if (!diff.empty()) {
            term.write_all(diff);
        }

        int poll_ms = state_.live.active ? 50 : 100;
        InputEvent ev;
        if (term.poll_event(ev, poll_ms)) {
            if (!handle_event(ev)) break;
            // Drain any immediately queued burst events (fast typing / arrow repeat / wheel) before redrawing
            for (int burst = 0; burst < 15 && term.has_buffered_input(); ++burst) {
                InputEvent bev;
                if (!term.poll_event(bev, 0)) break;
                if (!handle_event(bev)) {
                    running_ = false;
                    break;
                }
            }
        }
    }
    return 0;
}

} // namespace wh::tui
