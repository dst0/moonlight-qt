#include "streaming/sds/fileclipboard.h"
#include "streaming/sds/clipboard_platform.h"
#include "testutil.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTest>
#include <QUuid>

#include <thread>

#ifdef Q_OS_UNIX
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <io.h>
#endif
#ifdef Q_OS_DARWIN
#include <sys/xattr.h>
QStringList sdsTestPasteboardTypes(const QString& pasteboardName);
QStringList sdsTestPasteboardFiles(const QString& name);
bool sdsTestWriteFileUrls(const QString& name, const QStringList& paths);
bool sdsTestWritePng(const QString& name, const QByteArray& png);
QByteArray sdsTestReadPng(const QString& name);
#endif

using namespace Sds;

class TestFileClipboard : public QObject {
    Q_OBJECT
private slots:
    void codecRoundTrip();
    void codecRejects_data();
    void codecRejects();
    void sourceSnapshot();
#ifdef Q_OS_WIN
    void windowsRejectsUnsafePaths();
    void windowsRejectsLinksAndHardLinks();
    void windowsSourceHandleBlocksMutation();
#endif
    void nativeFileUrls();
    void tmpCanonicalParentAndLazyProvider();
    void lazyImagePublishesOnlyValidatedMemoryPng();
    void retiredStageCleansUpLateCreatedFiles();
    void sweepPreservesLivePidAndSameProcessStages();
    void lazyProviderDeallocatesWithoutLeak();
};

void TestFileClipboard::codecRoundTrip()
{
    QList<ClipboardFile> files{{QStringLiteral("empty.txt"), {}}, {QString::fromUtf8("report-é.txt"), QByteArray("a\0b", 3)}};
    auto json = encodeFileClipboard(files);
    QVERIFY(!json.isEmpty());
    QList<ClipboardFile> decoded;
    QVERIFY(decodeFileClipboard(json, &decoded));
    QCOMPARE(decoded.size(), 2);
    QCOMPARE(decoded[0].name, files[0].name);
    QCOMPARE(decoded[0].data, QByteArray());
    QCOMPARE(decoded[1].name, files[1].name);
    QCOMPARE(decoded[1].data, files[1].data);
    files = {{QStringLiteral("limit.bin"), QByteArray(kFileClipboardBytesMax, 'x')}};
    QVERIFY(!encodeFileClipboard(files).isEmpty());
    files[0].data.append('x');
    QVERIFY(encodeFileClipboard(files).isEmpty());
    files.clear();
    for (int i = 0; i < kFileClipboardCountMax; ++i) files.append({QString::number(i), {}});
    QVERIFY(!encodeFileClipboard(files).isEmpty());
    files.append({QStringLiteral("extra"), {}});
    QVERIFY(encodeFileClipboard(files).isEmpty());
}

void TestFileClipboard::codecRejects_data()
{
    QTest::addColumn<QByteArray>("json");
    const QList<QPair<const char*, QByteArray>> cases{
        {"root-array", "[]"}, {"empty", "{\"files\":[]}"},
        {"unknown-root", "{\"files\":[{\"name\":\"a\",\"data\":\"\"}],\"path\":\"/tmp\"}"},
        {"unknown-entry", "{\"files\":[{\"name\":\"a\",\"data\":\"\",\"path\":\"/tmp\"}]}"},
        {"traversal", "{\"files\":[{\"name\":\"../a\",\"data\":\"\"}]}"},
        {"backslash", "{\"files\":[{\"name\":\"a\\\\b\",\"data\":\"\"}]}"},
        {"hidden", "{\"files\":[{\"name\":\".secret\",\"data\":\"\"}]}"},
        {"case-alias", "{\"files\":[{\"name\":\"a\",\"data\":\"\"},{\"name\":\"A\",\"data\":\"\"}]}"},
        {"duplicate-root", "{\"files\":[],\"files\":[{\"name\":\"a\",\"data\":\"\"}]}"},
        {"escaped-duplicate", "{\"files\":[{\"name\":\"a\",\"na\\u006de\":\"b\",\"data\":\"\"}]}"},
        {"invalid-base64", "{\"files\":[{\"name\":\"a\",\"data\":\"!!!!\"}]}"},
        {"unpadded", "{\"files\":[{\"name\":\"a\",\"data\":\"YQ\"}]}"},
        {"pad-bits", "{\"files\":[{\"name\":\"a\",\"data\":\"YR==\"}]}"},
        {"whitespace-base64", "{\"files\":[{\"name\":\"a\",\"data\":\"YQ==\\n\"}]}"},
        {"surrogate", "{\"files\":[{\"name\":\"\\ud800\",\"data\":\"\"}]}"},
        {"nul", "{\"files\":[{\"name\":\"a\\u0000b\",\"data\":\"\"}]}"},
        {"depth-object", "{\"files\":[{\"name\":\"a\",\"data\":\"\",\"x\":{\"y\":1}}]}"},
        {"depth-array", "{\"files\":[{\"name\":[\"a\"],\"data\":\"\"}]}"},
        {"overlong-key", QByteArray("{\"files\":[{\"") + QByteArray(65, 'k') + "\":\"\",\"name\":\"a\",\"data\":\"\"}]}" },
        {"too-many-keys", []() {
            QByteArray items;
            for (int i = 0; i < 16; ++i) {
                if (i > 0) items += ',';
                items += "{\"name\":\"f" + QByteArray::number(i) + "\",\"data\":\"\"}";
            }
            return QByteArray("{\"files\":[") + items + "],\"k1\":1,\"k2\":2}";
        }()},
        {"wire-limit", QByteArray(kFileClipboardWireMax + 1, ' ')},
    };
    for (const auto& item : cases) QTest::newRow(item.first) << item.second;
}

