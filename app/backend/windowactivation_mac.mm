#include "windowactivation.h"
#include "SDL_compat.h"

#include <SDL_syswm.h>

#import <AppKit/AppKit.h>

namespace WindowActivation {

bool prepareAndRaiseProcess(qint64 pid)
{
    if (pid <= 0) {
        return false;
    }

    @autoreleasepool {
        NSRunningApplication* target = [NSRunningApplication runningApplicationWithProcessIdentifier:static_cast<pid_t>(pid)];
        if (target == nil || target.terminated) {
            return false;
        }

        [target unhide];

#if defined(__MAC_14_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
        if (@available(macOS 14.0, *)) {
            if (NSApp != nil) {
                [NSApp yieldActivationToApplication:target];
            }
            return [target activateFromApplication:[NSRunningApplication currentApplication]
                                           options:NSApplicationActivateAllWindows] == YES;
        }
        else
#endif
        {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            return [target activateWithOptions:(NSApplicationActivateAllWindows | NSApplicationActivateIgnoringOtherApps)] == YES;
#pragma clang diagnostic pop
        }
    }
}

void activateCurrentApp()
{
    @autoreleasepool {
        if (NSApp == nil) {
            return;
        }

        [NSApp unhideWithoutActivation];

#if defined(__MAC_14_0) && __MAC_OS_X_VERSION_MAX_ALLOWED >= 140000
        if (@available(macOS 14.0, *)) {
            [NSApp activate];
        }
        else
#endif
        {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
            [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
        }
    }
}

void raiseSdlWindow(SDL_Window* window)
{
    if (window == nullptr) {
        return;
    }

    @autoreleasepool {
        NSWindow* nsWindow = nil;
        SDL_SysWMinfo info;
        SDL_VERSION(&info.version);
        if (SDL_GetWindowWMInfo(window, &info) && info.subsystem == SDL_SYSWM_COCOA) {
            nsWindow = info.info.cocoa.window;
        }

        if (NSApp != nil) {
            [NSApp unhideWithoutActivation];
        }

        if (nsWindow != nil) {
            if ([nsWindow isMiniaturized]) {
                [nsWindow deminiaturize:nil];
            }
            [nsWindow makeKeyAndOrderFront:nil];
        }

        activateCurrentApp();
    }
}

} // namespace WindowActivation
