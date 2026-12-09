// Static policy checks over the client sources: no references to the removed Internet
// services and no URL literals except an allowlist of user-clickable help links.

#include <QtTest>
#include <QDirIterator>
#include <QFileInfo>
#include <QRegularExpression>

#include "path.h"
#include "streaming/macfullscreenhints.h"
#include "tests.h"

namespace {

QString sourceRoot()
{
    const QString root = qEnvironmentVariable("SDS_SOURCE_ROOT");
    if (!root.isEmpty()) {
        return root;
    }
    const QString source = QFINDTESTDATA("tst_sourcepolicy.cpp");
    return source.isEmpty() ? QString() : QDir::cleanPath(QFileInfo(source).absolutePath() + "/../..");
}

QString readFile(const QString& path)
{
    QFile file(path);
    if (!file.open(QIODevice::ReadOnly)) {
        return QString();
    }
    return QString::fromUtf8(file.readAll());
}

// Removes // and /* */ comments from C, C++, Objective-C, QML and JavaScript source while
// keeping string and character literals intact. Newlines are preserved so line numbers stay valid.
QString stripComments(const QString& source)
{
    enum { Code, LineComment, BlockComment, DoubleQuoted, SingleQuoted, Template } state = Code;
    QString out;
    out.reserve(source.size());

    for (int i = 0; i < source.size(); i++) {
        QChar c = source[i];
        QChar next = i + 1 < source.size() ? source[i + 1] : QChar();

        switch (state) {
        case Code:
            if (c == '/' && next == '/') {
                state = LineComment;
                i++;
            }
            else if (c == '/' && next == '*') {
                state = BlockComment;
                i++;
            }
            else {
                if (c == '"') state = DoubleQuoted;
                else if (c == '\'') state = SingleQuoted;
                else if (c == '`') state = Template;
                out += c;
            }
            break;
        case LineComment:
            if (c == '\n') {
                state = Code;
                out += c;
            }
            break;
        case BlockComment:
            if (c == '*' && next == '/') {
                state = Code;
                i++;
            }
            else if (c == '\n') {
                out += c;
            }
            break;
        case DoubleQuoted:
        case SingleQuoted:
        case Template:
            out += c;
            if (c == '\\' && i + 1 < source.size()) {
                out += source[++i];
            }
            else if ((state == DoubleQuoted && c == '"') ||
                     (state == SingleQuoted && c == '\'') ||
                     (state == Template && c == '`')) {
                state = Code;
            }
            else if (c == '\n' && state != Template) {
                // Unterminated literal (e.g. an apostrophe in a preprocessor line)
                state = Code;
            }
            break;
        }
    }

    return out;
}

int lineOf(const QString& text, qsizetype offset)
{
    return text.left(offset).count('\n') + 1;
}

// All C/C++/Objective-C/QML/JS sources under app/ (excluding the gamepad DB submodule)
// For every line of comment-stripped `source` that contains `needle`: its 1-based line number
// and the preprocessor conditions active there (outermost first).
QList<QPair<int, QStringList>> conditionsAtUses(const QString& source, const QString& needle)
{
    QList<QPair<int, QStringList>> uses;
    QStringList conditions;
    const QStringList lines = source.split(QLatin1Char('\n'));
    for (int i = 0; i < lines.size(); ++i) {
        QString line = lines.at(i).trimmed();
        if (line.startsWith(QLatin1Char('#'))) {
            // "#  ifdef X" -> "#ifdef X"
            line = QLatin1Char('#') + line.mid(1).trimmed();
        }
        if (line.startsWith(QLatin1String("#if"))) {
            conditions.append(line);
            continue;
        }
        if (line.startsWith(QLatin1String("#elif")) || line.startsWith(QLatin1String("#else"))) {
            if (!conditions.isEmpty()) {
                conditions.last() = line;
            }
            continue;
        }
        if (line.startsWith(QLatin1String("#endif"))) {
            if (!conditions.isEmpty()) {
                conditions.removeLast();
            }
            continue;
        }
        if (line.contains(needle)) {
            uses.append({i + 1, conditions});
        }
    }
    return uses;
}

// Uses that sit under any preprocessor condition (line and condition), for rules that must
// hold on every platform.
QStringList conditionalUses(const QList<QPair<int, QStringList>>& uses)
{
    QStringList problems;
    for (const auto& use : uses) {
        if (!use.second.isEmpty()) {
            problems.append(QStringLiteral("line %1 under %2").arg(use.first).arg(use.second.join(QLatin1String(" / "))));
        }
    }
    return problems;
}

// True when one of the active conditions is exactly `#ifdef QT_TESTCASE_BUILDDIR` or
// `#if defined(QT_TESTCASE_BUILDDIR)` (unit-test builds only). Negations, #elif and #else
// branches and compound conditions never count.
bool underTestOnlyGuard(const QStringList& conditions)
{
    static const QRegularExpression guard(QStringLiteral(
        "^#\\s*(?:ifdef\\s+QT_TESTCASE_BUILDDIR|if\\s+defined\\s*\\(\\s*QT_TESTCASE_BUILDDIR\\s*\\))\\s*$"));
    for (const QString& condition : conditions) {
        if (guard.match(condition.trimmed()).hasMatch()) {
            return true;
        }
    }
    return false;
}

QStringList appSources()
{
    QStringList files;
    QDirIterator it(sourceRoot() + QStringLiteral("/app"),
                    {"*.c", "*.cpp", "*.h", "*.hpp", "*.m", "*.mm", "*.qml", "*.js"},
                    QDir::Files, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        QString path = it.next();
        if (!path.contains(QStringLiteral("/SDL_GameControllerDB/"))) {
            files.append(path);
        }
    }
    files.sort();
    return files;
}

// The moonlight-common-c sources the client's qmake project compiles, plus its headers
QStringList commonCSources(QStringList* listedSourcesOut = nullptr)
{
    const QString proDir = sourceRoot() + QStringLiteral("/moonlight-common-c");
    const QString commonDir = proDir + QStringLiteral("/moonlight-common-c");
    QString pro = readFile(proDir + QStringLiteral("/moonlight-common-c.pro"));

    QStringList files;
    QStringList listed;
    static const QRegularExpression entry(QStringLiteral("^\\s*\\$\\$(COMMON_C_DIR|ENET_DIR)/(\\S+\\.[ch])(?=\\s|$)"),
                                          QRegularExpression::MultilineOption);
    auto matches = entry.globalMatch(pro);
    while (matches.hasNext()) {
        auto match = matches.next();
        QString base = match.captured(1) == QStringLiteral("ENET_DIR") ? commonDir + QStringLiteral("/enet") : commonDir;
        listed.append(match.captured(2));
        files.append(base + QStringLiteral("/") + match.captured(2));
    }
    if (listedSourcesOut != nullptr) {
        *listedSourcesOut = listed;
    }

    for (const QString& dir : {commonDir + QStringLiteral("/src"), commonDir + QStringLiteral("/enet/include")}) {
        QDirIterator it(dir, {"*.h"}, QDir::Files, QDirIterator::Subdirectories);
        while (it.hasNext()) {
            files.append(it.next());
        }
    }

    files.removeDuplicates();
    files.sort();
    return files;
}

// Hosts and names of the removed Internet services. Matched case-insensitively against the
// full text, comments included.
const char* const kForbiddenPatterns[] = {
    "moonlight-stream\\.org",
    "conntest",
    "discord",
    "ipv4only\\.arpa",
    "\\bstun\\.[a-z0-9-]",   // stun.<host>, but not a sentence ending in "STUN."
};

// User-clickable help links (opened in the user's browser, never fetched by the client).
// They are only allowed in QML files.
const char* const kAllowedUrls[] = {
    "https://github.com/moonlight-stream/moonlight-docs/wiki/Setup-Guide",
    "https://github.com/moonlight-stream/moonlight-docs/wiki/Troubleshooting",
    "https://github.com/moonlight-stream/moonlight-docs/wiki/Fixing-Hardware-Decoding-Problems",
    "https://github.com/moonlight-stream/moonlight-docs/wiki/Gamepad-Mapping",
    "https://github.com/moonlight-stream/moonlight-qt/releases",
};

QStringList findForbiddenReferences(const QStringList& files)
{
    QStringList problems;
    for (const char* pattern : kForbiddenPatterns) {
        QRegularExpression re(QString::fromLatin1(pattern), QRegularExpression::CaseInsensitiveOption);
        for (const QString& file : files) {
            QString text = readFile(file);
            auto matches = re.globalMatch(text);
            while (matches.hasNext()) {
                auto match = matches.next();
                problems.append(QStringLiteral("%1:%2: %3").arg(file).arg(lineOf(text, match.capturedStart())).arg(match.captured()));
            }
        }
    }
    return problems;
}

// Upstream's Path::readDataFile()/getDataFilePath() looked in the user-writable cache folder
// and the working directory before the built-in copy. Shaders, the overlay font and the
// gamepad mapping database must only come from Path::readBuiltinDataFile(), so any use of the
// old lookup is a violation.
QStringList findUnexpectedReadDataFileCalls(const QStringList& files)
{
    static const QRegularExpression call(QStringLiteral("\\b(?:readDataFile|getDataFilePath)\\s*\\([^)]*\\)"));
    QStringList problems;
    for (const QString& file : files) {
        const QString code = stripComments(readFile(file));
        auto matches = call.globalMatch(code);
        while (matches.hasNext()) {
            auto match = matches.next();
            problems.append(QStringLiteral("%1:%2: %3").arg(file).arg(lineOf(code, match.capturedStart())).arg(match.captured()));
        }
    }
    return problems;
}


// QML text safety policy. Host-supplied strings (host, adapter and app names, host errors)
// must never be interpreted as markup: AutoText turns "<img src=...>" into an image load (and
// in a Controls 2 MenuItem label it crashes Qt Quick). The rules:
//  1. Label/Text whose text is not a static (translated) string literal sets
//     textFormat: Text.PlainText.
//  2. A Controls 2 control's text (and a dialog's, menu's or group box's title) only uses
//     trusted UI state (translated literals, preferences, model.online/running/...) unless the
//     control has a contentItem Text/Label with Text.PlainText. (NavigableMessageDialog's
//     text is an alias for its own plain-text label, so rule 1 covers it.)
//  3. Every ComboBox has a delegate with a plain-text contentItem (AutoResizingComboBox does;
//     all combo boxes are AutoResizingComboBox).
//  4. A ListModel that is not the model of such a combo box is only filled with trusted
//     values (model-fed strings end up in controls).
QStringList findUnsafeQmlText(const QStringList& files)
{
    static const QRegularExpression elementOpen(QStringLiteral("^\\s*(?:([\\w.]+)\\s*:\\s*)?([A-Z]\\w*)\\s*\\{"));
    static const QRegularExpression textProp(QStringLiteral("(?<![\\w.])text\\s*:(.*)$"));
    static const QRegularExpression titleProp(QStringLiteral("(?<![\\w.])title\\s*:(.*)$"));
    static const QRegularExpression plainText(QStringLiteral("(?<![\\w.])textFormat\\s*:\\s*Text\\.PlainText\\b"));
    static const QRegularExpression idProp(QStringLiteral("(?:^|[{;])\\s*id\\s*:\\s*(\\w+)"));
    static const QRegularExpression staticExpr(QStringLiteral(
        "^(?:\\s|\\+|qsTr\\(\\s*\"(?:[^\"\\\\%]|\\\\.)*\"\\s*\\)|\"(?:[^\"\\\\]|\\\\.)*\")+$"));
    static const QRegularExpression continues(QStringLiteral("(?:[+?:(,]|&&|\\|\\|)\\s*$"));
    static const QRegularExpression stringLiteral(QStringLiteral("\"(?:[^\"\\\\]|\\\\.)*\"|'(?:[^'\\\\]|\\\\.)*'"));
    static const QRegularExpression identifier(QStringLiteral("(\\.\\s*)?([A-Za-z_]\\w*(?:\\.[A-Za-z_]\\w*)*)"));
    static const QRegularExpression modelCall(QStringLiteral("\\b(\\w+)\\.(?:append|insert|set|setProperty)\\s*\\((.*)$"));

    static const QSet<QString> controlTypes = {
        QStringLiteral("Button"), QStringLiteral("CheckBox"), QStringLiteral("RadioButton"),
        QStringLiteral("Switch"), QStringLiteral("MenuItem"), QStringLiteral("NavigableMenuItem"),
        QStringLiteral("ItemDelegate"), QStringLiteral("NavigableItemDelegate"),
        QStringLiteral("ToolButton"), QStringLiteral("NavigableToolButton"), QStringLiteral("TabButton"),
        QStringLiteral("RoundButton"), QStringLiteral("DelayButton"), QStringLiteral("CheckDelegate"),
        QStringLiteral("RadioDelegate"), QStringLiteral("SwitchDelegate"), QStringLiteral("MenuBarItem"),
    };
    static const QSet<QString> titledTypes = {
        QStringLiteral("Dialog"), QStringLiteral("NavigableDialog"), QStringLiteral("NavigableMessageDialog"),
        QStringLiteral("ErrorMessageDialog"), QStringLiteral("GroupBox"), QStringLiteral("Menu"),
        QStringLiteral("NavigableMenu"), QStringLiteral("Page"),
    };
    static const QRegularExpression propertyDecl(QStringLiteral("^\\s*(?:readonly\\s+)?property\\b"));
    static const QSet<QString> comboTypes = { QStringLiteral("ComboBox"), QStringLiteral("AutoResizingComboBox") };
    // Trusted values: translations, client preferences/properties and boolean model state
    static const QSet<QString> trustedRoots = {
        QStringLiteral("qsTr"), QStringLiteral("StreamingPreferences"), QStringLiteral("SystemProperties"),
        QStringLiteral("Math"), QStringLiteral("true"), QStringLiteral("false"), QStringLiteral("null"),
        QStringLiteral("undefined"),
    };
    static const QSet<QString> trustedChains = {
        QStringLiteral("model.online"), QStringLiteral("model.running"), QStringLiteral("model.paired"),
        QStringLiteral("model.busy"), QStringLiteral("model.fileClipboardApproved"),
        QStringLiteral("model.statusUnknown"), QStringLiteral("model.wakeable"),
    };
    static const QSet<QString> trustedMethods = {
        QStringLiteral("arg"), QStringLiteral("toFixed"), QStringLiteral("toString"),
    };

    auto isTrusted = [&](const QString& expression) {
        QString expr = expression;
        expr.replace(stringLiteral, QStringLiteral("\"\""));
        auto it = identifier.globalMatch(expr);
        while (it.hasNext()) {
            const auto m = it.next();
            const QString chain = m.captured(2);
            if (!m.captured(1).isEmpty()) {
                if (!trustedMethods.contains(chain)) {
                    return false;
                }
                continue;
            }
            if (!trustedChains.contains(chain) && !trustedRoots.contains(chain.section(QLatin1Char('.'), 0, 0))) {
                return false;
            }
        }
        return true;
    };

    struct Element
    {
        QString type;
        QString prefix;   // "contentItem", "delegate", "model", ...
        int balance = 0;
        QList<int> lines;
        bool plainContent = false;   // has contentItem: Text/Label { textFormat: Text.PlainText }
        bool plainDelegate = false;  // has delegate: <control with plain contentItem>
        QString parentType;
    };

    QStringList problems;
    for (const QString& file : files) {
        if (!file.endsWith(QStringLiteral(".qml"))) {
            continue;
        }
        const QStringList lines = stripComments(readFile(file)).split(QLatin1Char('\n'));
        QList<Element> stack;
        QSet<QString> listModels;
        QSet<QString> comboModels;

        auto expressionAt = [&](int ln, const QString& first) {
            QString expr = first.trimmed();
            for (int next = ln + 1; continues.match(expr).hasMatch() && next < lines.size(); ++next) {
                expr += QLatin1Char(' ') + lines[next].trimmed();
            }
            while (expr.endsWith(QLatin1Char('}')) || expr.endsWith(QLatin1Char(';'))) {
                expr.chop(1);
                expr = expr.trimmed();
            }
            return expr;
        };
        auto report = [&](int ln, const QString& what, const QString& expr) {
            problems.append(QStringLiteral("%1:%2: %3: %4").arg(file).arg(ln + 1).arg(what, expr.left(80)));
        };

        auto finish = [&](const Element& el) -> bool {
            bool hasPlain = false;
            QString id;
            for (int ln : el.lines) {
                hasPlain = hasPlain || plainText.match(lines[ln]).hasMatch();
                const auto idm = idProp.match(lines[ln]);
                if (idm.hasMatch()) {
                    id = idm.captured(1);
                }
            }
            const bool isTextItem = el.type == QLatin1String("Label") || el.type == QLatin1String("Text");
            if (el.type == QLatin1String("ListModel") && !id.isEmpty()) {
                listModels.insert(id);
                if (el.prefix == QLatin1String("model") && comboTypes.contains(el.parentType)) {
                    comboModels.insert(id);
                }
            }
            for (int ln : el.lines) {
                if (propertyDecl.match(lines[ln]).hasMatch()) {
                    continue;
                }
                const auto t = textProp.match(lines[ln]);
                if (t.hasMatch()) {
                    const QString expr = expressionAt(ln, t.captured(1));
                    if (isTextItem && !hasPlain && (expr.isEmpty() || !staticExpr.match(expr).hasMatch())) {
                        report(ln, el.type + QStringLiteral(" text without Text.PlainText"), expr);
                    }
                    else if (controlTypes.contains(el.type) && !el.plainContent && !isTrusted(expr)) {
                        report(ln, el.type + QStringLiteral(" text from untrusted data"), expr);
                    }
                }
                const auto ti = titleProp.match(lines[ln]);
                if (ti.hasMatch() && titledTypes.contains(el.type)) {
                    const QString expr = expressionAt(ln, ti.captured(1));
                    if (!isTrusted(expr)) {
                        report(ln, el.type + QStringLiteral(" title from untrusted data"), expr);
                    }
                }
            }
            if (el.type == QLatin1String("ComboBox") && !el.plainDelegate) {
                report(el.lines.value(0), QStringLiteral("ComboBox without a plain-text delegate"), QString());
            }
            return isTextItem && hasPlain;
        };

        for (int i = 0; i < lines.size(); ++i) {
            const QString& line = lines[i];
            const auto open = elementOpen.match(line);
            if (open.hasMatch()) {
                Element el;
                el.type = open.captured(2);
                el.prefix = open.captured(1);
                el.parentType = stack.isEmpty() ? QString() : stack.last().type;
                stack.append(el);
            }
            if (!stack.isEmpty()) {
                stack.last().lines.append(i);
            }
            QChar quote;
            for (int c = 0; c < line.size(); ++c) {
                const QChar ch = line[c];
                if (!quote.isNull()) {
                    if (ch == QLatin1Char('\\')) {
                        ++c;
                    }
                    else if (ch == quote) {
                        quote = QChar();
                    }
                    continue;
                }
                if (ch == QLatin1Char('"') || ch == QLatin1Char('\'')) {
                    quote = ch;
                }
                else if (ch == QLatin1Char('{') && !stack.isEmpty()) {
                    ++stack.last().balance;
                }
                else if (ch == QLatin1Char('}') && !stack.isEmpty()) {
                    if (--stack.last().balance <= 0) {
                        const Element done = stack.takeLast();
                        const bool plainTextItem = finish(done);
                        if (!stack.isEmpty()) {
                            if (done.prefix == QLatin1String("contentItem") && plainTextItem) {
                                stack.last().plainContent = true;
                            }
                            if (done.prefix == QLatin1String("delegate") && (done.plainContent || plainTextItem)) {
                                stack.last().plainDelegate = true;
                            }
                        }
                    }
                }
            }
        }

        // Rule 4: filling a ListModel that does not feed a plain-delegate combo box
        for (int i = 0; i < lines.size(); ++i) {
            const auto m = modelCall.match(lines[i]);
            if (!m.hasMatch() || !listModels.contains(m.captured(1)) || comboModels.contains(m.captured(1))) {
                continue;
            }
            QString args = m.captured(2);
            for (int next = i + 1; args.count(QLatin1Char('(')) + 1 > args.count(QLatin1Char(')')) && next < lines.size(); ++next) {
                args += QLatin1Char(' ') + lines[next].trimmed();
            }
            // Object keys are not values
            args.replace(QRegularExpression(QStringLiteral("([{,]\\s*)[\"']?\\w+[\"']?\\s*:(?!:)")), QStringLiteral("\\1"));
            if (!isTrusted(args)) {
                report(i, m.captured(1) + QStringLiteral(" filled with untrusted data"), args);
            }
        }
    }
    return problems;
}

QStringList findUnexpectedUrls(const QStringList& files, bool allowHelpLinksInQml)
{
    static const QRegularExpression url(QStringLiteral("https?://[^\\s\"'`)<>]*"),
                                        QRegularExpression::CaseInsensitiveOption);
    QStringList allowed;
    for (const char* u : kAllowedUrls) {
        allowed.append(QString::fromLatin1(u));
    }

    QStringList problems;
    for (const QString& file : files) {
        QString code = stripComments(readFile(file));
        bool isQml = file.endsWith(QStringLiteral(".qml"));
        auto matches = url.globalMatch(code);
        while (matches.hasNext()) {
            auto match = matches.next();
            if (allowHelpLinksInQml && isQml && allowed.contains(match.captured())) {
                continue;
            }
            problems.append(QStringLiteral("%1:%2: %3").arg(file).arg(lineOf(code, match.capturedStart())).arg(match.captured()));
        }
    }
    return problems;
}

}