void TestFileClipboard::codecRejects()
{
    QFETCH(QByteArray, json);
    QList<ClipboardFile> files{{QStringLiteral("previous"), "private"}};
    QVERIFY(!decodeFileClipboard(json, &files));
    QVERIFY(files.isEmpty());
}

void TestFileClipboard::sourceSnapshot()
{
#ifdef Q_OS_UNIX
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    // /var is a system symlink on macOS. Use its canonical directory so the
    // positive fixture genuinely satisfies the all-components no-follow rule.
    const auto root = QFileInfo(temp.path()).canonicalFilePath();
    const auto path = root + QStringLiteral("/synthetic.txt");
    QFile f(path);
    QVERIFY(f.open(QIODevice::WriteOnly));
    QCOMPARE(f.write("fixture"), qint64(7));
    f.close();
    QString error;
    auto json = snapshotClipboardFiles({path}, &error);
    QVERIFY2(!json.isEmpty(), qPrintable(error));
    QVERIFY(error.isEmpty());
    QVERIFY(!json.contains(root.toUtf8()));
    QList<ClipboardFile> decoded;
    QVERIFY(decodeFileClipboard(json, &decoded));
    QCOMPARE(decoded[0].data, QByteArray("fixture"));
    const auto link = root + QStringLiteral("/alias.txt");
    QVERIFY(::symlink(QFile::encodeName(path).constData(), QFile::encodeName(link).constData()) == 0);
    QVERIFY(snapshotClipboardFiles({link}, &error).isEmpty());
    QVERIFY(snapshotClipboardFiles({path, link}, &error).isEmpty());
    QVERIFY(snapshotClipboardFiles({root}, &error).isEmpty());
    const auto parentLink = root + QStringLiteral("/parent");
    QVERIFY(::symlink(QFile::encodeName(root).constData(), QFile::encodeName(parentLink).constData()) == 0);
    QVERIFY(snapshotClipboardFiles({parentLink + QStringLiteral("/synthetic.txt")}, &error).isEmpty());
    const auto fifo = root + QStringLiteral("/pipe");
    QVERIFY(::mkfifo(QFile::encodeName(fifo).constData(), 0600) == 0);
    QVERIFY(snapshotClipboardFiles({fifo}, &error).isEmpty());
    QVERIFY(snapshotClipboardFiles({path, path}, &error).isEmpty());

    // NFD filename (as returned by macOS APFS) opens and normalizes to NFC on the wire
    const QString nfdName = QString::fromUtf8("e\xCC\x81te\xCC\x81.txt");
    const QString nfdPath = root + QLatin1Char('/') + nfdName;
    QFile nfdFile(nfdPath);
    QVERIFY(nfdFile.open(QIODevice::WriteOnly));
    QCOMPARE(nfdFile.write("nfd-data"), qint64(8));
    nfdFile.close();
    auto nfdJson = snapshotClipboardFiles({nfdPath}, &error);
    QVERIFY2(!nfdJson.isEmpty(), qPrintable(error));
    QList<ClipboardFile> nfdDecoded;
    QVERIFY(decodeFileClipboard(nfdJson, &nfdDecoded));
    QCOMPARE(nfdDecoded.size(), 1);
    QCOMPARE(nfdDecoded[0].name, QStringLiteral("été.txt"));
    QCOMPARE(nfdDecoded[0].data, QByteArray("nfd-data"));
#elif defined(Q_OS_WIN)
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString path = QDir::toNativeSeparators(temp.path() + QStringLiteral("/binary.txt"));
    QByteArray contents = QByteArrayLiteral("first\r\n");
    contents.append('\0');
    contents.append(char(0x1a));
    contents.append("last");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(contents), qint64(contents.size()));
    file.close();

    QString error;
    const QByteArray json = snapshotClipboardFiles({path}, &error);
    QVERIFY2(!json.isEmpty(), qPrintable(error));
    QVERIFY(error.isEmpty());
    QList<ClipboardFile> decoded;
    QVERIFY(decodeFileClipboard(json, &decoded));
    QCOMPARE(decoded.size(), 1);
    QCOMPARE(decoded[0].name, QStringLiteral("binary.txt"));
    QCOMPARE(decoded[0].data, contents);

    QList<ClipboardEntryMeta> metadata;
    QVERIFY2(inspectClipboardFiles({path}, kFileClipboardBytesMax, &metadata, &error), qPrintable(error));
    QCOMPARE(metadata.size(), 1);
    QCOMPARE(metadata[0].name, QStringLiteral("binary.txt"));
    QCOMPARE(metadata[0].size, qint64(contents.size()));
    QVERIFY(!inspectClipboardFiles({path}, contents.size() - 1, &metadata, &error));
    QVERIFY(metadata.isEmpty());
    QVERIFY(snapshotClipboardFiles({path, path}, &error).isEmpty());
    QVERIFY(snapshotClipboardFiles({path}, nullptr) == json);

    const QString nfdName = QString::fromUtf8("e\xCC\x81te\xCC\x81.txt");
    const QString nfdPath = QDir::toNativeSeparators(temp.path() + QLatin1Char('/') + nfdName);
    QFile nfdFile(nfdPath);
    QVERIFY(nfdFile.open(QIODevice::WriteOnly));
    QCOMPARE(nfdFile.write("nfd-data"), qint64(8));
    nfdFile.close();
    const QByteArray nfdJson = snapshotClipboardFiles({nfdPath}, &error);
    QVERIFY2(!nfdJson.isEmpty(), qPrintable(error));
    QList<ClipboardFile> nfdDecoded;
    QVERIFY(decodeFileClipboard(nfdJson, &nfdDecoded));
    QCOMPARE(nfdDecoded.size(), 1);
    QCOMPARE(nfdDecoded[0].name, QStringLiteral("été.txt"));
    QCOMPARE(nfdDecoded[0].data, QByteArray("nfd-data"));

    const QString firstDirectory = QDir::toNativeSeparators(temp.path() + QStringLiteral("/first"));
    const QString secondDirectory = QDir::toNativeSeparators(temp.path() + QStringLiteral("/second"));
    QVERIFY(QDir().mkpath(firstDirectory));
    QVERIFY(QDir().mkpath(secondDirectory));
    const QString firstDuplicate = firstDirectory + QStringLiteral("/same.txt");
    const QString secondDuplicate = secondDirectory + QStringLiteral("/same.txt");
    for (const QString& duplicatePath : {firstDuplicate, secondDuplicate}) {
        QFile duplicate(duplicatePath);
        QVERIFY(duplicate.open(QIODevice::WriteOnly));
        QCOMPARE(duplicate.write("same-name"), qint64(9));
    }
    QVERIFY(!inspectClipboardFiles({firstDuplicate, secondDuplicate}, kFileClipboardBytesMax,
                                   &metadata, &error));
    QVERIFY(metadata.isEmpty());
    QVERIFY(snapshotClipboardFiles({firstDuplicate, secondDuplicate}, &error).isEmpty());
