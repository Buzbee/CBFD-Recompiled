// Which monitor the game opens on. SDL puts the window on the primary display, and with several displays (a duplicated
// TV, a virtual desktop for AR glasses) that is not always the one the player means; a duplicated display at another
// refresh rate also shows a tear moving through the picture. The option names the monitor by its number: 0 leaves the
// window where Windows puts it, 1 is the main monitor, 2 the next, and a number past the last one means the last one.
#include <SDL.h>

#include "conker.hpp"

#include <algorithm>
#include <cstdio>
#include <variant>

#include "recompui/config.h"

namespace {
    const char *const monitor_key = "monitor";

    int applied_monitor() {
        recomp::config::Config &config = recompui::config::get_graphics_config();
        const double value = std::get<double>(config.get_option_value(monitor_key));
        return std::clamp(static_cast<int>(value + 0.5), 0, 8);
    }
}

void conker::monitor::add_options(recomp::config::Config &config) {
    config.add_number_option(
        monitor_key,
        "Monitor",
        "Which monitor the game's window opens and goes fullscreen on. <recomp-color primary>0</recomp-color> leaves it to Windows. "
        "<recomp-color primary>1</recomp-color> is your main monitor, <recomp-color primary>2</recomp-color> the next one, and so on; "
        "a number past your last monitor means the last one. Use this when the game opens on the wrong screen, for example "
        "with a duplicated TV or a virtual desktop for AR glasses. A picture shown on a duplicated display at another refresh "
        "rate can tear, so run the game on one monitor.",
        0, 8, 1, 0, false, 0
    );
}

namespace {
    // Put the window on the monitor with these bounds. A window that fills its monitor (a borderless fullscreen the
    // renderer made itself, which SDL does not flag as fullscreen, or one at least as big as its display) is resized to
    // fill the new monitor, so a window that was as wide as one display is not left centred and cut off on another.
    // Any other window is centred and shrunk to fit.
    void move_to(SDL_Window *window, int index, const SDL_Rect &bounds) {
        const Uint32 flags = SDL_GetWindowFlags(window);
        int width = 0;
        int height = 0;
        SDL_GetWindowSize(window, &width, &height);

        if ((flags & SDL_WINDOW_FULLSCREEN) != 0) {
            // An SDL fullscreen window follows the display it is on: leave fullscreen, move onto the other display, go back.
            const Uint32 fullscreen_mode = flags & SDL_WINDOW_FULLSCREEN_DESKTOP;
            SDL_SetWindowFullscreen(window, 0);
            SDL_GetWindowSize(window, &width, &height);
            SDL_SetWindowPosition(window, bounds.x + std::max((bounds.w - width) / 2, 0), bounds.y + std::max((bounds.h - height) / 2, 0));
            SDL_SetWindowFullscreen(window, fullscreen_mode);
            return;
        }

        bool fills_display = (flags & SDL_WINDOW_BORDERLESS) != 0;
        SDL_Rect current{};
        const int current_index = SDL_GetWindowDisplayIndex(window);
        if (current_index >= 0 && SDL_GetDisplayBounds(current_index, &current) == 0) {
            fills_display = fills_display || (width >= current.w && height >= current.h);
        }

        if (fills_display) {
            SDL_SetWindowPosition(window, bounds.x, bounds.y);
            SDL_SetWindowSize(window, bounds.w, bounds.h);
            SDL_SetWindowPosition(window, bounds.x, bounds.y);
        }
        else {
            width = std::min(width, bounds.w);
            height = std::min(height, bounds.h);
            SDL_SetWindowSize(window, width, height);
            SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED_DISPLAY(index), SDL_WINDOWPOS_CENTERED_DISPLAY(index));
        }
    }
}

void conker::monitor::poll(SDL_Window *window) {
    // The window is moved when the setting changes and again for the first few seconds, because the renderer can
    // put the window into fullscreen on the display it was on after the first move.
    static int last_applied = -1;
    static int settle_polls = 0;
    constexpr int settle_poll_count = 600;
    if (window == nullptr) {
        return;
    }
    const int wanted = applied_monitor();
    if (wanted != last_applied) {
        last_applied = wanted;
        settle_polls = 0;
    }
    else if (settle_polls >= settle_poll_count) {
        return;
    }
    settle_polls++;
    if (wanted == 0) {
        return;
    }

    const int displays = SDL_GetNumVideoDisplays();
    if (displays <= 0) {
        return;
    }
    const int index = std::min(wanted, displays) - 1;
    SDL_Rect bounds{};
    if (SDL_GetDisplayBounds(index, &bounds) != 0) {
        std::fprintf(stderr, "[monitor] no bounds for display %d: %s\n", index, SDL_GetError());
        return;
    }
    int width = 0;
    int height = 0;
    SDL_GetWindowSize(window, &width, &height);
    const bool on_monitor = SDL_GetWindowDisplayIndex(window) == index && width <= bounds.w && height <= bounds.h;
    if (on_monitor) {
        return;
    }

    move_to(window, index, bounds);
    std::fprintf(stderr, "[monitor] window moved to monitor %d of %d (%dx%d at %d,%d)\n", index + 1, displays, bounds.w, bounds.h, bounds.x, bounds.y);
}
