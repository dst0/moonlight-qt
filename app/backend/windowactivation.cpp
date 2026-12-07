#include "windowactivation.h"

#if defined(Q_OS_WIN)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <SDL_syswm.h>

namespace WindowActivation {

namespace {

struct WindowSearchContext
{
    DWORD pid = 0;
    HWND found = nullptr;
};

BOOL CALLBACK findProcessMainWindowCallback(HWND hwnd, LPARAM lParam)
{
    auto* ctx = reinterpret_cast<WindowSearchContext*>(lParam);
    if (!ctx) {
        return FALSE;
    }

    DWORD windowPid = 0;
    GetWindowThreadProcessId(hwnd, &windowPid);
    if (windowPid == ctx->pid && IsWindowVisible(hwnd) && GetWindow(hwnd, GW_OWNER) == nullptr) {
        ctx->found = hwnd;
        return FALSE;
    }
    return TRUE;
}

} // namespace

bool prepareAndRaiseProcess(qint64 pid)
{
    if (pid <= 0) {
        return false;
    }

    const DWORD targetPid = static_cast<DWORD>(pid);
    const bool allowed = AllowSetForegroundWindow(targetPid) != FALSE;

    WindowSearchContext ctx;
    ctx.pid = targetPid;
    EnumWindows(findProcessMainWindowCallback, reinterpret_cast<LPARAM>(&ctx));

    if (ctx.found != nullptr) {
        if (IsIconic(ctx.found)) {
            ShowWindowAsync(ctx.found, SW_RESTORE);
        }
        BringWindowToTop(ctx.found);
        SetForegroundWindow(ctx.found);
    }

    return allowed || ctx.found != nullptr;
}

void activateCurrentApp()
{
}

void raiseSdlWindow(SDL_Window* window)
{
    if (window == nullptr) {
        return;
    }

    SDL_SysWMinfo info;
    SDL_VERSION(&info.version);
    if (SDL_GetWindowWMInfo(window, &info) && info.subsystem == SDL_SYSWM_WINDOWS) {
        HWND hwnd = info.info.win.window;
        if (hwnd != nullptr) {
            if (IsIconic(hwnd)) {
                ShowWindow(hwnd, SW_RESTORE);
            }
            BringWindowToTop(hwnd);
            SetForegroundWindow(hwnd);
        }
    }
}

} // namespace WindowActivation

#else

namespace WindowActivation {

bool prepareAndRaiseProcess(qint64 pid)
{
    Q_UNUSED(pid);
    return false;
}

void activateCurrentApp()
{
}

void raiseSdlWindow(SDL_Window* window)
{
    Q_UNUSED(window);
}

} // namespace WindowActivation

#endif
