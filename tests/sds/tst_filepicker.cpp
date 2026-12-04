// The "send files" picker gate behind Session::sendFilesToHost() (Sds::FilePickerGate).

#include "streaming/sds/sdsfilepicker.h"

#include <QTest>

using namespace Sds;

class TestFilePicker : public QObject
{
    Q_OBJECT

private slots:
    void selectionNeedsAnOpenPicker();
    void oneSelectionPerOpening();
    void onlyLocalFilesAreAccepted();
};

void TestFilePicker::selectionNeedsAnOpenPicker()
{
    FilePickerGate gate;
    const QList<QUrl> picked {QUrl::fromLocalFile(QStringLiteral("/tmp/a.txt"))};
    // QML (or anything else) calling sendFilesToHost() without a picker sends nothing
    QVERIFY(!gate.isOpen());
    QVERIFY(gate.takeSelection(picked).isEmpty());

    QVERIFY(gate.open());
    QVERIFY(gate.isOpen());
    QVERIFY(!gate.open()); // a second picker cannot be opened on top
    gate.close();
    QVERIFY(!gate.isOpen());
    // Cancelled or finished picker: nothing more goes through
    QVERIFY(gate.takeSelection(picked).isEmpty());
}

void TestFilePicker::oneSelectionPerOpening()
{
    FilePickerGate gate;
    QVERIFY(gate.open());
    const QList<QUrl> picked {QUrl::fromLocalFile(QStringLiteral("/tmp/a.txt")),
                              QUrl::fromLocalFile(QStringLiteral("/tmp/b c.bin"))};
    QCOMPARE(gate.takeSelection(picked), (QStringList{QStringLiteral("/tmp/a.txt"), QStringLiteral("/tmp/b c.bin")}));
    // The same opening cannot send again
    QVERIFY(gate.takeSelection(picked).isEmpty());
    QVERIFY(gate.isOpen());
    gate.close();

    // A new opening allows one new selection
    QVERIFY(gate.open());
    QCOMPARE(gate.takeSelection({QUrl::fromLocalFile(QStringLiteral("/tmp/c"))}), QStringList{QStringLiteral("/tmp/c")});
}

void TestFilePicker::onlyLocalFilesAreAccepted()
{
    FilePickerGate gate;
    QVERIFY(gate.open());
    QVERIFY(gate.takeSelection({}).isEmpty());
    const QList<QList<QUrl>> refused {
        {QUrl(QStringLiteral("https://example.invalid/a.txt"))},
        {QUrl::fromLocalFile(QStringLiteral("/tmp/a.txt")), QUrl(QStringLiteral("smb://host/share/b"))},
        {QUrl(QStringLiteral("qrc:/gui/main.qml"))},
        {QUrl()},
    };
    for (const QList<QUrl>& urls : refused) {
        QVERIFY(gate.takeSelection(urls).isEmpty());
    }
    // A refused selection does not use up the opening
    QCOMPARE(gate.takeSelection({QUrl::fromLocalFile(QStringLiteral("/tmp/ok"))}), QStringList{QStringLiteral("/tmp/ok")});
}

int runFilePickerTests(int argc, char** argv)
{
    TestFilePicker t;
    return QTest::qExec(&t, argc, argv);
}

#include "tst_filepicker.moc"
