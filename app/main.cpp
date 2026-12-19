#include <QGuiApplication>
#include <stdexcept>
#include <QStyleHints>
#include <QDirIterator>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QIcon>
#include <QPainter>
#include <QQuickImageProvider>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QMutex>
#include <QtDebug>
#include <QNetworkProxyFactory>
#include <QSslSocket>
#include <QPalette>
#include <QFont>
#include <QCursor>
#include <QElapsedTimer>
#include <QTemporaryFile>
#include <QRegularExpression>
#include <QTimer>
#include <QScreen>
#include <QWindow>

#include <algorithm>
#include <mutex>
#include <thread>

#ifdef Q_OS_UNIX
#include <sys/socket.h>
#include <signal.h>
#include <unistd.h>
#include <cerrno>
#endif

// Don't let SDL hook our main function, since Qt is already
// doing the same thing. This needs to be before any headers
// that might include SDL.h themselves.
#define SDL_MAIN_HANDLED
#include "SDL_compat.h"

#ifdef HAVE_FFMPEG
#include "streaming/video/ffmpeg.h"
#endif

#if defined(Q_OS_WIN32)
#include "antihookingprotection.h"

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <dxgi1_6.h>
#elif defined(Q_OS_LINUX)
#include <openssl/ssl.h>
#endif

#include "cli/listapps.h"
#include "cli/quitstream.h"
#include "cli/startstream.h"
#include "cli/pair.h"
#include "cli/commandlineparser.h"
#include "path.h"
#include "startuphardening.h"
#include "utils.h"
#include "gui/computermodel.h"
#include "gui/appmodel.h"
#include "gui/qmlnetworkpolicy.h"
#include "backend/computermanager.h"
#include "backend/shortcutconflictscontroller.h"
#include "backend/streamsessionmanager.h"
#include "backend/streamwindowlaunch.h"
#include "backend/systemproperties.h"
#include "backend/updatemanager.h"
#include "backend/windowactivation.h"
#include "streaming/session.h"
#include "settings/streamingpreferences.h"
#include "gui/sdlgamepadkeynavigation.h"

#if defined(Q_OS_WIN32)
#define IS_UNSPECIFIED_HANDLE(x) ((x) == INVALID_HANDLE_VALUE || (x) == NULL)

// Log to file or console dynamically for Windows builds
#define LOG_TO_FILE
#elif !defined(QT_DEBUG) && defined(Q_OS_DARWIN)
// Log to file for release Mac builds
#define LOG_TO_FILE
#else
// Log to console for debug Mac builds
#endif

// StreamUtils::setAsyncLogging() exposes control of this to the Session
// class to enable async logging once the stream has started.
//
// FIXME: Clean this up
QAtomicInt g_AsyncLoggingEnabled;

static QElapsedTimer s_LoggerTime;
static QTextStream s_LoggerStream(stderr);
static QThreadPool s_LoggerThread;
static QMutex s_SyncLoggerMutex;
static bool s_SuppressVerboseOutput;
static QRegularExpression k_RikeyRegex("&rikey=\\w+");
static QRegularExpression k_RikeyIdRegex("&rikeyid=[\\d-]+");
static QRegularExpression k_ClientCertRegex("&clientcert=\\w+");
static QRegularExpression k_SdsKemCtRegex("&sdsKemCt=[^\\s&]+");
#ifdef LOG_TO_FILE
// Max log file size of 10 MB
static const uint64_t k_MaxLogSizeBytes = 10 * 1024 * 1024;
static QAtomicInteger<uint64_t> s_LogBytesWritten = 0;
static QFile* s_LoggerFile;
#endif

#ifdef HAVE_DRM_MASTER_HOOKS
extern "C" bool g_DisableDrmHooks;
#endif

static std::mutex& controlPipeMutex()
{
    static auto* mutex = new std::mutex();
    return *mutex;
}
static bool g_ControlPipeShutdown = false;

static void handleControlFocusCommand()
{
    std::lock_guard<std::mutex> lock(controlPipeMutex());
    if (g_ControlPipeShutdown || QCoreApplication::closingDown()) {
        return;
    }

    if (Session::requestFocus()) {
        return;
    }

    if (QCoreApplication* app = QCoreApplication::instance()) {
        QMetaObject::invokeMethod(app, []() {
            {
                std::lock_guard<std::mutex> guard(controlPipeMutex());
                if (g_ControlPipeShutdown || QCoreApplication::closingDown()) {
                    return;
                }
            }

            if (Session::requestFocus()) {
                return;
            }

            for (QWindow* win : QGuiApplication::topLevelWindows()) {
                if (win == nullptr) {
                    continue;
                }
                const Qt::WindowType winType = win->type();
                if (winType == Qt::ToolTip || winType == Qt::Popup ||
                    (win->flags() & (Qt::ToolTip | Qt::Popup))) {
                    continue;
                }
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
                const bool isMinimized = (win->windowStates() & Qt::WindowMinimized) != 0;
#else
                const bool isMinimized = (win->windowState() == Qt::WindowMinimized);
#endif
                if (!win->isVisible() && !isMinimized) {
                    continue;
                }

                if (isMinimized) {
#if QT_VERSION >= QT_VERSION_CHECK(5, 10, 0)
                    win->setWindowStates(win->windowStates() & ~Qt::WindowMinimized);
#else
                    win->showNormal();
#endif
                }
                win->show();
                win->raise();
                win->requestActivate();
                WindowActivation::activateCurrentApp();
                Session::clearPendingFocus();
                break;
            }
        }, Qt::QueuedConnection);
    }
}