#else
    QSKIP("POSIX source snapshot test");
#endif
}

#ifdef Q_OS_WIN
void TestFileClipboard::windowsRejectsUnsafePaths()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString path = QDir::toNativeSeparators(temp.path() + QStringLiteral("/source.txt"));
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write("synthetic"), qint64(9));
    file.close();

    QString error;
    QString normalizedName;
    qint64 size = -1;
    const QString driveRelative = path.left(2) + path.mid(3);
    const QStringList rejected{
        QStringLiteral("relative.txt"),
        QStringLiteral("\\\\server\\share\\source.txt"),
        QStringLiteral("\\\\?\\") + path,
        QStringLiteral("\\\\.\\") + path,
        driveRelative,
        path + QStringLiteral(":alternate"),
        path + QLatin1Char('.'),
        path + QLatin1Char(' '),
        path.left(3) + QStringLiteral("CON\\source.txt"),
        path.left(3) + QStringLiteral("CON .txt\\source.txt"),
        path.left(3) + QStringLiteral("NUL.txt"),
        temp.path(),
    };
    for (const QString& rejectedPath : rejected) {
        QVERIFY2(openVerifiedSourceFile(rejectedPath, &normalizedName, &size, false, &error) < 0,
                 qPrintable(rejectedPath));
        QVERIFY(!error.isEmpty());
    }

    const QString slashPath = QString(path).replace(QLatin1Char('\\'), QLatin1Char('/'));
    const int descriptor = openVerifiedSourceFile(slashPath, &normalizedName, &size, true, &error);
    QVERIFY2(descriptor >= 0, qPrintable(error));
    QCOMPARE(normalizedName, QStringLiteral("source.txt"));
    QCOMPARE(size, qint64(9));
    QCOMPARE(_close(descriptor), 0);
}

void TestFileClipboard::windowsRejectsLinksAndHardLinks()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString target = QDir::toNativeSeparators(temp.path() + QStringLiteral("/target.txt"));
    QFile file(target);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write("synthetic"), qint64(9));
    file.close();
    QString error;

    const QString hardLink = QDir::toNativeSeparators(temp.path() + QStringLiteral("/hard-link.txt"));
    if (CreateHardLinkW(reinterpret_cast<const wchar_t*>(hardLink.utf16()),
                        reinterpret_cast<const wchar_t*>(target.utf16()), nullptr)) {
        QVERIFY(openVerifiedSourceFile(hardLink, nullptr, nullptr, false, &error) < 0);
        QList<ClipboardEntryMeta> metadata;
        QVERIFY(!inspectClipboardFiles({target}, kFileClipboardBytesMax, &metadata, &error));
        QVERIFY(snapshotClipboardFiles({target}, &error).isEmpty());
        QVERIFY(QFile::remove(hardLink));
    }
    else {
        QWARN("The temporary volume does not support hard links; checking reparse points instead");
    }

    QList<ClipboardEntryMeta> metadata;

    const QString leafLink = QDir::toNativeSeparators(temp.path() + QStringLiteral("/leaf-link.txt"));
    const DWORD symlinkFlags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    if (CreateSymbolicLinkW(reinterpret_cast<const wchar_t*>(leafLink.utf16()),
                            reinterpret_cast<const wchar_t*>(target.utf16()), symlinkFlags)) {
        QVERIFY(openVerifiedSourceFile(leafLink, nullptr, nullptr, false, &error) < 0);
        QVERIFY(!inspectClipboardFiles({leafLink}, kFileClipboardBytesMax, &metadata, &error));
        QVERIFY(snapshotClipboardFiles({leafLink}, &error).isEmpty());
        QVERIFY(DeleteFileW(reinterpret_cast<const wchar_t*>(leafLink.utf16())));
    }
    else {
        QWARN("Windows leaf symbolic links are unavailable; leaf reparse assertions were not exercised");
    }

    const QString directoryLink = QDir::toNativeSeparators(temp.path() + QStringLiteral("/directory-link"));
    if (!CreateSymbolicLinkW(reinterpret_cast<const wchar_t*>(directoryLink.utf16()),
                             reinterpret_cast<const wchar_t*>(QDir::toNativeSeparators(temp.path()).utf16()),
                             SYMBOLIC_LINK_FLAG_DIRECTORY | symlinkFlags)) {
        QWARN("Windows directory symlink creation is unavailable; leaf-link checks still ran");
        return;
    }
    const QString throughLink = directoryLink + QStringLiteral("\\target.txt");
    QVERIFY(openVerifiedSourceFile(throughLink, nullptr, nullptr, false, &error) < 0);
    QVERIFY(!inspectClipboardFiles({throughLink}, kFileClipboardBytesMax, &metadata, &error));
    QVERIFY(snapshotClipboardFiles({throughLink}, &error).isEmpty());
    QVERIFY(RemoveDirectoryW(reinterpret_cast<const wchar_t*>(directoryLink.utf16())));
}

