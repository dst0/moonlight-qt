#include "ConnectionFrameStats.h"
#include "tests.h"

#include <QtTest>

class TestConnectionFrameStats : public QObject
{
    Q_OBJECT

private slots:
    void locallyDroppedCompleteFramesAreNotCountedAsNetworkLoss()
    {
        CONNECTION_FRAME_STATS stats;
        connectionFrameStatsReset(&stats);
        stats.expectedFrameCount = 60;

        for (int frame = 0; frame < 60; frame++) {
            connectionFrameStatsRecordReceivedFrame(&stats);
        }

        QCOMPARE(connectionFrameStatsLossPercent(&stats), 0);
    }

    void missingFramesRemainVisibleAsConnectionLoss()
    {
        CONNECTION_FRAME_STATS stats;
        connectionFrameStatsReset(&stats);
        stats.expectedFrameCount = 100;

        for (int frame = 0; frame < 80; frame++) {
            connectionFrameStatsRecordReceivedFrame(&stats);
        }

        QCOMPARE(connectionFrameStatsLossPercent(&stats), 20);
    }

    void receivedFramesCannotProduceNegativeLoss()
    {
        CONNECTION_FRAME_STATS stats;
        connectionFrameStatsReset(&stats);
        stats.expectedFrameCount = 59;

        for (int frame = 0; frame < 60; frame++) {
            connectionFrameStatsRecordReceivedFrame(&stats);
        }

        QCOMPARE(connectionFrameStatsLossPercent(&stats), 0);
    }
};

int runConnectionFrameStatsTests(int argc, char** argv)
{
    TestConnectionFrameStats test;
    return QTest::qExec(&test, argc, argv);
}

#include "test_connectionframestats.moc"