static void controlPipeReaderThread()
{
    constexpr size_t kMaxLineBytes = 256;
    QByteArray lineBuf;
    bool discardingOversized = false;

    auto processChunk = [&](const char* data, size_t len) {
        for (size_t i = 0; i < len; ++i) {
            const char ch = data[i];
            if (ch == '\n') {
                if (discardingOversized) {
                    discardingOversized = false;
                    lineBuf.clear();
                }
                else {
                    const QByteArray trimmed = lineBuf.trimmed();
                    lineBuf.clear();
                    if (trimmed == "FOCUS") {
                        handleControlFocusCommand();
                    }
                }
            }
            else if (!discardingOversized) {
                if (static_cast<size_t>(lineBuf.size()) >= kMaxLineBytes) {
                    lineBuf.clear();
                    discardingOversized = true;
                }
                else {
                    lineBuf.append(ch);
                }
            }
        }
    };

#if defined(Q_OS_UNIX)
    char buf[256];
    for (;;) {
        const ssize_t n = ::read(STDIN_FILENO, buf, sizeof(buf));
        if (n > 0) {
            processChunk(buf, static_cast<size_t>(n));
        }
        else if (n == 0) {
            break;
        }
        else {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
    }
#elif defined(Q_OS_WIN32)
    HANDLE hIn = GetStdHandle(STD_INPUT_HANDLE);
    if (IS_UNSPECIFIED_HANDLE(hIn)) {
        return;
    }
    char buf[256];
    DWORD bytesRead = 0;
    for (;;) {
        const BOOL ok = ReadFile(hIn, buf, static_cast<DWORD>(sizeof(buf)), &bytesRead, nullptr);
        if (!ok || bytesRead == 0) {
            break;
        }
        processChunk(buf, static_cast<size_t>(bytesRead));
    }
#endif
}

class LoggerTask : public QRunnable
{
public:
    LoggerTask(const QString& msg) : m_Msg(msg)
    {
        setAutoDelete(true);
    }

    void run() override
    {
        // QTextStream is not thread-safe, so we must lock. This will generally
        // only contend in synchronous logging mode or during a transition
        // between synchronous and asynchronous. Asynchronous won't contend in
        // the common case because we only have a single logging thread.
        QMutexLocker locker(&s_SyncLoggerMutex);
        s_LoggerStream << m_Msg;
        s_LoggerStream.flush();
    }

private:
    QString m_Msg;
};

void logToLoggerStream(QString& message)
{
#if defined(QT_DEBUG) && defined(Q_OS_WIN32)
    // Output log messages to a debugger if attached
    if (IsDebuggerPresent()) {
        thread_local QString lineBuffer;
        lineBuffer += message;
        if (message.endsWith('\n')) {
            OutputDebugStringW(lineBuffer.toStdWString().c_str());
            lineBuffer.clear();
        }
    }
#endif

    // Strip session encryption keys, IVs, and client certificate from the logs
    //
    // NB: The client certificate is redacted for log line length reasons, since
    // certificates (especially PQC ones) can be particularly massive.
    message.replace(k_RikeyRegex, "&rikey=REDACTED");
    message.replace(k_RikeyIdRegex, "&rikeyid=REDACTED");
    message.replace(k_ClientCertRegex, "&clientcert=REDACTED");
    message.replace(k_SdsKemCtRegex, "&sdsKemCt=REDACTED");

#ifdef LOG_TO_FILE
    auto oldLogSize = s_LogBytesWritten.fetchAndAddRelaxed(message.size());
    if (oldLogSize >= k_MaxLogSizeBytes) {
        return;
    }
    else if (oldLogSize >= k_MaxLogSizeBytes - message.size()) {
        // Write one final message
        message = "Log size limit reached!";
    }
#endif

    if (g_AsyncLoggingEnabled) {
        // Queue the log message to be written asynchronously
        s_LoggerThread.start(new LoggerTask(message));
    }
    else {
        // Log the message immediately
        LoggerTask(message).run();
    }
}

void sdlLogToDiskHandler(void*, int category, SDL_LogPriority priority, const char* message)
{
    QString priorityTxt;

    switch (priority) {
    case SDL_LOG_PRIORITY_VERBOSE:
        if (s_SuppressVerboseOutput) {
            return;
        }
        priorityTxt = "Verbose";
        break;
    case SDL_LOG_PRIORITY_DEBUG:
        if (s_SuppressVerboseOutput) {
            return;
        }
        priorityTxt = "Debug";
        break;
    case SDL_LOG_PRIORITY_INFO:
        if (s_SuppressVerboseOutput) {
            return;
        }
        priorityTxt = "Info";
        break;
    case SDL_LOG_PRIORITY_WARN:
        if (s_SuppressVerboseOutput) {
            return;
        }
        priorityTxt = "Warn";
        break;
    case SDL_LOG_PRIORITY_ERROR:
        priorityTxt = "Error";
        break;
    case SDL_LOG_PRIORITY_CRITICAL:
        priorityTxt = "Critical";
        break;
    default:
        priorityTxt = "Unknown";
        break;
    }

    QTime logTime = QTime::fromMSecsSinceStartOfDay(s_LoggerTime.elapsed());
    QString txt = QString("%1 - SDL %2 (%3): %4\n").arg(logTime.toString()).arg(priorityTxt).arg(category).arg(message);

    logToLoggerStream(txt);
}

void qtLogToDiskHandler(QtMsgType type, const QMessageLogContext&, const QString& msg)
{
    QString typeTxt;

    switch (type) {
    case QtDebugMsg:
        if (s_SuppressVerboseOutput) {
            return;
        }
        typeTxt = "Debug";
        break;
    case QtInfoMsg:
        if (s_SuppressVerboseOutput) {
            return;
        }
        typeTxt = "Info";
        break;
    case QtWarningMsg:
        if (s_SuppressVerboseOutput) {
            return;
        }
        typeTxt = "Warning";
        break;
    case QtCriticalMsg:
        typeTxt = "Critical";
        break;
    case QtFatalMsg:
        typeTxt = "Fatal";
        break;
    }

    QTime logTime = QTime::fromMSecsSinceStartOfDay(s_LoggerTime.elapsed());
    QString txt = QString("%1 - Qt %2: %3\n").arg(logTime.toString()).arg(typeTxt).arg(msg);

    logToLoggerStream(txt);
}

#ifdef HAVE_FFMPEG

void ffmpegLogToDiskHandler(void* ptr, int level, const char* fmt, va_list vl)
{
    char lineBuffer[1024];
    thread_local int printPrefix = 1;

    if ((level & 0xFF) > av_log_get_level()) {
        return;
    }
    else if ((level & 0xFF) > AV_LOG_WARNING && s_SuppressVerboseOutput) {
        return;
    }

    // We need to use the *previous* printPrefix value to determine whether to
    // print the prefix this time. av_log_format_line() will set the printPrefix
    // value to indicate whether the prefix should be printed *next time*.
    bool shouldPrefixThisMessage = printPrefix != 0;

    av_log_format_line(ptr, level, fmt, vl, lineBuffer, sizeof(lineBuffer), &printPrefix);

    if (shouldPrefixThisMessage) {
        QTime logTime = QTime::fromMSecsSinceStartOfDay(s_LoggerTime.elapsed());
        QString txt = QString("%1 - FFmpeg: %2").arg(logTime.toString()).arg(lineBuffer);
        logToLoggerStream(txt);
    }
    else {
        QString txt = QString(lineBuffer);
        logToLoggerStream(txt);
    }
}

#endif

#ifdef Q_OS_WIN32
#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <DbgHelp.h>

static UINT s_HitUnhandledException = 0;

LONG WINAPI UnhandledExceptionHandler(struct _EXCEPTION_POINTERS *ExceptionInfo)
{
    // Only write a dump for the first unhandled exception
    if (InterlockedCompareExchange(&s_HitUnhandledException, 1, 0) != 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }

    WCHAR dmpFileName[MAX_PATH];
    swprintf_s(dmpFileName, L"%ls\\Moonlight-%I64u.dmp",
               (PWCHAR)QDir::toNativeSeparators(Path::getLogDir()).utf16(), QDateTime::currentSecsSinceEpoch());
    QString qDmpFileName = QString::fromUtf16((const char16_t*)dmpFileName);
    HANDLE dumpHandle = CreateFileW(dmpFileName, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (dumpHandle != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION info;

        info.ThreadId = GetCurrentThreadId();
        info.ExceptionPointers = ExceptionInfo;
        info.ClientPointers = FALSE;

        DWORD typeFlags = MiniDumpWithIndirectlyReferencedMemory |
                MiniDumpIgnoreInaccessibleMemory |
                MiniDumpWithUnloadedModules |
                MiniDumpWithThreadInfo;

        if (MiniDumpWriteDump(GetCurrentProcess(),
                               GetCurrentProcessId(),
                               dumpHandle,
                               (MINIDUMP_TYPE)typeFlags,
                               &info,
                               nullptr,
                               nullptr)) {
            qCritical() << "Unhandled exception! Minidump written to:" << qDmpFileName;
        }
        else {
            qCritical() << "Unhandled exception! Failed to write dump:" << GetLastError();
        }

        CloseHandle(dumpHandle);
    }
    else {
        qCritical() << "Unhandled exception! Failed to open dump file:" << qDmpFileName << "with error" << GetLastError();
    }

    // Sleep for a moment to allow the logging thread to finish up before crashing
    if (g_AsyncLoggingEnabled) {
        Sleep(500);
    }

    // Let the program crash and WER collect a dump
    return EXCEPTION_CONTINUE_SEARCH;
}

#endif

#ifdef Q_OS_UNIX

static int signalFds[2];

void handleSignal(int sig)
{
    send(signalFds[0], &sig, sizeof(sig), 0);
}

int SDLCALL signalHandlerThread(void* data)
{
    Q_UNUSED(data);

    Session* lastSession = nullptr;
    bool requestedQuit = false;

    int sig;
    while (recv(signalFds[1], &sig, sizeof(sig), MSG_WAITALL) == sizeof(sig)) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Received signal: %d", sig);

        Session* session;
        switch (sig) {
        case SIGINT:
        case SIGTERM:
            // Check if we have an active streaming session
            session = Session::get();
            if (session != nullptr) {
                // Exit immediately if we haven't changed state since last attempt
                if (session == lastSession || requestedQuit) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Exiting immediately on second signal");
                    _Exit(1);
                }

                if (sig == SIGTERM) {
                    // If this is a SIGTERM, set the flag to quit
                    session->setShouldExit();
                    requestedQuit = true;
                }

                // Stop the streaming session
                session->interrupt();
                lastSession = session;
            }
            else {
                // Exit immediately if we haven't changed state since last attempt
                if (requestedQuit) {
                    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Exiting immediately on second signal");
                    _Exit(1);
                }

                // If we're not streaming, we'll close the whole app on the main thread
                if (QCoreApplication* app = QCoreApplication::instance()) {
                    QMetaObject::invokeMethod(app, []() {
                        QCoreApplication::quit();
                    }, Qt::QueuedConnection);
                }
                requestedQuit = true;
            }
            break;

        default:
            Q_UNREACHABLE();
        }
    }

    return 0;
}

