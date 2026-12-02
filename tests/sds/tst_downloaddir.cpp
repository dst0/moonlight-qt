// S9 (never overwrite, O_EXCL) and S14 (quarantine attribute, no execute bits) for the client
// download folder.

#include "streaming/sds/filesanitize.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>
#include <QProcess>
#include <QTemporaryDir>
#include <QTest>

#ifdef Q_OS_UNIX
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef Q_OS_DARWIN
#include <pwd.h>
#include <sys/time.h>
#endif
#endif

#ifdef Q_OS_DARWIN
#include <sys/xattr.h>
#endif

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <io.h>
#endif

using namespace Sds;

namespace {

QByteArray readFile(const QString& path)
{
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        return QByteArray();
    }
    return f.readAll();
}

bool writeFile(const QString& path, const QByteArray& data)
{
    QFile f(path);
    return f.open(QIODevice::WriteOnly) && f.write(data) == data.size();
}

QByteArray quarantineOf(const QString& path)
{
#ifdef Q_OS_DARWIN
    char buf[512];
    ssize_t n = getxattr(QFile::encodeName(path).constData(), "com.apple.quarantine", buf, sizeof(buf), 0, XATTR_NOFOLLOW);
    return n > 0 ? QByteArray(buf, static_cast<int>(n)) : QByteArray();
#elif defined(Q_OS_WIN)
    const QString streamPath = path + QStringLiteral(":Zone.Identifier");
    HANDLE stream = ::CreateFileW(reinterpret_cast<LPCWSTR>(streamPath.utf16()), GENERIC_READ,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (stream == INVALID_HANDLE_VALUE) return QByteArray();
    char buffer[256];
    DWORD bytesRead = 0;
    const bool read = ::ReadFile(stream, buffer, sizeof(buffer), &bytesRead, nullptr) != FALSE;
    ::CloseHandle(stream);
    return read ? QByteArray(buffer, static_cast<int>(bytesRead)) : QByteArray();
#else
    Q_UNUSED(path);
    return QByteArray();
#endif
}

} // namespace

class TestDownloadDir : public QObject
{
    Q_OBJECT

private slots:
    void init();
    void cleanup();

#ifdef Q_OS_UNIX
    void opensAndCreatesPrivateFolder();
    void refusesSymlinkedFolder();
    void refusesFileAsFolder();
    void refusesWritableSharedFolder();
#ifdef Q_OS_DARWIN
    void refusesAclWritableFolder();
    void refusesInheritedWritablePart();
    void refusesWritablePartAclAtPublication();
    void acceptsReadOnlyAclAndCurrentOwnerMutationAcl();
#endif
    void refusesReplacedPartFile();
    void partFileIsExclusiveAndPrivate();
    void finalizeSetsQuarantineAndNoExecBits();
    void collisionNeverOverwrites();
    void symlinkAtTargetIsNotFollowed();
    void renameNoReplaceIsExclusive();
    void refusesUnsanitizedName();
    void discardRemovesPart();
    void removesStalePartFiles();
#elif defined(Q_OS_WIN)
    void opensAndCreatesPrivateFolder();
    void refusesSymlinkedFolder();
    void refusesFileAsFolder();
    void refusesUntrustedFolderAcl();
    void refusesWritableAncestorAcl();
    void refusesPathSwapWhileOpen();
    void partFileIsExclusiveAndPrivate();
    void refusesPartFilePathSwap();
    void finalizeSetsZoneIdentifier();
    void collisionNeverOverwrites();
    void renameNoReplaceIsExclusive();
    void refusesUnsanitizedName();
    void refusesReservedWindowsName();
    void discardRemovesPart();
    void removesStalePartFiles();
#endif
    void quarantineValueFormat();

private:
    QTemporaryDir* m_Tmp = nullptr;
    QString m_Folder;
};

void TestDownloadDir::init()
{
    m_Tmp = new QTemporaryDir();
    QVERIFY(m_Tmp->isValid());
    m_Folder = m_Tmp->filePath(QStringLiteral("Downloads/Moonlight"));
}

