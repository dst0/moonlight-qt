#pragma once

// secure-desktop-stream: factory for the platform clipboard backend.
// macOS uses NSPasteboard. Other platforms use the explicit SDS file-transfer fallback.

#include "sdstypes.h"

#include <QString>
#include <QtGlobal>

#include <memory>

namespace Sds {

// The general (system) clipboard by default. Tests pass a private pasteboard name so they
// never touch the user's clipboard; such a pasteboard is released when the backend is
// destroyed.
std::unique_ptr<IClipboardBackend> createPlatformClipboard(const QString& privatePasteboardName = QString());

inline bool platformClipboardSupportsNativeFileClipboard()
{
#if defined(Q_OS_DARWIN)
    return true;
#else
    return false;
#endif
}

inline bool platformClipboardSupportsLazyFileClipboard()
{
    return platformClipboardSupportsNativeFileClipboard();
}

#ifdef Q_OS_DARWIN
void flushRetiredFileStagesForTest();
#endif

} // namespace Sds