void configureSignalHandlers()
{
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, signalFds) == -1) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "socketpair() failed: %d",
                     errno);
        return;
    }

    // Create a thread to handle our signals safely outside of signal context
    SDL_Thread* thread = SDL_CreateThread(signalHandlerThread, "Signal Handler", nullptr);
    SDL_DetachThread(thread);

    struct sigaction sa = {};
    sa.sa_handler = handleSignal;
    sa.sa_flags = SA_RESTART;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, nullptr);
    sigaction(SIGTERM, &sa, nullptr);

    struct sigaction pipeSa = {};
    pipeSa.sa_handler = SIG_IGN;
    sigemptyset(&pipeSa.sa_mask);
    sigaction(SIGPIPE, &pipeSa, nullptr);
}

#endif

int main(int argc, char *argv[])
{
#ifdef Q_OS_DARWIN
    // macOS bundle only (it needs disable-library-validation), before Qt, SDL or OpenSSL do
    // anything: drop environment variables that could make them load foreign code, and stop
    // every libcrypto from ever reading an OpenSSL config file. The one variable read before
    // main() (SDL3_DYNAMIC_API, from sdl2-compat's constructor) is removed at its source: the
    // bundled SDL3 is built with the dynamic API compiled out (tools/build-client-mac.sh).
    if (StartupHardening::runningFromMacBundle()) {
        StartupHardening::scrubEnvironment();
        StartupHardening::lockDownOpenSsl();
    }
#endif

    // Smoke-test hook (tests/smoke/macos-bundle-smoke.sh): LaunchServices starts apps in "/",
    // so a LaunchServices smoke launch names its portable folder. Only a folder that already
    // holds portable.dat is accepted, which allows nothing beyond starting the app from there.
    if (qEnvironmentVariableIsSet("SDS_STARTUP_SMOKE_TEST")) {
        const QString smokeDir = qEnvironmentVariable("SDS_SMOKE_WORKDIR");
        if (!smokeDir.isEmpty() && QFileInfo(smokeDir + QStringLiteral("/portable.dat")).isFile()) {
            QDir::setCurrent(smokeDir);
        }
    }

    SDL_SetMainReady();

    // Set the app version for the QCommandLineParser's showVersion() command
    QCoreApplication::setApplicationVersion(VERSION_STR);

    // Set these here to allow us to use the default QSettings constructor.
    // These also ensure that our cache directory is named correctly. As such,
    // it is critical that these be called before Path::initialize().
    QCoreApplication::setOrganizationName("Secure Desktop Stream");
    QCoreApplication::setOrganizationDomain("secure-desktop-stream.local");
    QCoreApplication::setApplicationName("Moonlight");

    const bool portableMode = QFile(QDir::currentPath() + "/portable.dat").exists();
    if (portableMode) {
        QSettings::setDefaultFormat(QSettings::IniFormat);
        QSettings::setPath(QSettings::IniFormat, QSettings::UserScope, QDir::currentPath());
        QSettings::setPath(QSettings::IniFormat, QSettings::SystemScope, QDir::currentPath());

        // Initialize paths for portable mode
        Path::initialize(true);
    }
    else {
        // Initialize paths for standard installation
        Path::initialize(false);
    }

    // Never load QML bytecode from a user-writable cache folder (see QmlNetworkPolicy)
    QmlNetworkPolicy::disableDiskCache();
    // No on-disk shader cache either
    QCoreApplication::setAttribute(Qt::AA_DisableShaderDiskCache);
#ifdef Q_OS_DARWIN
    // Qt Quick always renders with Metal on macOS: no QSG_RHI_BACKEND choice can make it create
    // a Vulkan instance (which would dlopen QT_VULKAN_LIB) or use OpenGL.
    QQuickWindow::setGraphicsApi(QSGRendererInterface::Metal);
#endif

#ifdef Q_OS_WIN32
    // Grab the original std handles before we potentially redirect them later
    HANDLE oldConOut = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE oldConErr = GetStdHandle(STD_ERROR_HANDLE);
#endif

#ifdef LOG_TO_FILE
    QDir tempDir(Path::getLogDir());

#ifdef Q_OS_WIN32
    // Only log to a file if the user didn't redirect stderr somewhere else
    if (IS_UNSPECIFIED_HANDLE(oldConErr))
#endif
    {
        s_LoggerFile = new QFile(tempDir.filePath(QString("Moonlight-%1-%2.log")
                                                  .arg(QDateTime::currentSecsSinceEpoch())
                                                  .arg(QCoreApplication::applicationPid())));

        // The log directory may be shared with other users (/tmp on macOS), so
        // we must never open a file or symlink that someone else planted there.
        // NewOnly fails if anything already exists at this path.
        QIODevice::OpenMode logOpenMode = QIODevice::WriteOnly | QIODevice::Text | QIODevice::NewOnly;
#if QT_VERSION >= QT_VERSION_CHECK(6, 3, 0)
        if (s_LoggerFile->open(logOpenMode, QFileDevice::ReadOwner | QFileDevice::WriteOwner)) {
#else
        if (s_LoggerFile->open(logOpenMode)) {
#endif
            QTextStream(stderr) << "Redirecting log output to " << s_LoggerFile->fileName() << Qt::endl;
            s_LoggerStream.setDevice(s_LoggerFile);
        }
    }
#endif

    // Serialize log messages on a single thread
    s_LoggerThread.setMaxThreadCount(1);
    s_LoggerTime.start();

    // Register our logger with all libraries
#if SDL_VERSION_ATLEAST(3, 0, 0)
    SDL_SetLogOutputFunction(sdlLogToDiskHandler, nullptr);
#else
    SDL_LogOutputFunction oldSdlLogFn;
    void* oldSdlLogUserdata;
    SDL_LogGetOutputFunction(&oldSdlLogFn, &oldSdlLogUserdata);
    SDL_LogSetOutputFunction(sdlLogToDiskHandler, nullptr);
#endif
    qInstallMessageHandler(qtLogToDiskHandler);
#ifdef HAVE_FFMPEG
    av_log_set_callback(ffmpegLogToDiskHandler);
#endif

#ifdef Q_OS_WIN32
    // Create a crash dump when we crash on Windows
    SetUnhandledExceptionFilter(UnhandledExceptionHandler);
#endif

#ifdef LOG_TO_FILE
    // Prune the oldest existing logs if there are more than 10
    QStringList existingLogNames = tempDir.entryList(QStringList("Moonlight-*.log"), QDir::NoFilter, QDir::SortFlag::Time);
    for (int i = 10; i < existingLogNames.size(); i++) {
        qInfo() << "Removing old log file:" << existingLogNames.at(i);
        QFile(tempDir.filePath(existingLogNames.at(i))).remove();
    }
#endif

#if defined(Q_OS_WIN32)
    // Force AntiHooking.dll to be statically imported and loaded
    // by ntdll on Win32 platforms by calling a dummy function.
    AntiHookingDummyImport();
#elif defined(APP_IMAGE)
    // Force libssl.so to be directly linked to our binary, so
    // linuxdeployqt can find it and include it in our AppImage.
    // QtNetwork will pull it in via dlopen().
    SSL_free(nullptr);
#endif

    // We keep this at function scope to ensure it stays around while we're running,
    // because the Qt QPA will need to read it. Since the temporary file is only
    // created when open() is called, this doesn't do any harm for other platforms.
    QTemporaryFile eglfsConfigFile;

    // Avoid using High DPI on EGLFS. It breaks font rendering.
    // https://bugreports.qt.io/browse/QTBUG-64377
    //
    // NB: We can't use QGuiApplication::platformName() here because it is only
    // set once the QGuiApplication is created, which is too late to enable High DPI :(
    if (WMUtils::isRunningWindowManager()) {
#if QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
        // Enable High DPI support on Qt 5.x. It is always enabled on Qt 6.0
        QCoreApplication::setAttribute(Qt::AA_EnableHighDpiScaling);
#endif

#if QT_VERSION >= QT_VERSION_CHECK(5, 14, 0)
        // Enable fractional High DPI scaling on Qt 5.14 and later
        QGuiApplication::setHighDpiScaleFactorRoundingPolicy(Qt::HighDpiScaleFactorRoundingPolicy::PassThrough);
#endif
    }
    else {
#ifndef STEAM_LINK
        if (!qEnvironmentVariableIsSet("QT_QPA_PLATFORM")) {
            qInfo() << "Unable to detect Wayland or X11, so EGLFS will be used by default. Set QT_QPA_PLATFORM to override this.";
            qputenv("QT_QPA_PLATFORM", "eglfs");

            if (!qEnvironmentVariableIsSet("QT_QPA_EGLFS_ALWAYS_SET_MODE")) {
                qInfo() << "Setting display mode by default. Set QT_QPA_EGLFS_ALWAYS_SET_MODE=0 to override this.";

                // The UI doesn't appear on RetroPie without this option.
                qputenv("QT_QPA_EGLFS_ALWAYS_SET_MODE", "1");
            }

            if (!QFile("/dev/dri").exists()) {
                qWarning() << "Unable to find a KMSDRM display device!";
                qWarning() << "On the Raspberry Pi, you must enable the 'fake KMS' driver in raspi-config to use Moonlight outside of the GUI environment.";
            }
            else if (!qEnvironmentVariableIsSet("QT_QPA_EGLFS_KMS_CONFIG")) {
                // HACK: Remove this when Qt is fixed to properly check for display support before picking a card
                QString cardOverride = WMUtils::getDrmCardOverride();
                if (!cardOverride.isEmpty()) {
                    if (eglfsConfigFile.open()) {
                        qInfo() << "Overriding default Qt EGLFS card selection to" << cardOverride;
                        QTextStream(&eglfsConfigFile) << "{ \"device\": \"" << cardOverride << "\" }";
                        qputenv("QT_QPA_EGLFS_KMS_CONFIG", eglfsConfigFile.fileName().toUtf8());
                        eglfsConfigFile.close();
                    }
                }
            }
        }

        // EGLFS uses OpenGLES 2.0, so we will too. Some embedded platforms may not
        // even have working OpenGL implementations, so GLES is the only option.
        // See https://github.com/moonlight-stream/moonlight-qt/issues/868
        SDL_SetHint(SDL_HINT_RENDER_DRIVER, "opengles2");
#endif
    }

    bool forceGles;
    if (!Utils::getEnvironmentVariableOverride("FORCE_QT_GLES", &forceGles)) {
        forceGles = WMUtils::isRunningNvidiaProprietaryDriverX11() ||
                    !WMUtils::supportsDesktopGLWithEGL();
    }
    if (forceGles) {
        // The Nvidia proprietary driver causes Qt to render a black window when using
        // the default Desktop GL profile with EGL. AS a workaround, we default to
        // OpenGL ES when running on Nvidia on X11.
        // https://qt-project.atlassian.net/browse/QTBUG-106065
        QSurfaceFormat fmt;
        fmt.setRenderableType(QSurfaceFormat::OpenGLES);
        QSurfaceFormat::setDefaultFormat(fmt);
    }

    // Some ARM and RISC-V embedded devices don't have working GLX which can cause
    // SDL to fail to find a working OpenGL implementation at all. Let's force EGL
    // on all platforms for both SDL and Qt. This also avoids GLX-EGL interop issues
    // when trying to use EGL on the main thread after Qt uses GLX.
    SDL_SetHint(SDL_HINT_VIDEO_X11_FORCE_EGL, "1");
    qputenv("QT_XCB_GL_INTEGRATION", "xcb_egl");

#ifdef Q_OS_WIN32
    // Let us see the true VBlank rather than DWM's approximation. We do this here
    // because this API must be called before the first swapchain (which Qt will
    // create when the window is displayed). This is supported on Win11 22H2+.
    auto fnDXGIDisableVBlankVirtualization =
        (decltype(DXGIDisableVBlankVirtualization)*)GetProcAddress(GetModuleHandleW(L"dxgi.dll"),
                                                                   "DXGIDisableVBlankVirtualization");
    if (fnDXGIDisableVBlankVirtualization) {
        fnDXGIDisableVBlankVirtualization();
    }
#endif

#ifdef Q_OS_MACOS
    // This avoids using the default keychain for SSL, which may cause
    // password prompts on macOS.
    qputenv("QT_SSL_USE_TEMPORARY_KEYCHAIN", "1");
#endif

#if defined(Q_OS_WIN32) && QT_VERSION < QT_VERSION_CHECK(6, 0, 0)
    if (!qEnvironmentVariableIsSet("QT_OPENGL")) {
        // On Windows, use ANGLE so we don't have to load OpenGL
        // user-mode drivers into our app. OGL drivers (especially Intel)
        // seem to crash Moonlight far more often than DirectX.
        qputenv("QT_OPENGL", "angle");
    }
#endif

#if !defined(Q_OS_WIN32) || QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
    // Moonlight requires the non-threaded renderer because we depend
    // on being able to control the render thread by blocking in the
    // main thread (and pumping events from the main thread when needed).
    // That doesn't work with the threaded renderer which causes all
    // sorts of odd behavior depending on the platform.
    //
    // NB: Windows defaults to the "windows" non-threaded render loop on
    // Qt 5 and the threaded render loop on Qt 6.
    qputenv("QSG_RENDER_LOOP", "basic");
#endif

#if defined(Q_OS_DARWIN) && defined(QT_DEBUG) && !defined(HAVE_LIBPLACEBO_VULKAN)
    // Enable Metal valiation for debug builds without libplacebo
    //
    // The current MoltenVK driver as of Vulkan SDK 1.4.350 triggers Metal debug layer
    // violations on frame and overlay uploads like:
    // _validateReplaceRegion:252: failed assertion `Replace Region Validation
    // bytesPerRow(4803) must be a multiple of MTLPixelFormatBGRA8Unorm pixel bytes(4).
    qputenv("MTL_DEBUG_LAYER", "1");
    qputenv("MTL_SHADER_VALIDATION", "1");
#endif

    // We don't want system proxies to apply to us
    QNetworkProxyFactory::setUseSystemConfiguration(false);

    // Clear any default application proxy
    QNetworkProxy noProxy(QNetworkProxy::NoProxy);
    QNetworkProxy::setApplicationProxy(noProxy);

    // Register custom metatypes for use in signals
    qRegisterMetaType<NvApp>("NvApp");

    // Allow the display to sleep by default. We will manually use SDL_DisableScreenSaver()
    // and SDL_EnableScreenSaver() when appropriate. This hint must be set before
    // initializing the SDL video subsystem to have any effect.
    SDL_SetHint(SDL_HINT_VIDEO_ALLOW_SCREENSAVER, "1");

    // We use MMAL to render on Raspberry Pi, so we do not require DRM master.
    SDL_SetHint(SDL_HINT_KMSDRM_REQUIRE_DRM_MASTER, "0");

    // Use Direct3D 9Ex to avoid a deadlock caused by the D3D device being reset when
    // the user triggers a UAC prompt. This option controls the software/SDL renderer.
    // The DXVA2 renderer uses Direct3D 9Ex itself directly.
    SDL_SetHint(SDL_HINT_WINDOWS_USE_D3D9EX, "1");

    if (SDL_InitSubSystem(SDL_INIT_TIMER) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_TIMER) failed: %s",
                     SDL_GetError());
        return -1;
    }

