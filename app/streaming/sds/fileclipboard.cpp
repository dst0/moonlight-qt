#include "fileclipboard.h"
#include "filesanitize.h"

#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSet>
#include <cerrno>
#include <limits>
#include <vector>

#ifdef Q_OS_UNIX
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif
#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <aclapi.h>
#include <winternl.h>
#ifndef FILE_OPEN
#define FILE_OPEN 0x00000001
#endif
#ifndef FILE_DIRECTORY_FILE
#define FILE_DIRECTORY_FILE 0x00000001
#endif
#ifndef FILE_SYNCHRONOUS_IO_NONALERT
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#endif
#ifndef FILE_NON_DIRECTORY_FILE
#define FILE_NON_DIRECTORY_FILE 0x00000040
#endif
#ifndef FILE_OPEN_REPARSE_POINT
#define FILE_OPEN_REPARSE_POINT 0x00200000
#endif
#include <fcntl.h>
#include <io.h>
#endif

namespace Sds {
namespace {
// QJsonDocument otherwise silently collapses duplicate members. Parse only the
// already-syntax-validated string/key boundaries and reject duplicates in each object.
bool uniqueMembers(const QByteArray& json)
{
    QList<QSet<QString>> objects;
    int depth = 0;
    int totalKeys = 0;
    for (qsizetype i = 0; i < json.size(); ++i) {
        if (json[i] == '{') {
            if (++depth > 3) return false;
            objects.append(QSet<QString>());
        }
        else if (json[i] == '}') {
            if (--depth < 0 || objects.isEmpty()) return false;
            objects.removeLast();
        }
        else if (json[i] == '[') {
            if (++depth > 3) return false;
        }
        else if (json[i] == ']') {
            if (--depth < 0) return false;
        }
        else if (json[i] == '"') {
            const auto start = i++;
            while (i < json.size() && json[i] != '"') {
                if (json[i] == '\\') ++i;
                ++i;
            }
            if (i >= json.size()) return false;
            auto next = i + 1;
            while (next < json.size() && (json[next] == ' ' || json[next] == '\t' ||
                                         json[next] == '\r' || json[next] == '\n')) ++next;
            if (next < json.size() && json[next] == ':') {
                if (objects.isEmpty()) return false;
                if (++totalKeys > 33) return false;
                if (i - start + 1 > 64) return false;
                const auto token = QByteArray("[") + json.mid(start, i - start + 1) + ']';
                const auto key = QJsonDocument::fromJson(token).array().first().toString();
                if (objects.last().contains(key)) return false;
                objects.last().insert(key);
            }
        }
    }
    return depth == 0 && objects.isEmpty();
}

bool validName(const QString& name)
{
    return !name.isEmpty() && !name.startsWith(QLatin1Char('.')) &&
            !name.contains(QLatin1Char('/')) && !name.contains(QLatin1Char('\\')) &&
            sanitizeFileName(name) == name && name.toUtf8().size() <= kMaxNameBytes;
}

void setError(QString* error, const QString& message)
{
    if (error != nullptr) {
        *error = message;
    }
}

#ifdef Q_OS_WIN
class ScopedWindowsHandle
{
public:
    explicit ScopedWindowsHandle(HANDLE handle = INVALID_HANDLE_VALUE) : handle_(handle) {}
    ~ScopedWindowsHandle()
    {
        if (handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr) {
            CloseHandle(handle_);
        }
    }
    ScopedWindowsHandle(const ScopedWindowsHandle&) = delete;
    ScopedWindowsHandle& operator=(const ScopedWindowsHandle&) = delete;
    ScopedWindowsHandle(ScopedWindowsHandle&& other) noexcept : handle_(other.release()) {}
    ScopedWindowsHandle& operator=(ScopedWindowsHandle&& other) noexcept
    {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    HANDLE get() const { return handle_; }
    HANDLE release()
    {
        const HANDLE handle = handle_;
        handle_ = INVALID_HANDLE_VALUE;
        return handle;
    }
    void reset(HANDLE handle = INVALID_HANDLE_VALUE)
    {
        if (handle_ != INVALID_HANDLE_VALUE && handle_ != nullptr) {
            CloseHandle(handle_);
        }
        handle_ = handle;
    }

private:
    HANDLE handle_;
};

struct WindowsFileIdentity
{
    BY_HANDLE_FILE_INFORMATION handleInfo{};
    FILE_STANDARD_INFO standardInfo{};
    FILE_BASIC_INFO basicInfo{};
    FILE_ATTRIBUTE_TAG_INFO attributeInfo{};
};

bool queryWindowsFileIdentity(HANDLE handle, WindowsFileIdentity* identity)
{
    return GetFileType(handle) == FILE_TYPE_DISK &&
            GetFileInformationByHandle(handle, &identity->handleInfo) &&
            GetFileInformationByHandleEx(handle, FileStandardInfo, &identity->standardInfo,
                                         sizeof(identity->standardInfo)) &&
            GetFileInformationByHandleEx(handle, FileBasicInfo, &identity->basicInfo,
                                         sizeof(identity->basicInfo)) &&
            GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &identity->attributeInfo,
                                         sizeof(identity->attributeInfo));
}

bool isWindowsRegularFile(const WindowsFileIdentity& identity)
{
    const DWORD attributes = identity.attributeInfo.FileAttributes;
    return !identity.standardInfo.Directory && !identity.standardInfo.DeletePending &&
            identity.standardInfo.EndOfFile.QuadPart >= 0 && identity.standardInfo.NumberOfLinks == 1 &&
            (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                           FILE_ATTRIBUTE_DEVICE)) == 0;
}

bool sameWindowsFileIdentity(const WindowsFileIdentity& before,
                             const WindowsFileIdentity& after)
{
    return before.handleInfo.dwVolumeSerialNumber == after.handleInfo.dwVolumeSerialNumber &&
            before.handleInfo.nFileIndexHigh == after.handleInfo.nFileIndexHigh &&
            before.handleInfo.nFileIndexLow == after.handleInfo.nFileIndexLow &&
            before.standardInfo.EndOfFile.QuadPart == after.standardInfo.EndOfFile.QuadPart &&
            before.standardInfo.NumberOfLinks == after.standardInfo.NumberOfLinks &&
            before.basicInfo.CreationTime.QuadPart == after.basicInfo.CreationTime.QuadPart &&
            before.basicInfo.LastWriteTime.QuadPart == after.basicInfo.LastWriteTime.QuadPart &&
            before.basicInfo.ChangeTime.QuadPart == after.basicInfo.ChangeTime.QuadPart &&
            before.attributeInfo.FileAttributes == after.attributeInfo.FileAttributes &&
            before.attributeInfo.ReparseTag == after.attributeInfo.ReparseTag;
}

bool isWindowsReservedDeviceComponent(const QString& component)
{
    const qsizetype dot = component.indexOf(QLatin1Char('.'));
    QString stem = dot < 0 ? component : component.left(dot);
    while (stem.endsWith(QLatin1Char(' '))) {
        stem.chop(1);
    }
    stem = stem.toUpper();
    if (stem == QLatin1String("CON") || stem == QLatin1String("PRN") ||
            stem == QLatin1String("AUX") || stem == QLatin1String("NUL") ||
            stem == QLatin1String("CONIN$") || stem == QLatin1String("CONOUT$") ||
            stem == QLatin1String("CLOCK$")) {
        return true;
    }
    if (stem.size() == 4 && (stem.startsWith(QLatin1String("COM")) ||
                             stem.startsWith(QLatin1String("LPT")))) {
        const QChar digit = stem.at(3);
        return (digit >= QLatin1Char('1') && digit <= QLatin1Char('9')) ||
                digit == QChar(0x00B9) || digit == QChar(0x00B2) || digit == QChar(0x00B3);
    }
    return false;
}

bool isValidWindowsPathComponent(const QString& component)
{
    if (component.isEmpty() || component == QLatin1String(".") ||
            component == QLatin1String("..") || component.endsWith(QLatin1Char('.')) ||
            component.endsWith(QLatin1Char(' ')) || isWindowsReservedDeviceComponent(component)) {
        return false;
    }
    for (qsizetype i = 0; i < component.size(); ++i) {
        const ushort value = component.at(i).unicode();
        if (value < 0x20 || component.at(i) == QLatin1Char('<') ||
                component.at(i) == QLatin1Char('>') || component.at(i) == QLatin1Char('"') ||
                component.at(i) == QLatin1Char(':') || component.at(i) == QLatin1Char('/') ||
                component.at(i) == QLatin1Char('\\') || component.at(i) == QLatin1Char('|') ||
                component.at(i) == QLatin1Char('?') || component.at(i) == QLatin1Char('*')) {
            return false;
        }
        if (QChar::isHighSurrogate(value)) {
            if (i + 1 >= component.size() || !QChar::isLowSurrogate(component.at(i + 1).unicode())) {
                return false;
            }
            ++i;
        }
        else if (QChar::isLowSurrogate(value)) {
            return false;
        }
    }
    return true;
}

bool isWindowsVolumeRoot(const QString& path)
{
    const QString prefix = QStringLiteral("\\\\?\\Volume{");
    if (!path.startsWith(prefix, Qt::CaseInsensitive) || !path.endsWith(QStringLiteral("}\\")) ||
            path.size() != prefix.size() + 36 + 2) {
        return false;
    }
    const QString guid = path.mid(prefix.size(), 36);
    for (qsizetype i = 0; i < guid.size(); ++i) {
        const QChar ch = guid.at(i);
        const bool hex = (ch >= QLatin1Char('0') && ch <= QLatin1Char('9')) ||
                (ch >= QLatin1Char('a') && ch <= QLatin1Char('f')) ||
                (ch >= QLatin1Char('A') && ch <= QLatin1Char('F'));
        if ((i == 8 || i == 13 || i == 18 || i == 23) ? ch != QLatin1Char('-') : !hex) {
            return false;
        }
    }
    return true;
}

QString windowsVolumeRootForHandle(HANDLE handle)
{
    std::vector<wchar_t> buffer(32768);
    const DWORD length = GetFinalPathNameByHandleW(handle, buffer.data(),
                                                    static_cast<DWORD>(buffer.size()),
                                                    FILE_NAME_NORMALIZED | VOLUME_NAME_GUID);
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    const QString path = QString::fromWCharArray(buffer.data(), static_cast<int>(length));
    return isWindowsVolumeRoot(path) ? path : QString();
}

bool openWindowsRelative(HANDLE parent,
                         const QString& component,
                         bool directory,
                         ScopedWindowsHandle* result)
{
    static_assert(sizeof(wchar_t) == sizeof(ushort));
    if (component.isEmpty() || component.size() >
            std::numeric_limits<USHORT>::max() / sizeof(wchar_t)) {
        return false;
    }

    using NtCreateFileFunction = NTSTATUS (NTAPI *)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES,
            PIO_STATUS_BLOCK, PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
    const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    const auto ntCreateFile = ntdll == nullptr ? nullptr :
            reinterpret_cast<NtCreateFileFunction>(GetProcAddress(ntdll, "NtCreateFile"));
    if (ntCreateFile == nullptr) {
        return false;
    }

    UNICODE_STRING objectName{};
    objectName.Buffer = reinterpret_cast<PWSTR>(const_cast<ushort*>(component.utf16()));
    objectName.Length = static_cast<USHORT>(component.size() * sizeof(wchar_t));
    objectName.MaximumLength = objectName.Length;
    OBJECT_ATTRIBUTES attributes{};
    InitializeObjectAttributes(&attributes, &objectName, OBJ_CASE_INSENSITIVE, parent, nullptr);

    IO_STATUS_BLOCK ioStatus{};
    HANDLE opened = INVALID_HANDLE_VALUE;
    const ACCESS_MASK access = directory
            ? FILE_READ_ATTRIBUTES | FILE_TRAVERSE | SYNCHRONIZE
            : GENERIC_READ | READ_CONTROL | SYNCHRONIZE;
    const ULONG options = FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT |
            (directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE);
    const NTSTATUS status = ntCreateFile(&opened, access, &attributes, &ioStatus, nullptr,
                                         FILE_ATTRIBUTE_NORMAL, FILE_SHARE_READ, FILE_OPEN,
                                         options, nullptr, 0);
    if (status < 0) {
        if (opened != INVALID_HANDLE_VALUE && opened != nullptr) {
            CloseHandle(opened);
        }
        return false;
    }
    result->reset(opened);
    return true;
}

bool windowsOwnerMatchesCurrentUser(HANDLE file)
{
    HANDLE token = nullptr;
    if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
        if (GetLastError() != ERROR_NO_TOKEN || !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) {
            return false;
        }
    }
    ScopedWindowsHandle tokenHandle(token);

