// secure-desktop-stream client tests. Set SDS_TEST_ONLY to a suite name to run one suite.

#include <QByteArray>
#include <QSslSocket>
#include <QtGlobal>
#if defined(Q_OS_DARWIN)
#include <QCoreApplication>
#else
#include <QGuiApplication>
#endif

int runSanitizerTests(int argc, char** argv);
int runDownloadDirTests(int argc, char** argv);
int runClipboardTests(int argc, char** argv);
int runFileClipboardTests(int argc, char** argv);
int runControllerTests(int argc, char** argv);
int runSdsClientTests(int argc, char** argv);
int runFilePickerTests(int argc, char** argv);

int main(int argc, char** argv)
{
#if defined(Q_OS_DARWIN)
    QCoreApplication app(argc, argv);
#else
    qputenv("QT_QPA_PLATFORM", QByteArrayLiteral("offscreen"));
    QGuiApplication app(argc, argv);
#endif
#if defined(Q_OS_DARWIN) && QT_VERSION >= QT_VERSION_CHECK(6, 1, 0)
    if (QSslSocket::availableBackends().contains(QStringLiteral("openssl"))) {
        QSslSocket::setActiveBackend(QStringLiteral("openssl"));
    }
#endif

    const QByteArray only = qgetenv("SDS_TEST_ONLY");
    struct Suite
    {
        const char* name;
        int (*run)(int, char**);
    } suites[] = {
        { "sanitizer", runSanitizerTests },
        { "downloaddir", runDownloadDirTests },
        { "clipboard", runClipboardTests },
        { "fileclipboard", runFileClipboardTests },
        { "controller", runControllerTests },
        { "client", runSdsClientTests },
        { "filepicker", runFilePickerTests },
    };

    int failed = 0;
    for (const Suite& s : suites) {
        if (only.isEmpty() || only == s.name) {
            failed += s.run(argc, argv);
        }
    }
    return failed == 0 ? 0 : 1;
}