#if defined(STEAM_LINK) || defined(Q_OS_WIN32)
    // Steam Link requires that we initialize video before creating our
    // QGuiApplication in order to configure the framebuffer correctly.
    //
    // We keep the video subsystem initialized on Windows because it's
    // much more costly to reinitialize than other platforms. It hurts
    // the settings page transition performance significantly.
    if (SDL_InitSubSystem(SDL_INIT_VIDEO) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "SDL_InitSubSystem(SDL_INIT_VIDEO) failed: %s",
                     SDL_GetError());
        return -1;
    }
#endif

    // Use atexit() to ensure SDL_Quit() is called. This avoids
    // racing with object destruction where SDL may be used.
    atexit(SDL_Quit);

    // Avoid the default behavior of changing the timer resolution to 1 ms.
    // We don't want this all the time that Moonlight is open. We will set
    // it manually when we start streaming.
    SDL_SetHint(SDL_HINT_TIMER_RESOLUTION, "0");

    // Disable minimize on focus loss by default. Users seem to want this off by default.
    SDL_SetHint(SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS, "0");

    // SDL 2.0.12 changes the default behavior to use the button label rather than the button
    // position as most other software does. Set this back to 0 to stay consistent with prior
    // releases of Moonlight.
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");

    // Disable relative mouse scaling to renderer size or logical DPI. We want to send
    // the mouse motion exactly how it was given to us.
    SDL_SetHint(SDL_HINT_MOUSE_RELATIVE_SCALING, "0");

    // Set our app name for SDL to use with PulseAudio and PipeWire. This matches what we
    // provide as our app name to libsoundio too. On SDL 2.0.18+, SDL_APP_NAME is also used
    // for screensaver inhibitor reporting.
    SDL_SetHint(SDL_HINT_AUDIO_DEVICE_APP_NAME, "Moonlight");
    SDL_SetHint(SDL_HINT_APP_NAME, "Moonlight");

    // SDL will try to lock the mouse cursor on Wayland if it's not visible in order to
    // support applications that assume they can warp the cursor (which isn't possible
    // on Wayland). We don't want this behavior because it interferes with seamless mouse
    // mode when toggling between windowed and fullscreen modes by unexpectedly locking
    // the mouse cursor.
    SDL_SetHint(SDL_HINT_VIDEO_WAYLAND_EMULATE_MOUSE_WARP, "0");