void TestDownloadDir::cleanup()
{
    delete m_Tmp;
    m_Tmp = nullptr;
}

#ifdef Q_OS_UNIX
void TestDownloadDir::opensAndCreatesPrivateFolder()
{
    DownloadDir dir(m_Folder);
    QString error;
    QVERIFY2(dir.open(&error), qPrintable(error));
    QVERIFY(dir.isOpen());

    struct stat st;
    QCOMPARE(::lstat(QFile::encodeName(m_Folder).constData(), &st), 0);
    QVERIFY(S_ISDIR(st.st_mode));
    QCOMPARE(st.st_mode & 0777, mode_t(0700));

    // Opening an existing folder works too
    DownloadDir again(m_Folder);
    QVERIFY2(again.open(&error), qPrintable(error));
}

void TestDownloadDir::refusesSymlinkedFolder()
{
    QString real = m_Tmp->filePath(QStringLiteral("elsewhere"));
    QVERIFY(QDir().mkpath(real));
    QVERIFY(QDir().mkpath(m_Tmp->filePath(QStringLiteral("Downloads"))));
    QCOMPARE(::symlink(QFile::encodeName(real).constData(), QFile::encodeName(m_Folder).constData()), 0);

    DownloadDir dir(m_Folder);
    QString error;
    QVERIFY(!dir.open(&error));
    QVERIFY(error.contains(QStringLiteral("not a real directory")));
}

void TestDownloadDir::refusesFileAsFolder()
{
    QVERIFY(QDir().mkpath(m_Tmp->filePath(QStringLiteral("Downloads"))));
    QVERIFY(writeFile(m_Folder, "not a folder"));

    DownloadDir dir(m_Folder);
    QString error;
    QVERIFY(!dir.open(&error));
}

void TestDownloadDir::refusesWritableSharedFolder()
{
    QVERIFY(QDir().mkpath(m_Folder));
    for (mode_t mode : {mode_t(0770), mode_t(0702)}) {
        QCOMPARE(::chmod(QFile::encodeName(m_Folder).constData(), mode), 0);
        DownloadDir dir(m_Folder);
        QString error;
        QVERIFY2(!dir.open(&error), "a different user must not be able to replace received files");
        QVERIFY(!dir.isOpen());
    }
    QCOMPARE(::chmod(QFile::encodeName(m_Folder).constData(), 0700), 0);
}

void TestDownloadDir::refusesReplacedPartFile()
{
    DownloadDir dir(m_Folder);
    QString error, part, finalName;
    QVERIFY(dir.open(&error));
    int fd = dir.createPartFile(&part, &error);
    QVERIFY(fd >= 0);
    QCOMPARE(::write(fd, "verified", 8), ssize_t(8));
    const QString source = QDir(m_Folder).filePath(part);
    const QString outside = m_Tmp->filePath(QStringLiteral("outside"));
    QVERIFY(writeFile(outside, "unverified"));
    QCOMPARE(::unlink(QFile::encodeName(source).constData()), 0);
    QCOMPARE(::symlink(QFile::encodeName(outside).constData(), QFile::encodeName(source).constData()), 0);
    QVERIFY2(!dir.finalizePartFile(fd, part, QStringLiteral("received.txt"), &finalName, &error),
             "publication must refer to the same file that was written and quarantined");
    QVERIFY(!QFile::exists(QDir(m_Folder).filePath(QStringLiteral("received.txt"))));
    QCOMPARE(readFile(outside), QByteArray("unverified"));
}

#ifdef Q_OS_DARWIN
void TestDownloadDir::refusesAclWritableFolder()
{
    QVERIFY(QDir().mkpath(m_Folder));
    QCOMPARE(::chmod(QFile::encodeName(m_Folder).constData(), 0700), 0);
    QCOMPARE(QProcess::execute("/bin/chmod", {"+a", "user:nobody allow add_file,delete_child", m_Folder}), 0);
    struct stat st;
    QCOMPARE(::stat(QFile::encodeName(m_Folder).constData(), &st), 0);
    QCOMPARE(st.st_mode & 0777, mode_t(0700));
    DownloadDir dir(m_Folder);
    QString error;
    QVERIFY2(!dir.open(&error), "mode 0700 does not exclude another user granted access by an ACL");
}