    DWORD tokenUserSize = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &tokenUserSize);
    if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || tokenUserSize == 0) {
        return false;
    }
    std::vector<unsigned char> tokenUserData(tokenUserSize);
    if (!GetTokenInformation(token, TokenUser, tokenUserData.data(), tokenUserSize, &tokenUserSize)) {
        return false;
    }
    const auto* tokenUser = reinterpret_cast<const TOKEN_USER*>(tokenUserData.data());

    PSID owner = nullptr;
    PSECURITY_DESCRIPTOR descriptor = nullptr;
    const DWORD result = GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION,
                                         &owner, nullptr, nullptr, nullptr, &descriptor);
    const bool matches = result == ERROR_SUCCESS && owner != nullptr && IsValidSid(owner) &&
            IsValidSid(tokenUser->User.Sid) && EqualSid(owner, tokenUser->User.Sid);
    if (descriptor != nullptr) {
        LocalFree(descriptor);
    }
    return matches;
}

int openWindowsVerifiedSourceFile(const QString& path,
                                  QString* normalizedNameOut,
                                  qint64* sizeOut,
                                  bool requireSameUid,
                                  QString* error)
{
    auto fail = [error](const QString& message) {
        setError(error, message);
        return -1;
    };

    if (path.isEmpty() || path.size() > 32760 || path.contains(QChar(0))) {
        return fail(QStringLiteral("Invalid local file path"));
    }
    QString normalizedPath = path;
    normalizedPath.replace(QLatin1Char('/'), QLatin1Char('\\'));
    if (normalizedPath.size() < 4 || normalizedPath.at(1) != QLatin1Char(':') ||
            normalizedPath.at(2) != QLatin1Char('\\') ||
            !((normalizedPath.at(0) >= QLatin1Char('A') && normalizedPath.at(0) <= QLatin1Char('Z')) ||
              (normalizedPath.at(0) >= QLatin1Char('a') && normalizedPath.at(0) <= QLatin1Char('z'))) ||
            normalizedPath.endsWith(QLatin1Char('\\')) || normalizedPath.indexOf(QLatin1Char(':'), 2) >= 0) {
        return fail(QStringLiteral("Invalid local file path"));
    }

    QStringList components;
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    const auto inputComponents = normalizedPath.mid(3).split(QLatin1Char('\\'), Qt::SkipEmptyParts);
#else
    const auto inputComponents = normalizedPath.mid(3).split(QLatin1Char('\\'), QString::SkipEmptyParts);
#endif
    for (const auto& component : inputComponents) {
        if (component == QLatin1String(".")) {
            continue;
        }
        if (component == QLatin1String("..")) {
            if (components.isEmpty()) {
                return fail(QStringLiteral("Invalid local file path"));
            }
            components.removeLast();
            continue;
        }
        if (!isValidWindowsPathComponent(component)) {
            return fail(QStringLiteral("Unsupported local file path component"));
        }
        components.append(component);
    }
    if (components.isEmpty()) {
        return fail(QStringLiteral("Invalid local file path"));
    }

    const QString& rawName = components.last();
    const QString name = sanitizeFileName(rawName.normalized(QString::NormalizationForm_C));
    if (!validName(name)) {
        return fail(QStringLiteral("Selected file has an unsupported name"));
    }

    const QString driveRoot = normalizedPath.left(3);
    const wchar_t* driveRootWide = reinterpret_cast<const wchar_t*>(driveRoot.utf16());
    const UINT driveType = GetDriveTypeW(driveRootWide);
    if (driveType != DRIVE_FIXED && driveType != DRIVE_REMOVABLE &&
            driveType != DRIVE_RAMDISK && driveType != DRIVE_CDROM) {
        return fail(QStringLiteral("Only local drives are supported"));
    }

    ScopedWindowsHandle root(CreateFileW(driveRootWide, FILE_READ_ATTRIBUTES | FILE_TRAVERSE,
                                          FILE_SHARE_READ,
                                          nullptr, OPEN_EXISTING,
                                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                                          nullptr));
    if (root.get() == INVALID_HANDLE_VALUE) {
        return fail(QStringLiteral("Cannot open local drive root"));
    }
    WindowsFileIdentity rootIdentity;
    if (!queryWindowsFileIdentity(root.get(), &rootIdentity) || !rootIdentity.standardInfo.Directory ||
            rootIdentity.standardInfo.DeletePending ||
            (rootIdentity.attributeInfo.FileAttributes &
             (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) != 0) {
        return fail(QStringLiteral("Cannot verify local drive root"));
    }
    const QString volumeRoot = windowsVolumeRootForHandle(root.get());
    if (volumeRoot.isEmpty()) {
        return fail(QStringLiteral("Cannot anchor local drive root"));
    }

    std::vector<ScopedWindowsHandle> directories;
    directories.reserve(static_cast<size_t>(components.size()));
    directories.emplace_back(root.release());
    qsizetype currentPathLength = volumeRoot.size();
    for (qsizetype i = 0; i + 1 < components.size(); ++i) {
        const QString& component = components.at(i);
        currentPathLength += component.size() + 1;
        if (currentPathLength >= 32760) {
            return fail(QStringLiteral("Local file path is too long"));
        }
        ScopedWindowsHandle directory;
        if (!openWindowsRelative(directories.back().get(), component, true, &directory)) {
            return fail(QStringLiteral("Cannot access selected file directory"));
        }
        WindowsFileIdentity directoryIdentity;
        if (!queryWindowsFileIdentity(directory.get(), &directoryIdentity) ||
                !directoryIdentity.standardInfo.Directory || directoryIdentity.standardInfo.DeletePending ||
                directoryIdentity.handleInfo.dwVolumeSerialNumber != rootIdentity.handleInfo.dwVolumeSerialNumber ||
                (directoryIdentity.attributeInfo.FileAttributes &
                 (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DEVICE)) != 0) {
            return fail(QStringLiteral("Selected file path contains an unsupported directory"));
        }
        directories.emplace_back(directory.release());
    }

    currentPathLength += rawName.size();
    if (currentPathLength >= 32760) {
        return fail(QStringLiteral("Local file path is too long"));
    }
    ScopedWindowsHandle file;
    if (!openWindowsRelative(directories.back().get(), rawName, false, &file)) {
        return fail(QStringLiteral("Cannot open selected file"));
    }
    WindowsFileIdentity identity;
    if (!queryWindowsFileIdentity(file.get(), &identity) || !isWindowsRegularFile(identity) ||
            identity.handleInfo.dwVolumeSerialNumber != rootIdentity.handleInfo.dwVolumeSerialNumber) {
        return fail(QStringLiteral("Selected source is not a single-link regular file"));
    }
    if (requireSameUid && !windowsOwnerMatchesCurrentUser(file.get())) {
        return fail(QStringLiteral("Only regular files you own can be transferred"));
    }

    const int descriptor = _open_osfhandle(reinterpret_cast<intptr_t>(file.get()), _O_RDONLY | _O_BINARY);
    if (descriptor < 0) {
        return fail(QStringLiteral("Cannot create a binary source descriptor"));
    }
    file.release();
    if (normalizedNameOut != nullptr) {
        *normalizedNameOut = name;
    }
    if (sizeOut != nullptr) {
        *sizeOut = identity.standardInfo.EndOfFile.QuadPart;
    }
    setError(error, QString());
    return descriptor;
}

bool snapshotWindowsFile(int descriptor, qint64 expectedSize, QByteArray* data)
{
    if (expectedSize < 0 || expectedSize > kFileClipboardBytesMax) {
        return false;
    }
    const intptr_t rawHandle = _get_osfhandle(descriptor);
    if (rawHandle == -1) {
        return false;
    }
    const HANDLE handle = reinterpret_cast<HANDLE>(rawHandle);
    WindowsFileIdentity before;
    if (!queryWindowsFileIdentity(handle, &before) || !isWindowsRegularFile(before) ||
            before.standardInfo.EndOfFile.QuadPart != expectedSize) {
        return false;
    }

    data->resize(static_cast<int>(expectedSize));
    qint64 offset = 0;
    while (offset < expectedSize) {
        const unsigned int requested = static_cast<unsigned int>(
                qMin<qint64>(expectedSize - offset, std::numeric_limits<int>::max()));
        const int count = _read(descriptor, data->data() + offset, requested);
        if (count < 0 && errno == EINTR) {
            continue;
        }
        if (count <= 0) {
            return false;
        }
        offset += count;
    }
    char extra = 0;
    int extraCount = 0;
    do {
        extraCount = _read(descriptor, &extra, 1);
    } while (extraCount < 0 && errno == EINTR);

    WindowsFileIdentity after;
    return extraCount == 0 && queryWindowsFileIdentity(handle, &after) &&
            isWindowsRegularFile(after) && sameWindowsFileIdentity(before, after);
}
#endif

void closeSourceFileDescriptorInternal(int descriptor)
{
#ifdef Q_OS_UNIX
    ::close(descriptor);
#elif defined(Q_OS_WIN)
    _close(descriptor);
#else
    Q_UNUSED(descriptor);
#endif
}

#ifdef Q_OS_UNIX
bool isAllowedRootSystemSymlink(const QString& topComponent)
{
#ifdef Q_OS_DARWIN
    if (topComponent != QLatin1String("tmp") &&
            topComponent != QLatin1String("var") &&
            topComponent != QLatin1String("etc")) {
        return false;
    }
    const QByteArray rootPath = QByteArrayLiteral("/") + QFile::encodeName(topComponent);
    struct stat st{};
    return ::lstat(rootPath.constData(), &st) == 0 && S_ISLNK(st.st_mode) && st.st_uid == 0;
#else
    Q_UNUSED(topComponent);
    return false;
#endif
}

bool matchStatIdentity(const struct stat& before, const struct stat& after)
{
    bool ok = before.st_dev == after.st_dev &&
              before.st_ino == after.st_ino &&
              before.st_size == after.st_size &&
              before.st_mtime == after.st_mtime &&
              before.st_ctime == after.st_ctime;
#ifdef Q_OS_DARWIN
    ok = ok && before.st_mtimespec.tv_nsec == after.st_mtimespec.tv_nsec &&
         before.st_ctimespec.tv_nsec == after.st_ctimespec.tv_nsec;
#else
    ok = ok && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
         before.st_ctim.tv_nsec == after.st_ctim.tv_nsec;
#endif
    return ok;
}
#endif
} // namespace