#ifdef QT_DEBUG
    // Allow thread naming using exceptions on debug builds. SDL doesn't use SEH
    // when throwing the exceptions, so we don't enable it for release builds out
    // of caution.
    SDL_SetHint(SDL_HINT_WINDOWS_DISABLE_THREAD_NAMING, "0");
#endif

    // Enable fast parameter checks on SDL 3.4.0+. We don't abuse the API by passing
    // incorrect objects, so we don't need additional expensive parameter checks.
    SDL_SetHint("SDL_INVALID_PARAM_CHECKS", "1");

    // Disable hotplug detection for SDL_GetKeyboards() and SDL_GetMice(). We don't
    // use this functionality and it can cause hangs when querying broken devices.
    SDL_SetHint("SDL_WINDOWS_DETECT_DEVICE_HOTPLUG", "0");

    // SDL3 supports offloading scaling to the Wayland compositor, which we take
    // advantage of in the GL_IS_SLOW case to help fillrate-limited GPUs. To stay
    // consistent with our own scaling logic, we need aspect ratio scaling which
    // KDE doesn't currently handle properly. As a compromise, we'll just enable
    // aspect ratio scaling in non-KDE environments.
    //
    // NB: We do not force SDL_VIDEO_WAYLAND_MODE_SCALING to "stretch" on KDE,
    // because SDL 3.6 has a workaround for KDE and switches the default to
    // "aspect" for all desktops.
    if (!qgetenv("XDG_CURRENT_DESKTOP").contains("KDE")) {
        SDL_SetHint("SDL_VIDEO_WAYLAND_MODE_SCALING", "aspect");
    }

    // Qt (and its platform plugins) never see the command line: QGuiApplication reads options
    // such as -platformpluginpath, -platformtheme or -plugin anywhere in argv, also after "--",
    // and loads plugins inside this constructor. The app's own parsers read the saved original
    // arguments below (StartupHardening::processArguments).
    static int qtArgc = 1;
    static char* qtArgv[] = { StartupHardening::safeQtArg0(argc, argv), nullptr };
    QGuiApplication app(qtArgc, qtArgv);

    QStringList droppedToolkitOptions;
    const QStringList appArguments = StartupHardening::withoutToolkitOptions(
                StartupHardening::processArguments(argc, argv), &droppedToolkitOptions);
    if (!droppedToolkitOptions.isEmpty()) {
        qWarning().noquote() << "Ignoring toolkit command-line options:" << droppedToolkitOptions.join(QStringLiteral(", "));
    }

    // Plugins only from the bundle's PlugIns folder (qt.conf already keeps Qt's own prefix
    // inside the bundle; this also drops the executable folder and any other search path)
    StartupHardening::restrictLibraryPaths();

