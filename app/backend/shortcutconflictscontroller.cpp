#include "shortcutconflictscontroller.h"
#include "streaming/input/shortcutprobe.h"

namespace {
ShortcutConflictsController* s_ControllerInstance = nullptr;

bool isValidConflictIdToken(const QString& id)
{
    if (id.isEmpty() || id.size() > 64) {
        return false;
    }
    for (const QChar ch : id) {
        const ushort u = ch.unicode();
        if (!((u >= 'a' && u <= 'z') || (u >= '0' && u <= '9') ||
              u == '.' || u == '_' || u == '-')) {
            return false;
        }
    }
    return true;
}

SdsInput::ShortcutCaptureConfig buildCaptureConfig(const StreamingPreferences* prefs)
{
    SdsInput::ShortcutCaptureConfig cfg;
    if (!prefs) {
        return cfg;
    }
    cfg.captureSysKeysMode = prefs->captureSysKeysMode;
    cfg.absoluteMouseMode = prefs->absoluteMouseMode;
    cfg.windowFullscreen = (prefs->windowMode == StreamingPreferences::WM_FULLSCREEN ||
                            prefs->windowMode == StreamingPreferences::WM_FULLSCREEN_DESKTOP);
    cfg.macMenuSuppression = prefs->macMenuShortcutSuppression;
    cfg.macCaptureCmdTab = prefs->macCaptureCmdTab;
    cfg.macCaptureCmdSpace = prefs->macCaptureCmdSpace;
    return cfg;
}
} // namespace

ShortcutConflictsController::ShortcutConflictsController(QObject* parent)
    : QObject(parent)
{
    if (s_ControllerInstance == nullptr) {
        s_ControllerInstance = this;
    }

    m_PollTimer.setInterval(500);
    connect(&m_PollTimer, &QTimer::timeout, this, [this]() {
        m_Snapshot = SdsInput::probePlatformShortcuts();
        reevaluate();
    });

    auto* prefs = StreamingPreferences::get();
    if (prefs) {
        connect(prefs, &StreamingPreferences::shortcutTranslationModeChanged, this, [this]() { reevaluate(); });
        connect(prefs, &StreamingPreferences::hostShortcutTranslationOverridesChanged, this, [this]() { reevaluate(); });
        connect(prefs, &StreamingPreferences::hostOsOverridesChanged, this, [this]() { reevaluate(); });
        connect(prefs, &StreamingPreferences::captureSysKeysModeChanged, this, [this]() { reevaluate(); });
        connect(prefs, &StreamingPreferences::macMenuShortcutSuppressionChanged, this, [this]() { reevaluate(); });
        connect(prefs, &StreamingPreferences::macCaptureCmdTabChanged, this, [this]() { reevaluate(); });
        connect(prefs, &StreamingPreferences::macCaptureCmdSpaceChanged, this, [this]() { reevaluate(); });
        connect(prefs, &StreamingPreferences::ignoredShortcutConflictsChanged, this, [this]() { reevaluate(); });
    }

    m_Snapshot = SdsInput::probePlatformShortcuts();
    reevaluate();
}

ShortcutConflictsController::~ShortcutConflictsController()
{
    if (s_ControllerInstance == this) {
        s_ControllerInstance = nullptr;
    }
}

ShortcutConflictsController* ShortcutConflictsController::instanceIfCreated()
{
    return s_ControllerInstance;
}

QVector<SdsInput::TapInterceptRule> ShortcutConflictsController::buildActiveMacTapRules(
    const StreamingPreferences* prefs,
    SdsInput::OsKind hostOs,
    const QString& hostFingerprint)
{
    QVector<SdsInput::TapInterceptRule> rules;
    if (SdsInput::localClientOs() != SdsInput::OsKind::MacOS || !prefs) {
        return rules;
    }

    const auto mode = prefs->effectiveShortcutTranslationMode(hostFingerprint);
    if (mode == StreamingPreferences::STM_OFF) {
        return rules;
    }

    const SdsInput::PlatformShortcutSnapshot snap = SdsInput::probePlatformShortcuts();
    const SdsInput::ShortcutCaptureConfig cfg = buildCaptureConfig(prefs);
    const SdsInput::ConflictEvaluationResult eval = SdsInput::evaluateShortcutConflicts(
                SdsInput::OsKind::MacOS,
                hostOs,
                mode,
                cfg,
                snap,
                prefs->ignoredShortcutConflicts,
                {});

    for (const SdsInput::ShortcutConflict& c : eval.conflicts) {
        if (c.macKeyCode < 0 || c.macCarbonModifiers == 0 || c.ignored) {
            continue;
        }
        if (c.optInCapture && !c.enabledByUser) {
            continue;
        }
        rules.append({c.macKeyCode, c.macCarbonModifiers});
        if (c.id == QLatin1String("macos.app_switcher")) {
            // Also intercept Cmd+Shift+Tab reverse switcher when user opted into Cmd+Tab
            rules.append({c.macKeyCode, c.macCarbonModifiers | SdsInput::kCarbonShiftKeyMask});
        }
    }
    return rules;
}

bool ShortcutConflictsController::macMenuSuppression() const
{
    return StreamingPreferences::get()->macMenuShortcutSuppression;
}

bool ShortcutConflictsController::macCaptureCmdTab() const
{
    return StreamingPreferences::get()->macCaptureCmdTab;
}

bool ShortcutConflictsController::macCaptureCmdSpace() const
{
    return StreamingPreferences::get()->macCaptureCmdSpace;
}

