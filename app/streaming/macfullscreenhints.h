#pragma once

#include "SDL_compat.h"

namespace MacFullscreenHints {

// Pairs SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES with SDL_HINT_VIDEO_MAC_FULLSCREEN_MENU_VISIBILITY.
// Under sdl2-compat / SDL3, programmatic Fullscreen Spaces otherwise call
// [NSMenu setMenuBarVisible:NO] on key-window focus, forcing global AllHidden
// presentation across non-fullscreen displays and triggering MenuBarAgent focus
// oscillation on multi-monitor setups. Let macOS Fullscreen Spaces manage per-space
// menu bar auto-hide natively instead.
inline void apply(bool shouldUseFullScreenSpaces)
{
    const char* value = shouldUseFullScreenSpaces ? "1" : "0";
    SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, value);
    SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_MENU_VISIBILITY, value);
}

} // namespace MacFullscreenHints