#ifdef Q_OS_DARWIN
#if QT_VERSION >= QT_VERSION_CHECK(6, 1, 0)
    // Prefer OpenSSL over Apple SecureTransport (which lacks TLS 1.3 and ML-KEM)
    if (QSslSocket::availableBackends().contains(QStringLiteral("openssl"))) {
        QSslSocket::setActiveBackend(QStringLiteral("openssl"));
    }
#endif
    // macOS defaults "Keyboard navigation" to text fields and lists only, which
    // prevents Tab (and the gamepad navigation that synthesizes it) from moving
    // focus between non-text controls on the settings page. Force Tab to reach
    // all controls so keyboard and gamepad UI navigation work without requiring
    // the user to enable a system accessibility setting. Other platforms already
    // default to this behavior.
    app.styleHints()->setTabFocusBehavior(Qt::TabFocusAllControls);
#endif

#ifdef Q_OS_UNIX
    // Register signal handlers to arbitrate between SDL and Qt.
    // NB: This has to be done after the QGuiApplication is constructed to
    // ensure Qt has already installed its VT signals before we override
    // some of them with our own.
    configureSignalHandlers();
#endif

#ifdef Q_OS_WIN32
    // If we don't have stdout or stderr handles (which will normally be the case
    // since we're a /SUBSYSTEM:WINDOWS app), attach to our parent console and use
    // that for stdout and stderr.
    //
    // If we do have stdout or stderr handles, that means the user has used standard
    // handle redirection. In that case, we don't want to override those handles.
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        // If we didn't have an old stdout/stderr handle, use the new CONOUT$ handle
        if (IS_UNSPECIFIED_HANDLE(oldConOut)) {
            FILE* fp;
            if (freopen_s(&fp, "CONOUT$", "w", stdout) == 0) {
                setvbuf(fp, NULL, _IONBF, 0);
            }
            else {
                freopen_s(&fp, "NUL", "w", stdout);
            }
        }
        if (IS_UNSPECIFIED_HANDLE(oldConErr)) {
            FILE* fp;
            if (freopen_s(&fp, "CONOUT$", "w", stderr) == 0) {
                setvbuf(fp, NULL, _IONBF, 0);
            }
            else {
                freopen_s(&fp, "NUL", "w", stderr);
            }
        }
    }
#endif

    GlobalCommandLineParser parser;
    GlobalCommandLineParser::ParseResult commandLineParserResult = parser.parse(appArguments);
    switch (commandLineParserResult) {
    case GlobalCommandLineParser::ListRequested:
        // Don't log to the console since it will jumble the command output
        s_SuppressVerboseOutput = true;
        break;
    default:
        break;
    }

    SDL_version compileVersion;
    SDL_VERSION(&compileVersion);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Compiled with SDL %d.%d.%d",
                compileVersion.major, compileVersion.minor, compileVersion.patch);

    SDL_version runtimeVersion;
    SDL_GetVersion(&runtimeVersion);
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "Running with SDL %d.%d.%d",
                runtimeVersion.major, runtimeVersion.minor, runtimeVersion.patch);

    // If we're running under sdl2-compat, it may tell us the underlying SDL3 version
    const char* sdl3Version = SDL_GetHint("SDL3_VERSION");
    int sdl3VersionInt = 0;
    if (sdl3Version) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "SDL3 version: %s",
                    sdl3Version);

        // Parse the version into integer form
        QStringList list = QString(sdl3Version).split('.');
        Q_ASSERT(list.size() == 3);
        if (list.size() == 3) {
            sdl3VersionInt = SDL_VERSIONNUM(list.at(0).toInt(), list.at(1).toInt(), list.at(2).toInt());
        }
    }

    // SDL 3.4.0 and 3.4.2 have bugs in atomic KMSDRM support that break us,
    // so disable atomic on the affected SDL3 versions. Since not all versions
    // of sdl2-compat will set the SDL3_VERSION hint, we assume that versions
    // prior to 2.32.66 are affected (since that was released at the same time
    // as SDL 3.4.4 with the atomic fixes).
    if ((sdl3VersionInt != 0 && sdl3VersionInt < SDL_VERSIONNUM(3, 4, 4)) ||
            (runtimeVersion.patch >= 50 && runtimeVersion.patch < 66)) {
#if !defined(Q_OS_WIN32) && !defined(Q_OS_DARWIN)
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "Setting SDL_KMSDRM_ATOMIC=0 for older sdl2-compat/SDL3 version");
        SDL_SetHint("SDL_KMSDRM_ATOMIC", "0");
#endif
    }

    // Apply the initial translation based on user preference
    StreamingPreferences::get()->retranslate();

    // Trickily declare the translation for dialog buttons
    QCoreApplication::translate("QPlatformTheme", "&Yes");
    QCoreApplication::translate("QPlatformTheme", "&No");
    QCoreApplication::translate("QPlatformTheme", "OK");
    QCoreApplication::translate("QPlatformTheme", "Help");
    QCoreApplication::translate("QPlatformTheme", "Cancel");

    // After the QGuiApplication is created, the platform stuff will be initialized
    // and we can set the SDL video driver to match Qt.
    if (QGuiApplication::platformName() == "xcb") {
        qputenv("SDL_VIDEODRIVER", "x11");
    }
    else if (QGuiApplication::platformName().startsWith("wayland")) {
        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION, "Detected Wayland");
        qputenv("SDL_VIDEODRIVER", "wayland");
    }
#ifndef STEAM_LINK
    // Force use of the KMSDRM backend for SDL when using Qt platform plugins
    // that directly draw to the display without a windowing system.
    else if (QGuiApplication::platformName() == "eglfs" || QGuiApplication::platformName() == "linuxfb") {
        qputenv("SDL_VIDEODRIVER", "kmsdrm");
    }
#endif

#ifdef HAVE_DRM_MASTER_HOOKS
    // Only use the Qt-SDL DRM master interoperability hooks if Qt is using KMS
    g_DisableDrmHooks = QGuiApplication::platformName() != "eglfs";
#endif

#ifdef STEAM_LINK
    // Qt 5.9 from the Steam Link SDK is not able to load any fonts
    // since the Steam Link doesn't include any of the ones it looks
    // for. We know it has NotoSans so we will explicitly ask for that.
    if (app.font().family().isEmpty()) {
        qWarning() << "SL HACK: No default font - using NotoSans";

        QFont fon("NotoSans");
        app.setFont(fon);
    }

    // Move the mouse to the bottom right so it's invisible when using
    // gamepad-only navigation.
    QCursor().setPos(0xFFFF, 0xFFFF);
#elif !SDL_VERSION_ATLEAST(2, 0, 11) && defined(Q_OS_LINUX) && (defined(__arm__) || defined(__aarch64__))
    if (qgetenv("SDL_VIDEO_GL_DRIVER").isEmpty() && QGuiApplication::platformName() == "eglfs") {
        // Look for Raspberry Pi GLES libraries. SDL 2.0.10 and earlier needs some help finding
        // the correct libraries for the KMSDRM backend if not compiled with the RPI backend enabled.
        if (SDL_LoadObject("libbrcmGLESv2.so") != nullptr) {
            qputenv("SDL_VIDEO_GL_DRIVER", "libbrcmGLESv2.so");
        }
        else if (SDL_LoadObject("/opt/vc/lib/libbrcmGLESv2.so") != nullptr) {
            qputenv("SDL_VIDEO_GL_DRIVER", "/opt/vc/lib/libbrcmGLESv2.so");
        }
    }