class TestSourcePolicy : public QObject
{
    Q_OBJECT

private slots:
    void initTestCase()
    {
        qInfo() << "Source root:" << sourceRoot();
        QVERIFY2(QFile::exists(sourceRoot() + QStringLiteral("/app/app.pro")), qPrintable(sourceRoot()));
    }

    void commentStripperKeepsLiteralsAndDropsComments()
    {
        QString source = QStringLiteral(
                    "a = \"http://kept.example\"; // http://dropped.example\n"
                    "/* https://dropped.example\n */ b = 'x'; c = \"// not a comment\";\n"
                    "d = \"esc\\\"aped // still string\"; // don't\n"
                    "e = `tmpl http://kept2.example`;\n");
        QString stripped = stripComments(source);
        QVERIFY(stripped.contains(QStringLiteral("http://kept.example")));
        QVERIFY(stripped.contains(QStringLiteral("http://kept2.example")));
        QVERIFY(stripped.contains(QStringLiteral("// not a comment")));
        QVERIFY(stripped.contains(QStringLiteral("// still string")));
        QVERIFY(!stripped.contains(QStringLiteral("dropped")));
        QVERIFY(!stripped.contains(QStringLiteral("don't")));
        QCOMPARE(stripped.count('\n'), source.count('\n'));
    }