void TestDownloadDir::refusesInheritedWritablePart()
{
    DownloadDir dir(m_Folder);
    QString error, part;
    QVERIFY(dir.open(&error));
    QCOMPARE(QProcess::execute("/bin/chmod", {"+a", "user:nobody allow write,file_inherit", m_Folder}), 0);
    int fd = dir.createPartFile(&part, &error);
    if (fd >= 0) dir.discardPartFile(fd, part);
    QVERIFY2(fd < 0, "new part files must not inherit write access for a different user");
}

void TestDownloadDir::refusesWritablePartAclAtPublication()
{
    DownloadDir dir(m_Folder);
    QString error, part, finalName;
    QVERIFY(dir.open(&error));
    int fd = dir.createPartFile(&part, &error);
    QVERIFY(fd >= 0);
    QCOMPARE(::write(fd, "verified", 8), ssize_t(8));
    const QString path = QDir(m_Folder).filePath(part);
    QCOMPARE(QProcess::execute("/bin/chmod", {"+a", "user:nobody allow write", path}), 0);
    QVERIFY2(!dir.finalizePartFile(fd, part, "received.txt", &finalName, &error),
             "an extended ACL must not let another user change a verified download");
    QVERIFY(!QFile::exists(QDir(m_Folder).filePath("received.txt")));
}