void closeSourceFileDescriptor(int descriptor)
{
    closeSourceFileDescriptorInternal(descriptor);
}

int openVerifiedSourceFile(const QString& path,
                           QString* normalizedNameOut,
                           qint64* sizeOut,
                           bool requireSameUid,
                           QString* error)
{
    auto fail = [error](const QString& msg) {
        if (error) {
            *error = msg;
        }
        return -1;
    };

#ifdef Q_OS_UNIX
    if (!path.startsWith(QLatin1Char('/')) || path.contains(QChar(0))) {
        return fail(QStringLiteral("Invalid local file path"));
    }
#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
    const auto parts = path.split(QLatin1Char('/'), Qt::SkipEmptyParts);
#else
    const auto parts = path.split(QLatin1Char('/'), QString::SkipEmptyParts);
#endif
    if (parts.isEmpty()) {
        return fail(QStringLiteral("Invalid local file path"));
    }

    int directory = ::open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (directory < 0) {
        return fail(QStringLiteral("Cannot traverse root directory"));
    }

    for (int i = 0; i + 1 < parts.size() && directory >= 0; ++i) {
        int next = -1;
        if (parts[i] != QLatin1String(".") && parts[i] != QLatin1String("..")) {
            int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
            if (!(i == 0 && isAllowedRootSystemSymlink(parts[i]))) {
                flags |= O_NOFOLLOW;
            }
            next = ::openat(directory, QFile::encodeName(parts[i]).constData(), flags);
        }
        ::close(directory);
        directory = next;
    }
    if (directory < 0) {
        return fail(QStringLiteral("Cannot access parent directory"));
    }

    const auto& rawName = parts.last();
    const auto name = sanitizeFileName(rawName.normalized(QString::NormalizationForm_C));
    if (!validName(name)) {
        ::close(directory);
        return fail(QStringLiteral("%1 has an unsupported file name").arg(rawName));
    }

    int fd = ::openat(directory, QFile::encodeName(rawName).constData(),
                      O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    ::close(directory);
    if (fd < 0) {
        return fail((errno == ELOOP || errno == EISDIR || errno == ENXIO)
                        ? QStringLiteral("%1 is not a regular file").arg(name)
                        : QStringLiteral("Cannot open %1").arg(name));
    }

    struct stat st{};
    if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
            (requireSameUid && st.st_uid != ::geteuid())) {
        const bool badKind = ::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode);
        ::close(fd);
        return fail(badKind
                        ? QStringLiteral("%1 is not a regular file").arg(name)
                        : QStringLiteral("Only regular files you own can be transferred"));
    }

    if (normalizedNameOut != nullptr) {
        *normalizedNameOut = name;
    }
    if (sizeOut != nullptr) {
        *sizeOut = static_cast<qint64>(st.st_size);
    }
    if (error != nullptr) {
        error->clear();
    }
    return fd;