    void scannerDetectsViolations()
    {
        // Guard against a scanner that silently matches nothing
        QTemporaryDir dir;
        QString path = dir.filePath(QStringLiteral("bad.cpp"));
        QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("// see https://example.org/doc\n"
                   "QUrl u(\"https://moonlight-stream.org/updates/qt.json\");\n"
                   "LiFindExternalAddressIP4(\"STUN.example.net\", 3478, &a);\n");
        file.close();

        QCOMPARE(findForbiddenReferences({path}).size(), 2);
        QStringList urls = findUnexpectedUrls({path}, true);
        QCOMPARE(urls.size(), 1);
        QVERIFY(urls.first().endsWith(QStringLiteral("https://moonlight-stream.org/updates/qt.json")));

        // Help links are only accepted in QML
        QString cppWithHelpLink = dir.filePath(QStringLiteral("help.cpp"));
        QFile helpFile(cppWithHelpLink);
        QVERIFY(helpFile.open(QIODevice::WriteOnly));
        helpFile.write(QByteArray("const char* u = \"") + kAllowedUrls[0] + "\";\n");
        helpFile.close();
        QCOMPARE(findUnexpectedUrls({cppWithHelpLink}, true).size(), 1);
    }

    void appSourcesHaveNoRemovedServices()
    {
        QStringList files = appSources();
        QVERIFY2(files.size() > 100, qPrintable(QString::number(files.size())));
        QStringList problems = findForbiddenReferences(files);
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void appSourcesHaveOnlyAllowlistedUrls()
    {
        QStringList problems = findUnexpectedUrls(appSources(), true);
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void commonCSourcesHaveNoRemovedServicesOrUrls()
    {
        QStringList files = commonCSources();
        QVERIFY2(files.size() > 30, qPrintable(QString::number(files.size())));
        for (const QString& file : files) {
            QVERIFY2(QFile::exists(file), qPrintable(file));
        }

        QStringList problems = findForbiddenReferences(files);
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));

        problems = findUnexpectedUrls(files, false);
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void commonCProjectOmitsStunAndConnectionTester()
    {
        QStringList listed;
        commonCSources(&listed);
        QVERIFY(listed.contains(QStringLiteral("src/Connection.c")));
        QVERIFY(listed.contains(QStringLiteral("src/PortFlags.c")));
        QVERIFY(!listed.contains(QStringLiteral("src/SimpleStun.c")));
        QVERIFY(!listed.contains(QStringLiteral("src/ConnectionTester.c")));

        const QString src = sourceRoot() + QStringLiteral("/moonlight-common-c/moonlight-common-c/src/");
        QVERIFY(!QFile::exists(src + QStringLiteral("SimpleStun.c")));
        QVERIFY(!QFile::exists(src + QStringLiteral("ConnectionTester.c")));

        QString header = readFile(src + QStringLiteral("Limelight.h"));
        QVERIFY(!header.isEmpty());
        QVERIFY(!stripComments(header).contains(QStringLiteral("LiFindExternalAddressIP4")));
        QVERIFY(!stripComments(header).contains(QStringLiteral("LiTestClientConnectivity")));
    }

    void qmlShowsDynamicTextAsPlainText()
    {
        // Security review finding 4 and re-review: host-controlled strings are always rendered
        // as plain text, in labels, Controls 2 controls, combo box items and model-fed text
        const QStringList qml = appSources().filter(QRegularExpression(QStringLiteral("\\.qml$")));
        QVERIFY2(qml.size() > 10, qPrintable(QString::number(qml.size())));
        QStringList problems = findUnsafeQmlText(qml);
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));