void TestDownloadDir::acceptsReadOnlyAclAndCurrentOwnerMutationAcl()
{
    QVERIFY(QDir().mkpath(m_Folder));
    QCOMPARE(::chmod(QFile::encodeName(m_Folder).constData(), 0700), 0);
    QCOMPARE(QProcess::execute("/bin/chmod", {"+a", "user:nobody allow read", m_Folder}), 0);
    const auto* owner = ::getpwuid(::geteuid());
    QVERIFY(owner != nullptr);
    const QString grant = QStringLiteral("user:%1 allow write").arg(QString::fromLocal8Bit(owner->pw_name));
    QCOMPARE(QProcess::execute("/bin/chmod", {"+a", grant, m_Folder}), 0);
    DownloadDir dir(m_Folder);
    QString error, part;
    QVERIFY2(dir.open(&error), qPrintable(error));
    int fd = dir.createPartFile(&part, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    dir.discardPartFile(fd, part);
}
#endif

void TestDownloadDir::partFileIsExclusiveAndPrivate()
{
    DownloadDir dir(m_Folder);
    QString error, part;
    QVERIFY(dir.open(&error));

    int fd = dir.createPartFile(&part, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    QVERIFY(QRegularExpression(QStringLiteral("^\\.[0-9a-f]{32}\\.part$")).match(part).hasMatch());

    struct stat st;
    QCOMPARE(::fstat(fd, &st), 0);
    QVERIFY(S_ISREG(st.st_mode));
    QCOMPARE(st.st_mode & 0777, mode_t(0600));

    // The same name cannot be created twice (O_EXCL)
    int dirFd = ::open(QFile::encodeName(m_Folder).constData(), O_RDONLY | O_DIRECTORY);
    QVERIFY(dirFd >= 0);
    int again = ::openat(dirFd, QFile::encodeName(part).constData(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    QCOMPARE(again, -1);
    QCOMPARE(errno, EEXIST);
    ::close(dirFd);

    dir.discardPartFile(fd, part);
}

void TestDownloadDir::finalizeSetsQuarantineAndNoExecBits()
{
    DownloadDir dir(m_Folder);
    QString error, part, finalName;
    QVERIFY(dir.open(&error));

    int fd = dir.createPartFile(&part, &error);
    QVERIFY(fd >= 0);
    // Even if the data looks like a script it must not become executable
    QByteArray content("#!/bin/sh\necho owned\n");
    QCOMPARE(::write(fd, content.constData(), content.size()), ssize_t(content.size()));
    ::fchmod(fd, 0755); // simulate a hostile mode change before finalize

    QVERIFY2(dir.finalizePartFile(fd, part, QStringLiteral("run.sh"), &finalName, &error), qPrintable(error));
    QCOMPARE(finalName, QStringLiteral("run.sh"));

    QString path = QDir(m_Folder).filePath(finalName);
    QCOMPARE(readFile(path), content);
    QVERIFY(!QFile::exists(QDir(m_Folder).filePath(part)));

    struct stat st;
    QCOMPARE(::lstat(QFile::encodeName(path).constData(), &st), 0);
    QVERIFY(S_ISREG(st.st_mode));
    QCOMPARE(st.st_mode & 0111, mode_t(0)); // S14: no execute bits
    QCOMPARE(st.st_mode & 0777, mode_t(0600));

#ifdef Q_OS_DARWIN
    QByteArray q = quarantineOf(path);
    QVERIFY2(QRegularExpression(QStringLiteral("^0081;[0-9a-f]{8};Moonlight;[0-9A-F-]{36}$"))
             .match(QString::fromLatin1(q)).hasMatch(), q.constData());
#endif
}

void TestDownloadDir::collisionNeverOverwrites()
{
    DownloadDir dir(m_Folder);
    QString error;
    QVERIFY(dir.open(&error));

    QString existing = QDir(m_Folder).filePath(QStringLiteral("report.pdf"));
    QVERIFY(writeFile(existing, "original"));

    for (int i = 1; i <= 3; i++) {
        QString part, finalName;
        int fd = dir.createPartFile(&part, &error);
        QVERIFY(fd >= 0);
        QByteArray content = "download " + QByteArray::number(i);
        QCOMPARE(::write(fd, content.constData(), content.size()), ssize_t(content.size()));
        QVERIFY2(dir.finalizePartFile(fd, part, QStringLiteral("report.pdf"), &finalName, &error), qPrintable(error));
        QCOMPARE(finalName, QStringLiteral("report (%1).pdf").arg(i));
        QCOMPARE(readFile(QDir(m_Folder).filePath(finalName)), content);
    }

    QCOMPARE(readFile(existing), QByteArray("original"));
}

void TestDownloadDir::symlinkAtTargetIsNotFollowed()
{
    DownloadDir dir(m_Folder);
    QString error, part, finalName;
    QVERIFY(dir.open(&error));

    QString outside = m_Tmp->filePath(QStringLiteral("outside-target"));
    QString link = QDir(m_Folder).filePath(QStringLiteral("a.txt"));
    QCOMPARE(::symlink(QFile::encodeName(outside).constData(), QFile::encodeName(link).constData()), 0);

    int fd = dir.createPartFile(&part, &error);
    QVERIFY(fd >= 0);
    QCOMPARE(::write(fd, "data", 4), ssize_t(4));
    QVERIFY(dir.finalizePartFile(fd, part, QStringLiteral("a.txt"), &finalName, &error));

    QCOMPARE(finalName, QStringLiteral("a (1).txt"));
    QVERIFY(!QFile::exists(outside)); // the dangling symlink's target was never created
    QVERIFY(QFileInfo(link).isSymLink());
}

void TestDownloadDir::renameNoReplaceIsExclusive()
{
    DownloadDir dir(m_Folder);
    QString error;
    QVERIFY(dir.open(&error));

    QVERIFY(writeFile(QDir(m_Folder).filePath(QStringLiteral("src")), "new"));
    QVERIFY(writeFile(QDir(m_Folder).filePath(QStringLiteral("dst")), "old"));

    QCOMPARE(dir.renameNoReplace(QStringLiteral("src"), QStringLiteral("dst")), EEXIST);
    QCOMPARE(readFile(QDir(m_Folder).filePath(QStringLiteral("dst"))), QByteArray("old"));
    QCOMPARE(dir.renameNoReplace(QStringLiteral("src"), QStringLiteral("../escape")), EINVAL);
    QCOMPARE(dir.renameNoReplace(QStringLiteral("src"), QStringLiteral("dst2")), 0);
    QCOMPARE(readFile(QDir(m_Folder).filePath(QStringLiteral("dst2"))), QByteArray("new"));
}

void TestDownloadDir::refusesUnsanitizedName()
{
    DownloadDir dir(m_Folder);
    QString error, part, finalName;
    QVERIFY(dir.open(&error));

    int fd = dir.createPartFile(&part, &error);
    QVERIFY(fd >= 0);
    QVERIFY(!dir.finalizePartFile(fd, part, QStringLiteral("../escape.txt"), &finalName, &error));
    QVERIFY(!QFile::exists(QDir(m_Folder).filePath(part)));
    QVERIFY(!QFile::exists(m_Tmp->filePath(QStringLiteral("Downloads/escape.txt"))));
}

void TestDownloadDir::discardRemovesPart()
{
    DownloadDir dir(m_Folder);
    QString error, part;
    QVERIFY(dir.open(&error));
    int fd = dir.createPartFile(&part, &error);
    QVERIFY(fd >= 0);
    dir.discardPartFile(fd, part);
    QVERIFY(!QFile::exists(QDir(m_Folder).filePath(part)));
}

void TestDownloadDir::removesStalePartFiles()
{
    QVERIFY(QDir().mkpath(m_Folder));
    QString stale = QDir(m_Folder).filePath(QStringLiteral(".0123456789abcdef0123456789abcdef.part"));
    QString fresh = QDir(m_Folder).filePath(QStringLiteral(".fedcba9876543210fedcba9876543210.part"));
    QString other = QDir(m_Folder).filePath(QStringLiteral(".unrelated.part"));
    QVERIFY(writeFile(stale, "x"));
    QVERIFY(writeFile(fresh, "x"));
    QVERIFY(writeFile(other, "x"));

    struct timeval times[2];
    gettimeofday(&times[0], nullptr);
    times[0].tv_sec -= 3 * 24 * 3600;
    times[1] = times[0];
    QCOMPARE(::utimes(QFile::encodeName(stale).constData(), times), 0);
    QCOMPARE(::utimes(QFile::encodeName(other).constData(), times), 0);

    DownloadDir dir(m_Folder);
    QString error;
    QVERIFY(dir.open(&error));

    QVERIFY(!QFile::exists(stale));
    QVERIFY(QFile::exists(fresh));
    QVERIFY(QFile::exists(other));
}
#elif defined(Q_OS_WIN)
void TestDownloadDir::opensAndCreatesPrivateFolder()
{
    DownloadDir dir(m_Folder);
    QString error;
    QVERIFY2(dir.open(&error), qPrintable(error));
    QVERIFY(dir.isOpen());
    QVERIFY(QFileInfo(m_Folder).isDir());
    QVERIFY(!QFileInfo(m_Folder).isSymLink());

    DownloadDir again(m_Folder);
    QVERIFY2(again.open(&error), qPrintable(error));
}

void TestDownloadDir::refusesSymlinkedFolder()
{
    const QString target = m_Tmp->path();
    const QString link = m_Tmp->filePath(QStringLiteral("linked-parent"));
    DWORD flags = SYMBOLIC_LINK_FLAG_DIRECTORY;
#ifdef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
    flags |= SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
#endif
    if (!::CreateSymbolicLinkW(reinterpret_cast<LPCWSTR>(link.utf16()),
                               reinterpret_cast<LPCWSTR>(target.utf16()), flags)) {
        const DWORD code = ::GetLastError();
        if (code == ERROR_PRIVILEGE_NOT_HELD || code == ERROR_INVALID_PARAMETER || code == ERROR_NOT_SUPPORTED) {
            QSKIP("Windows directory symlink creation is unavailable to this test account");
        }
        QFAIL(qPrintable(QStringLiteral("cannot create synthetic directory symlink (%1)").arg(code)));
    }

    DownloadDir dir(QDir(link).filePath(QStringLiteral("Moonlight")));
    QString error;
    QVERIFY2(!dir.open(&error), "reparse-point ancestors must be refused");
}

void TestDownloadDir::refusesFileAsFolder()
{
    const QString filePath = m_Tmp->filePath(QStringLiteral("not-a-folder"));
    QVERIFY(writeFile(filePath, QByteArrayLiteral("synthetic")));
    DownloadDir dir(filePath);
    QString error;
    QVERIFY2(!dir.open(&error), "a regular file must not be accepted as a directory");
}

void TestDownloadDir::refusesUntrustedFolderAcl()
{
    QVERIFY(QDir().mkpath(m_Folder));
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    QVERIFY(::ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;OICI;FA;;;WD)(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)",
                SDDL_REVISION_1, &descriptor, nullptr));
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL dacl = nullptr;
    QVERIFY(::GetSecurityDescriptorDacl(descriptor, &present, &dacl, &defaulted));
    QVERIFY(present && dacl != nullptr);
    const DWORD result = ::SetNamedSecurityInfoW(reinterpret_cast<LPWSTR>(const_cast<ushort*>(m_Folder.utf16())),
                                                 SE_FILE_OBJECT,
                                                 DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                                 nullptr, nullptr, dacl, nullptr);
    ::LocalFree(descriptor);
    QCOMPARE(result, DWORD(ERROR_SUCCESS));

    DownloadDir dir(m_Folder);
    QString error;
    QVERIFY2(!dir.open(&error), "a folder granting other users full control must be refused");
}

void TestDownloadDir::refusesWritableAncestorAcl()
{
    const QString ancestor = m_Tmp->filePath(QStringLiteral("Downloads"));
    QVERIFY(QDir().mkpath(ancestor));
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    QVERIFY(::ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;OICI;FA;;;WD)(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)",
                SDDL_REVISION_1, &descriptor, nullptr));
    BOOL present = FALSE;
    BOOL defaulted = FALSE;
    PACL dacl = nullptr;
    QVERIFY(::GetSecurityDescriptorDacl(descriptor, &present, &dacl, &defaulted));
    QVERIFY(present && dacl != nullptr);
    const DWORD result = ::SetNamedSecurityInfoW(reinterpret_cast<LPWSTR>(const_cast<ushort*>(ancestor.utf16())),
                                                 SE_FILE_OBJECT,
                                                 DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION,
                                                 nullptr, nullptr, dacl, nullptr);
    ::LocalFree(descriptor);
    QCOMPARE(result, DWORD(ERROR_SUCCESS));

    DownloadDir dir(m_Folder);
    QString error;
    QVERIFY2(!dir.open(&error), "an ancestor granting other users mutation access must be refused");
    QVERIFY(!QFileInfo::exists(m_Folder));
}

