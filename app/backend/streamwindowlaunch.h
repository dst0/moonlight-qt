#pragma once

#include <QByteArray>
#include <QPoint>
#include <QRect>
#include <QString>
#include <QStringList>
#include <QVector>

// Command line of a stream-window child process (multi-stream).
//
// The host's UUID and the app name come from the host, so they never appear on the child's
// command line as they are: Qt's QGuiApplication keeps parsing its own options
// (-platformpluginpath, -platformtheme, -plugin, ...) after "--", and AppKit reads -NS... and
// -Apple... user defaults from the process's real argv. Both values travel hex-encoded in
// one positional argument with a fixed prefix, which can never start with '-':
//
//     <exe> stream sdswindow.<hex(UTF-8 UUID)>.<hex(UTF-8 app name)>
//
// A child started this way resolves its host by exact UUID only (ComputerSeeker).
namespace StreamWindowLaunch
{

inline constexpr const char kTargetScreenXEnv[] = "MOONLIGHT_TARGET_SCREEN_X";
inline constexpr const char kTargetScreenYEnv[] = "MOONLIGHT_TARGET_SCREEN_Y";

// The arguments after the executable for a stream window of this host and app
QStringList childArguments(const QString& uuid, const QString& appName);

// True if the argument has the stream-window prefix (it may still be malformed)
bool isEncoded(const QString& argument);

// Decodes an argument made by childArguments(). Fails for anything malformed, for a UUID
// that NvComputer::isValidUuid() refuses and for an empty or overlong app name.
bool decode(const QString& argument, QString& uuid, QString& appName);

// Parses strict base-10 signed screen origin coordinates in [-100000, 100000].
bool parseTargetScreenOrigin(const QByteArray& rawX, const QByteArray& rawY, QPoint& outOrigin);

// Returns the display index matching targetOrigin by exact topLeft(), else first display
// containing targetOrigin, else fallbackIndex clamped to valid bounds (0 if empty).
int matchDisplayOrigin(const QPoint& targetOrigin, const QVector<QRect>& displayBounds, int fallbackIndex = 0);

constexpr int kMaxAppNameLength = 1024;

} // namespace StreamWindowLaunch
