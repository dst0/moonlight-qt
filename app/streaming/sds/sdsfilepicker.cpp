#include "sdsfilepicker.h"

namespace Sds {

bool FilePickerGate::open()
{
    if (m_Open) {
        return false;
    }
    m_Open = true;
    m_SelectionTaken = false;
    return true;
}

void FilePickerGate::close()
{
    m_Open = false;
    m_SelectionTaken = false;
}

QStringList FilePickerGate::takeSelection(const QList<QUrl>& urls)
{
    if (!m_Open || m_SelectionTaken || urls.isEmpty()) {
        return {};
    }
    QStringList paths;
    paths.reserve(urls.size());
    for (const QUrl& url : urls) {
        if (!url.isLocalFile() || url.toLocalFile().isEmpty()) {
            return {};
        }
        paths.append(url.toLocalFile());
    }
    m_SelectionTaken = true;
    return paths;
}

} // namespace Sds