void TestFileClipboard::windowsSourceHandleBlocksMutation()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QString path = QDir::toNativeSeparators(temp.path() + QStringLiteral("/locked.bin"));
    QByteArray contents = QByteArrayLiteral("locked\r\n");
    contents.append('\0');
    contents.append(char(0x1a));
    contents.append("bytes");
    QFile file(path);
    QVERIFY(file.open(QIODevice::WriteOnly));
    QCOMPARE(file.write(contents), qint64(contents.size()));
    file.close();

    QString error;
    const int descriptor = openVerifiedSourceFile(path, nullptr, nullptr, true, &error);
    QVERIFY2(descriptor >= 0, qPrintable(error));
    struct DescriptorGuard
    {
        int descriptor;
        ~DescriptorGuard() { if (descriptor >= 0) _close(descriptor); }
    } guard{descriptor};

    HANDLE writer = CreateFileW(reinterpret_cast<const wchar_t*>(path.utf16()), GENERIC_WRITE,
                                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    QVERIFY(writer == INVALID_HANDLE_VALUE);
    QCOMPARE(GetLastError(), DWORD(ERROR_SHARING_VIOLATION));
    QVERIFY(!QFile::remove(path));
    QVERIFY(!QFile::rename(path, path + QStringLiteral(".renamed")));

    QByteArray actual(contents.size(), Qt::Uninitialized);
    QCOMPARE(_read(descriptor, actual.data(), static_cast<unsigned int>(actual.size())), actual.size());
    QCOMPARE(actual, contents);
    QCOMPARE(_close(descriptor), 0);
    guard.descriptor = -1;
    QVERIFY(QFile::remove(path));
}
#endif

void TestFileClipboard::nativeFileUrls()
{
#ifdef Q_OS_DARWIN
    const auto name = QStringLiteral("SDS-file-clipboard-test-") + QUuid::createUuid().toString();
    auto backend = createPlatformClipboard(name);
    const auto bundle = encodeFileClipboard({{QStringLiteral("synthetic.txt"), "bytes"}, {QStringLiteral("empty.txt"), {}}});
    QString error;
    const auto generation = backend->writeFiles(bundle, backend->changeCount(), &error);
    QVERIFY2(generation >= 0, qPrintable(error));
    QVERIFY(backend->hasFileSelection());
    auto paths = sdsTestPasteboardFiles(name);
    QCOMPARE(paths.size(), 2);
    const QString expectedRoot = QFileInfo(
        QStandardPaths::writableLocation(QStandardPaths::CacheLocation) + QStringLiteral("/file-clipboard"))
        .canonicalFilePath();
    QVERIFY(!expectedRoot.isEmpty());
    QVERIFY2(QFileInfo(paths[0]).canonicalFilePath().startsWith(expectedRoot + QLatin1Char('/')),
             qPrintable(paths[0]));
    QFile f(paths[0]);
    QVERIFY(f.open(QIODevice::ReadOnly));
    QCOMPARE(f.readAll(), QByteArray("bytes"));
    struct stat st{};
    QVERIFY(::stat(QFile::encodeName(paths[0]).constData(), &st) == 0);
    QCOMPARE(st.st_mode & 0777, mode_t(0600));
    QVERIFY(::stat(QFile::encodeName(QFileInfo(paths[0]).absolutePath()).constData(), &st) == 0);
    QCOMPARE(st.st_mode & 0777, mode_t(0700));
    QVERIFY(::getxattr(QFile::encodeName(paths[0]).constData(), "com.apple.quarantine", nullptr, 0, 0, 0) > 0);
    QVERIFY(backend->readFiles(&error).isEmpty()); // never echo our own staging URLs
    QVERIFY(backend->read(1024, 1024).item.isEmpty()); // never send file paths as text
    backend->retireFiles();
    QVERIFY(sdsTestPasteboardFiles(name).isEmpty());
    QVERIFY(QFileInfo::exists(paths[0])); // native readers get a bounded grace
    QTemporaryDir source;
    const auto sourceFile = QFileInfo(source.path()).canonicalFilePath() + QStringLiteral("/local.txt");
    QFile local(sourceFile);
    QVERIFY(local.open(QIODevice::WriteOnly));
    QCOMPARE(local.write("local"), qint64(5));
    local.close();
    QVERIFY(sdsTestWriteFileUrls(name, {sourceFile}));
    QVERIFY(!backend->readFiles(&error).isEmpty());
    const auto beforeStale = backend->changeCount();
    QVERIFY(backend->writeFiles(bundle, beforeStale - 1, &error) < 0);
    QCOMPARE(backend->changeCount(), beforeStale);
    QCOMPARE(sdsTestPasteboardFiles(name), QStringList{sourceFile});
    backend->retireFiles();
    QCOMPARE(sdsTestPasteboardFiles(name), QStringList{sourceFile}); // preserve user's Copy

    // Stale leftover stage directories inside the private cache root are swept on construction
    const QString staleStage = expectedRoot + QStringLiteral("/.sds-file-clipboard-stale123");
    QVERIFY(QDir().mkpath(staleStage));
    {
        QFile staleFile(staleStage + QStringLiteral("/old.txt"));
        QVERIFY(staleFile.open(QIODevice::WriteOnly));
        staleFile.write("leftover");
    }
    auto sweeper = createPlatformClipboard(name + QStringLiteral("-sweep"));
    QVERIFY(!QFileInfo::exists(staleStage));
#else
    QSKIP("macOS named pasteboard only");
#endif
}

