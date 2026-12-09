#include "streaming/input/shortcutconflicts.h"
#include "tests.h"

#include <QTest>

using namespace SdsInput;

namespace {

const ShortcutConflict* findConflict(const QList<ShortcutConflict>& list, const QString& id)
{
    for (const ShortcutConflict& c : list) {
        if (c.id == id) {
            return &c;
        }
    }
    return nullptr;
}

} // namespace

class TestShortcutConflicts : public QObject
{
    Q_OBJECT

private slots:
    void macDefaultKeepsCmdTabAndCmdSpaceLocal()
    {
        ShortcutCaptureConfig cfg;
        cfg.macMenuSuppression = true;
        cfg.macCaptureCmdTab = false;
        cfg.macCaptureCmdSpace = false;

        PlatformShortcutSnapshot snap;
        snap.clientOs = OsKind::MacOS;
        snap.macAccessibilityGranted = false;
        snap.macMainMenuHasQuitOrHide = true;

        const ConflictEvaluationResult res = evaluateShortcutConflicts(
                    OsKind::MacOS,
                    OsKind::Linux,
                    StreamingPreferences::STM_AUTO,
                    cfg,
                    snap,
                    QVariantMap(),
                    QSet<QString>());

        const ShortcutConflict* cmdTab = findConflict(res.conflicts, QStringLiteral("macos.app_switcher"));
        const ShortcutConflict* spotlight = findConflict(res.conflicts, QStringLiteral("macos.spotlight"));
        QVERIFY(cmdTab != nullptr);
        QVERIFY(spotlight != nullptr);
        QVERIFY(cmdTab->optInCapture);
        QVERIFY(!cmdTab->enabledByUser);
        QVERIFY(!cmdTab->blocksStreamLaunch);
        QVERIFY(spotlight->optInCapture);
        QVERIFY(!spotlight->enabledByUser);
        QVERIFY(!spotlight->blocksStreamLaunch);

        const ShortcutConflict* menu = findConflict(res.conflicts, QStringLiteral("macos.app_menu_quit_hide"));
        QVERIFY(menu != nullptr);
        QVERIFY(menu->resolved);
        QVERIFY(!menu->blocksStreamLaunch);
        QCOMPARE(res.activeFixableCount, 0);
        QVERIFY(!res.hasUnsnoozedLaunchConflicts);
    }