        // The engine-wide guard is installed before any QML is loaded
        const QString mainCpp = stripComments(readFile(sourceRoot() + QStringLiteral("/app/main.cpp")));
        const qsizetype install = mainCpp.indexOf(QStringLiteral("QmlNetworkPolicy::install(engine)"));
        QVERIFY(install > 0);
        QVERIFY(install < mainCpp.indexOf(QStringLiteral("engine.load(")));

        // Guard against a scanner that silently matches nothing
        QTemporaryDir dir;
        const QString bad = dir.filePath(QStringLiteral("Bad.qml"));
        QFile file(bad);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("Item {\n"
                   "    Label { text: model.name }\n"
                   "    Label {\n"
                   "        text: qsTr(\"Remove %1?\").arg(pcName)\n"
                   "    }\n"
                   "    Text {\n"
                   "        text: qsTr(\"Static\") +\n"
                   "              hostName\n"
                   "    }\n"
                   "    Label { text: hostName; textFormat: Text.PlainText }\n"
                   "    Label {\n"
                   "        textFormat: Text.PlainText\n"
                   "        text: hostName\n"
                   "    }\n"
                   "    Label { text: qsTr(\"Static {braces}\") }\n"
                   "    Button { text: model.name; ToolTip.text: model.name }\n"
                   "    MenuItem { text: qsTr(\"PC Status: %1\").arg(model.online ? qsTr(\"On\") : qsTr(\"Off\")) }\n"
                   "    Button { text: qsTr(\"Default (%1)\").arg(StreamingPreferences.bitrate / 1000) }\n"
                   "    MenuItem {\n"
                   "        text: adapter.name\n"
                   "        contentItem: Text { text: parent.text; textFormat: Text.PlainText }\n"
                   "    }\n"
                   "    NavigableDialog { title: pcName }\n"
                   "    ComboBox { model: [\"a\"] }\n"
                   "    ComboBox {\n"
                   "        delegate: ItemDelegate {\n"
                   "            text: modelData\n"
                   "            contentItem: Label { text: parent.text; textFormat: Text.PlainText }\n"
                   "        }\n"
                   "    }\n"
                   "    AutoResizingComboBox {\n"
                   "        model: ListModel { id: comboModel }\n"
                   "    }\n"
                   "    ListModel { id: looseModel }\n"
                   "    function fill() {\n"
                   "        comboModel.append({ \"text\": adapter.name })\n"
                   "        looseModel.append({ \"text\": qsTr(\"Fixed\") })\n"
                   "        looseModel.append({ \"text\": adapter.name, \"id\": 3 })\n"
                   "    }\n"
                   "}\n");
        file.close();
        problems = findUnsafeQmlText({bad});
        QVERIFY2(problems.size() == 7, qPrintable(problems.join('\n')));
    }

    void qmlDiskCacheIsNeverUsed()
    {
        // Re-review 2: cached QML bytecode is trusted by URL and source MD5 only, so the client
        // turns the disk cache off before its engine exists and never points it anywhere.
        const QString mainCpp = stripComments(readFile(sourceRoot() + QStringLiteral("/app/main.cpp")));
        const qsizetype disable = mainCpp.indexOf(QStringLiteral("QmlNetworkPolicy::disableDiskCache()"));
        const qsizetype engine = mainCpp.indexOf(QStringLiteral("QQmlApplicationEngine engine"));
        QVERIFY2(disable > 0, "main.cpp must call QmlNetworkPolicy::disableDiskCache()");
        QVERIFY(engine > 0);
        QVERIFY2(disable < engine, "the QML disk cache must be disabled before the engine is created");

        const QString policy = stripComments(readFile(sourceRoot() + QStringLiteral("/app/gui/qmlnetworkpolicy.cpp")));
        QVERIFY(policy.contains(QStringLiteral("qputenv(\"QML_DISABLE_DISK_CACHE\", \"1\")")));
        QVERIFY(policy.contains(QStringLiteral("qunsetenv(\"QML_FORCE_DISK_CACHE\")")));
        // Re-review 3: Qt Quick's graphics pipeline cache is a plantable on-disk cache too
        QVERIFY(policy.contains(QStringLiteral("qputenv(\"QSG_RHI_DISABLE_DISK_CACHE\", \"1\")")));
        QVERIFY(policy.contains(QStringLiteral("qunsetenv(\"QSG_RHI_PIPELINE_CACHE_LOAD\")")));
        QVERIFY(policy.contains(QStringLiteral("qunsetenv(\"QSG_RHI_PIPELINE_CACHE_SAVE\")")));

        // Nothing re-enables the cache or chooses a cache folder for it
        static const QRegularExpression enable(QStringLiteral(
            "qputenv\\(\\s*\"(?:QML_(?:DISK_CACHE_PATH|FORCE_DISK_CACHE|DISK_CACHE)|QSG_RHI_PIPELINE_CACHE_(?:LOAD|SAVE))\""
            "|getQmlCacheDir|qmlcache|setPipelineCache(?:Load|Save)File|setAutomaticPipelineCache"));
        QStringList problems;
        for (const QString& file : appSources()) {
            const QString code = stripComments(readFile(file));
            auto it = enable.globalMatch(code);
            while (it.hasNext()) {
                const auto m = it.next();
                problems.append(QStringLiteral("%1:%2: %3").arg(file).arg(lineOf(code, m.capturedStart())).arg(m.captured()));
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void startupHardeningRunsFirst()
    {
        // Re-review 3: the ad-hoc signed bundle needs disable-library-validation, so nothing
        // may run before the environment is scrubbed and OpenSSL is locked down, and plugins
        // are restricted to the bundle as soon as the application object exists.
        const QString mainCpp = stripComments(readFile(sourceRoot() + QStringLiteral("/app/main.cpp")));
        const qsizetype mainAt = mainCpp.indexOf(QStringLiteral("int main(int argc, char *argv[])"));
        QVERIFY(mainAt > 0);
        const qsizetype bodyAt = mainCpp.indexOf(QLatin1Char('{'), mainAt) + 1;
        const QString body = mainCpp.mid(bodyAt);
        // macOS bundle only: there the bundle needs disable-library-validation; on other
        // platforms the scrub would break legitimate setups
        static const QRegularExpression firstTwo(QStringLiteral(
            "^\\s*#ifdef Q_OS_DARWIN\\s*if \\(StartupHardening::runningFromMacBundle\\(\\)\\) \\{"
            "\\s*StartupHardening::scrubEnvironment\\(\\);\\s*StartupHardening::lockDownOpenSsl\\(\\);"
            "\\s*\\}\\s*#endif"));
        QVERIFY2(firstTwo.match(body).hasMatch(),
                 "main() must start with the macOS-bundle-only scrub and OpenSSL lock-down");
        QCOMPARE(body.count(QStringLiteral("StartupHardening::scrubEnvironment()")), 1);

        // (Qt gets argv[0] only: review F3, qtNeverSeesTheCommandLine)
        const qsizetype app = body.indexOf(QStringLiteral("QGuiApplication app(qtArgc, qtArgv);"));
        const qsizetype restrict = body.indexOf(QStringLiteral("StartupHardening::restrictLibraryPaths();"));
        const qsizetype engine = body.indexOf(QStringLiteral("QQmlApplicationEngine engine"));
        QVERIFY(app > 0);
        QVERIFY2(restrict > app, "restrictLibraryPaths() must follow the QGuiApplication");
        QVERIFY2(restrict < engine, "restrictLibraryPaths() must precede the QML engine");
        // Qt Quick is pinned to Metal and the shader disk cache is off before the app exists
        const qsizetype metal = body.indexOf(QStringLiteral("QQuickWindow::setGraphicsApi(QSGRendererInterface::Metal);"));
        const qsizetype shaderCache = body.indexOf(QStringLiteral("QCoreApplication::setAttribute(Qt::AA_DisableShaderDiskCache);"));
        QVERIFY2(metal > 0 && metal < app, "Qt Quick must be pinned to Metal before the QGuiApplication");
        QVERIFY2(shaderCache > 0 && shaderCache < app, "AA_DisableShaderDiskCache must be set before the QGuiApplication");

        // Nothing between the application object and the restriction may load a plugin
        const QString between = body.mid(app, restrict - app);
        static const QRegularExpression pluginUse(QStringLiteral("QSslSocket|QQml|QImageReader|QPluginLoader|QLibrary\\b|SDL_Init"));
        QVERIFY2(!between.contains(pluginUse), qPrintable(between));
    }

    void shadersLoadOnlyFromBuiltinResources()
    {
        // Security review finding 5 and re-review: a shader, the overlay font or the gamepad
        // mapping database planted in the user-writable cache folder or the working directory
        // must never be loaded by the hardened process.
        QStringList problems = findUnexpectedReadDataFileCalls(appSources());
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));

        // Guard against a scanner that silently matches nothing
        QTemporaryDir dir;
        const QString bad = dir.filePath(QStringLiteral("shader.mm"));
        QFile file(bad);
        QVERIFY(file.open(QIODevice::WriteOnly));
        file.write("QByteArray src = Path::readDataFile(\"sds_lossless.metal\");\n"
                   "m_FontData(Path::readDataFile(\"ModeSeven.ttf\"));\n"
                   "QFile f(Path::getDataFilePath(\"gamecontrollerdb.txt\"));\n"
                   "QByteArray ok = Path::readBuiltinDataFile(QStringLiteral(\"ModeSeven.ttf\"));\n"
                   "// Path::readDataFile(\"commented.metal\")\n");
        file.close();
        QCOMPARE(findUnexpectedReadDataFileCalls({bad}).size(), 3);
    }

    void builtinDataFileIgnoresPlantedCopies()
    {
        Path::initialize(false);
        const QString name = QStringLiteral("sds_builtin_probe.txt");
        const QString plantedOnly = QStringLiteral("sds_planted_only_probe.metal");
        const QString cacheDir = Path::getCacheFileInfo(name).absolutePath();
        QVERIFY(QDir().mkpath(cacheDir));
        const QStringList planted = {
            QDir(cacheDir).absoluteFilePath(name),
            QDir(cacheDir).absoluteFilePath(plantedOnly),
            QDir::current().absoluteFilePath(name),
            QDir::current().absoluteFilePath(plantedOnly),
        };
        for (const QString& path : planted) {
            QFile f(path);
            QVERIFY2(f.open(QIODevice::WriteOnly | QIODevice::Truncate), qPrintable(path));
            f.write("planted-by-another-app\n");
        }

        const QByteArray builtin = Path::readBuiltinDataFile(name);
        const QByteArray plantedRead = Path::readBuiltinDataFile(plantedOnly);
        const QByteArray traversal = Path::readBuiltinDataFile(QStringLiteral("../") + name);
        for (const QString& path : planted) {
            QFile::remove(path);
        }

        QCOMPARE(builtin, QByteArray("builtin-probe-embedded\n"));
        QVERIFY(plantedRead.isEmpty());
        QVERIFY(traversal.isEmpty());
        QVERIFY(Path::readBuiltinDataFile(QString()).isEmpty());
    }

    void appProjectOmitsRemovedComponents()
    {
        QString pro = readFile(sourceRoot() + QStringLiteral("/app/app.pro"));
        QVERIFY(!pro.isEmpty());
        for (const char* removed : {"autoupdatechecker", "compatfetcher", "mappingfetcher",
                                    "richpresencemanager", "discord"}) {
            QVERIFY2(!pro.contains(QString::fromLatin1(removed), Qt::CaseInsensitive), removed);
        }
    }

    void macFullscreenSpacesPairsMenuVisibilityHint()
    {
        static constexpr const char* kHints[] = {
            SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES,
            SDL_HINT_VIDEO_MAC_FULLSCREEN_MENU_VISIBILITY,
        };

        struct HintRestoreGuard
        {
            QByteArray prior[2];
            bool hadPrior[2] = {};

            HintRestoreGuard()
            {
                for (int i = 0; i < 2; ++i) {
                    if (const char* p = SDL_GetHint(kHints[i])) {
                        hadPrior[i] = true;
                        prior[i] = QByteArray(p);
                    }
                }
            }

            ~HintRestoreGuard()
            {
                for (int i = 0; i < 2; ++i) {
                    if (hadPrior[i]) {
                        SDL_SetHint(kHints[i], prior[i].constData());
                    }
                    else {
#if SDL_VERSION_ATLEAST(2, 24, 0)
                        SDL_ResetHint(kHints[i]);
#else
                        SDL_SetHint(kHints[i], "");
#endif
                    }
                }
            }
        } restoreGuard;

        MacFullscreenHints::apply(true);
        for (const char* hint : kHints) {
            QCOMPARE(qstrcmp(SDL_GetHint(hint), "1"), 0);
        }

        MacFullscreenHints::apply(false);
        for (const char* hint : kHints) {
            QCOMPARE(qstrcmp(SDL_GetHint(hint), "0"), 0);
        }

        const QString sessionCpp = stripComments(readFile(sourceRoot() + QStringLiteral("/app/streaming/session.cpp")));
        QVERIFY(!sessionCpp.isEmpty());
        const qsizetype initStart = sessionCpp.indexOf(QStringLiteral("bool Session::initialize(QQuickWindow* qtWindow)"));
        const qsizetype applyAt = sessionCpp.indexOf(QStringLiteral("MacFullscreenHints::apply(shouldUseFullScreenSpaces);"), initStart);
        const qsizetype sdlInitAt = sessionCpp.indexOf(QStringLiteral("SDL_InitSubSystem(SDL_INIT_VIDEO)"), initStart);
        QVERIFY(initStart >= 0 && applyAt > initStart && sdlInitAt > applyAt);
    }

    void receivedFileBytesAreWrittenOnEveryPlatform()
    {
        // d371cfd1 made the Windows download folder work, but every write of received bytes
        // still sat inside `#ifdef Q_OS_UNIX` while the file hash was computed over the bytes in
        // memory, so Windows saved empty files that passed the X-SDS-File-Sha256 check. Every
        // writeAll() use must be unconditional: any #if/#ifdef/#ifndef/#else around one could
        // leave out a platform.
        const QString src = stripComments(readFile(sourceRoot() + QStringLiteral("/app/backend/sdsclient.cpp")));
        QVERIFY(!src.isEmpty());
        const auto uses = conditionsAtUses(src, QStringLiteral("writeAll("));
        const QStringList problems = conditionalUses(uses);
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
        // The definition, the outbox download and the lazy clipboard staging
        QVERIFY(uses.size() >= 3);

        // The scanner flags writes under any condition, whatever its direction
        const QString sample = QStringLiteral(
            "writeAll(a);\n"
            "#ifdef Q_OS_UNIX\nwriteAll(b);\n#endif\n"
            "#ifndef Q_OS_WIN\nwriteAll(c);\n#endif\n"
            "#if !defined(Q_OS_WIN)\nwriteAll(d);\n#endif\n"
            "#ifdef Q_OS_WIN\n#else\nwriteAll(e);\n#endif\n");
        QCOMPARE(conditionalUses(conditionsAtUses(sample, QStringLiteral("writeAll("))).size(), 4);
    }

    void shaderSourceNeverComesFromTheEnvironment()
    {
        // d18bb785 let loadMetalShaderSource() fall back to $SDS_SOURCE_ROOT/app/shaders in the
        // app itself. Shaders come only from the built-in resources (security review finding
        // 5); the environment fallback may exist only in unit-test builds. Only a positive
        // `#ifdef QT_TESTCASE_BUILDDIR` / `#if defined(QT_TESTCASE_BUILDDIR)` counts as test-only;
        // #ifndef, !defined, #elif and #else branches do not.
        QStringList problems;
        int uses = 0;
        for (const QString& path : appSources()) {
            const QString src = stripComments(readFile(path));
            for (const auto& use : conditionsAtUses(src, QStringLiteral("SDS_SOURCE_ROOT"))) {
                ++uses;
                if (!underTestOnlyGuard(use.second)) {
                    problems.append(QStringLiteral("%1:%2").arg(path).arg(use.first));
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join(QLatin1Char('\n'))));
        QVERIFY(uses >= 1);

        // The scanner accepts only positive test guards
        const QString sample = QStringLiteral(
            "a = qEnvironmentVariable(\"SDS_SOURCE_ROOT\");\n"
            "#ifdef QT_TESTCASE_BUILDDIR\nb = qEnvironmentVariable(\"SDS_SOURCE_ROOT\");\n#endif\n"
            "#if defined(QT_TESTCASE_BUILDDIR)\nc = qEnvironmentVariable(\"SDS_SOURCE_ROOT\");\n#endif\n"
            "#  ifdef QT_TESTCASE_BUILDDIR\n#ifdef Q_OS_MAC\nd = qEnvironmentVariable(\"SDS_SOURCE_ROOT\");\n#endif\n#endif\n"
            "#ifndef QT_TESTCASE_BUILDDIR\ne = qEnvironmentVariable(\"SDS_SOURCE_ROOT\");\n#endif\n"
            "#if !defined(QT_TESTCASE_BUILDDIR)\nf = qEnvironmentVariable(\"SDS_SOURCE_ROOT\");\n#endif\n"
            "#ifdef QT_TESTCASE_BUILDDIR\n#else\ng = qEnvironmentVariable(\"SDS_SOURCE_ROOT\");\n#endif\n"
            "#if 0\n#elif defined(QT_TESTCASE_BUILDDIR)\nh = qEnvironmentVariable(\"SDS_SOURCE_ROOT\");\n#endif\n"
            "#if defined(QT_TESTCASE_BUILDDIR) || 1\ni = qEnvironmentVariable(\"SDS_SOURCE_ROOT\");\n#endif\n"
            "#ifdef QT_TESTCASE_BUILDDIR_X\nj = qEnvironmentVariable(\"SDS_SOURCE_ROOT\");\n#endif\n");
        QList<bool> accepted;
        for (const auto& use : conditionsAtUses(sample, QStringLiteral("SDS_SOURCE_ROOT"))) {
            accepted.append(underTestOnlyGuard(use.second));
        }
        QCOMPARE(accepted, (QList<bool>{false, true, true, true, false, false, false, false, false, false}));
    }

    void cursorAndPickerShimsUseTheTestedPolicies()
    {
        // The SDL/Session code that cannot run in unit tests must go through the policies the
        // tests drive: Sds::FilePickerGate (tst_filepicker) and
        // sds::lossless::cursor_controller_t (test_lossless_codec).
        const QString session = stripComments(readFile(sourceRoot() + QStringLiteral("/app/streaming/session.cpp")));
        QVERIFY(!session.isEmpty());
        const qsizetype sendFn = session.indexOf(QStringLiteral("void Session::sendFilesToHost("));
        QVERIFY(sendFn >= 0);
        const qsizetype take = session.indexOf(QStringLiteral("m_SdsFilePicker.takeSelection("), sendFn);
        const qsizetype send = session.indexOf(QStringLiteral("m_Sds->sendFiles("), sendFn);
        QVERIFY(take > sendFn && send > take);
        QCOMPARE(session.count(QStringLiteral("->sendFiles(")), 1);

        const QString decoder = stripComments(readFile(sourceRoot() + QStringLiteral("/app/streaming/video/lossless_decoder.cpp")));
        QVERIFY(!decoder.isEmpty());
        QVERIFY(decoder.contains(QStringLiteral("m_CursorController.apply(")));
        QVERIFY(decoder.contains(QStringLiteral("m_CursorController.on_pointer_moved(")));
        QVERIFY(decoder.contains(QStringLiteral("m_CursorController.on_update(")));
        // OS cursors from host images are created only by the sink, after the render-time check
        const qsizetype sink = decoder.indexOf(QStringLiteral("class LosslessSdlCursorSink"));
        const qsizetype sinkEnd = decoder.indexOf(QStringLiteral("\n};"), sink);
        QVERIFY(sink >= 0 && sinkEnd > sink);
        const QString sinkBody = decoder.mid(sink, sinkEnd - sink);
        QVERIFY(sinkBody.contains(QStringLiteral("cursor_image_renderable(image)")));
        QCOMPARE(decoder.count(QStringLiteral("SDL_CreateColorCursor(")), sinkBody.count(QStringLiteral("SDL_CreateColorCursor(")));
        QVERIFY(session.contains(QStringLiteral("notifyPointerMoved(event.motion.x, event.motion.y)")));
    }

    void wakeOnLanGoesThroughTheLanPlanner()
    {
        // A live test saw magic packets to 255.255.255.255, a VPN subnet broadcast and ff02::1
        // on utun/llw interfaces. NvComputer::wake() may only send to WakePlan::planTargets().
        const QString src = stripComments(readFile(sourceRoot() + QStringLiteral("/app/backend/nvcomputer.cpp")));
        QVERIFY(!src.isEmpty());
        const qsizetype fn = src.indexOf(QStringLiteral("bool NvComputer::wake() const"));
        const qsizetype end = src.indexOf(QStringLiteral("\n}\n"), fn);
        QVERIFY(fn >= 0 && end > fn);
        const QString body = src.mid(fn, end - fn);
        QVERIFY(body.contains(QStringLiteral("WakePlan::planTargets(")));
        QVERIFY(!body.contains(QStringLiteral("allInterfaces")));
        QVERIFY(!body.contains(QStringLiteral("255.255.255.255")));
        QVERIFY(!body.contains(QStringLiteral("FF02::1"), Qt::CaseInsensitive));
        // Every socket is bound to the planned interface (its address, then the OS option) before
        // the first datagram, and a failed bind skips the target
        const qsizetype bindAddr = body.indexOf(QStringLiteral("sock.bind(target.localAddress"));
        const qsizetype bindIf = body.indexOf(QStringLiteral("WakePlan::bindToPlannedInterface(sock.socketDescriptor(), target)"));
        const qsizetype firstSend = body.indexOf(QStringLiteral("writeDatagram("));
        QVERIFY(bindAddr > 0 && bindIf > bindAddr && firstSend > bindIf);
        QVERIFY(body.mid(bindIf, firstSend - bindIf).contains(QStringLiteral("continue;")));
        QVERIFY(body.mid(bindAddr, bindIf - bindAddr).contains(QStringLiteral("continue;")));
        // Every datagram in the app is a magic packet sent from this function
        int datagrams = 0;
        for (const QString& path : appSources()) {
            datagrams += stripComments(readFile(path)).count(QStringLiteral("writeDatagram("));
        }
        QCOMPARE(datagrams, body.count(QStringLiteral("writeDatagram(")));
    }

    void sdsClipboardFollowsWindowFocus()
    {
        // Review F4: the controller's focus gate (tests/sds tst_controller) is fed with the
        // stream window's SDL keyboard focus; an SdsSession without a focus source syncs nothing.
        const QString session = stripComments(readFile(sourceRoot() + QStringLiteral("/app/streaming/session.cpp")));
        const qsizetype create = session.indexOf(QStringLiteral("SdsSession::create("));
        const qsizetype createEnd = session.indexOf(QStringLiteral(");"), session.indexOf(QStringLiteral("SDL_GetKeyboardFocus()"), create));
        QVERIFY(create > 0 && createEnd > create);
        QVERIFY(session.mid(create, createEnd - create).contains(QStringLiteral("SDL_GetKeyboardFocus() == m_Window")));
        const QString sds = stripComments(readFile(sourceRoot() + QStringLiteral("/app/streaming/sds/sdssession.cpp")));
        QVERIFY(sds.contains(QStringLiteral("hooks.windowFocused = windowFocused ? std::move(windowFocused) : []() { return false; };")));
    }

    void qtNeverSeesTheCommandLine()
    {
        // Review F3: QGuiApplication gets argv[0] only (tested by behaviour in
        // tst_streamsessionmanager::streamWindowArgvCarriesNoHostText, "hardened" probe);
        // every app parser reads the saved arguments.
        const QString mainSrc = stripComments(readFile(sourceRoot() + QStringLiteral("/app/main.cpp")));
        QVERIFY(!mainSrc.isEmpty());
        QVERIFY(mainSrc.contains(QStringLiteral("static int qtArgc = 1;")));
        QVERIFY(mainSrc.contains(QStringLiteral("static char* qtArgv[] = { StartupHardening::safeQtArg0(argc, argv), nullptr };")));
        QCOMPARE(mainSrc.count(QRegularExpression(QStringLiteral("\\bQ(Gui|Core)?Application\\s+app\\s*\\("))), 1);
        QVERIFY(mainSrc.contains(QStringLiteral("QGuiApplication app(qtArgc, qtArgv);")));
        QVERIFY(mainSrc.contains(QStringLiteral(
            "StartupHardening::withoutToolkitOptions(\n                StartupHardening::processArguments(argc, argv), &droppedToolkitOptions)")));
        for (const QString& path : appSources()) {
            const QString src = stripComments(readFile(path));
            QVERIFY2(!src.contains(QStringLiteral(".arguments()")) && !src.contains(QStringLiteral("::arguments()")) &&
                         !src.contains(QStringLiteral("application.arguments")),
                     qPrintable(path));
        }
    }

    void streamWindowsUseTheTestedHostAndErrorPolicies()
    {
        // Multi-stream: a stream window process finds its host only through
        // NvComputer::bestSeekMatch (UUID first, tst_streamsessionmanager), and the stderr text of
        // a failed window reaches the UI only through sanitizeChildErrorText.
        const QString seeker = stripComments(readFile(sourceRoot() + QStringLiteral("/app/backend/computerseeker.cpp")));
        QVERIFY(!seeker.isEmpty());
        QVERIFY(seeker.contains(QStringLiteral("NvComputer::bestSeekMatch(m_ComputerManager->getComputers(), m_ComputerName, m_ExactUuidOnly)")));
        // A stream window (exact UUID) fails before any manual add or name lookup
        const qsizetype exactStart = seeker.indexOf(QStringLiteral("if (m_ExactUuidOnly && !findMatchingComputer())"));
        const qsizetype manualAdd = seeker.indexOf(QStringLiteral("addNewHostManually("));
        QVERIFY(exactStart > 0 && manualAdd > exactStart);
        QVERIFY(seeker.mid(exactStart, manualAdd - exactStart).contains(QStringLiteral("return;")));
        const QString launcher = stripComments(readFile(sourceRoot() + QStringLiteral("/app/cli/startstream.cpp")));
        QVERIFY(launcher.contains(QStringLiteral("new ComputerSeeker(m_ComputerManager, m_ComputerName, q, m_ExactUuid)")));
        const QString mainSrc = stripComments(readFile(sourceRoot() + QStringLiteral("/app/main.cpp")));
        QVERIFY(mainSrc.contains(QStringLiteral("launcher->setStreamWindowLaunch(streamParser.isStreamWindowLaunch());")));
        QVERIFY(!seeker.contains(QStringLiteral("->uuid")));
        QVERIFY(!seeker.contains(QStringLiteral("->name")));

        const QString manager = stripComments(readFile(sourceRoot() + QStringLiteral("/app/backend/streamsessionmanager.cpp")));
        QVERIFY(!manager.isEmpty());
        const qsizetype finished = manager.indexOf(QStringLiteral("void StreamSessionManager::handleProcessFinished("));
        const qsizetype finishedEnd = manager.indexOf(QStringLiteral("\n}\n"), finished);
        QVERIFY(finished >= 0 && finishedEnd > finished);
        const QString body = manager.mid(finished, finishedEnd - finished);
        QVERIFY(body.contains(QStringLiteral("sanitizeChildErrorText(tail)")));
        QVERIFY(!body.contains(QStringLiteral("QString::fromUtf8(")));
        // (What the child's command line carries is tested by behaviour:
        // tst_streamsessionmanager::streamWindowArgvCarriesNoHostText.)
        // Host metrics requests go only to LAN-policy addresses, pinned
        const qsizetype poll = manager.indexOf(QStringLiteral("void StreamSessionManager::pollHostMetricsForStream("));
        QVERIFY(poll >= 0);
        const QString pollBody = manager.mid(poll);
        const qsizetype lan = pollBody.indexOf(QStringLiteral("LanPolicy::isPermittedConnectionTarget(parsedHost)"));
        const qsizetype get = pollBody.indexOf(QStringLiteral("m_Nam->get("));
        QVERIFY(lan > 0 && get > lan);
        QVERIFY(pollBody.mid(0, get).contains(QStringLiteral("CertPinning::restrictToPinned(")));
        QVERIFY(pollBody.contains(QStringLiteral("CertPinning::enforce(reply, target.serverCert)")));
        QCOMPARE(manager.count(QStringLiteral("m_Nam->get(")), 1);
    }

    void qt6OnlyQmlResourcesAreGatedAndInfoPlistIsRaceFree()
    {
        const QString qmlQrc = readFile(sourceRoot() + QStringLiteral("/app/qml.qrc"));
        const QString qmlQt6Qrc = readFile(sourceRoot() + QStringLiteral("/app/qml_qt6.qrc"));
        const QString appPro = readFile(sourceRoot() + QStringLiteral("/app/app.pro"));
        QVERIFY(!qmlQrc.isEmpty());
        QVERIFY(!qmlQt6Qrc.isEmpty());
        QVERIFY(!appPro.isEmpty());

        // Qt 5 qtquickcompiler and SDS_STARTUP_SMOKE_TEST (:/gui) must never compile Qt 6 versionless imports
        QVERIFY(!qmlQrc.contains(QStringLiteral("StreamSegueFileDialogQt6.qml")));
        QVERIFY(qmlQt6Qrc.contains(QStringLiteral("gui/StreamSegueFileDialogQt6.qml")));
        QVERIFY(QFile::exists(sourceRoot() + QStringLiteral("/app/gui/StreamSegueFileDialogQt6.qml")));
        QVERIFY(appPro.contains(QStringLiteral("greaterThan(QT_MAJOR_VERSION, 5): RESOURCES += qml_qt6.qrc")));

        // Info.plist generation in app.pro must create $$OUT_PWD first, write atomically via mv -f,
        // and never truncate Info.plist from a racing QMAKE_POST_LINK rule during parallel make -j.
        const qsizetype macxBlock = appPro.indexOf(QStringLiteral("QMAKE_INFO_PLIST = $$OUT_PWD/Info.plist"));
        QVERIFY(macxBlock > 0);
        const qsizetype mkpathAt = appPro.lastIndexOf(QStringLiteral("mkpath($$OUT_PWD)"), macxBlock);
        const qsizetype systemAt = appPro.lastIndexOf(QStringLiteral("system(sed "), macxBlock);
        QVERIFY(mkpathAt > 0 && systemAt > mkpathAt && macxBlock > systemAt);
        const QString plistGen = appPro.mid(mkpathAt, macxBlock - mkpathAt);
        QVERIFY(plistGen.contains(QStringLiteral("mv -f")));
        QVERIFY(plistGen.contains(QStringLiteral("<string>VERSION</string>")));
        QVERIFY(!appPro.contains(QStringLiteral("QMAKE_POST_LINK")));

        const QString infoPlist = readFile(sourceRoot() + QStringLiteral("/app/Info.plist"));
        QVERIFY(!infoPlist.isEmpty());
        QCOMPARE(infoPlist.count(QStringLiteral("<string>VERSION</string>")), 2);

        // Early Session::initialize() failure paths must clear any pending focus request
        const QString sessionCpp = stripComments(readFile(sourceRoot() + QStringLiteral("/app/streaming/session.cpp")));
        const qsizetype initStart = sessionCpp.indexOf(QStringLiteral("bool Session::initialize(QQuickWindow* qtWindow)"));
        const qsizetype initEnd = sessionCpp.indexOf(QStringLiteral("\nvoid Session::emitLaunchWarning("), initStart);
        QVERIFY(initStart >= 0 && initEnd > initStart);
        const QString initBody = sessionCpp.mid(initStart, initEnd - initStart);
        const qsizetype clearCall = initBody.indexOf(QStringLiteral("Session::clearPendingFocus()"));
        const qsizetype firstReturnFalse = initBody.indexOf(QStringLiteral("return false;"));
        const qsizetype disarm = initBody.lastIndexOf(QStringLiteral(".armed = false;"));
        const qsizetype finalReturnTrue = initBody.lastIndexOf(QStringLiteral("return true;"));
        QVERIFY(clearCall > 0 && firstReturnFalse > clearCall);
        QVERIFY(disarm > firstReturnFalse && finalReturnTrue > disarm);
    }
};

int runSourcePolicyTests(int argc, char** argv)
{
    TestSourcePolicy tests;
    return QTest::qExec(&tests, argc, argv);
}

#include "tst_sourcepolicy.moc"
