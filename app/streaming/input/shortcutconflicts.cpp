#include "shortcutconflicts.h"

namespace SdsInput {

namespace {

// Pure macOS HIToolbox virtual key codes (<HIToolbox/Events.h>)
constexpr int kMacVkA = 0x00;
constexpr int kMacVkS = 0x01;
constexpr int kMacVkD = 0x02;
constexpr int kMacVkF = 0x03;
constexpr int kMacVkH = 0x04;
constexpr int kMacVkZ = 0x06;
constexpr int kMacVkX = 0x07;
constexpr int kMacVkC = 0x08;
constexpr int kMacVkV = 0x09;
constexpr int kMacVkQ = 0x0C;
constexpr int kMacVkW = 0x0D;
constexpr int kMacVkR = 0x0F;
constexpr int kMacVkT = 0x11;
constexpr int kMacVk1 = 0x12;
constexpr int kMacVk2 = 0x13;
constexpr int kMacVk3 = 0x14;
constexpr int kMacVk4 = 0x15;
constexpr int kMacVk5 = 0x17;
constexpr int kMacVkN = 0x2D;
constexpr int kMacVkM = 0x2E;
constexpr int kMacVkTab = 0x30;
constexpr int kMacVkSpace = 0x31;
constexpr int kMacVkGrave = 0x32;
constexpr int kMacVkLeft = 0x7B;
constexpr int kMacVkRight = 0x7C;
constexpr int kMacVkDown = 0x7D;
constexpr int kMacVkUp = 0x7E;

QString macKeyCodeName(int keyCode)
{
    switch (keyCode) {
    case kMacVkA: return QStringLiteral("A");
    case kMacVkS: return QStringLiteral("S");
    case kMacVkD: return QStringLiteral("D");
    case kMacVkF: return QStringLiteral("F");
    case kMacVkH: return QStringLiteral("H");
    case kMacVkZ: return QStringLiteral("Z");
    case kMacVkX: return QStringLiteral("X");
    case kMacVkC: return QStringLiteral("C");
    case kMacVkV: return QStringLiteral("V");
    case kMacVkQ: return QStringLiteral("Q");
    case kMacVkW: return QStringLiteral("W");
    case kMacVkR: return QStringLiteral("R");
    case kMacVkT: return QStringLiteral("T");
    case kMacVk1: return QStringLiteral("1");
    case kMacVk2: return QStringLiteral("2");
    case kMacVk3: return QStringLiteral("3");
    case kMacVk4: return QStringLiteral("4");
    case kMacVk5: return QStringLiteral("5");
    case kMacVkN: return QStringLiteral("N");
    case kMacVkM: return QStringLiteral("M");
    case kMacVkTab: return QStringLiteral("Tab");
    case kMacVkSpace: return QStringLiteral("Space");
    case kMacVkGrave: return QStringLiteral("`");
    case kMacVkLeft: return QStringLiteral("Left");
    case kMacVkRight: return QStringLiteral("Right");
    case kMacVkDown: return QStringLiteral("Down");
    case kMacVkUp: return QStringLiteral("Up");
    default: return QStringLiteral("Key#%1").arg(keyCode);
    }
}

QString fixActionToString(FixAction action)
{
    switch (action) {
    case FixAction::EnableCaptureSysKeysAlways: return QStringLiteral("enable_capture_syskeys_always");
    case FixAction::EnableMacMenuSuppression: return QStringLiteral("enable_mac_menu_suppression");
    case FixAction::RequestMacAccessibility: return QStringLiteral("request_mac_accessibility");
    case FixAction::OpenMacKeyboardSettings: return QStringLiteral("open_mac_keyboard_settings");
    case FixAction::OpenWinKeyboardSettings: return QStringLiteral("open_win_keyboard_settings");
    case FixAction::None:
    default:
        return QString();
    }
}

bool isIgnoredWithFingerprint(const QVariantMap& ignoredMap, const ShortcutConflict& c)
{
    if (!ignoredMap.contains(c.id)) {
        return false;
    }
    const QString stored = ignoredMap.value(c.id).toString();
    return stored == c.snoozeFingerprint;
}

QString macSymbolicFriendlyOwner(int hotkeyId, const QString& fallbackName)
{
    if (!fallbackName.isEmpty()) {
        return fallbackName;
    }
    switch (hotkeyId) {
    case 27: return QStringLiteral("macOS Window Cycle");
    case 28:
    case 29:
    case 30:
    case 31:
    case 184: return QStringLiteral("macOS Screenshot");
    case 32:
    case 33:
    case 34:
    case 35: return QStringLiteral("macOS Mission Control");
    case 52: return QStringLiteral("macOS Dock Hiding");
    case 60:
    case 61: return QStringLiteral("macOS Input Source Switcher");
    case 64:
    case 65: return QStringLiteral("macOS Spotlight");
    case 79:
    case 80:
    case 81:
    case 82: return QStringLiteral("macOS Spaces");
    default: return QStringLiteral("macOS System Shortcut (#%1)").arg(hotkeyId);
    }
}

QString macSymbolicRemoteAction(const MacSymbolicHotkeyEntry& entry, OsKind hostOs)
{
    const quint32 m = entry.carbonModifiers &
            (kCarbonCmdKeyMask | kCarbonShiftKeyMask | kCarbonOptionKeyMask | kCarbonControlKeyMask);
    const QString hostName = osDisplayName(hostOs);

    if (m == kCarbonControlKeyMask) {
        if (entry.carbonKeyCode == kMacVkLeft || entry.carbonKeyCode == kMacVkRight) {
            return QStringLiteral("Terminal / IDE navigation (%1)").arg(hostName);
        }
        if (entry.carbonKeyCode == kMacVkSpace) {
            return QStringLiteral("Ctrl+Space autocomplete / tmux prefix (%1)").arg(hostName);
        }
        if (entry.carbonKeyCode == kMacVkTab) {
            return QStringLiteral("Ctrl+Tab next tab (%1)").arg(hostName);
        }
        if (entry.carbonKeyCode == kMacVkUp || entry.carbonKeyCode == kMacVkDown) {
            return QStringLiteral("Ctrl+Up/Down scroll or IDE navigation (%1)").arg(hostName);
        }
    }
    if ((m & kCarbonCmdKeyMask) != 0 && entry.carbonKeyCode == kMacVkGrave) {
        return QStringLiteral("Alt+` window switcher (%1)").arg(hostName);
    }
    if ((m & kCarbonCmdKeyMask) != 0 && (m & kCarbonShiftKeyMask) != 0 &&
        (entry.carbonKeyCode == kMacVk3 || entry.carbonKeyCode == kMacVk4 || entry.carbonKeyCode == kMacVk5)) {
        return QStringLiteral("Ctrl+Shift+%1 (%2)").arg(macKeyCodeName(entry.carbonKeyCode), hostName);
    }
    return QStringLiteral("Remote shortcut on %1").arg(hostName);
}

bool isMacHotkeyRelevantToSession(const MacSymbolicHotkeyEntry& entry,
                                  OsKind hostOs,
                                  StreamingPreferences::ShortcutTranslationMode mode)
{
    if (!entry.enabled) {
        return false;
    }
    // Spotlight (64/65) & App Switcher have dedicated opt-in entries (A3)
    if (entry.hotkeyId == 64 || entry.hotkeyId == 65) {
        return false;
    }
    const quint32 m = entry.carbonModifiers &
            (kCarbonCmdKeyMask | kCarbonShiftKeyMask | kCarbonOptionKeyMask | kCarbonControlKeyMask);
    // Never intercept/flag Ctrl+Alt+Shift (Moonlight escape), Cmd+Opt+Esc, Cmd+Tab/Space, Cmd+Q/H/W/M
    if ((m & (kCarbonControlKeyMask | kCarbonOptionKeyMask | kCarbonShiftKeyMask)) ==
        (kCarbonControlKeyMask | kCarbonOptionKeyMask | kCarbonShiftKeyMask)) {
        return false;
    }
    if (entry.carbonKeyCode == 0x35 ||
        (entry.carbonKeyCode == kMacVkTab && (m & kCarbonCmdKeyMask) != 0) ||
        (entry.carbonKeyCode == kMacVkSpace && (m & kCarbonCmdKeyMask) != 0)) {
        return false;
    }
    const bool isKnownId =
            entry.hotkeyId == 27 ||
            (entry.hotkeyId >= 28 && entry.hotkeyId <= 35) ||
            entry.hotkeyId == 52 ||
            entry.hotkeyId == 60 || entry.hotkeyId == 61 ||
            (entry.hotkeyId >= 79 && entry.hotkeyId <= 82) ||
            entry.hotkeyId == 184;
    if (!isKnownId) {
        return false;
    }
    if (mode == StreamingPreferences::STM_OFF && hostOs == OsKind::MacOS) {
        return (entry.hotkeyId == 60 || entry.hotkeyId == 61 ||
                (entry.hotkeyId >= 79 && entry.hotkeyId <= 82) ||
                entry.hotkeyId == 32 || entry.hotkeyId == 33 || entry.hotkeyId == 27);
    }
    return true;
}

} // namespace

QVariantMap ShortcutConflict::toVariantMap() const
{
    QVariantMap m;
    m.insert(QStringLiteral("id"), id);
    m.insert(QStringLiteral("chordDisplay"), chordDisplay);
    m.insert(QStringLiteral("intendedRemoteAction"), intendedRemoteAction);
    m.insert(QStringLiteral("osOwner"), osOwner);
    m.insert(QStringLiteral("details"), details);
    m.insert(QStringLiteral("fixLabel"), fixLabel);
    m.insert(QStringLiteral("snoozeFingerprint"), snoozeFingerprint);
    m.insert(QStringLiteral("tier"), static_cast<int>(tier));
    m.insert(QStringLiteral("fixAction"), fixActionToString(fixAction));
    m.insert(QStringLiteral("resolved"), resolved);
    m.insert(QStringLiteral("ignored"), ignored);
    m.insert(QStringLiteral("optInCapture"), optInCapture);
    m.insert(QStringLiteral("enabledByUser"), enabledByUser);
    m.insert(QStringLiteral("runtimeObserved"), runtimeObserved);
    m.insert(QStringLiteral("blocksStreamLaunch"), blocksStreamLaunch);
    m.insert(QStringLiteral("macKeyCode"), macKeyCode);
    m.insert(QStringLiteral("macCarbonModifiers"), static_cast<qulonglong>(macCarbonModifiers));
    return m;
}

QString formatMacCarbonChord(int keyCode, quint32 carbonModifiers)
{
    QStringList parts;
    if (carbonModifiers & kCarbonControlKeyMask) {
        parts.append(QStringLiteral("Ctrl"));
    }
    if (carbonModifiers & kCarbonOptionKeyMask) {
        parts.append(QStringLiteral("Option"));
    }
    if (carbonModifiers & kCarbonShiftKeyMask) {
        parts.append(QStringLiteral("Shift"));
    }
    if (carbonModifiers & kCarbonCmdKeyMask) {
        parts.append(QStringLiteral("Cmd"));
    }
    parts.append(macKeyCodeName(keyCode));
    return parts.join(QLatin1Char('+'));
}

ConflictEvaluationResult evaluateShortcutConflicts(
    OsKind clientOs,
    OsKind hostOs,
    StreamingPreferences::ShortcutTranslationMode mode,
    const ShortcutCaptureConfig& cfg,
    const PlatformShortcutSnapshot& snapshot,
    const QVariantMap& ignoredMap,
    const QSet<QString>& runtimeObservedIds)
{
    ConflictEvaluationResult result;

    const bool translationEnabled = (mode != StreamingPreferences::STM_OFF);
    const bool crossOsTranslating = translationEnabled &&
            hostOs != OsKind::Unknown && clientOs != hostOs;

    auto addConflict = [&](ShortcutConflict c) {
        c.runtimeObserved = runtimeObservedIds.contains(c.id);
        c.ignored = c.optInCapture ? false : isIgnoredWithFingerprint(ignoredMap, c);

        // Compute launch-blocking & badge count:
        // - Tier 4 OS-reserved NEVER block or require action.
        // - Tier 3 guidance-only items don't block unless runtime observed.
        // - Opt-in items (Cmd+Tab / Cmd+Space per A3) only block if opted in and unresolved.
        if (c.tier == ConflictTier::Tier4OsReserved) {
            c.blocksStreamLaunch = false;
        }
        else if (c.optInCapture) {
            c.blocksStreamLaunch = c.enabledByUser && !c.resolved;
        }
        else if (c.ignored) {
            c.blocksStreamLaunch = false;
        }
        else if (c.tier == ConflictTier::Tier1InAppFix || c.tier == ConflictTier::Tier2FocusedCaptureOrPermission) {
            c.blocksStreamLaunch = !c.resolved;
        }
        else {
            c.blocksStreamLaunch = c.runtimeObserved && !c.resolved;
        }

        if (!c.resolved && !c.ignored && c.tier != ConflictTier::Tier4OsReserved &&
            (!c.optInCapture || c.enabledByUser)) {
            ++result.activeFixableCount;
        }
        if (c.blocksStreamLaunch) {
            result.hasUnsnoozedLaunchConflicts = true;
        }
        result.conflicts.append(std::move(c));
    };

    if (clientOs == OsKind::MacOS) {
        const QString remoteTargetLabel = (hostOs != OsKind::Unknown)
                ? osDisplayName(hostOs)
                : QStringLiteral("remote PC");

        // Tier 1: AppKit menu bar interception (Cmd+Q / Cmd+H / Cmd+W / Cmd+M)
        if (translationEnabled && (snapshot.macMainMenuHasQuitOrHide || crossOsTranslating)) {
            ShortcutConflict c;
            c.id = QStringLiteral("macos.app_menu_quit_hide");
            c.chordDisplay = QStringLiteral("Cmd+Q / Cmd+H / Cmd+W / Cmd+M");
            c.intendedRemoteAction = (hostOs == OsKind::Linux || hostOs == OsKind::Windows)
                    ? QStringLiteral("Close app / Ctrl+H / Ctrl+W / Ctrl+M on %1").arg(remoteTargetLabel)
                    : QStringLiteral("Remote app Quit / Hide / Close / Minimize");
            c.osOwner = QStringLiteral("macOS App Menu");
            c.details = cfg.macMenuSuppression
                    ? QStringLiteral("Suppressed cleanly while the stream window is focused (restored on focus loss or dialog).")
                    : QStringLiteral("macOS would quit or hide Moonlight locally instead of forwarding these shortcuts.");
            c.fixLabel = QStringLiteral("Suppress while focused");
            c.snoozeFingerprint = QStringLiteral("app_menu_v1");
            c.tier = ConflictTier::Tier1InAppFix;
            c.fixAction = FixAction::EnableMacMenuSuppression;
            c.resolved = cfg.macMenuSuppression;
            addConflict(std::move(c));
        }

        // Dynamic CopySymbolicHotKeys() probe entries
        for (const MacSymbolicHotkeyEntry& entry : snapshot.macSymbolicHotkeys) {
            if (!isMacHotkeyRelevantToSession(entry, hostOs, mode)) {
                continue;
            }
            const quint32 normMods = entry.carbonModifiers &
                    (kCarbonCmdKeyMask | kCarbonShiftKeyMask | kCarbonOptionKeyMask | kCarbonControlKeyMask);
            ShortcutConflict c;
            c.id = QStringLiteral("macos.sym_%1").arg(entry.hotkeyId);
            c.chordDisplay = formatMacCarbonChord(entry.carbonKeyCode, normMods);
            c.intendedRemoteAction = macSymbolicRemoteAction(entry, hostOs);
            c.osOwner = macSymbolicFriendlyOwner(entry.hotkeyId, entry.friendlyName);
            c.snoozeFingerprint = QStringLiteral("sym:%1:%2:%3")
                    .arg(entry.hotkeyId)
                    .arg(entry.carbonKeyCode)
                    .arg(normMods);
            c.macKeyCode = entry.carbonKeyCode;
            c.macCarbonModifiers = normMods;
            c.tier = ConflictTier::Tier2FocusedCaptureOrPermission;
            c.fixAction = FixAction::RequestMacAccessibility;
            c.resolved = snapshot.macAccessibilityGranted && !snapshot.macSecureEventInput;
            if (snapshot.macSecureEventInput) {
                c.details = QStringLiteral("Secure Keyboard Entry is active in another app, blocking macOS event capture.");
            }
            else if (snapshot.macAccessibilityGranted) {
                c.details = QStringLiteral("Intercepted by Moonlight only while the stream window is focused.");
            }
            else {
                c.details = QStringLiteral("macOS grabs this shortcut before apps see it. Grant Accessibility for focused-window capture, or disable it in macOS Keyboard Settings.");
            }
            c.fixLabel = QStringLiteral("Enable Focused Capture");
            addConflict(std::move(c));
        }

        // Locked A3 defaults: Cmd+Tab & Cmd+Space stay local unless user opts in
        {
            ShortcutConflict c;
            c.id = QStringLiteral("macos.app_switcher");
            c.chordDisplay = QStringLiteral("Cmd+Tab");
            c.intendedRemoteAction = (hostOs == OsKind::Linux || hostOs == OsKind::Windows)
                    ? QStringLiteral("Alt+Tab window switcher on %1").arg(remoteTargetLabel)
                    : QStringLiteral("Remote App Switcher");
            c.osOwner = QStringLiteral("macOS App Switcher");
            c.optInCapture = true;
            c.enabledByUser = cfg.macCaptureCmdTab;
            c.snoozeFingerprint = QStringLiteral("app_switcher_v1");
            c.macKeyCode = kMacVkTab;
            c.macCarbonModifiers = kCarbonCmdKeyMask;
            c.tier = ConflictTier::Tier2FocusedCaptureOrPermission;
            c.fixAction = cfg.macCaptureCmdTab ? FixAction::RequestMacAccessibility : FixAction::None;
            c.resolved = !cfg.macCaptureCmdTab || (snapshot.macAccessibilityGranted && !snapshot.macSecureEventInput);
            c.fixLabel = QStringLiteral("Enable Focused Capture");
            c.details = cfg.macCaptureCmdTab
                    ? (c.resolved
                       ? QStringLiteral("Captured for the remote host while the stream window is focused.")
                       : QStringLiteral("Grant Accessibility to intercept Cmd+Tab while focused."))
                    : QStringLiteral("Kept local by default so Cmd+Tab continues switching Mac apps.");
            addConflict(std::move(c));
        }

        {
            int spotKey = kMacVkSpace;
            quint32 spotMods = kCarbonCmdKeyMask;
            for (const MacSymbolicHotkeyEntry& entry : snapshot.macSymbolicHotkeys) {
                if (entry.hotkeyId == 64 && entry.enabled) {
                    spotKey = entry.carbonKeyCode;
                    spotMods = entry.carbonModifiers &
                            (kCarbonCmdKeyMask | kCarbonShiftKeyMask | kCarbonOptionKeyMask | kCarbonControlKeyMask);
                    break;
                }
            }
            ShortcutConflict c;
            c.id = QStringLiteral("macos.spotlight");
            c.chordDisplay = formatMacCarbonChord(spotKey, spotMods);
            c.intendedRemoteAction = (hostOs == OsKind::Linux || hostOs == OsKind::Windows)
                    ? QStringLiteral("Super / Start menu on %1").arg(remoteTargetLabel)
                    : QStringLiteral("Remote Spotlight");
            c.osOwner = QStringLiteral("macOS Spotlight");
            c.optInCapture = true;
            c.enabledByUser = cfg.macCaptureCmdSpace;
            c.snoozeFingerprint = QStringLiteral("spotlight:%1:%2").arg(spotKey).arg(spotMods);
            c.macKeyCode = spotKey;
            c.macCarbonModifiers = spotMods;
            c.tier = ConflictTier::Tier2FocusedCaptureOrPermission;
            c.fixAction = cfg.macCaptureCmdSpace ? FixAction::RequestMacAccessibility : FixAction::None;
            c.resolved = !cfg.macCaptureCmdSpace || (snapshot.macAccessibilityGranted && !snapshot.macSecureEventInput);
            c.fixLabel = QStringLiteral("Enable Focused Capture");
            c.details = cfg.macCaptureCmdSpace
                    ? (c.resolved
                       ? QStringLiteral("Captured for the remote host while the stream window is focused.")
                       : QStringLiteral("Grant Accessibility to intercept Spotlight while focused."))
                    : QStringLiteral("Kept local by default so Spotlight stays available on macOS.");
            addConflict(std::move(c));
        }

        // Tier 4 OS-reserved on macOS
        {
            ShortcutConflict c;
            c.id = QStringLiteral("macos.tier4_reserved");
            c.chordDisplay = QStringLiteral("Cmd+Opt+Esc / Ctrl+Cmd+Q");
            c.intendedRemoteAction = QStringLiteral("macOS Force Quit / Lock Screen");
            c.osOwner = QStringLiteral("macOS WindowServer (Reserved)");
            c.details = QStringLiteral("Always handled by macOS for emergency escape and security.");
            c.snoozeFingerprint = QStringLiteral("tier4_mac_v1");
            c.tier = ConflictTier::Tier4OsReserved;
            c.resolved = false;
            addConflict(std::move(c));
        }
    }
    else if (clientOs == OsKind::Windows) {
        const bool captureEffective =
                cfg.captureSysKeysMode == StreamingPreferences::CSK_ALWAYS ||
                (cfg.captureSysKeysMode == StreamingPreferences::CSK_FULLSCREEN && cfg.windowFullscreen);

        if (crossOsTranslating || hostOs == OsKind::MacOS) {
            ShortcutConflict c;
            c.id = QStringLiteral("win.capture_syskeys");
            c.chordDisplay = QStringLiteral("Alt+Tab / Win key / Alt+F4");
            c.intendedRemoteAction = (hostOs == OsKind::MacOS)
                    ? QStringLiteral("Cmd+Tab / Cmd+Q / Spotlight on remote macOS")
                    : QStringLiteral("Remote window & desktop shortcuts");
            c.osOwner = QStringLiteral("Windows Shell");
            c.details = captureEffective
                    ? QStringLiteral("System keyboard capture is active for this stream.")
                    : QStringLiteral("Windows intercepts Alt+Tab and Win keys unless \"Capture system keyboard shortcuts\" is enabled.");
            c.fixLabel = QStringLiteral("Enable Always Capture");
            c.snoozeFingerprint = QStringLiteral("win_csk_%1").arg(static_cast<int>(cfg.captureSysKeysMode));
            c.tier = ConflictTier::Tier1InAppFix;
            c.fixAction = FixAction::EnableCaptureSysKeysAlways;
            c.resolved = captureEffective;
            addConflict(std::move(c));
        }

        if (snapshot.winStickyKeysPrompt) {
            ShortcutConflict c;
            c.id = QStringLiteral("win.sticky_keys");
            c.chordDisplay = QStringLiteral("5x Shift (Sticky Keys)");
            c.intendedRemoteAction = QStringLiteral("Repeated Shift taps");
            c.osOwner = QStringLiteral("Windows Accessibility");
            c.details = QStringLiteral("Pressing Shift 5 times triggers the Windows Sticky Keys popup.");
            c.fixLabel = QStringLiteral("Open Windows Keyboard Settings");
            c.snoozeFingerprint = QStringLiteral("win_sticky_1");
            c.tier = ConflictTier::Tier3OsSettingsGuidance;
            c.fixAction = FixAction::OpenWinKeyboardSettings;
            addConflict(std::move(c));
        }

        if (snapshot.winPrintScreenSnipping) {
            ShortcutConflict c;
            c.id = QStringLiteral("win.print_screen");
            c.chordDisplay = QStringLiteral("Print Screen");
            c.intendedRemoteAction = QStringLiteral("Remote PrintScreen");
            c.osOwner = QStringLiteral("Windows Snipping Tool");
            c.details = QStringLiteral("Windows intercepts Print Screen for Snipping Tool.");
            c.fixLabel = QStringLiteral("Open Windows Keyboard Settings");
            c.snoozeFingerprint = QStringLiteral("win_prtsc_1");
            c.tier = ConflictTier::Tier3OsSettingsGuidance;
            c.fixAction = FixAction::OpenWinKeyboardSettings;
            addConflict(std::move(c));
        }

        {
            ShortcutConflict c;
            c.id = QStringLiteral("win.tier4_reserved");
            c.chordDisplay = QStringLiteral("Ctrl+Alt+Del / Win+L");
            c.intendedRemoteAction = QStringLiteral("Secure Attention Sequence / Lock");
            c.osOwner = QStringLiteral("Windows Kernel (Reserved)");
            c.details = QStringLiteral("Always intercepted by Windows for security.");
            c.snoozeFingerprint = QStringLiteral("tier4_win_v1");
            c.tier = ConflictTier::Tier4OsReserved;
            addConflict(std::move(c));
        }
    }
    else if (clientOs == OsKind::Linux) {
        const bool captureEffective =
                cfg.captureSysKeysMode == StreamingPreferences::CSK_ALWAYS ||
                (cfg.captureSysKeysMode == StreamingPreferences::CSK_FULLSCREEN && cfg.windowFullscreen);

        if (crossOsTranslating || hostOs == OsKind::MacOS) {
            ShortcutConflict c;
            c.id = QStringLiteral("linux.capture_syskeys");
            c.chordDisplay = QStringLiteral("Alt+Tab / Super key");
            c.intendedRemoteAction = (hostOs == OsKind::MacOS)
                    ? QStringLiteral("Cmd+Tab / Remote launcher")
                    : QStringLiteral("Remote window switcher & Super");
            c.osOwner = QStringLiteral("Linux Compositor / WM");
            c.details = captureEffective
                    ? QStringLiteral("System keyboard shortcut inhibit requested.")
                    : QStringLiteral("Enable \"Capture system keyboard shortcuts\" so Moonlight requests compositor shortcut inhibition.");
            c.fixLabel = QStringLiteral("Enable Always Capture");
            c.snoozeFingerprint = QStringLiteral("linux_csk_%1").arg(static_cast<int>(cfg.captureSysKeysMode));
            c.tier = ConflictTier::Tier1InAppFix;
            c.fixAction = FixAction::EnableCaptureSysKeysAlways;
            c.resolved = captureEffective;
            addConflict(std::move(c));
        }

        if (snapshot.linuxXWayland) {
            ShortcutConflict c;
            c.id = QStringLiteral("linux.xwayland");
            c.chordDisplay = QStringLiteral("Global WM shortcuts");
            c.intendedRemoteAction = QStringLiteral("System shortcut inhibit");
            c.osOwner = QStringLiteral("XWayland");
            c.details = QStringLiteral("Running under XWayland; native Wayland allows compositors to honor keyboard-shortcuts-inhibit.");
            c.snoozeFingerprint = QStringLiteral("linux_xwayland_1");
            c.tier = ConflictTier::Tier3OsSettingsGuidance;
            addConflict(std::move(c));
        }
        else if (snapshot.linuxWayland && !snapshot.linuxShortcutsInhibitAvailable) {
            ShortcutConflict c;
            c.id = QStringLiteral("linux.wayland_no_inhibit");
            c.chordDisplay = QStringLiteral("Compositor shortcuts");
            c.intendedRemoteAction = QStringLiteral("Alt+Tab / Super");
            c.osOwner = snapshot.linuxDesktop.isEmpty() ? QStringLiteral("Wayland Compositor") : snapshot.linuxDesktop;
            c.details = QStringLiteral("Compositor does not advertise zwp_keyboard_shortcuts_inhibit_manager_v1; compositor bindings remain local.");
            c.snoozeFingerprint = QStringLiteral("linux_wl_noinhibit_1");
            c.tier = ConflictTier::Tier3OsSettingsGuidance;
            addConflict(std::move(c));
        }

        {
            ShortcutConflict c;
            c.id = QStringLiteral("linux.tier4_reserved");
            c.chordDisplay = QStringLiteral("Ctrl+Alt+F1..F12");
            c.intendedRemoteAction = QStringLiteral("Virtual Terminal Switch");
            c.osOwner = QStringLiteral("Linux Kernel VT (Reserved)");
            c.details = QStringLiteral("Always handled by the display server / kernel.");
            c.snoozeFingerprint = QStringLiteral("tier4_linux_v1");
            c.tier = ConflictTier::Tier4OsReserved;
            addConflict(std::move(c));
        }
    }

    return result;
}

} // namespace SdsInput
