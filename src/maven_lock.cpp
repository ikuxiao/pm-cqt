#include "maven_lock.h"
#include "storage.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <windows.h>

namespace lp {

QString normalizeMavenLockPath(QString path)
{
    if (path.startsWith(QStringLiteral("\\\\?\\UNC\\"), Qt::CaseInsensitive))
        path.replace(0, 8, QStringLiteral("\\\\"));
    else if (path.startsWith(QStringLiteral("\\\\?\\")))
        path.remove(0, 4);

    path.replace(u'\\', u'/');
    while (path.endsWith(u'/') && !(path.size() == 3 && path.at(1) == u':'))
        path.chop(1);
    for (auto &character : path) {
        const auto code = character.unicode();
        if (code >= u'A' && code <= u'Z')
            character = QChar(code + (u'a' - u'A'));
    }
    return path;
}

QString finalMavenPath(const QString &path)
{
    const auto native = QDir::toNativeSeparators(path);
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), FILE_READ_ATTRIBUTES,
                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                   nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return {};
    const auto required = GetFinalPathNameByHandleW(handle, nullptr, 0, VOLUME_NAME_DOS | FILE_NAME_NORMALIZED);
    std::wstring buffer(required, L'\0');
    const auto length = required ? GetFinalPathNameByHandleW(handle, buffer.data(), required,
                                                          VOLUME_NAME_DOS | FILE_NAME_NORMALIZED) : 0;
    CloseHandle(handle);
    return length && length < required ? QString::fromWCharArray(buffer.data(), length) : QString{};
}

QString mavenLockKey(const QString &normalizedPath)
{
    return QString::fromLatin1(QCryptographicHash::hash(normalizedPath.toUtf8(), QCryptographicHash::Sha256).toHex());
}

std::unique_ptr<MavenLock> MavenLock::acquire(const QString &root, QString &error)
{
    const auto final = localPath(root) && QFileInfo(root).isDir() ? finalMavenPath(root) : QString{};
    if (final.isEmpty()) {
        error = QStringLiteral("无法解析 Maven 根目录的本机路径。");
        return {};
    }
    const auto localAppData = qEnvironmentVariable("LOCALAPPDATA");
    auto locks = qEnvironmentVariable("PM_MAVEN_LOCK_DIRECTORY");
    if (locks.isEmpty() && !localAppData.isEmpty())
        locks = QDir(localAppData).filePath("PM/maven-locks/v1");
    if (!localPath(locks) || !QDir().mkpath(locks)) {
        error = QStringLiteral("无法打开 Maven 锁目录。");
        return {};
    }
    const auto path = QDir::toNativeSeparators(QDir(locks).filePath(mavenLockKey(normalizeMavenLockPath(final)) + ".lock"));
    if (!localPath(path)) {
        error = QStringLiteral("Maven 锁文件必须位于本机磁盘。");
        return {};
    }
    const auto file = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        error = QStringLiteral("无法打开 Maven 锁文件（Windows %1）。").arg(GetLastError());
        return {};
    }
    OVERLAPPED offset{};
    if (!LockFileEx(file, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK, 0, 1, 0, &offset)) {
        const auto code = GetLastError();
        CloseHandle(file);
        error = code == ERROR_LOCK_VIOLATION
            ? QStringLiteral("同一 Maven 根目录已有构建，请等待其完成。")
            : QStringLiteral("无法获取 Maven 锁（Windows %1）。").arg(code);
        return {};
    }
    return std::unique_ptr<MavenLock>(new MavenLock(file));
}

MavenLock::~MavenLock()
{
    OVERLAPPED offset{};
    UnlockFileEx(file, 0, 1, 0, &offset);
    CloseHandle(file);
}

}