#endif

#ifndef Q_OS_DARWIN
    // Set the window icon except on macOS where we want to keep the
    // modified macOS 11 style rounded corner icon.
    app.setWindowIcon(QIcon(":/res/moonlight.svg"));
#endif

    // This is necessary to show our icon correctly on Wayland
    app.setDesktopFileName("com.moonlight_stream.Moonlight");
    qputenv("SDL_VIDEO_WAYLAND_WMCLASS", "com.moonlight_stream.Moonlight");
    qputenv("SDL_VIDEO_X11_WMCLASS", "com.moonlight_stream.Moonlight");

    // Register our C++ types for QML
    qmlRegisterType<ComputerModel>("ComputerModel", 1, 0, "ComputerModel");
    qmlRegisterType<AppModel>("AppModel", 1, 0, "AppModel");
    qmlRegisterUncreatableType<Session>("Session", 1, 0, "Session", "Session cannot be created from QML");
    qmlRegisterSingletonType<ComputerManager>("ComputerManager", 1, 0,
                                              "ComputerManager",
                                              [](QQmlEngine* qmlEngine, QJSEngine*) -> QObject* {
                                                  return new ComputerManager(StreamingPreferences::get(qmlEngine));
                                              });
    qmlRegisterSingletonType<SystemProperties>("SystemProperties", 1, 0,
                                               "SystemProperties",
                                               [](QQmlEngine*, QJSEngine*) -> QObject* {
                                                   return new SystemProperties();
                                               });
    qmlRegisterSingletonType<SdlGamepadKeyNavigation>("SdlGamepadKeyNavigation", 1, 0,
                                                      "SdlGamepadKeyNavigation",
                                                      [](QQmlEngine* qmlEngine, QJSEngine*) -> QObject* {
                                                          return new SdlGamepadKeyNavigation(StreamingPreferences::get(qmlEngine));
                                                      });
    qmlRegisterSingletonType<StreamingPreferences>("StreamingPreferences", 1, 0,
                                                   "StreamingPreferences",
                                                   [](QQmlEngine* qmlEngine, QJSEngine*) -> QObject* {
                                                       return StreamingPreferences::get(qmlEngine);
                                                   });
    qmlRegisterSingletonType<StreamSessionManager>("StreamSessionManager", 1, 0,
                                                   "StreamSessionManager",
                                                   [](QQmlEngine* qmlEngine, QJSEngine*) -> QObject* {
                                                       auto* mgr = new StreamSessionManager();
                                                       QObject::connect(mgr, &StreamSessionManager::shortcutConflictReported,
                                                                        qmlEngine, [](const QString& conflictId) {
                                                           if (auto* ctrl = ShortcutConflictsController::instanceIfCreated()) {
                                                               ctrl->recordRuntimeConflict(conflictId);
                                                           }
                                                       });
                                                       return mgr;
                                                   });
    qmlRegisterSingletonType<ShortcutConflictsController>("ShortcutConflictsController", 1, 0,
                                                          "ShortcutConflictsController",
                                                          [](QQmlEngine*, QJSEngine*) -> QObject* {
                                                              return new ShortcutConflictsController();
                                                          });
    qmlRegisterSingletonType<UpdateManager>("UpdateManager", 1, 0,
                                            "UpdateManager",
                                            [](QQmlEngine*, QJSEngine*) -> QObject* {
                                                return new UpdateManager();
                                            });

    // Create the identity manager on the main thread
    try {
        IdentityManager::get();
    } catch (const std::runtime_error& error) {
        qCritical() << "Unable to load the pairing identity:" << error.what();
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Pairing identity unavailable", error.what(), nullptr);
        return 1;
    }

    // Use the Material theme paired with OS-following Light/Dark palette tokens
    QQuickStyle::setStyle("Material");

#if QT_VERSION >= QT_VERSION_CHECK(6, 5, 0)
    const bool systemDark = QGuiApplication::styleHints() &&
                            QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark;
#else
    const bool systemDark = false;