#elif defined(Q_OS_WIN)
    return openWindowsVerifiedSourceFile(path, normalizedNameOut, sizeOut, requireSameUid, error);
#else
    Q_UNUSED(path);
    Q_UNUSED(normalizedNameOut);
    Q_UNUSED(sizeOut);
    Q_UNUSED(requireSameUid);
    return fail(QStringLiteral("Unsupported platform"));
#endif
}

bool inspectClipboardFiles(const QStringList& paths,
                           qint64 maxTotalBytes,
                           QList<ClipboardEntryMeta>* entriesOut,
                           QString* error)
{
    entriesOut->clear();
    if (paths.isEmpty() || paths.size() > kFileClipboardCountMax) {
        if (error) {
            *error = QStringLiteral("Copy up to %1 regular files, not folders").arg(kFileClipboardCountMax);
        }
        return false;
    }

    QList<ClipboardEntryMeta> result;
    QSet<QString> seenNames;
    qint64 total = 0;
#if defined(Q_OS_UNIX) || defined(Q_OS_WIN)
    for (int i = 0; i < paths.size(); ++i) {
        QString name;
        qint64 size = 0;
        int fd = openVerifiedSourceFile(paths[i], &name, &size, true, error);
        if (fd < 0) {
            return false;
        }
        closeSourceFileDescriptorInternal(fd);

        const QString key = name.normalized(QString::NormalizationForm_C).toCaseFolded();
        if (seenNames.contains(key)) {
            if (error) {
                *error = QStringLiteral("Duplicate file names cannot be copied together");
            }
            return false;
        }
        if (maxTotalBytes > 0 && (size > maxTotalBytes - total)) {
            if (error) {
                *error = QStringLiteral("Selected files exceed host clipboard limit");
            }
            return false;
        }
        seenNames.insert(key);
        total += size;
        result.append({QStringLiteral("e%1").arg(i), name, size, paths[i]});
    }

    *entriesOut = std::move(result);
    if (error != nullptr) {
        error->clear();
    }
    return true;
#else
    Q_UNUSED(maxTotalBytes);
    Q_UNUSED(result);
    Q_UNUSED(seenNames);
    Q_UNUSED(total);
    if (error != nullptr) {
        *error = QStringLiteral("Unsupported platform");
    }
    return false;
#endif
}

