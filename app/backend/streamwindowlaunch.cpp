#include "streamwindowlaunch.h"

#include "nvcomputer.h"

#include <QByteArray>

namespace {

const QLatin1String kPrefix("sdswindow.");
constexpr int kMaxArgumentLength = 16 + 2 * 64 * 4 + 2 * StreamWindowLaunch::kMaxAppNameLength * 4;

QString hexOf(const QString& value)
{
    return QString::fromLatin1(value.toUtf8().toHex());
}

bool isLowerHex(const QString& s)
{
    if (s.isEmpty() || (s.size() % 2) != 0) {
        return false;
    }
    for (const QChar c : s) {
        const ushort u = c.unicode();
        if (!((u >= '0' && u <= '9') || (u >= 'a' && u <= 'f'))) {
            return false;
        }
    }
    return true;
}

} // namespace

QStringList StreamWindowLaunch::childArguments(const QString& uuid, const QString& appName)
{
    return { QStringLiteral("stream"), kPrefix + hexOf(uuid) + QLatin1Char('.') + hexOf(appName) };
}

bool StreamWindowLaunch::isEncoded(const QString& argument)
{
    return argument.startsWith(kPrefix);
}

bool StreamWindowLaunch::decode(const QString& argument, QString& uuid, QString& appName)
{
    uuid.clear();
    appName.clear();
    if (!isEncoded(argument) || argument.size() > kMaxArgumentLength) {
        return false;
    }
    const QString body = argument.mid(kPrefix.size());
    const int dot = body.indexOf(QLatin1Char('.'));
    if (dot <= 0 || body.indexOf(QLatin1Char('.'), dot + 1) >= 0) {
        return false;
    }
    const QString uuidHex = body.left(dot);
    const QString appHex = body.mid(dot + 1);
    if (!isLowerHex(uuidHex) || !isLowerHex(appHex)) {
        return false;
    }
    const QString decodedUuid = QString::fromUtf8(QByteArray::fromHex(uuidHex.toLatin1()));
    const QString decodedApp = QString::fromUtf8(QByteArray::fromHex(appHex.toLatin1()));
    if (!NvComputer::isValidUuid(decodedUuid) || decodedApp.isEmpty() ||
            decodedApp.size() > kMaxAppNameLength) {
        return false;
    }
    uuid = decodedUuid;
    appName = decodedApp;
    return true;
}