void TestFileClipboard::tmpCanonicalParentAndLazyProvider()
{
#ifdef Q_OS_UNIX
    // /tmp is a root-owned symlink to /private/tmp on macOS: regular files under /tmp must work,
    // while symlink leaves inside /tmp remain rejected.
    QTemporaryDir tmpRoot(QStringLiteral("/tmp/sds-fileclip-tmp-XXXXXX"));
    QVERIFY(tmpRoot.isValid());
    const QString tmpFile = tmpRoot.path() + QStringLiteral("/via-tmp.txt");
    QFile tf(tmpFile);
    QVERIFY(tf.open(QIODevice::WriteOnly));
    QCOMPARE(tf.write("tmp-bytes"), qint64(9));
    tf.close();

    QString err;
    const QByteArray bundle = snapshotClipboardFiles({tmpFile}, &err);
    QVERIFY2(!bundle.isEmpty(), qPrintable(err));
    QList<ClipboardEntryMeta> metas;
    QVERIFY2(inspectClipboardFiles({tmpFile}, kClientFileMax, &metas, &err), qPrintable(err));
    QCOMPARE(metas.size(), 1);
    QCOMPARE(metas[0].name, QStringLiteral("via-tmp.txt"));
    QCOMPARE(metas[0].size, qint64(9));

    const QString tmpLeafLink = tmpRoot.path() + QStringLiteral("/leaf-link.txt");
    QCOMPARE(::symlink(QFile::encodeName(tmpFile).constData(), QFile::encodeName(tmpLeafLink).constData()), 0);
    QVERIFY(snapshotClipboardFiles({tmpLeafLink}, &err).isEmpty());
    QVERIFY(!inspectClipboardFiles({tmpLeafLink}, kClientFileMax, &metas, &err));
#endif

#ifdef Q_OS_DARWIN
    // Test MacClipboard NSPasteboardItemDataProvider lazy promise & 4.5s timeout concrete fallback.
    const QString pbName = QStringLiteral("SDS-lazy-pb-") + QUuid::createUuid().toString();
    auto backend = createPlatformClipboard(pbName);

    QString stageErr;
    const QString stageDir = backend->createLazyStageDir(&stageErr);
    QVERIFY2(!stageDir.isEmpty(), qPrintable(stageErr));
    const QString stagedFile = stageDir + QStringLiteral("/promised.txt");
    QFile sf(stagedFile);
    QVERIFY(sf.open(QIODevice::WriteOnly));
    sf.write("lazy-content");
    sf.close();

    LazyClipboardOffer offer;
    offer.offerId = QStringLiteral("offer_lazy_1");
    offer.kind = QStringLiteral("files");
    offer.fromHost = true;
    offer.entries.append({QStringLiteral("e0"), QStringLiteral("promised.txt"), 12, QString()});

    auto transfer = std::make_shared<LazyTransferResult>();
    int demandCalls = 0;
    const qint64 cc = backend->writeLazyOffer(offer, transfer, [&](const QString& oid) {
        ++demandCalls;
        QCOMPARE(oid, QStringLiteral("offer_lazy_1"));
        {
            std::lock_guard<std::mutex> lock(transfer->mutex);
            transfer->ok = true;
            transfer->stagedPaths = QStringList{stagedFile};
            transfer->finished = true;
        }
        transfer->cv.notify_all();
    }, &err);
    QVERIFY2(cc >= 0, qPrintable(err));
    QCOMPARE(demandCalls, 0);
    QVERIFY(!sdsTestPasteboardTypes(pbName).isEmpty());
    QCOMPARE(demandCalls, 0); // Reading types alone never invokes provideDataForType

    const QStringList resolved = sdsTestPasteboardFiles(pbName);
    QCOMPARE(demandCalls, 1);
    QCOMPARE(resolved, QStringList{stagedFile});
    QCOMPARE(backend->changeCount(), cc); // Promise fulfillment must not change changeCount

    qint64 newCc = -1;
    bool needRepaste = false;
    QVERIFY(backend->completeLazyOffer(offer.offerId, true, {stagedFile}, {}, {}, &newCc, &needRepaste));
    QVERIFY(!needRepaste); // Provider already fulfilled immediately without repaste prompt

    // Test PNG lazy offer (`kind = "image"`) and `readLazyImage` staging above threshold.
    const QByteArray smallPng = SdsTest::makePng(8, 8);
    QVERIFY(sdsTestWritePng(pbName, smallPng));
    QString tempImgPath;
    qint64 imgSize = 0;
    QVERIFY(!backend->readLazyImage(smallPng.size() + 1, kClientFileMax, &tempImgPath, &imgSize, &err));
    QVERIFY2(backend->readLazyImage(10, kClientFileMax, &tempImgPath, &imgSize, &err), qPrintable(err));
    QCOMPARE(imgSize, qint64(smallPng.size()));
    QFile imgFile(tempImgPath);
    QVERIFY(imgFile.open(QIODevice::ReadOnly));
    QCOMPARE(imgFile.readAll(), smallPng);
    struct stat imgSt{};
    QVERIFY(::stat(QFile::encodeName(tempImgPath).constData(), &imgSt) == 0);
    QCOMPARE(imgSt.st_mode & 0777, mode_t(0600));
    QVERIFY(::getxattr(QFile::encodeName(tempImgPath).constData(), "com.apple.quarantine", nullptr, 0, 0, 0) > 0);

    LazyClipboardOffer pngOffer;
    pngOffer.offerId = QStringLiteral("offer_png_1");
    pngOffer.kind = QStringLiteral("image");
    pngOffer.mime = QStringLiteral("image/png");
    pngOffer.fromHost = true;
    pngOffer.entries.append({QStringLiteral("img0"), QStringLiteral("clipboard.png"), smallPng.size(), QString()});
    auto pngTransfer = std::make_shared<LazyTransferResult>();
    int pngDemand = 0;
    QVERIFY(backend->writeLazyOffer(pngOffer, pngTransfer, [&](const QString& oid) {
        ++pngDemand;
        QCOMPARE(oid, QStringLiteral("offer_png_1"));
        {
            std::lock_guard<std::mutex> lock(pngTransfer->mutex);
            pngTransfer->ok = true;
            pngTransfer->png = smallPng;
            pngTransfer->finished = true;
        }
        pngTransfer->cv.notify_all();
    }, &err) >= 0);
    QCOMPARE(pngDemand, 0);
    QCOMPARE(sdsTestReadPng(pbName), smallPng);
    QCOMPARE(pngDemand, 1);

    // Timeout fallback case (>4.5s wait): provider returns cleanly, then completeLazyOffer
    // publishes concrete staged NSURLs and sets needRepasteToast = true.
    const QString pbTimeoutName = QStringLiteral("SDS-lazy-timeout-") + QUuid::createUuid().toString();
    auto backend2 = createPlatformClipboard(pbTimeoutName);
    const QString stageDir2 = backend2->createLazyStageDir(&stageErr);
    QVERIFY(!stageDir2.isEmpty());
    const QString stagedFile2 = stageDir2 + QStringLiteral("/late.txt");
    QFile sf2(stagedFile2);
    QVERIFY(sf2.open(QIODevice::WriteOnly));
    sf2.write("late-content");
    sf2.close();

    LazyClipboardOffer offer2 = offer;
    offer2.offerId = QStringLiteral("offer_lazy_2");
    offer2.entries = {{QStringLiteral("e0"), QStringLiteral("late.txt"), 12, QString()}};
    auto transfer2 = std::make_shared<LazyTransferResult>();
    int lateDemand = 0;
    QVERIFY(backend2->writeLazyOffer(offer2, transfer2, [&](const QString&) {
        ++lateDemand;
        // Leave transfer2 unfinished so provider times out cleanly at 4.5s without deadlock
    }, &err) >= 0);
    QVERIFY(sdsTestPasteboardFiles(pbTimeoutName).isEmpty());
    QCOMPARE(lateDemand, 1);
    {
        std::lock_guard<std::mutex> lock(transfer2->mutex);
        transfer2->ok = true;
        transfer2->stagedPaths = QStringList{stagedFile2};
        transfer2->finished = true;
    }
    transfer2->cv.notify_all();
    qint64 fallbackCc = -1;
    bool fallbackRepaste = false;
    QVERIFY(backend2->completeLazyOffer(offer2.offerId, true, {stagedFile2}, {}, {}, &fallbackCc, &fallbackRepaste));
    QVERIFY(fallbackRepaste);
    QVERIFY(fallbackCc >= 0);
    QCOMPARE(sdsTestPasteboardFiles(pbTimeoutName), QStringList{stagedFile2});
    backend2->retireFiles();
    QVERIFY(sdsTestPasteboardFiles(pbTimeoutName).isEmpty());
#endif
}

