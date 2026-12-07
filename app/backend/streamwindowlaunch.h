#pragma once

#include <QString>
#include <QStringList>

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

// The arguments after the executable for a stream window of this host and app
QStringList childArguments(const QString& uuid, const QString& appName);

// True if the argument has the stream-window prefix (it may still be malformed)
bool isEncoded(const QString& argument);

// Decodes an argument made by childArguments(). Fails for anything malformed, for a UUID
// that NvComputer::isValidUuid() refuses and for an empty or overlong app name.
bool decode(const QString& argument, QString& uuid, QString& appName);

constexpr int kMaxAppNameLength = 1024;

} // namespace StreamWindowLaunch
