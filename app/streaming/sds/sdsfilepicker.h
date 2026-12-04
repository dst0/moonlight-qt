#pragma once

#include <QList>
#include <QStringList>
#include <QUrl>

namespace Sds {

// secure-desktop-stream: gate between the "send files" picker and the upload. Files reach
// the host from the picker only while a picker opened by the local key combo is showing,
// only once per opening, and only as local file paths.
class FilePickerGate
{
public:
    bool isOpen() const { return m_Open; }

    // Opens the gate for one picker; false if one is already open.
    bool open();

    // Closes it (dialog accepted or cancelled, or the session ends).
    void close();

    // The local paths of the selection made in the open picker. Empty, and nothing is
    // consumed, when no picker is open, the selection was already taken, it is empty, or any
    // URL is not a local file.
    QStringList takeSelection(const QList<QUrl>& urls);

private:
    bool m_Open = false;
    bool m_SelectionTaken = false;
};

} // namespace Sds