void TestFileClipboard::lazyImagePublishesOnlyValidatedMemoryPng()
{
#ifdef Q_OS_DARWIN
    // Security review finding 1: the pasteboard provider and the concrete fallback never read
    // a staged file into memory, and never publish bytes that fail the PNG header check.
    const QString pbName = QStringLiteral("SDS-lazy-img-") + QUuid::createUuid().toString();
    auto backend = createPlatformClipboard(pbName);
    QString err;
    // Any on-disk file stands in for a staged image (private stages are a capped, global
    // resource that the previous test case already used up for the next 60 s).
    QTemporaryDir stageDir;
    QVERIFY(stageDir.isValid());
    const QByteArray stagedBytes = QByteArray("not a png, but whatever was staged on disk ") + SdsTest::randomBytes(64);
    const QString stagedFile = stageDir.filePath(QStringLiteral("clipboard.png"));
    {
        QFile sf(stagedFile);
        QVERIFY(sf.open(QIODevice::WriteOnly));
        QCOMPARE(sf.write(stagedBytes), qint64(stagedBytes.size()));
    }

    auto offerFor = [](const QString& id, qint64 size) {
        LazyClipboardOffer offer;
        offer.offerId = id;
        offer.kind = QStringLiteral("image");
        offer.mime = QStringLiteral("image/png");
        offer.fromHost = true;
        offer.entries.append({QStringLiteral("img0"), QStringLiteral("clipboard.png"), size, QString()});
        return offer;
    };

    // Image offers above the client image cap are refused outright.
    auto hugeTransfer = std::make_shared<LazyTransferResult>();
    QCOMPARE(backend->writeLazyOffer(offerFor(QStringLiteral("img_huge"), kClientImageMax + 1), hugeTransfer,
                                     [](const QString&) {}, &err), qint64(-1));

    // Provider path: a finished transfer that only names a staged file publishes nothing.
    auto stagedOnly = std::make_shared<LazyTransferResult>();
    QVERIFY(backend->writeLazyOffer(offerFor(QStringLiteral("img_staged"), stagedBytes.size()), stagedOnly,
                                    [&](const QString&) {
        {
            std::lock_guard<std::mutex> lock(stagedOnly->mutex);
            stagedOnly->ok = true;
            stagedOnly->stagedPaths = QStringList{stagedFile};
            stagedOnly->finished = true;
        }
        stagedOnly->cv.notify_all();
    }, &err) >= 0);
    QVERIFY(sdsTestReadPng(pbName).isEmpty());

    // Provider path: in-memory bytes that are not a valid PNG are not published either.
    QByteArray badPng = SdsTest::makePngHeader(4, 4, 8, 6, true); // IHDR CRC mismatch
    auto badTransfer = std::make_shared<LazyTransferResult>();
    QVERIFY(backend->writeLazyOffer(offerFor(QStringLiteral("img_bad"), badPng.size()), badTransfer,
                                    [&](const QString&) {
        {
            std::lock_guard<std::mutex> lock(badTransfer->mutex);
            badTransfer->ok = true;
            badTransfer->png = badPng;
            badTransfer->finished = true;
        }
        badTransfer->cv.notify_all();
    }, &err) >= 0);
    QVERIFY(sdsTestReadPng(pbName).isEmpty());

    // Concrete fallback (completeLazyOffer after a demand the provider could not satisfy):
    // a staged path without validated bytes is ignored, validated bytes are published.
    auto late = std::make_shared<LazyTransferResult>();
    const QString lateId = QStringLiteral("img_late");
    QVERIFY(backend->writeLazyOffer(offerFor(lateId, stagedBytes.size()), late, [&](const QString&) {
        {
            std::lock_guard<std::mutex> lock(late->mutex);
            late->ok = false; // provider gives up without data; the demand stays recorded
            late->finished = true;
        }
        late->cv.notify_all();
    }, &err) >= 0);
    QVERIFY(sdsTestReadPng(pbName).isEmpty());
    qint64 cc = -1;
    bool repaste = false;
    QVERIFY(backend->completeLazyOffer(lateId, true, {stagedFile}, {}, {}, &cc, &repaste));
    QCOMPARE(cc, qint64(-1));
    QVERIFY(!repaste);
    QVERIFY(sdsTestReadPng(pbName).isEmpty());

    const QByteArray goodPng = SdsTest::makePng(6, 6);
    QVERIFY(backend->completeLazyOffer(lateId, true, {}, goodPng, {}, &cc, &repaste));
    QVERIFY(cc >= 0);
    QVERIFY(repaste);
    QCOMPARE(sdsTestReadPng(pbName), goodPng);
    backend->retireFiles();
#else
    QSKIP("macOS named pasteboard only");
#endif
}