void TestDownloadDir::refusesPathSwapWhileOpen()
{
    DownloadDir dir(m_Folder);
    QString error;
    QVERIFY2(dir.open(&error), qPrintable(error));
    const QString moved = m_Tmp->filePath(QStringLiteral("Moonlight-moved"));
    QVERIFY(!::MoveFileExW(reinterpret_cast<LPCWSTR>(m_Folder.utf16()),
                           reinterpret_cast<LPCWSTR>(moved.utf16()), MOVEFILE_REPLACE_EXISTING));
    QVERIFY(!QFileInfo::exists(moved));
}

void TestDownloadDir::partFileIsExclusiveAndPrivate()
{
    DownloadDir dir(m_Folder);
    QString error, part;
    QVERIFY2(dir.open(&error), qPrintable(error));
    const int fd = dir.createPartFile(&part, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    QVERIFY(QRegularExpression(QStringLiteral("^\\.[0-9a-f]{32}\\.part$")).match(part).hasMatch());
    QCOMPARE(::_write(fd, "synthetic", 9), 9);

    const QString path = QDir(m_Folder).filePath(part);
    HANDLE duplicate = ::CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), GENERIC_WRITE,
                                     FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                     CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    QVERIFY(duplicate == INVALID_HANDLE_VALUE);
    dir.discardPartFile(fd, part);
    QVERIFY(!QFileInfo::exists(path));
}