    void macOptInCmdTabAndDynamicSymbolicHotkeys()
    {
        ShortcutCaptureConfig cfg;
        cfg.macMenuSuppression = false;
        cfg.macCaptureCmdTab = true;
        cfg.macCaptureCmdSpace = false;

        PlatformShortcutSnapshot snap;
        snap.clientOs = OsKind::MacOS;
        snap.macAccessibilityGranted = false;
        snap.macMainMenuHasQuitOrHide = true;
        snap.macSymbolicHotkeys = {
            {79, 0x7B, kCarbonControlKeyMask, true, QString()},
            {61, 0x30, kCarbonControlKeyMask, true, QString()}, // Ctrl+Tab custom Input Source
        };

        const ConflictEvaluationResult res = evaluateShortcutConflicts(
                    OsKind::MacOS,
                    OsKind::Linux,
                    StreamingPreferences::STM_AUTO,
                    cfg,
                    snap,
                    QVariantMap(),
                    QSet<QString>{QStringLiteral("macos.sym_61")});

        // Menu suppression disabled (1) + Cmd+Tab opted-in without Accessibility (1) + 2 symbolic hotkeys (2) = 4
        QCOMPARE(res.activeFixableCount, 4);
        QVERIFY(res.hasUnsnoozedLaunchConflicts);

        const ShortcutConflict* sym61 = findConflict(res.conflicts, QStringLiteral("macos.sym_61"));
        QVERIFY(sym61 != nullptr);
        QCOMPARE(sym61->chordDisplay, QStringLiteral("Ctrl+Tab"));
        QVERIFY(sym61->runtimeObserved);
        QVERIFY(!sym61->resolved);

        // Snoozing with matching fingerprint silences sym_61, while changing the key invalidates the snooze!
        QVariantMap ignored;
        ignored.insert(QStringLiteral("macos.sym_61"), sym61->snoozeFingerprint);

        const ConflictEvaluationResult snoozedRes = evaluateShortcutConflicts(
                    OsKind::MacOS,
                    OsKind::Linux,
                    StreamingPreferences::STM_AUTO,
                    cfg,
                    snap,
                    ignored,
                    QSet<QString>());
        const ShortcutConflict* snoozed61 = findConflict(snoozedRes.conflicts, QStringLiteral("macos.sym_61"));
        QVERIFY(snoozed61 != nullptr);
        QVERIFY(snoozed61->ignored);
        QVERIFY(!snoozed61->blocksStreamLaunch);

        snap.macSymbolicHotkeys[1].carbonKeyCode = 0x31; // User changed OS binding to Ctrl+Space
        const ConflictEvaluationResult reboundRes = evaluateShortcutConflicts(
                    OsKind::MacOS,
                    OsKind::Linux,
                    StreamingPreferences::STM_AUTO,
                    cfg,
                    snap,
                    ignored,
                    QSet<QString>());
        const ShortcutConflict* rebound61 = findConflict(reboundRes.conflicts, QStringLiteral("macos.sym_61"));
        QVERIFY(rebound61 != nullptr);
        QVERIFY(!rebound61->ignored);
        QVERIFY(rebound61->blocksStreamLaunch);

        // Granting Accessibility resolves Tier 2 items cleanly (unless Secure Input is active)
        snap.macAccessibilityGranted = true;
        cfg.macMenuSuppression = true;
        const ConflictEvaluationResult trustedRes = evaluateShortcutConflicts(
                    OsKind::MacOS,
                    OsKind::Linux,
                    StreamingPreferences::STM_AUTO,
                    cfg,
                    snap,
                    QVariantMap(),
                    QSet<QString>());
        QCOMPARE(trustedRes.activeFixableCount, 0);
        QVERIFY(!trustedRes.hasUnsnoozedLaunchConflicts);

        snap.macSecureEventInput = true;
        const ConflictEvaluationResult secureBlockedRes = evaluateShortcutConflicts(
                    OsKind::MacOS,
                    OsKind::Linux,
                    StreamingPreferences::STM_AUTO,
                    cfg,
                    snap,
                    QVariantMap(),
                    QSet<QString>());
        QVERIFY(secureBlockedRes.hasUnsnoozedLaunchConflicts);
    }

    void windowsAndLinuxSnapshots()
    {
        ShortcutCaptureConfig cfg;
        cfg.captureSysKeysMode = StreamingPreferences::CSK_OFF;

        PlatformShortcutSnapshot winSnap;
        winSnap.clientOs = OsKind::Windows;
        winSnap.winStickyKeysPrompt = true;
        winSnap.winPrintScreenSnipping = true;

        const ConflictEvaluationResult winRes = evaluateShortcutConflicts(
                    OsKind::Windows,
                    OsKind::MacOS,
                    StreamingPreferences::STM_AUTO,
                    cfg,
                    winSnap,
                    QVariantMap(),
                    QSet<QString>());
        QVERIFY(findConflict(winRes.conflicts, QStringLiteral("win.capture_syskeys")) != nullptr);
        QVERIFY(findConflict(winRes.conflicts, QStringLiteral("win.sticky_keys")) != nullptr);
        QVERIFY(findConflict(winRes.conflicts, QStringLiteral("win.print_screen")) != nullptr);
        QVERIFY(findConflict(winRes.conflicts, QStringLiteral("win.tier4_reserved")) != nullptr);
        QVERIFY(!findConflict(winRes.conflicts, QStringLiteral("win.tier4_reserved"))->blocksStreamLaunch);
        QVERIFY(winRes.hasUnsnoozedLaunchConflicts);

        PlatformShortcutSnapshot linuxSnap;
        linuxSnap.clientOs = OsKind::Linux;
        linuxSnap.linuxWayland = true;
        linuxSnap.linuxXWayland = true;
        const ConflictEvaluationResult linuxRes = evaluateShortcutConflicts(
                    OsKind::Linux,
                    OsKind::MacOS,
                    StreamingPreferences::STM_AUTO,
                    cfg,
                    linuxSnap,
                    QVariantMap(),
                    QSet<QString>());
        QVERIFY(findConflict(linuxRes.conflicts, QStringLiteral("linux.capture_syskeys")) != nullptr);
        QVERIFY(findConflict(linuxRes.conflicts, QStringLiteral("linux.xwayland")) != nullptr);
    }
};

int runShortcutConflictsTests(int argc, char** argv)
{
    TestShortcutConflicts test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_shortcutconflicts.moc"