QByteArray snapshotClipboardFiles(const QStringList& paths, QString* error)
{
    setError(error, QStringLiteral("Only up to 16 regular files totaling 8 MiB can be copied between computers"));
    if (paths.isEmpty() || paths.size() > kFileClipboardCountMax) return {};
    QList<ClipboardFile> files;
    qint64 remaining = kFileClipboardBytesMax;
#if defined(Q_OS_UNIX) || defined(Q_OS_WIN)
    for (const auto& path : paths) {
        QString name;
        qint64 size = 0;
        QString openErr;
        int fd = openVerifiedSourceFile(path, &name, &size, true, &openErr);
        if (fd < 0) {
            return {};
        }

        QByteArray data;
#ifdef Q_OS_UNIX
        struct stat before{}, after{};
        bool valid = ::fstat(fd, &before) == 0 && size >= 0 && size <= remaining;
        if (valid) {
            data.resize(size);
            qint64 offset = 0;
            while (offset < data.size()) {
                const auto n = ::read(fd, data.data() + offset, size_t(data.size() - offset));
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) { valid = false; break; }
                offset += n;
            }
            char extra;
            valid = valid && ::read(fd, &extra, 1) == 0 && ::fstat(fd, &after) == 0 &&
                    matchStatIdentity(before, after);
        }
#else
        const bool valid = size <= remaining && snapshotWindowsFile(fd, size, &data);
#endif
        closeSourceFileDescriptorInternal(fd);
        if (!valid) return {};
        remaining -= data.size();
        files.append({name, data});
    }
    setError(error, QStringLiteral("Only up to 16 regular files totaling 8 MiB can be copied between computers"));
    auto result = encodeFileClipboard(files);
    if (!result.isEmpty()) setError(error, QString());
    return result;
