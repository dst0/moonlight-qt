#pragma once

#include "settings/streamingpreferences.h"
#include "streaming/input/shortcuttranslator.h"

#include <QList>
#include <QSet>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <cstdint>

namespace SdsInput {

enum class ConflictTier
{
    Tier1InAppFix = 1,
    Tier2FocusedCaptureOrPermission = 2,
    Tier3OsSettingsGuidance = 3,
    Tier4OsReserved = 4
};

enum class FixAction
{
    None = 0,
    EnableCaptureSysKeysAlways = 1,
    EnableMacMenuSuppression = 2,
    RequestMacAccessibility = 3,
    OpenMacKeyboardSettings = 4,
    OpenWinKeyboardSettings = 5
};

// Pure Carbon modifier bit constants (matching <HIToolbox/Events.h>)
constexpr quint32 kCarbonCmdKeyMask     = 1u << 8;
constexpr quint32 kCarbonShiftKeyMask   = 1u << 9;
constexpr quint32 kCarbonOptionKeyMask  = 1u << 11;
constexpr quint32 kCarbonControlKeyMask = 1u << 12;

struct MacSymbolicHotkeyEntry
{
    int hotkeyId = 0;
    int carbonKeyCode = 0;
    quint32 carbonModifiers = 0;
    bool enabled = false;
    QString friendlyName;
};

struct PlatformShortcutSnapshot
{
    OsKind clientOs = OsKind::Unknown;

    // macOS probe fields
    bool macAccessibilityGranted = false;
    bool macAdHocSigned = false;
    bool macSecureEventInput = false;
    bool macMainMenuHasQuitOrHide = false;
    QList<MacSymbolicHotkeyEntry> macSymbolicHotkeys;

    // Windows probe fields
    bool winStickyKeysPrompt = false;
    bool winPrintScreenSnipping = false;
    bool winGameBarEnabled = false;

    // Linux probe fields
    bool linuxWayland = false;
    bool linuxXWayland = false;
    bool linuxShortcutsInhibitAvailable = false;
    QString linuxDesktop;
};

struct ShortcutCaptureConfig
{
    StreamingPreferences::CaptureSysKeysMode captureSysKeysMode = StreamingPreferences::CSK_OFF;
    bool absoluteMouseMode = false;
    bool windowFullscreen = false;
    bool macMenuSuppression = true;
    bool macCaptureCmdTab = false;
    bool macCaptureCmdSpace = false;
};

struct ShortcutConflict
{
    QString id;
    QString chordDisplay;
    QString intendedRemoteAction;
    QString osOwner;
    QString details;
    QString fixLabel;
    QString snoozeFingerprint;
    ConflictTier tier = ConflictTier::Tier3OsSettingsGuidance;
    FixAction fixAction = FixAction::None;
    bool resolved = false;
    bool ignored = false;
    bool optInCapture = false;
    bool enabledByUser = true;
    bool runtimeObserved = false;
    bool blocksStreamLaunch = false;
    int macKeyCode = -1;
    quint32 macCarbonModifiers = 0;

    QVariantMap toVariantMap() const;
};

struct ConflictEvaluationResult
{
    QList<ShortcutConflict> conflicts;
    int activeFixableCount = 0;
    bool hasUnsnoozedLaunchConflicts = false;
};

QString formatMacCarbonChord(int keyCode, quint32 carbonModifiers);

ConflictEvaluationResult evaluateShortcutConflicts(
    OsKind clientOs,
    OsKind hostOs,
    StreamingPreferences::ShortcutTranslationMode mode,
    const ShortcutCaptureConfig& cfg,
    const PlatformShortcutSnapshot& snapshot,
    const QVariantMap& ignoredMap,
    const QSet<QString>& runtimeObservedIds);

} // namespace SdsInput