void TestFileClipboard::retiredStageCleansUpLateCreatedFiles()
{
#ifdef Q_OS_DARWIN
    flushRetiredFileStagesForTest();
    const QString pbName = QStringLiteral("SDS-stage-rewind-") + QUuid::createUuid().toString();
    auto backend = createPlatformClipboard(pbName);

    QString err;
    const QString stageDir = backend->createLazyStageDir(&err);
    QVERIFY2(!stageDir.isEmpty(), qPrintable(err));

    // Create an initial file and retire the stage so trackStageDirectoryEntries() scans once
    // and advances the open directory offset to EOF.
    const QString firstFile = stageDir + QStringLiteral("/first.txt");
    {
        QFile f(firstFile);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write("first"), qint64(5));
    }
    backend->retireStageDir(stageDir);

    // Simulate a file appearing in the stage directory after the initial scan.
    const QString lateFile = stageDir + QStringLiteral("/late.txt");
    {
        QFile f(lateFile);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write("late"), qint64(4));
    }

    // Destroying the retired FileStage must rewind the directory before rescanning so
    // late.txt is unlinked and rmdir does not fail with ENOTEMPTY.
    flushRetiredFileStagesForTest();
    QVERIFY2(!QFileInfo::exists(lateFile), "Late staged file was left behind after ~FileStage");
    QVERIFY2(!QFileInfo::exists(stageDir), "Stage directory was left behind (ENOTEMPTY)");
#else
    QSKIP("macOS FileStage only");
#endif
}

