#pragma once

#include <QString>
#include <QtGlobal>

struct SDL_Window;

namespace WindowActivation {

inline QString formatPcWindowTitle(const QString& computerName)
{
    const QString trimmed = computerName.trimmed();
    if (trimmed.isEmpty()) {
        return QString();
    }
#ifdef Q_OS_DARWIN
    return trimmed;
#else
    return trimmed + QStringLiteral(" - Moonlight");
#endif
}

/**
 * Parent-side helper: yields activation / foreground rights to @p pid and
 * performs an immediate OS-level raise when supported.
 */
bool prepareAndRaiseProcess(qint64 pid);

/**
 * Child-side helper: unhides and activates the current application.
 */
void activateCurrentApp();

/**
 * Child-side helper: unhides app, restores @p window if minimized, orders it
 * front, and activates the application.
 */
void raiseSdlWindow(SDL_Window* window);

} // namespace WindowActivation