#else
    return {};
#endif
}

bool decodeFileClipboard(const QByteArray& json, QList<ClipboardFile>* files)
{
    files->clear();
    if (json.isEmpty() || json.size() > kFileClipboardWireMax || !isValidUtf8(json)) return false;
    QJsonParseError error;
    const auto doc = QJsonDocument::fromJson(json, &error);
    if (error.error != QJsonParseError::NoError || !doc.isObject()) return false;
    const auto root = doc.object();
    if (root.size() != 1 || !root.value(QStringLiteral("files")).isArray()) return false;
    const auto entries = root.value(QStringLiteral("files")).toArray();
    if (entries.isEmpty() || entries.size() > kFileClipboardCountMax) return false;
    if (!uniqueMembers(json)) return false;
    QList<ClipboardFile> result;
    QSet<QString> names;
    qint64 total = 0;
    for (const auto& entry : entries) {
        if (!entry.isObject()) return false;
        const auto object = entry.toObject();
        if (object.size() != 2 || !object.value(QStringLiteral("name")).isString() ||
                !object.value(QStringLiteral("data")).isString()) return false;
        const auto name = object.value(QStringLiteral("name")).toString();
        const auto key = name.normalized(QString::NormalizationForm_C).toCaseFolded();
        if (!validName(name) || names.contains(key)) return false;
        names.insert(key);
        const auto encoded = object.value(QStringLiteral("data")).toString().toUtf8();
        if (encoded.size() > ((kFileClipboardBytesMax - total + 2) / 3) * 4) return false;
#if QT_VERSION >= QT_VERSION_CHECK(5, 15, 0)
        const auto decoded = QByteArray::fromBase64Encoding(encoded, QByteArray::AbortOnBase64DecodingErrors);
        if (!decoded || decoded.decoded.toBase64() != encoded) return false;
        const QByteArray& decodedBytes = decoded.decoded;
#else
        const QByteArray decodedBytes = QByteArray::fromBase64(encoded);
        if (decodedBytes.toBase64() != encoded) return false;
#endif
        total += decodedBytes.size();
        if (total > kFileClipboardBytesMax) return false;
        result.append(ClipboardFile{name, decodedBytes});
    }
    *files = result;
    return true;
}

QByteArray encodeFileClipboard(const QList<ClipboardFile>& files)
{
    QJsonArray entries;
    qint64 total = 0;
    if (files.isEmpty() || files.size() > kFileClipboardCountMax) return {};
    for (const auto& file : files) {
        total += file.data.size();
        if (total > kFileClipboardBytesMax) return {};
        entries.append(QJsonObject{{QStringLiteral("name"), file.name},
                                   {QStringLiteral("data"), QString::fromLatin1(file.data.toBase64())}});
    }
    auto result = QJsonDocument(QJsonObject{{QStringLiteral("files"), entries}}).toJson(QJsonDocument::Compact);
    QList<ClipboardFile> checked;
    return decodeFileClipboard(result, &checked) ? result : QByteArray();
}

} // namespace Sds
