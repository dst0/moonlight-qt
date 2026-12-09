#pragma once

#include "SDL_compat.h"
#include "streaming/input/shortcutconflicts.h"

#include <QString>
#include <QVector>

#include <functional>
#include <memory>

// Non-colliding SDL_USEREVENT code to drain intercepted macOS shortcuts (200/201 are SDS)
#define SDL_CODE_SHORTCUT_TAP_DRAIN 202

namespace SdsInput {

struct TapInterceptRule
{
    int macKeyCode = -1;
    quint32 carbonModifiers = 0; // Normalized kCarbon* mask
};

struct RuntimeConflictNotification
{
    QString conflictId;
    QString toastMessage;
};

class ShortcutCaptureManager
{
public:
    ShortcutCaptureManager();
    ~ShortcutCaptureManager();

    ShortcutCaptureManager(const ShortcutCaptureManager&) = delete;
    ShortcutCaptureManager& operator=(const ShortcutCaptureManager&) = delete;

    // Configures rules, options, and callbacks (SDL main thread only)
    void configure(OsKind clientOs,
                   OsKind hostOs,
                   StreamingPreferences::ShortcutTranslationMode translationMode,
                   StreamingPreferences::CaptureSysKeysMode captureSysKeysMode,
                   bool menuSuppressionEnabled,
                   bool captureCmdSpaceEnabled,
                   const QVector<TapInterceptRule>& tapRules,
                   std::function<void(const RuntimeConflictNotification&)> onRuntimeConflict,
                   std::function<void(const QString&)> onWarningToast);

    // Updates dynamic focus/capture state (SDL main thread only)
    void setCaptureState(bool windowFocused, bool captureActive, bool modalDialogOpen);

    // Explicitly disables Tier 1/Tier 2 capture immediately (focus loss, modal, Ctrl+Alt+Shift+Z/K, exit)
    void suspendCapture();

    // Tracks modifier/non-modifier timing for zero-permission runtime hijack detection
    void noteKeyEvent(const SDL_KeyboardEvent* event, bool wasSpecialCombo);

    // Checks periodic tap status / timeout circuit-breaker notices (SDL main thread)
    void pollStatus();

    // Drains events captured by CGEventTap into SDL_KeyboardEvent structs (SDL main thread)
    void drainCapturedKeyEvents(std::vector<SDL_KeyboardEvent>& outEvents);

    bool isTapActive() const;
    bool isMenuSuppressionActive() const;

private:
    class Impl;
    std::unique_ptr<Impl> m_Impl;
};

} // namespace SdsInput
