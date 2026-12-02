#include "backend/streamsessionmanager.h"
#include "tests.h"

#include <QCoreApplication>
#include <QFile>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTest>

class TestStreamSessionManager : public QObject
{
    Q_OBJECT

private slots:
    void launchesMultipleStreamsAndStopsIndependently()
    {
        StreamSessionManager manager;
#ifdef Q_OS_WIN
        QTemporaryDir readyDir;
        QVERIFY(readyDir.isValid());
        const QString readyPath = readyDir.path();
        const QString winScript = QStringLiteral(
            "Add-Type -AssemblyName System.Windows.Forms; "
            "$f = New-Object System.Windows.Forms.Form; "
            "$f.ShowInTaskbar = $false; "
            "$f.WindowState = 'Minimized'; "
            "$f.add_Shown({ [System.IO.File]::WriteAllText((Join-Path '%1' ($args[2] + '.ready')), 'ok') }); "
            "[System.Windows.Forms.Application]::Run($f) #").arg(readyPath);
        manager.setExecutableOverrideForTest(QStringLiteral("powershell.exe"),
                                             {QStringLiteral("-NoProfile"), QStringLiteral("-NonInteractive"), QStringLiteral("-WindowStyle"), QStringLiteral("Hidden"),
                                              QStringLiteral("-Command"), winScript});
#else
        manager.setExecutableOverrideForTest(QStringLiteral("/bin/sh"),
                                             {QStringLiteral("-c"), QStringLiteral("exec sleep 30")});
#endif

        QSignalSpy activeSpy(&manager, &StreamSessionManager::activeStreamsChanged);
        QSignalSpy duplicateSpy(&manager, &StreamSessionManager::streamAlreadyRunning);
        QSignalSpy failedSpy(&manager, &StreamSessionManager::streamLaunchFailed);

        // Missing inputs fail cleanly
        QVERIFY(!manager.launchStream(QString(), QStringLiteral("PC-A"), QStringLiteral("Desktop")));
        QCOMPARE(failedSpy.count(), 1);
        QCOMPARE(manager.activeStreamCount(), 0);

        // Launch two simultaneous streams for two different hosts
        QVERIFY(manager.launchStream(QStringLiteral("uuid-pc-1"), QStringLiteral("Workstation 1"), QStringLiteral("Desktop")));
        QVERIFY(manager.launchStream(QStringLiteral("uuid-pc-2"), QStringLiteral("Workstation 2"), QStringLiteral("Desktop")));
        QCOMPARE(manager.activeStreamCount(), 2);
        QVERIFY(manager.isComputerStreaming(QStringLiteral("uuid-pc-1")));
        QVERIFY(manager.isComputerStreaming(QStringLiteral("uuid-pc-2")));
        QCOMPARE(activeSpy.count(), 2);

        // Duplicate launch for an already-streaming host is rejected
        QVERIFY(!manager.launchStream(QStringLiteral("uuid-pc-1"), QStringLiteral("Workstation 1"), QStringLiteral("Desktop")));
        QCOMPARE(duplicateSpy.count(), 1);
        QCOMPARE(manager.activeStreamCount(), 2);

#ifdef Q_OS_WIN
        // Wait until both WinForms message loops have created an HWND that responds to WM_CLOSE.
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(readyPath + QStringLiteral("/uuid-pc-1.ready")), 10000);
        QTRY_VERIFY_WITH_TIMEOUT(QFile::exists(readyPath + QStringLiteral("/uuid-pc-2.ready")), 10000);
#endif

        // Stop only the first stream; the second keeps running
        QVERIFY(manager.stopStream(QStringLiteral("uuid-pc-1")));
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 1, 5000);
        QVERIFY(!manager.isComputerStreaming(QStringLiteral("uuid-pc-1")));
        QVERIFY(manager.isComputerStreaming(QStringLiteral("uuid-pc-2")));

        // User-initiated stop must not report a launch failure
        QCOMPARE(failedSpy.count(), 1);

        // Stop all remaining streams cleanly
        manager.stopAllStreams();
        QTRY_COMPARE_WITH_TIMEOUT(manager.activeStreamCount(), 0, 5000);
        QVERIFY(!manager.isComputerStreaming(QStringLiteral("uuid-pc-2")));
        QCOMPARE(failedSpy.count(), 1);
    }
};

int runStreamSessionManagerTests(int argc, char** argv)
{
    TestStreamSessionManager test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_streamsessionmanager.moc"
