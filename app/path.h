#pragma once

#include <QString>
#include <QFileInfo>

class Path
{
public:
    static QString getLogDir();
    static QString getBoxArtCacheDir();
    static QString getQmlCacheDir();

    // Reads only the copy compiled into the binary (":/data/<fileName>"), never a file from
    // the user-writable cache, the working directory or another on-disk location. Every data
    // file (shaders, the overlay font, the gamepad mapping database) is loaded this way, so
    // another local app cannot replace what the hardened process parses or executes.
    static QByteArray readBuiltinDataFile(const QString& fileName);
    static void writeCacheFile(QString fileName, QByteArray data);
    static void deleteCacheFile(QString fileName);
    static QFileInfo getCacheFileInfo(QString fileName);

    static void initialize(bool portable);

private:
    static QString s_CacheDir;
    static QString s_LogDir;
    static QString s_BoxArtCacheDir;
    static QString s_QmlCacheDir;
};