void TestFileClipboard::sweepPreservesLivePidAndSameProcessStages()
{
#ifdef Q_OS_DARWIN
    flushRetiredFileStagesForTest();

    const QString rootPath = QStandardPaths::writableLocation(QStandardPaths::CacheLocation) +
                             QStringLiteral("/file-clipboard");
    QVERIFY(QDir().mkpath(rootPath));
    const QString canonicalRoot = QFileInfo(rootPath).canonicalFilePath();
    QVERIFY(!canonicalRoot.isEmpty());

    QProcess liveChild;
    liveChild.start(QStringLiteral("/bin/sleep"), {QStringLiteral("30")});
    QVERIFY2(liveChild.waitForStarted(5000), "Failed to start live helper process");
    struct ChildGuard {
        QProcess* proc;
        QString liveDir;
        ~ChildGuard() {
            if (!liveDir.isEmpty()) {
                QDir(liveDir).removeRecursively();
            }
            if (proc != nullptr && proc->state() != QProcess::NotRunning) {
                proc->kill();
                proc->waitForFinished(3000);
            }
        }
    } guard{&liveChild, QString()};

    const qint64 livePid = liveChild.processId();
    QVERIFY(livePid > 0);

    const QString liveStage = canonicalRoot + QStringLiteral("/.sds-file-clipboard-p%1-test").arg(livePid);
    const QString liveFile = liveStage + QStringLiteral("/active.txt");
    QVERIFY(QDir().mkpath(liveStage));
    guard.liveDir = liveStage;
    {
        QFile f(liveFile);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write("live"), qint64(4));
    }

    const QString deadStage = canonicalRoot + QStringLiteral("/.sds-file-clipboard-p99999999-test");
    const QString deadFile = deadStage + QStringLiteral("/stale.txt");
    QVERIFY(QDir().mkpath(deadStage));
    {
        QFile f(deadFile);
        QVERIFY(f.open(QIODevice::WriteOnly));
        QCOMPARE(f.write("dead"), qint64(4));
    }

    const QString pb1 = QStringLiteral("SDS-sweep-1-") + QUuid::createUuid().toString();
    auto backend1 = createPlatformClipboard(pb1);
    QString err;
    const QString sameProcessStage = backend1->createLazyStageDir(&err);
    QVERIFY2(!sameProcessStage.isEmpty(), qPrintable(err));
    QVERIFY2(QFileInfo(sameProcessStage).fileName().startsWith(
                 QStringLiteral(".sds-file-clipboard-p%1-").arg(static_cast<long long>(::getpid()))),
             qPrintable(sameProcessStage));

    // Constructing a second MacClipboard runs sweepLeftoverFileStages()
    const QString pb2 = QStringLiteral("SDS-sweep-2-") + QUuid::createUuid().toString();
    auto backend2 = createPlatformClipboard(pb2);

    QVERIFY2(QFileInfo::exists(liveStage), "Live-PID stage directory was unexpectedly swept");
    QVERIFY2(QFileInfo::exists(liveFile), "Live-PID stage file was unexpectedly swept");
    QVERIFY2(QFileInfo::exists(sameProcessStage), "Same-process active stage directory was unexpectedly swept");
    QVERIFY2(!QFileInfo::exists(deadStage), "Dead-PID stage directory was not swept");

    backend2.reset();
    backend1.reset();
    flushRetiredFileStagesForTest();
#else
    QSKIP("macOS FileStage only");
#endif
}

void TestFileClipboard::lazyProviderDeallocatesWithoutLeak()
{
#ifdef Q_OS_DARWIN
    flushRetiredFileStagesForTest();
    const QString pbName = QStringLiteral("SDS-lazy-dealloc-") + QUuid::createUuid().toString();
    auto backend = createPlatformClipboard(pbName);

    LazyClipboardOffer fileOffer;
    fileOffer.offerId = QStringLiteral("offer_leak_files");
    fileOffer.kind = QStringLiteral("files");
    fileOffer.fromHost = true;
    fileOffer.entries.append({QStringLiteral("e0"), QStringLiteral("doc.txt"), 5, QString()});

    auto fileTransfer = std::make_shared<LazyTransferResult>();
    std::weak_ptr<LazyTransferResult> weakFileTransfer = fileTransfer;
    auto fileDemandToken = std::make_shared<int>(1);
    std::weak_ptr<int> weakFileDemandToken = fileDemandToken;
    QString err;
    QVERIFY2(backend->writeLazyOffer(fileOffer, fileTransfer,
                                     [fileDemandToken](const QString&) { (void)fileDemandToken; }, &err) >= 0,
             qPrintable(err));
    fileDemandToken.reset();
    QVERIFY(!weakFileDemandToken.expired());

    // Keep fileTransfer alive externally to verify [SdsLazyPasteboardProvider abandon] clears
    // binding->onDemand immediately under lock without waiting for transfer/provider teardown.
    backend->retireFiles();
    QVERIFY2(weakFileDemandToken.expired(), "SdsLazyPasteboardProvider retained onDemand lambda after abandon");
    fileTransfer.reset();
    QVERIFY2(weakFileTransfer.expired(), "SdsLazyPasteboardProvider leaked file LazyTransferResult after retireFiles");

    LazyClipboardOffer imgOffer;
    imgOffer.offerId = QStringLiteral("offer_leak_img");
    imgOffer.kind = QStringLiteral("image");
    imgOffer.mime = QStringLiteral("image/png");
    imgOffer.fromHost = true;
    imgOffer.entries.append({QStringLiteral("img0"), QStringLiteral("clipboard.png"), 64, QString()});

    auto imgTransfer = std::make_shared<LazyTransferResult>();
    std::weak_ptr<LazyTransferResult> weakImgTransfer = imgTransfer;
    auto imgDemandToken = std::make_shared<int>(2);
    std::weak_ptr<int> weakImgDemandToken = imgDemandToken;
    QVERIFY2(backend->writeLazyOffer(imgOffer, imgTransfer,
                                     [imgDemandToken](const QString&) { (void)imgDemandToken; }, &err) >= 0,
             qPrintable(err));
    imgDemandToken.reset();
    imgTransfer.reset();
    QVERIFY(!weakImgDemandToken.expired());
    QVERIFY(!weakImgTransfer.expired());

    const QString stageDir = backend->createLazyStageDir(&err);
    QVERIFY2(!stageDir.isEmpty(), qPrintable(err));
    backend->retireStageDir(stageDir);

    backend.reset();
    QVERIFY2(weakImgDemandToken.expired(), "SdsLazyPasteboardProvider leaked image onDemand lambda after backend destruction");
    QVERIFY2(weakImgTransfer.expired(), "SdsLazyPasteboardProvider leaked image LazyTransferResult after backend destruction");

    // Off-main-thread flushRetiredFileStagesForTest() must not touch main-thread QTimer
    std::thread([]() { flushRetiredFileStagesForTest(); }).join();
    flushRetiredFileStagesForTest();
#else
    QSKIP("macOS named pasteboard only");
#endif
}

int runFileClipboardTests(int argc, char** argv)
{
    TestFileClipboard test;
    return QTest::qExec(&test, argc, argv);
}

#include "tst_fileclipboard.moc"
