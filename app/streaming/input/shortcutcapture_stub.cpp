#include "shortcutcapture.h"

#include <QElapsedTimer>
#include <QSet>

namespace SdsInput {

class ShortcutCaptureManager::Impl
{
public:
    Impl()
    {
        m_Timer.start();
    }

    void configure(OsKind clientOs,
                   OsKind hostOs,
                   StreamingPreferences::ShortcutTranslationMode translationMode,
                   StreamingPreferences::CaptureSysKeysMode captureSysKeysMode,
                   bool /*menuSuppressionEnabled*/,
                   bool /*captureCmdSpaceEnabled*/,
                   const QVector<TapInterceptRule>& /*tapRules*/,
                   std::function<void(const RuntimeConflictNotification&)> onRuntimeConflict,
                   std::function<void(const QString&)> onWarningToast)
    {
        m_ClientOs = clientOs;
        m_HostOs = hostOs;
        m_TranslationMode = translationMode;
        m_CaptureSysKeysMode = captureSysKeysMode;
        m_OnRuntimeConflict = std::move(onRuntimeConflict);
        m_OnWarningToast = std::move(onWarningToast);
    }

    void setCaptureState(bool windowFocused, bool captureActive, bool modalDialogOpen)
    {
        const bool wasFocused = m_WindowFocused;
        m_WindowFocused = windowFocused;
        m_CaptureActive = captureActive;
        m_ModalDialogOpen = modalDialogOpen;

        if (wasFocused && !windowFocused && !modalDialogOpen &&
            m_CaptureSysKeysMode == StreamingPreferences::CSK_OFF &&
            m_TranslationMode != StreamingPreferences::STM_OFF) {
            const qint64 now = m_Timer.elapsed();
            if (m_LastModifierDownMs > 0 && (now - m_LastModifierDownMs) < 350 &&
                (now - m_LastSpecialComboMs) >= 1000 && !m_SawNonModAfterMod) {
                const QString id = (m_ClientOs == OsKind::Windows)
                        ? QStringLiteral("win.capture_syskeys")
                        : QStringLiteral("linux.capture_syskeys");
                if (!m_ReportedIds.contains(id)) {
                    m_ReportedIds.insert(id);
                    if (m_OnRuntimeConflict) {
                        m_OnRuntimeConflict({
                            id,
                            QStringLiteral("OS intercepted shortcut (enable Capture system shortcuts in Settings)")
                        });
                    }
                }
            }
        }
    }

    void noteKeyEvent(const SDL_KeyboardEvent* event, bool wasSpecialCombo)
    {
        if (!event) {
            return;
        }
        if (wasSpecialCombo) {
            m_LastSpecialComboMs = m_Timer.elapsed();
            return;
        }
        if (event->state == SDL_PRESSED && !event->repeat) {
            const SDL_Scancode sc = event->keysym.scancode;
            if (sc == SDL_SCANCODE_LALT || sc == SDL_SCANCODE_RALT ||
                sc == SDL_SCANCODE_LGUI || sc == SDL_SCANCODE_RGUI ||
                sc == SDL_SCANCODE_LCTRL || sc == SDL_SCANCODE_RCTRL) {
                m_LastModifierDownMs = m_Timer.elapsed();
                m_SawNonModAfterMod = false;
            }
            else {
                m_SawNonModAfterMod = true;
            }
        }
    }

private:
    OsKind m_ClientOs = localClientOs();
    OsKind m_HostOs = OsKind::Unknown;
    StreamingPreferences::ShortcutTranslationMode m_TranslationMode = StreamingPreferences::STM_AUTO;
    StreamingPreferences::CaptureSysKeysMode m_CaptureSysKeysMode = StreamingPreferences::CSK_OFF;
    bool m_WindowFocused = false;
    bool m_CaptureActive = false;
    bool m_ModalDialogOpen = false;
    QElapsedTimer m_Timer;
    qint64 m_LastModifierDownMs = -1;
    qint64 m_LastSpecialComboMs = -10000;
    bool m_SawNonModAfterMod = false;
    QSet<QString> m_ReportedIds;
    std::function<void(const RuntimeConflictNotification&)> m_OnRuntimeConflict;
    std::function<void(const QString&)> m_OnWarningToast;
};

ShortcutCaptureManager::ShortcutCaptureManager()
    : m_Impl(std::make_unique<Impl>())
{
}

ShortcutCaptureManager::~ShortcutCaptureManager() = default;

void ShortcutCaptureManager::configure(OsKind clientOs,
                                       OsKind hostOs,
                                       StreamingPreferences::ShortcutTranslationMode translationMode,
                                       StreamingPreferences::CaptureSysKeysMode captureSysKeysMode,
                                       bool menuSuppressionEnabled,
                                       bool captureCmdSpaceEnabled,
                                       const QVector<TapInterceptRule>& tapRules,
                                       std::function<void(const RuntimeConflictNotification&)> onRuntimeConflict,
                                       std::function<void(const QString&)> onWarningToast)
{
    m_Impl->configure(clientOs,
                      hostOs,
                      translationMode,
                      captureSysKeysMode,
                      menuSuppressionEnabled,
                      captureCmdSpaceEnabled,
                      tapRules,
                      std::move(onRuntimeConflict),
                      std::move(onWarningToast));
}

void ShortcutCaptureManager::setCaptureState(bool windowFocused, bool captureActive, bool modalDialogOpen)
{
    m_Impl->setCaptureState(windowFocused, captureActive, modalDialogOpen);
}

void ShortcutCaptureManager::suspendCapture()
{
    // Nothing held on non-macOS stubs
}

void ShortcutCaptureManager::noteKeyEvent(const SDL_KeyboardEvent* event, bool wasSpecialCombo)
{
    m_Impl->noteKeyEvent(event, wasSpecialCombo);
}

void ShortcutCaptureManager::pollStatus()
{
}

void ShortcutCaptureManager::drainCapturedKeyEvents(std::vector<SDL_KeyboardEvent>& outEvents)
{
    outEvents.clear();
}

bool ShortcutCaptureManager::isTapActive() const
{
    return false;
}

bool ShortcutCaptureManager::isMenuSuppressionActive() const
{
    return false;
}

} // namespace SdsInput