bool ShortcutConflictsController::captureSysKeysEnabled() const
{
    return StreamingPreferences::get()->captureSysKeysMode != StreamingPreferences::CSK_OFF;
}

void ShortcutConflictsController::refresh(const QString& detectedHostOs, const QString& hostFingerprint)
{
    if (!detectedHostOs.isEmpty() || !hostFingerprint.isEmpty()) {
        m_DetectedHostOs = detectedHostOs.trimmed().toLower();
        m_HostFingerprint = hostFingerprint.trimmed();
    }
    m_Snapshot = SdsInput::probePlatformShortcuts();
    reevaluate();
}

bool ShortcutConflictsController::hasUnsnoozedLaunchConflicts(const QString& detectedHostOs,
                                                              const QString& hostFingerprint)
{
    m_DetectedHostOs = detectedHostOs.trimmed().toLower();
    m_HostFingerprint = hostFingerprint.trimmed();
    m_Snapshot = SdsInput::probePlatformShortcuts();
    reevaluate();

    auto* prefs = StreamingPreferences::get();
    const SdsInput::ShortcutCaptureConfig cfg = buildCaptureConfig(prefs);
    const SdsInput::ConflictEvaluationResult eval = SdsInput::evaluateShortcutConflicts(
                SdsInput::localClientOs(),
                SdsInput::osFromString(m_HostOs),
                m_EffectiveMode,
                cfg,
                m_Snapshot,
                prefs->ignoredShortcutConflicts,
                m_RuntimeObservedIds);
    return eval.hasUnsnoozedLaunchConflicts;
}

bool ShortcutConflictsController::applyFix(const QString& fixActionId)
{
    auto* prefs = StreamingPreferences::get();
    if (fixActionId == QLatin1String("enable_capture_syskeys_always")) {
        prefs->captureSysKeysMode = StreamingPreferences::CSK_ALWAYS;
        prefs->save();
        emit prefs->captureSysKeysModeChanged();
        refresh();
        return true;
    }
    if (fixActionId == QLatin1String("enable_mac_menu_suppression")) {
        prefs->macMenuShortcutSuppression = true;
        prefs->save();
        emit prefs->macMenuShortcutSuppressionChanged();
        refresh();
        return true;
    }
    if (fixActionId == QLatin1String("request_mac_accessibility")) {
        const bool ok = SdsInput::requestMacAccessibilityPermission();
        refresh();
        return ok;
    }
    if (fixActionId == QLatin1String("open_mac_keyboard_settings")) {
        return SdsInput::openMacKeyboardShortcutsSettings();
    }
    if (fixActionId == QLatin1String("open_win_keyboard_settings")) {
        return SdsInput::openWindowsKeyboardSettings();
    }
    return false;
}

void ShortcutConflictsController::setConflictIgnored(const QString& conflictId,
                                                     const QString& snoozeFingerprint,
                                                     bool ignored)
{
    auto* prefs = StreamingPreferences::get();
    prefs->setShortcutConflictIgnored(conflictId, snoozeFingerprint, ignored);
    prefs->save();
    reevaluate();
}

void ShortcutConflictsController::setMacCaptureCmdTab(bool enabled)
{
    auto* prefs = StreamingPreferences::get();
    if (prefs->macCaptureCmdTab != enabled) {
        prefs->macCaptureCmdTab = enabled;
        prefs->save();
        emit prefs->macCaptureCmdTabChanged();
        reevaluate();
    }
}

void ShortcutConflictsController::setMacCaptureCmdSpace(bool enabled)
{
    auto* prefs = StreamingPreferences::get();
    if (prefs->macCaptureCmdSpace != enabled) {
        prefs->macCaptureCmdSpace = enabled;
        prefs->save();
        emit prefs->macCaptureCmdSpaceChanged();
        reevaluate();
    }
}

void ShortcutConflictsController::startLivePolling()
{
    if (!m_PollTimer.isActive()) {
        m_PollTimer.start();
    }
}

void ShortcutConflictsController::stopLivePolling()
{
    if (m_PollTimer.isActive()) {
        m_PollTimer.stop();
    }
}

void ShortcutConflictsController::recordRuntimeConflict(const QString& conflictId)
{
    const QString clean = conflictId.trimmed().toLower();
    if (!isValidConflictIdToken(clean)) {
        return;
    }
    if (!m_RuntimeObservedIds.contains(clean)) {
        m_RuntimeObservedIds.insert(clean);
        reevaluate();
    }
}

void ShortcutConflictsController::reevaluate()
{
    auto* prefs = StreamingPreferences::get();
    m_EffectiveMode = prefs->effectiveShortcutTranslationMode(m_HostFingerprint);
    m_HostOs = prefs->effectiveHostOs(m_HostFingerprint, m_DetectedHostOs);

    const SdsInput::ShortcutCaptureConfig cfg = buildCaptureConfig(prefs);
    const SdsInput::ConflictEvaluationResult eval = SdsInput::evaluateShortcutConflicts(
                SdsInput::localClientOs(),
                SdsInput::osFromString(m_HostOs),
                m_EffectiveMode,
                cfg,
                m_Snapshot,
                prefs->ignoredShortcutConflicts,
                m_RuntimeObservedIds);

    QVariantList nextModel;
    nextModel.reserve(eval.conflicts.size());
    for (const SdsInput::ShortcutConflict& c : eval.conflicts) {
        nextModel.append(c.toVariantMap());
    }

    m_ConflictsModel = std::move(nextModel);
    m_ActiveFixableCount = eval.activeFixableCount;
    emit conflictsChanged();
}
