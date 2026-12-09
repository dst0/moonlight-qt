#pragma once

#include "settings/streamingpreferences.h"
#include "streaming/input/shortcutcapture.h"
#include "streaming/input/shortcutconflicts.h"

#include <QObject>
#include <QSet>
#include <QString>
#include <QTimer>
#include <QVariantList>
#include <QVector>

class ShortcutConflictsController : public QObject
{
    Q_OBJECT

    Q_PROPERTY(int activeFixableCount READ activeFixableCount NOTIFY conflictsChanged)
    Q_PROPERTY(QVariantList conflictsModel READ conflictsModel NOTIFY conflictsChanged)
    Q_PROPERTY(bool accessibilityGranted READ accessibilityGranted NOTIFY conflictsChanged)
    Q_PROPERTY(bool isAdHocSigned READ isAdHocSigned NOTIFY conflictsChanged)
    Q_PROPERTY(bool secureEventInputActive READ secureEventInputActive NOTIFY conflictsChanged)
    Q_PROPERTY(QString clientOs READ clientOs CONSTANT)
    Q_PROPERTY(QString hostOs READ hostOs NOTIFY conflictsChanged)
    Q_PROPERTY(QString hostFingerprint READ hostFingerprint NOTIFY conflictsChanged)
    Q_PROPERTY(int effectiveMode READ effectiveMode NOTIFY conflictsChanged)
    Q_PROPERTY(bool macMenuSuppression READ macMenuSuppression NOTIFY conflictsChanged)
    Q_PROPERTY(bool macCaptureCmdTab READ macCaptureCmdTab NOTIFY conflictsChanged)
    Q_PROPERTY(bool macCaptureCmdSpace READ macCaptureCmdSpace NOTIFY conflictsChanged)
    Q_PROPERTY(bool captureSysKeysEnabled READ captureSysKeysEnabled NOTIFY conflictsChanged)

public:
    explicit ShortcutConflictsController(QObject* parent = nullptr);
    ~ShortcutConflictsController() override;

    static ShortcutConflictsController* instanceIfCreated();

    static QVector<SdsInput::TapInterceptRule> buildActiveMacTapRules(
        const StreamingPreferences* prefs,
        SdsInput::OsKind hostOs,
        const QString& hostFingerprint);

    int activeFixableCount() const { return m_ActiveFixableCount; }
    QVariantList conflictsModel() const { return m_ConflictsModel; }
    bool accessibilityGranted() const { return m_Snapshot.macAccessibilityGranted; }
    bool isAdHocSigned() const { return m_Snapshot.macAdHocSigned; }
    bool secureEventInputActive() const { return m_Snapshot.macSecureEventInput; }
    QString clientOs() const { return SdsInput::osToString(SdsInput::localClientOs()); }
    QString hostOs() const { return m_HostOs; }
    QString hostFingerprint() const { return m_HostFingerprint; }
    int effectiveMode() const { return static_cast<int>(m_EffectiveMode); }
    bool macMenuSuppression() const;
    bool macCaptureCmdTab() const;
    bool macCaptureCmdSpace() const;
    bool captureSysKeysEnabled() const;

    Q_INVOKABLE void refresh(const QString& detectedHostOs = QString(),
                           const QString& hostFingerprint = QString());
    Q_INVOKABLE bool hasUnsnoozedLaunchConflicts(const QString& detectedHostOs,
                                                 const QString& hostFingerprint);
    Q_INVOKABLE bool applyFix(const QString& fixActionId);
    Q_INVOKABLE void setConflictIgnored(const QString& conflictId,
                                        const QString& snoozeFingerprint,
                                        bool ignored);
    Q_INVOKABLE void setMacCaptureCmdTab(bool enabled);
    Q_INVOKABLE void setMacCaptureCmdSpace(bool enabled);
    Q_INVOKABLE void startLivePolling();
    Q_INVOKABLE void stopLivePolling();

    void recordRuntimeConflict(const QString& conflictId);

signals:
    void conflictsChanged();

private:
    void reevaluate();

    QTimer m_PollTimer;
    SdsInput::PlatformShortcutSnapshot m_Snapshot;
    QVariantList m_ConflictsModel;
    int m_ActiveFixableCount = 0;
    QString m_DetectedHostOs = QStringLiteral("unknown");
    QString m_HostOs = QStringLiteral("unknown");
    QString m_HostFingerprint;
    StreamingPreferences::ShortcutTranslationMode m_EffectiveMode = StreamingPreferences::STM_AUTO;
    QSet<QString> m_RuntimeObservedIds;
};
