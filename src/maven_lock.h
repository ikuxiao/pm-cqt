#pragma once

#include <QString>
#include <memory>

namespace lp {

QString normalizeMavenLockPath(QString finalPath);
QString finalMavenPath(const QString &path);
QString mavenLockKey(const QString &normalizedPath);

class MavenLock {
public:
    static std::unique_ptr<MavenLock> acquire(const QString &root, QString &error);
    ~MavenLock();
    MavenLock(const MavenLock &) = delete;
    MavenLock &operator=(const MavenLock &) = delete;

private:
    explicit MavenLock(void *handle) : file(handle) {}
    void *file;
};

}