#endif
    qputenv("QT_QUICK_CONTROLS_MATERIAL_THEME", systemDark ? "Dark" : "Light");

    if (!qEnvironmentVariableIsSet("QT_QUICK_CONTROLS_MATERIAL_ACCENT")) {
        qputenv("QT_QUICK_CONTROLS_MATERIAL_ACCENT", systemDark ? "#58a6ff" : "#0969da");
    }
    if (!qEnvironmentVariableIsSet("QT_QUICK_CONTROLS_MATERIAL_VARIANT")) {
        qputenv("QT_QUICK_CONTROLS_MATERIAL_VARIANT", "Dense");
    }
    if (!qEnvironmentVariableIsSet("QT_QUICK_CONTROLS_MATERIAL_PRIMARY")) {
        qputenv("QT_QUICK_CONTROLS_MATERIAL_PRIMARY", systemDark ? "#1d2026" : "#f2f4f7");
    }

    class TintedImageProvider final : public QQuickImageProvider
    {
    public:
        TintedImageProvider() : QQuickImageProvider(QQuickImageProvider::Image) {}

        QImage requestImage(const QString& id, QSize* size, const QSize& requestedSize) override
        {
            const int slash = id.indexOf('/');
            if (slash <= 0) {
                return {};
            }
            const QColor tint('#' + id.left(slash));
            const QString resPath = QStringLiteral(":/") + id.mid(slash + 1);
            const QSize target = (requestedSize.isValid() && !requestedSize.isEmpty())
                                 ? requestedSize
                                 : QSize(48, 48);
            QImage base = QIcon(resPath).pixmap(target).toImage().convertToFormat(QImage::Format_ARGB32_Premultiplied);
            if (base.isNull()) {
                return {};
            }
            if (tint.isValid()) {
                QPainter painter(&base);
                painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
                painter.fillRect(base.rect(), tint);
            }
            if (size) {
                *size = base.size();
            }
            return base;
        }
    };

    QQmlApplicationEngine engine;
    // No QML Text/Image may ever load http(s) content (host strings are untrusted).
    QmlNetworkPolicy::install(engine);
    engine.addImageProvider(QStringLiteral("tinted"), new TintedImageProvider());
    QString initialView;
    QString initialTargetPc;
    bool hasGUI = true;

    switch (commandLineParserResult) {
    case GlobalCommandLineParser::NormalStartRequested:
        initialView = "qrc:/gui/PcView.qml";
        break;
    case GlobalCommandLineParser::StreamRequested:
        {
            initialView = "qrc:/gui/CliStartStreamSegue.qml";
            StreamingPreferences* preferences = StreamingPreferences::get();
            StreamCommandLineParser streamParser;
            streamParser.parse(appArguments, preferences);
            QString host    = streamParser.getHost();
            QString appName = streamParser.getAppName();
            initialTargetPc = NvComputer::sanitizeHostName(qEnvironmentVariable("MOONLIGHT_COMPUTER_NAME"));
            if (initialTargetPc.isEmpty() && !streamParser.isStreamWindowLaunch()) {
                initialTargetPc = NvComputer::sanitizeHostName(host);
            }
            auto launcher   = new CliStartStream::Launcher(host, appName, preferences, &app);
            launcher->setStreamWindowLaunch(streamParser.isStreamWindowLaunch());
            engine.rootContext()->setContextProperty("launcher", launcher);
            break;
        }
    case GlobalCommandLineParser::QuitRequested:
        {
            initialView = "qrc:/gui/CliQuitStreamSegue.qml";
            QuitCommandLineParser quitParser;
            quitParser.parse(appArguments);
            initialTargetPc = NvComputer::sanitizeHostName(qEnvironmentVariable("MOONLIGHT_COMPUTER_NAME"));
            if (initialTargetPc.isEmpty()) {
                initialTargetPc = NvComputer::sanitizeHostName(quitParser.getHost());
            }
            auto launcher = new CliQuitStream::Launcher(quitParser.getHost(), &app);
            engine.rootContext()->setContextProperty("launcher", launcher);
            break;
        }
    case GlobalCommandLineParser::PairRequested:
        {
            initialView = "qrc:/gui/CliPair.qml";
            PairCommandLineParser pairParser;
            pairParser.parse(appArguments);
            initialTargetPc = NvComputer::sanitizeHostName(qEnvironmentVariable("MOONLIGHT_COMPUTER_NAME"));
            if (initialTargetPc.isEmpty()) {
                initialTargetPc = NvComputer::sanitizeHostName(pairParser.getHost());
            }
            auto launcher = new CliPair::Launcher(pairParser.getHost(), pairParser.getPredefinedPin(), &app);
            engine.rootContext()->setContextProperty("launcher", launcher);
            break;
        }
    case GlobalCommandLineParser::ListRequested:
        {
            ListCommandLineParser listParser;
            listParser.parse(appArguments);
            auto launcher = new CliListApps::Launcher(listParser.getHost(), listParser, &app);
            launcher->execute(new ComputerManager(StreamingPreferences::get()));
            hasGUI = false;
            break;
        }
    }

    if (hasGUI) {
        const bool isGuiLaunch = (commandLineParserResult == GlobalCommandLineParser::NormalStartRequested);
        QPoint targetOrigin;
        const bool hasTargetScreen = !isGuiLaunch &&
                StreamWindowLaunch::parseTargetScreenOrigin(
                    qgetenv(StreamWindowLaunch::kTargetScreenXEnv),
                    qgetenv(StreamWindowLaunch::kTargetScreenYEnv),
                    targetOrigin);
        QScreen* matchedScreen = nullptr;
        bool hasInitialWindowPos = false;
        int initialWindowX = 0;
        int initialWindowY = 0;
        if (hasTargetScreen) {
            const QList<QScreen*> screens = QGuiApplication::screens();
            if (!screens.isEmpty()) {
                QVector<QRect> qtDisplayBounds;
                qtDisplayBounds.reserve(screens.size());
                for (QScreen* screen : screens) {
                    qtDisplayBounds.append(screen != nullptr ? screen->geometry() : QRect());
                }
                const int matchedIndex = StreamWindowLaunch::matchDisplayOrigin(targetOrigin, qtDisplayBounds, 0);
                matchedScreen = screens.at(matchedIndex);
                if (matchedScreen != nullptr) {
                    const QRect avail = matchedScreen->availableGeometry();
                    constexpr int kWinW = 640;
                    constexpr int kWinH = 240;
                    initialWindowX = avail.x() + std::max(0, (avail.width() - kWinW) / 2);
                    initialWindowY = avail.y() + std::max(0, (avail.height() - kWinH) / 2);
                    hasInitialWindowPos = true;
                }
            }
        }
        engine.rootContext()->setContextProperty("initialView", initialView);
        engine.rootContext()->setContextProperty("isGuiLaunch", isGuiLaunch);
        engine.rootContext()->setContextProperty("hasInitialWindowPos", hasInitialWindowPos);
        engine.rootContext()->setContextProperty("initialWindowX", initialWindowX);
        engine.rootContext()->setContextProperty("initialWindowY", initialWindowY);
        engine.rootContext()->setContextProperty("initialWindowTitle",
                                                 isGuiLaunch ? QString() : WindowActivation::formatPcWindowTitle(initialTargetPc));

        // Load the main.qml file
        engine.load(QUrl(QStringLiteral("qrc:/gui/main.qml")));
        if (engine.rootObjects().isEmpty())
            return -1;

        if (hasTargetScreen && matchedScreen != nullptr && !engine.rootObjects().isEmpty()) {
            if (auto* quickWin = qobject_cast<QQuickWindow*>(engine.rootObjects().first())) {
                if (quickWin->screen() != matchedScreen) {
                    quickWin->setScreen(matchedScreen);
                }
            }
        }

        // Startup smoke test hook (tests/smoke/macos-bundle-smoke.sh): only in portable mode,
        // where settings and the Keychain identity are isolated from the user's real ones.
        if (portableMode && qEnvironmentVariableIsSet("SDS_STARTUP_SMOKE_TEST")) {
            qInfo() << "SDS startup smoke test: main window loaded";
            // Pages created later (e.g. StreamSegue.qml with its QtQuick.Dialogs file picker,
            // created only when a stream starts) must resolve every import inside the bundle too.
            // Compiling a component resolves its imports without instantiating it.
            int compiledPages = 0;
            QDirIterator pages(QStringLiteral(":/gui"), {QStringLiteral("*.qml")}, QDir::Files);
            while (pages.hasNext()) {
                const QUrl url(QStringLiteral("qrc") + pages.next());
                QQmlComponent component(&engine, url);
                if (component.isError()) {
                    qWarning().noquote() << "SDS startup smoke test: failed to load component" << url.toString()
                                         << component.errorString();
                } else {
                    ++compiledPages;
                }
            }
            qInfo() << "SDS startup smoke test: compiled QML pages:" << compiledPages;
            QTimer::singleShot(3000, &app, [] {
                qInfo() << "SDS startup smoke test: quitting";
                QCoreApplication::quit();
            });
        }
    }

    if (hasGUI &&
        commandLineParserResult == GlobalCommandLineParser::StreamRequested &&
        qEnvironmentVariableIntValue("MOONLIGHT_CONTROL_PIPE") == 1) {
        std::thread(controlPipeReaderThread).detach();
    }

    int err = app.exec();

    {
        std::lock_guard<std::mutex> lock(controlPipeMutex());
        g_ControlPipeShutdown = true;
    }

    // Give worker tasks time to properly exit. Fixes PendingQuitTask
    // sometimes freezing and blocking process exit.
    QThreadPool::globalInstance()->waitForDone(30000);

    // Restore the default logger for all libraries before shutting down ours
#if SDL_VERSION_ATLEAST(3, 0, 0)
    SDL_SetLogOutputFunction(SDL_GetDefaultLogOutputFunction(), nullptr);
#else
    SDL_LogSetOutputFunction(oldSdlLogFn, oldSdlLogUserdata);
#endif
    qInstallMessageHandler(nullptr);
#ifdef HAVE_FFMPEG
    av_log_set_callback(av_log_default_callback);
#endif

    // We should not be in async logging mode anymore
    Q_ASSERT(g_AsyncLoggingEnabled == 0);

    // Wait for pending log messages to be printed
    s_LoggerThread.waitForDone();

#ifdef Q_OS_WIN32
    // Without an explicit flush, console redirection for the list command
    // doesn't work reliably (sometimes the target file contains no text).
    fflush(stderr);
    fflush(stdout);
#endif

    return err;
}