void TestDownloadDir::refusesPartFilePathSwap()
{
    DownloadDir dir(m_Folder);
    QString error, part;
    QVERIFY2(dir.open(&error), qPrintable(error));
    const int fd = dir.createPartFile(&part, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    const QString path = QDir(m_Folder).filePath(part);
    const QString replacement = QDir(m_Folder).filePath(QStringLiteral("replacement.part"));
    QVERIFY(!::MoveFileExW(reinterpret_cast<LPCWSTR>(path.utf16()),
                           reinterpret_cast<LPCWSTR>(replacement.utf16()), MOVEFILE_REPLACE_EXISTING));
    dir.discardPartFile(fd, part);
    QVERIFY(!QFileInfo::exists(path));
    QVERIFY(!QFileInfo::exists(replacement));
}

void TestDownloadDir::finalizeSetsZoneIdentifier()
{
    DownloadDir dir(m_Folder);
    QString error, part, finalName;
    QVERIFY2(dir.open(&error), qPrintable(error));
    const int fd = dir.createPartFile(&part, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    QCOMPARE(::_write(fd, "synthetic payload", 17), 17);
    QVERIFY2(dir.finalizePartFile(fd, part, QStringLiteral("received.txt"), &finalName, &error), qPrintable(error));
    QCOMPARE(finalName, QStringLiteral("received.txt"));
    QCOMPARE(quarantineOf(QDir(m_Folder).filePath(finalName)),
             QByteArrayLiteral("[ZoneTransfer]\r\nZoneId=3\r\n"));
    QCOMPARE(readFile(QDir(m_Folder).filePath(finalName)), QByteArrayLiteral("synthetic payload"));
}

void TestDownloadDir::collisionNeverOverwrites()
{
    DownloadDir dir(m_Folder);
    QString error, part, finalName;
    QVERIFY2(dir.open(&error), qPrintable(error));
    const QString existing = QDir(m_Folder).filePath(QStringLiteral("same.txt"));
    QVERIFY(writeFile(existing, QByteArrayLiteral("original")));
    const int fd = dir.createPartFile(&part, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    QCOMPARE(::_write(fd, "new", 3), 3);
    QVERIFY2(dir.finalizePartFile(fd, part, QStringLiteral("same.txt"), &finalName, &error), qPrintable(error));
    QCOMPARE(finalName, QStringLiteral("same (1).txt"));
    QCOMPARE(readFile(existing), QByteArrayLiteral("original"));
    QCOMPARE(readFile(QDir(m_Folder).filePath(finalName)), QByteArrayLiteral("new"));
}

void TestDownloadDir::renameNoReplaceIsExclusive()
{
    DownloadDir dir(m_Folder);
    QString error, part;
    QVERIFY2(dir.open(&error), qPrintable(error));
    const QString existing = QDir(m_Folder).filePath(QStringLiteral("existing.txt"));
    QVERIFY(writeFile(existing, QByteArrayLiteral("original")));
    const int fd = dir.createPartFile(&part, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    QCOMPARE(::_write(fd, "new", 3), 3);
    QCOMPARE(dir.renameNoReplace(part, QStringLiteral("existing.txt")), EEXIST);
    QCOMPARE(readFile(existing), QByteArrayLiteral("original"));
    dir.discardPartFile(fd, part);
}

void TestDownloadDir::refusesUnsanitizedName()
{
    DownloadDir dir(m_Folder);
    QString error, part, finalName;
    QVERIFY2(dir.open(&error), qPrintable(error));
    const int fd = dir.createPartFile(&part, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    QVERIFY(!dir.finalizePartFile(fd, part, QStringLiteral("../unsafe.txt"), &finalName, &error));
    QVERIFY(QDir(m_Folder).entryList({QStringLiteral(".*.part")}, QDir::Files | QDir::Hidden).isEmpty());
}

void TestDownloadDir::refusesReservedWindowsName()
{
    DownloadDir dir(m_Folder);
    QString error, part, finalName;
    QVERIFY2(dir.open(&error), qPrintable(error));
    const int fd = dir.createPartFile(&part, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    QVERIFY(!dir.finalizePartFile(fd, part, QStringLiteral("CON.txt"), &finalName, &error));
    QVERIFY(!QFileInfo::exists(QDir(m_Folder).filePath(QStringLiteral("CON.txt"))));
}

void TestDownloadDir::discardRemovesPart()
{
    DownloadDir dir(m_Folder);
    QString error, part;
    QVERIFY2(dir.open(&error), qPrintable(error));
    const int fd = dir.createPartFile(&part, &error);
    QVERIFY2(fd >= 0, qPrintable(error));
    const QString path = QDir(m_Folder).filePath(part);
    QCOMPARE(::_write(fd, "synthetic", 9), 9);
    dir.discardPartFile(fd, part);
    QVERIFY(!QFileInfo::exists(path));
}

void TestDownloadDir::removesStalePartFiles()
{
    DownloadDir setup(m_Folder);
    QString error;
    QVERIFY2(setup.open(&error), qPrintable(error));

    const QString staleName = QStringLiteral(".0123456789abcdef0123456789abcdef.part");
    const QString stalePath = QDir(m_Folder).filePath(staleName);
    QVERIFY(writeFile(stalePath, QByteArrayLiteral("synthetic stale data")));
    const QString freshName = QStringLiteral(".abcdef0123456789abcdef0123456789.part");
    const QString freshPath = QDir(m_Folder).filePath(freshName);
    QVERIFY(writeFile(freshPath, QByteArrayLiteral("synthetic fresh data")));
    const QString unrelatedPath = QDir(m_Folder).filePath(QStringLiteral("keep.txt"));
    QVERIFY(writeFile(unrelatedPath, QByteArrayLiteral("synthetic unrelated data")));

    HANDLE stale = ::CreateFileW(reinterpret_cast<LPCWSTR>(stalePath.utf16()), FILE_WRITE_ATTRIBUTES,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    QVERIFY(stale != INVALID_HANDLE_VALUE);
    FILETIME currentTime{};
    ::GetSystemTimeAsFileTime(&currentTime);
    ULARGE_INTEGER oldValue{};
    oldValue.HighPart = currentTime.dwHighDateTime;
    oldValue.LowPart = currentTime.dwLowDateTime;
    oldValue.QuadPart -= 2ULL * 24 * 60 * 60 * 10000000;
    FILETIME oldTime{oldValue.LowPart, oldValue.HighPart};
    const BOOL timeSet = ::SetFileTime(stale, nullptr, nullptr, &oldTime);
    ::CloseHandle(stale);
    QVERIFY(timeSet);

    DownloadDir reopened(m_Folder);
    QVERIFY2(reopened.open(&error), qPrintable(error));
    QVERIFY(!QFileInfo::exists(stalePath));
    QVERIFY(QFileInfo::exists(freshPath));
    QVERIFY(QFileInfo::exists(unrelatedPath));
}
#endif

void TestDownloadDir::quarantineValueFormat()
{
    QUuid id = QUuid::fromString(QStringLiteral("{12345678-9abc-def0-1234-56789abcdef0}"));
    QCOMPARE(quarantineValue(0x691f2b3c, id), QByteArray("0081;691f2b3c;Moonlight;12345678-9ABC-DEF0-1234-56789ABCDEF0"));
    QCOMPARE(quarantineValue(0x10, id).left(14), QByteArray("0081;00000010;"));
}

int runDownloadDirTests(int argc, char** argv)
{
    TestDownloadDir t;
    return QTest::qExec(&t, argc, argv);
}

#include "tst_downloaddir.moc"
