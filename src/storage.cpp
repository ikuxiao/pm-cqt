#include "storage.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QSettings>
#include <QDateTime>
#include <QUuid>
#include <algorithm>
#include <cstddef>
#include <windows.h>
#include <winioctl.h>

namespace lp {
namespace {
const QString sharedFile = "shared/config.json";
const QString stateFile = "state.json";
const QString pendingFile = "pending.json";
const QString writeLockFile = ".catalog-write.lock";
constexpr qint64 configLimit = 4 * 1024 * 1024;
constexpr qint64 backupLimit = 64 * 1024 * 1024;
constexpr qint64 journalLimit = 192 * 1024 * 1024;

bool containsSharedNetworkAddress(const QString &text)
{
    // Shared carrier/VPN space (100.64.0.0/10) is outside the local development scope.
    static const QRegularExpression shared(
        R"((?<!\d)100\.(?:6[4-9]|[7-9]\d|1[01]\d|12[0-7])(?:\.(?:25[0-5]|2[0-4]\d|1?\d?\d)){2}(?!\d))");
    return shared.match(text).hasMatch();
}

QString junctionTarget(const QString &path)
{
    // Read the junction's substitute name without opening its target.
    struct MountPointReparseData {
        DWORD tag;
        WORD length, reserved;
        WORD substituteOffset, substituteLength, printOffset, printLength;
        WCHAR path[(MAXIMUM_REPARSE_DATA_BUFFER_SIZE - 16) / sizeof(WCHAR)];
    } data{};
    const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(path.utf16()), 0,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return {};
    DWORD bytes = 0;
    const auto read = DeviceIoControl(handle, FSCTL_GET_REPARSE_POINT, nullptr, 0,
        &data, sizeof(data), &bytes, nullptr);
    CloseHandle(handle);

    constexpr auto header = offsetof(MountPointReparseData, path);
    const auto end = size_t(data.substituteOffset) + data.substituteLength;
    if (!read || bytes < header || data.tag != IO_REPARSE_TAG_MOUNT_POINT ||
        data.substituteOffset % sizeof(WCHAR) || data.substituteLength % sizeof(WCHAR) ||
        end > bytes - header || end > sizeof(data.path))
        return {};
    const auto substitute = QString::fromWCharArray(data.path + data.substituteOffset / sizeof(WCHAR),
        data.substituteLength / sizeof(WCHAR));
    return substitute.startsWith(QStringLiteral("\\??\\")) ? substitute.mid(4) : QString{};
}

// Inspect every component before traversing it. Catalog paths allow no reparse points.
bool checkedLocalPath(const QString &path, int junctionsRemaining)
{
    const auto normalized = QDir::fromNativeSeparators(path);
    static const QRegularExpression drive("^[A-Za-z]:/");
    if (!drive.match(normalized).hasMatch() || containsSharedNetworkAddress(normalized))
        return false;
    const auto root = QDir::toNativeSeparators(normalized.left(3));
    const auto kind = GetDriveTypeW(reinterpret_cast<LPCWSTR>(root.utf16()));
    if (kind != DRIVE_FIXED && kind != DRIVE_REMOVABLE && kind != DRIVE_RAMDISK)
        return false;
    auto partPath = normalized.left(3);
    static const QRegularExpression invalid(R"([<>:"|?*\x00-\x1f])");
    static const QRegularExpression device(R"(^(con|prn|aux|nul|com[1-9¹²³]|lpt[1-9¹²³])(?:\.|$))",
                                          QRegularExpression::CaseInsensitiveOption);
    const auto parts = normalized.mid(3).split('/', Qt::SkipEmptyParts);
    for (qsizetype i = 0; i < parts.size(); ++i) {
        const auto &part = parts.at(i);
        if (part.endsWith('.') || part.endsWith(' ') || invalid.match(part).hasMatch() || device.match(part).hasMatch())
            return false;
        if (!partPath.endsWith('/'))
            partPath.append('/');
        partPath.append(part);
        const auto native = QStringLiteral("\\\\?\\") + QDir::toNativeSeparators(partPath);
        const auto attrs = GetFileAttributesW(reinterpret_cast<LPCWSTR>(native.utf16()));
        if (attrs == INVALID_FILE_ATTRIBUTES) {
            const auto error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
                return false;
        } else if (attrs & FILE_ATTRIBUTE_REPARSE_POINT) {
            if (!junctionsRemaining || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
                return false;
            const auto target = junctionTarget(native);
            if (target.isEmpty())
                return false;
            // Verify the stored target and remaining path without traversing the alias.
            return checkedLocalPath(target + '/' + parts.sliced(i + 1).join('/'), junctionsRemaining - 1);
        }
    }
    return true;
}

bool transferLocalPath(const QString &path)
{
    return checkedLocalPath(path, 0);
}

bool safeFolder(const QString &name)
{
    static const QRegularExpression slug("^[a-z0-9][a-z0-9_-]{0,63}\\z");
    static const QRegularExpression device("^(con|prn|aux|nul|com[0-9]|lpt[0-9])\\z");
    return slug.match(name).hasMatch() && !device.match(name).hasMatch();
}

bool configPath(const QString &file)
{
    const auto parts = file.split('/');
    return file == sharedFile || file == stateFile ||
        (parts.size() == 3 && parts[0] == "projects" && safeFolder(parts[1]) && parts[2] == "config.json");
}

bool withinConfig(const QDir &root, const QString &file)
{
    if (!transferLocalPath(root.filePath(file)))
        return false;
    const auto base = root.canonicalPath();
    if (base.isEmpty())
        return false;
    auto candidate = QFileInfo(root.filePath(file));
    while (!candidate.exists() && !candidate.isSymLink())
        candidate = QFileInfo(candidate.absolutePath());
    const auto resolved = candidate.canonicalFilePath();
    return resolved.compare(base, Qt::CaseInsensitive) == 0 || resolved.startsWith(base + "/", Qt::CaseInsensitive);
}

bool readConfig(const QDir &root, const QString &file, QByteArray &raw, QString &error, qint64 limit = configLimit)
{
    if (!withinConfig(root, file)) {
        error = QStringLiteral("%1 必须位于配置目录内。").arg(file);
        return false;
    }
    if (!readBytes(root.filePath(file), raw, error, limit)) {
        error.prepend(file + " · ");
        return false;
    }
    return true;
}

bool readLayout(const QDir &root, QHash<QString, QByteArray> &files, QString &error)
{
    for (const auto &part : {QString{}, QString("projects"), QString("shared")}) {
        if (!transferLocalPath(root.absoluteFilePath(part))) {
            error = QStringLiteral("配置目录必须位于本机磁盘，且不能经过重解析点。");
            return false;
        }
    }
    if (!root.exists())
        return true;
    QStringList paths{stateFile, sharedFile};
    const QDir projects(root.filePath("projects"));
    for (const auto &folder : projects.entryList(QDir::Dirs | QDir::NoDotAndDotDot, QDir::Name)) {
        const auto path = "projects/" + folder + "/config.json";
        // Check the project directory before inspecting a file through it.
        if (!transferLocalPath(projects.filePath(folder))) {
            error = QStringLiteral("项目配置目录包含重解析点或无效路径。");
            return false;
        }
        const QFileInfo info(root.filePath(path));
        if (!info.exists() && !info.isSymLink())
            continue;
        if (!safeFolder(folder)) {
            error = QStringLiteral("%1 的目录名必须为小写英文字母、数字、下划线或短横线。").arg(path);
            return false;
        }
        paths.append(path);
    }
    for (const auto &path : paths) {
        const QFileInfo info(root.filePath(path));
        if (!info.exists() && !info.isSymLink())
            continue;
        QByteArray raw;
        if (!readConfig(root, path, raw, error))
            return false;
        files.insert(path, raw);
    }
    return true;
}

QString digest(const QByteArray &bytes)
{
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

// Transfer transactions use a rollback journal. Removing it commits the
// transaction, so a restart before that point restores the original bytes.
bool rollbackTransfer(const QDir &root, const QJsonObject &entries, QString &error)
{
    bool complete = !entries.isEmpty();
    for (auto it = entries.begin(); it != entries.end(); ++it) {
        const auto record = it.value().toObject();
        const auto original = record.value("original");
        const auto replacement = record.value("replacement");
        if (!configPath(it.key()) || !withinConfig(root, it.key()) ||
            (!original.isNull() && !original.isString()) ||
            (!replacement.isNull() && !replacement.isString())) {
            complete = false;
            continue;
        }
        const auto oldBytes = QByteArray::fromBase64(original.toString().toLatin1(),
            QByteArray::AbortOnBase64DecodingErrors);
        if (original.isString() && oldBytes.isEmpty()) {
            complete = false;
            continue;
        }
        const auto path = root.filePath(it.key());
        const auto exists = QFileInfo::exists(path);
        QByteArray current;
        QString problem;
        if (exists && !readConfig(root, it.key(), current, problem)) {
            complete = false;
            continue;
        }
        if (exists == original.isString() && (!exists || current == oldBytes))
            continue;
        if (exists != replacement.isString() || (exists && digest(current) != replacement.toString())) {
            complete = false;
            continue;
        }
        const bool restored = original.isNull() ? QFile::remove(path) : writeBytes(path, oldBytes, problem);
        complete = restored && complete;
    }
    if (!complete || !QFile::remove(root.filePath(pendingFile))) {
        error = QStringLiteral("配置回滚未能完成。请保留配置文件和 pending.json，解除文件占用后重新打开应用。");
        return false;
    }
    return true;
}

bool finishConfigWrite(const QDir &root, QString &error)
{
    QByteArray raw;
    if (!readConfig(root, pendingFile, raw, error, journalLimit))
        return false;
    const auto transaction = QJsonDocument::fromJson(raw).object();
    const auto entries = transaction.value("changes").toObject();
    if (transaction.value("version") == 2)
        return rollbackTransfer(root, entries, error);
    if (transaction.value("version") != 1 || entries.isEmpty()) {
        error = QStringLiteral("配置恢复记录损坏。");
        return false;
    }
    auto paths = entries.keys();
    paths.removeAll(stateFile);
    if (entries.contains(stateFile))
        paths.append(stateFile);
    for (const auto &path : paths) {
        const auto change = entries.value(path).toObject();
        const auto expected = change.value("previous").toString();
        const auto value = change.value("value");
        if (!configPath(path) || !withinConfig(root, path) || (!value.isNull() && !value.isObject())) {
            error = QStringLiteral("配置恢复记录包含无效条目 %1。").arg(path);
            return false;
        }
        const auto fullPath = root.filePath(path);
        const auto exists = QFileInfo::exists(fullPath);
        if (value.isNull() && !exists)
            continue;
        QByteArray current;
        if (exists && !readConfig(root, path, current, error))
            return false;
        const auto next = value.isObject() ? QJsonDocument(value.toObject()).toJson() : QByteArray{};
        if (exists && !next.isEmpty() && next == current)
            continue;
        if ((exists ? digest(current) : QString{}) != expected) {
            error = QStringLiteral("%1 已被外部修改。请保留文件和配置恢复记录。").arg(path);
            return false;
        }
        if (value.isNull()) {
            if (QFile::remove(fullPath))
                continue;
        } else if (root.mkpath(QFileInfo(path).path()) && writeBytes(fullPath, next, error)) {
            continue;
        }
        error = QStringLiteral("无法保存 %1。%2").arg(path, error);
        return false;
    }
    if (!QFile::remove(root.filePath(pendingFile))) {
        error = QStringLiteral("无法清除已完成的配置恢复记录。");
        return false;
    }
    return true;
}

bool writeTransfer(const QDir &root, const QHash<QString, QByteArray> &previous,
                   const QHash<QString, QByteArray> &next, QString &error)
{
    QHash<QString, QByteArray> current;
    if (!readLayout(root, current, error))
        return false;
    if (current != previous || QFileInfo::exists(root.filePath(pendingFile))) {
        error = QStringLiteral("配置已被修改或有待恢复的写入。请重新加载后再预览。");
        return false;
    }
    if (!QDir().mkpath(root.absolutePath())) {
        error = QStringLiteral("无法创建配置目录。");
        return false;
    }
    QSet<QString> changed;
    for (auto it = next.cbegin(); it != next.cend(); ++it)
        if (!previous.contains(it.key()) || previous.value(it.key()) != it.value())
            changed.insert(it.key());
    for (auto it = previous.cbegin(); it != previous.cend(); ++it)
        if (!next.contains(it.key()))
            changed.insert(it.key());
    if (changed.isEmpty())
        return true;
    QJsonObject entries;
    auto paths = changed.values();
    paths.sort();
    if (paths.removeOne(stateFile))
        paths.append(stateFile);
    for (const auto &path : paths) {
        if (!configPath(path) || !withinConfig(root, path) || next.value(path).size() > configLimit) {
            error = QStringLiteral("配置目标无效或超过大小上限。");
            return false;
        }
        const auto old = previous.contains(path) ? QJsonValue(QString::fromLatin1(previous.value(path).toBase64())) : QJsonValue::Null;
        const auto expected = next.contains(path) ? QJsonValue(digest(next.value(path))) : QJsonValue::Null;
        entries.insert(path, QJsonObject{{"original", old}, {"replacement", expected}});
    }
    const auto journal = QJsonDocument(QJsonObject{{"version", 2}, {"changes", entries}}).toJson(QJsonDocument::Compact);
    if (journal.size() > journalLimit || !withinConfig(root, pendingFile)) {
        error = QStringLiteral("配置恢复记录过大或路径无效。");
        return false;
    }
    if (!writeBytes(root.filePath(pendingFile), journal, error))
        return false;
    bool written = true;
    for (const auto &path : paths) {
        const auto fullPath = root.filePath(path);
        QByteArray existing;
        if (!withinConfig(root, path) || QFileInfo::exists(fullPath) != previous.contains(path) ||
            (previous.contains(path) && (!readConfig(root, path, existing, error) || existing != previous.value(path)))) {
            written = false;
            break;
        }
        if (next.contains(path))
            written = root.mkpath(QFileInfo(path).path()) && writeBytes(fullPath, next.value(path), error);
        else
            written = QFile::remove(fullPath);
        if (!written)
            break;
    }
    if (written && QFile::remove(root.filePath(pendingFile)))
        return true;
    if (error.isEmpty())
        error = QStringLiteral("无法完成配置写入。");
    QString rollbackError;
    if (!rollbackTransfer(root, entries, rollbackError))
        error += QStringLiteral("\n") + rollbackError;
    return false;
}

bool writeLayout(const QDir &root, const QHash<QString, QByteArray> &previous,
                 const QHash<QString, QByteArray> &next, QString &error)
{
    if (!QDir().mkpath(root.absolutePath())) {
        error = QStringLiteral("无法创建配置目录。");
        return false;
    }
    QLockFile lock(root.filePath(writeLockFile));
    if (!lock.tryLock()) {
        error = QStringLiteral("配置正在写入，请稍后重试。");
        return false;
    }
    QHash<QString, QByteArray> current;
    if (!readLayout(root, current, error))
        return false;
    if (current != previous || QFileInfo::exists(root.filePath(pendingFile))) {
        error = QStringLiteral("配置文件已更改或有待恢复的写入。请先重新加载配置。");
        return false;
    }
    QJsonObject changes;
    for (auto it = next.cbegin(); it != next.cend(); ++it) {
        if (it.value() == current.value(it.key()))
            continue;
        if (it.value().size() > configLimit) {
            error = QStringLiteral("%1 超过配置文件大小上限。").arg(it.key());
            return false;
        }
        changes.insert(it.key(), QJsonObject{{"previous", current.contains(it.key()) ? digest(current.value(it.key())) : QString{}},
                       {"value", QJsonDocument::fromJson(it.value()).object()}});
    }
    for (auto it = current.cbegin(); it != current.cend(); ++it) {
        if (!next.contains(it.key()))
            changes.insert(it.key(), QJsonObject{{"previous", digest(it.value())}, {"value", QJsonValue::Null}});
    }
    if (changes.isEmpty())
        return true;
    const auto journal = QJsonDocument(QJsonObject{{"version", 1}, {"changes", changes}}).toJson(QJsonDocument::Compact);
    if (journal.size() > 64 * 1024 * 1024) {
        error = QStringLiteral("待保存的配置超过大小上限。");
        return false;
    }
    if (!writeBytes(root.filePath(pendingFile), journal, error))
        return false;
    return finishConfigWrite(root, error);
}

QString projectSlug(const QString &name)
{
    auto slug = name.toLower().replace(QRegularExpression("[^a-z0-9_-]+"), "-").left(48);
    if (!safeFolder(slug))
        slug = "project-" + digest(name.toUtf8()).left(12);
    return slug;
}

QString projectFile(const QString &slug)
{
    return QStringLiteral("projects/%1/config.json").arg(slug);
}

bool onlyFields(const QJsonObject &object, const QStringList &fields)
{
    for (auto it = object.begin(); it != object.end(); ++it)
        if (!fields.contains(it.key()))
            return false;
    return true;
}

bool uniqueJsonKeys(const QByteArray &bytes)
{
    // The document is already syntactically valid. Scan string tokens that
    // precede colons before Qt can silently collapse duplicate object keys.
    QList<QSet<QString>> keys;
    for (qsizetype i = 0; i < bytes.size(); ++i) {
        if (bytes[i] == '{')
            keys.append(QSet<QString>{});
        else if (bytes[i] == '}')
            keys.removeLast();
        else if (bytes[i] == '"') {
            const auto first = i++;
            for (; bytes[i] != '"'; ++i)
                if (bytes[i] == '\\')
                    ++i;
            auto after = i + 1;
            while (after < bytes.size() && QByteArrayView(" \r\n\t").contains(bytes[after]))
                ++after;
            if (after >= bytes.size() || bytes[after] != ':')
                continue;
            const auto key = QJsonDocument::fromJson("[" + bytes.mid(first, i - first + 1) + "]").array()[0].toString();
            if (keys.last().contains(key))
                return false;
            keys.last().insert(key);
        }
    }
    return true;
}

QJsonObject encode(const Command &c)
{
    QJsonObject environment;
    for (auto it = c.environment.cbegin(); it != c.environment.cend(); ++it)
        environment.insert(it.key(), it.value());
    return {{"program", c.program}, {"arguments", QJsonArray::fromStringList(c.arguments)}, {"environment", environment}};
}

Command decode(const QJsonObject &o)
{
    Command c{o.value("program").toString(), {}};
    for (const auto &item : o.value("arguments").toArray())
        c.arguments.append(item.toString());
    const auto environment = o.value("environment").toObject();
    for (auto it = environment.begin(); it != environment.end(); ++it) {
        if (it.value().isString())
            c.environment.insert(it.key(), it.value().toString());
    }
    return c;
}

QJsonArray encodeServices(const QList<Service> &services, bool includeProject = true)
{
    QJsonArray entries;
    for (const auto &s : services) {
        QJsonObject entry{{"id", s.id}, {"name", s.name},
                       {"type", s.type}, {"layer", s.layer}, {"port", s.port}, {"observe", s.observe},
                       {"directory", s.directory}, {"start", encode(s.start)}, {"stop", encode(s.stop)},
                       {"build", encode(s.build)}, {"configFile", s.configFile}, {"logFile", s.logFile},
                       {"repository", s.repository}, {"mysqlRole", s.mysqlRole}, {"windowsService", s.windowsService},
                       {"requiresPort", s.requiresPort}};
        if (includeProject)
            entry.insert("project", s.project);
        if (!s.maven.isEmpty())
            entry.insert("maven", s.maven);
        if (s.restart.present())
            entry.insert("restart", encode(s.restart));
        if (!s.readinessPath.isEmpty())
            entry.insert("readinessPath", s.readinessPath);
        entries.append(entry);
    }
    return entries;
}

QJsonArray encodeTrash(const QList<TrashEntry> &entries)
{
    QJsonArray trash;
    for (const auto &item : entries) {
        QJsonObject record{{"id", item.id}, {"project", item.project}, {"wholeProject", item.wholeProject},
                           {"mysqlMode", item.mysqlMode}, {"services", encodeServices(item.services)}};
        if (!item.nginxExecutable.isEmpty())
            record.insert("nginx", QJsonObject{{"executable", item.nginxExecutable}, {"config", item.nginxConfig}});
        trash.append(record);
    }
    return trash;
}

bool commandShape(const QJsonValue &value)
{
    if (value.isUndefined())
        return true;
    const auto o = value.toObject();
    if (!value.isObject() || !onlyFields(o, {"program", "arguments", "environment"}) || !o.value("program").isString())
        return false;
    if (o.contains("arguments") && !o.value("arguments").isArray())
        return false;
    for (const auto &arg : o.value("arguments").toArray())
        if (!arg.isString())
            return false;
    if (o.contains("environment") && !o.value("environment").isObject())
        return false;
    const auto environment = o.value("environment").toObject();
    for (auto it = environment.begin(); it != environment.end(); ++it)
        if (!it.value().isString())
            return false;
    return true;
}

bool mavenShape(const QJsonValue &value)
{
    if (value.isUndefined())
        return true;
    const auto options = value.toObject();
    if (!value.isObject())
        return false;
    static const QStringList flags{"enabled", "parallelEnabled", "cleanByDefault", "fastStartup", "recordDuration", "developmentEnabled", "installLocally"};
    static const QStringList paths{"root", "executable", "fallback", "repository", "settings", "jar", "developmentRecipe"};
    for (auto it = options.begin(); it != options.end(); ++it) {
        const auto field = it.key();
        if (flags.contains(field) && it.value().isBool())
            continue;
        if (paths.contains(field) && it.value().isString())
            continue;
        if (field == "threads" && it.value().toInt(-1) >= 0)
            continue;
        return false;
    }
    return true;
}

bool validReadiness(const Service &s)
{
    static const QRegularExpression path("^(?:/|/[A-Za-z0-9_~.-]+(?:/[A-Za-z0-9_~.-]+)*/?)\\z");
    return s.readinessPath.isEmpty() || (!s.observe && s.type != "Docker" && s.windowsService.isEmpty() &&
        !s.restart.present() && s.port > 0 && s.readinessPath.size() <= 256 &&
        path.match(s.readinessPath).hasMatch());
}

bool decodeServices(const QJsonArray &entries, const QStringList &projects, QList<Service> &services,
                    const QString &fixedProject = {}, QString *error = nullptr)
{
    QSet<QString> ids;
    for (const auto &item : entries) {
        const auto v = item.toObject();
        Service s;
        s.id = v.value("id").toString();
        s.project = fixedProject.isEmpty() ? v.value("project").toString() : fixedProject;
        s.name = v.value("name").toString();
        s.type = v.value("type").toString();
        s.layer = v.value("layer").toInt(-1);
        s.port = v.value("port").toInt(-1);
        s.observe = v.value("observe").toBool();
        s.directory = v.value("directory").toString();
        s.start = decode(v.value("start").toObject());
        s.stop = decode(v.value("stop").toObject());
        s.build = decode(v.value("build").toObject());
        s.restart = decode(v.value("restart").toObject());
        s.maven = v.value("maven").toObject();
        s.configFile = v.value("configFile").toString();
        s.logFile = v.value("logFile").toString();
        s.readinessPath = v.value("readinessPath").toString();
        s.repository = v.value("repository").toString();
        s.mysqlRole = v.value("mysqlRole").toString();
        s.windowsService = v.value("windowsService").toString();
        s.requiresPort = v.value("requiresPort").toInt();
        static const QStringList textFields{"directory", "configFile", "logFile", "repository", "mysqlRole", "windowsService",
                                            "readinessPath"};
        static const QStringList serviceFields = QStringList{"id", "project", "name", "type", "layer", "port",
            "requiresPort", "observe", "start", "stop", "build", "restart", "maven"} + textFields;
        const bool invalidShape = !fixedProject.isEmpty() &&
            (!onlyFields(v, serviceFields) || (v.contains("project") && v.value("project") != fixedProject) ||
             std::any_of(textFields.cbegin(), textFields.cend(), [&](const QString &field) {
                 return v.contains(field) && !v.value(field).isString();
             }) ||
             (v.contains("observe") && !v.value("observe").isBool()) ||
             (v.contains("requiresPort") && v.value("requiresPort").toInt(-1) < 0) ||
             s.requiresPort > 65535 || (s.requiresPort && s.requiresPort == s.port) ||
             !QStringList{"Java", "Node", "Python", "Docker", "Native"}.contains(s.type) ||
             !commandShape(v.value("start")) || !commandShape(v.value("stop")) ||
             !commandShape(v.value("build")));
        const bool invalidRestart = v.contains("restart") &&
            (!commandShape(v.value("restart")) || !s.restart.present() || !validCommandShape(s.restart) ||
             s.observe || !s.windowsService.isEmpty() || s.type == "Docker");
        if (s.id.trimmed().isEmpty() || ids.contains(s.id) || !projects.contains(s.project) ||
            s.name.trimmed().isEmpty() || layerName(s.layer).isEmpty() || s.port < 0 || s.port > 65535 ||
            invalidShape || invalidRestart || !validReadiness(s) ||
            (v.contains("readinessPath") && s.readinessPath.isEmpty()) || !mavenShape(v.value("maven"))) {
            if (error)
                *error = QStringLiteral("services[%1]（%2）包含无效字段或重复 ID。").arg(ids.size()).arg(s.id);
            return false;
        }
        ids.insert(s.id);
        services.append(s);
    }
    return true;
}
}

QString layerName(int layer)
{
    return QStringList{QStringLiteral("基础中间件"), QStringLiteral("后端服务"), QStringLiteral("前端应用")}.value(layer);
}

bool localPathWithoutLinks(const QString &path)
{
    return transferLocalPath(path);
}

bool localPath(const QString &path)
{
    const auto onLocalDrive = [](const QString &candidate) {
        static const QRegularExpression drive(QStringLiteral("^[A-Za-z]:/"));
        const auto normalized = QDir::fromNativeSeparators(candidate);
        if (!drive.match(normalized).hasMatch())
            return false;
        const auto root = QDir::toNativeSeparators(normalized.left(3));
        const auto kind = GetDriveTypeW(reinterpret_cast<LPCWSTR>(root.utf16()));
        return kind == DRIVE_FIXED || kind == DRIVE_REMOVABLE || kind == DRIVE_RAMDISK;
    };
    if (!onLocalDrive(path))
        return false;
    const auto canonical = QFileInfo(path).canonicalFilePath();
    return canonical.isEmpty() || onLocalDrive(canonical);
}

static QString validateService(const Service &s, bool portable)
{
    const auto validPath = portable ? transferLocalPath : localPath;
    if (s.name.trimmed().isEmpty() || s.project.trimmed().isEmpty())
        return QStringLiteral("请填写项目和服务名称。");
    if (layerName(s.layer).isEmpty() || s.port < 0 || s.port > 65535 ||
        s.requiresPort < 0 || s.requiresPort > 65535 || (s.requiresPort && s.requiresPort == s.port))
        return QStringLiteral("请选择有效分层和端口。");
    if (!QStringList{"Java", "Node", "Python", "Docker", "Native"}.contains(s.type))
        return QStringLiteral("请选择支持的服务类型。");
    if (s.observe && !s.port)
        return QStringLiteral("观察模式需要指定 TCP 端口。");
    static const QRegularExpression serviceName(QStringLiteral("^[A-Za-z0-9_][A-Za-z0-9_.-]{0,127}$"));
    if (!s.windowsService.isEmpty() && (s.type != "Native" || s.observe || s.layer != 0 || !s.port ||
                                       !serviceName.match(s.windowsService).hasMatch()))
        return QStringLiteral("Windows 服务需要有效的服务名、基础中间件分层和本机端口。");
    if (s.windowsService.isEmpty() && !s.observe &&
        (!s.start.present() || !validPath(s.directory) || (!portable && !QFileInfo(s.directory).isDir())))
        return QStringLiteral("托管服务需要启动程序和存在的本机工作目录。");
    if (portable && !s.directory.isEmpty() && !validPath(s.directory))
        return QStringLiteral("工作目录必须是本机盘符的绝对路径。");
    if (!s.observe && s.type == "Docker" && !s.stop.present())
        return QStringLiteral("Docker 服务需要配置停止命令，才能停止本机容器。");
    if (commandConfigured(s.restart) && (!validCommandShape(s.restart) || s.observe ||
                                         !s.windowsService.isEmpty() || s.type == "Docker"))
        return QStringLiteral("独立重启需要有效命令和使用本机原生进程的托管服务。");
    if (!validReadiness(s))
        return QStringLiteral("HTTP 就绪检查需要本机托管进程、TCP 端口和站内路径，并使用默认重启流程。");
    if (!s.mysqlRole.isEmpty() &&
        ((s.mysqlRole == "local" && ((!s.observe && s.windowsService.isEmpty()) || !s.port)) ||
         (s.mysqlRole == "docker" && (s.observe || s.type != "Docker" || !s.port)) ||
         (s.mysqlRole == "client" && (s.observe || s.type != "Java")) ||
         !QStringList{"local", "docker", "client"}.contains(s.mysqlRole)))
        return QStringLiteral("MySQL 服务与运行模式不匹配。");
    for (const auto &path : {s.configFile, s.logFile, s.repository}) {
        if (!path.isEmpty() && !validPath(path))
            return QStringLiteral("绑定路径必须是本机盘符的绝对路径。");
    }
    const auto fallback = s.maven.value("fallback").toString();
    if (!fallback.isEmpty() && fallback != "mvn")
        return QStringLiteral("Maven 后备工具需设为 mvn。");
    const auto jar = s.maven.value("jar").toString();
    static const QRegularExpression relativeJar(QStringLiteral("^(?!.*(?:^|/)\\.{1,2}(?:/|$))[^/\\\\:\\x00\\r\\n]+(?:/[^/\\\\:\\x00\\r\\n]+)*$"));
    if (!jar.isEmpty() && (!jar.endsWith(".jar", Qt::CaseInsensitive) ||
        (!relativeJar.match(jar).hasMatch() && !validPath(jar))))
        return QStringLiteral("请指定确切的 JAR 文件，可使用本机绝对路径或工作目录内的相对路径。");
    for (const auto *field : {"root", "repository", "settings", "executable", "developmentRecipe"}) {
        const auto path = s.maven.value(field).toString();
        if (path.isEmpty())
            continue;
        if (QStringView(u"executable") == QLatin1StringView(field) &&
            QStringList{"auto", "mvn", "mvnd", "wrapper"}.contains(path))
            continue;
        if (!validPath(path))
            return QStringLiteral("Maven 配置路径必须是本机盘符的绝对路径。");
    }
    if (s.developmentEnabled() && (s.maven.value("developmentRecipe").toString().isEmpty() ||
        s.restart.present() || !s.port ||
        !QStringList{"java", "javaw"}.contains(QFileInfo(s.start.program).completeBaseName().toLower())))
        return QStringLiteral("增量编译需要开发运行配置、本机 Java 命令和就绪端口，并使用默认重启。");
    return {};
}

QString validate(const Service &s)
{
    return validateService(s, false);
}

bool commandConfigured(const Command &command)
{
    return command.present() || !command.arguments.isEmpty() || !command.environment.isEmpty();
}

bool validCommandShape(const Command &command)
{
    if (!commandConfigured(command))
        return true;
    static const QRegularExpression envName("^[A-Za-z_][A-Za-z0-9_]*\\z");
    const auto restricted = [](const QString &value) {
        return value.contains(u'\0') || containsSharedNetworkAddress(value);
    };
    const auto program = QDir::fromNativeSeparators(command.program);
    if (program.trimmed().isEmpty() || restricted(program) ||
        (program.contains('/') && !checkedLocalPath(program, 31)) ||
        std::any_of(command.arguments.cbegin(), command.arguments.cend(), restricted))
        return false;
    QSet<QString> names;
    for (auto it = command.environment.cbegin(); it != command.environment.cend(); ++it) {
        const auto key = it.key().toUpper();
        if (!envName.match(it.key()).hasMatch() || names.contains(key) || restricted(it.value()))
            return false;
        names.insert(key);
    }
    return true;
}

bool readBytes(const QString &path, QByteArray &data, QString &error, qint64 limit)
{
    QFile file(path);
    if (!localPath(path) || !QFileInfo(file).isFile()) {
        error = QStringLiteral("请选择存在的本机文件。");
        return false;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        error = file.errorString();
        return false;
    }
    data = file.read(limit + 1);
    if (file.error() != QFile::NoError || data.size() > limit) {
        error = data.size() > limit ? QStringLiteral("文件超过允许的大小。") : file.errorString();
        return false;
    }
    return true;
}

bool writeBytes(const QString &path, const QByteArray &data, QString &error)
{
    if (!localPath(path)) {
        error = QStringLiteral("写入目标必须在本机磁盘。");
        return false;
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(data) != data.size() || !file.commit()) {
        error = file.errorString();
        return false;
    }
    return true;
}

Store::Store(QString directory) : root(std::move(directory)) {}

QString Store::configDirectory() const
{
    return QDir(root).filePath("config");
}

QString Store::projectConfigPath(const QString &project) const
{
    const auto path = projectFiles.value(project);
    return path.isEmpty() ? QDir(root).filePath("projects.json") : QDir(configDirectory()).filePath(path);
}

bool Store::load(QString &error, bool migrate)
{
    const QDir directory(configDirectory());
    if (!transferLocalPath(directory.absoluteFilePath(pendingFile))) {
        error = QStringLiteral("配置目录或恢复记录路径无效。");
        return false;
    }
    const QFileInfo pending(directory.filePath(pendingFile));
    if (pending.exists() || pending.isSymLink()) {
        QLockFile lock(directory.filePath(writeLockFile));
        if (!migrate || !lock.tryLock() ||
            (QFileInfo::exists(pending.absoluteFilePath()) && !finishConfigWrite(directory, error))) {
            if (error.isEmpty())
                error = QStringLiteral("pending.json 有待恢复的配置写入。请保留恢复记录和配置文件。");
            return false;
        }
    }
    QHash<QString, QByteArray> files;
    if (!readLayout(directory, files, error))
        return false;
    const auto legacy = QDir(root).filePath("projects.json");
    const auto legacyNginx = QDir(root).filePath("nginx.ini");
    const bool useLegacy = files.isEmpty() && (QFileInfo::exists(legacy) || QFileInfo::exists(legacyNginx));
    return loadLayout(files, error, migrate, useLegacy);
}

bool Store::loadLayout(const QHash<QString, QByteArray> &files, QString &error, bool migrate, bool useLegacy)
{
    const auto legacy = QDir(root).filePath("projects.json");
    const auto legacyNginx = QDir(root).filePath("nginx.ini");
    QStringList loadedProjects;
    QList<Service> loadedServices;
    QHash<QString, QString> loadedModes, loadedFiles;
    QString loadedNginxExe, loadedNginxFile;
    QJsonObject o;
    if (!files.isEmpty()) {
        if (files.contains(stateFile)) {
            o = QJsonDocument::fromJson(files.value(stateFile)).object();
            if (o.value("version") != 1 || !o.value("projects").isArray()) {
                error = QStringLiteral("state.json 损坏或版本不受支持。");
                return false;
            }
        }
        auto paths = files.keys();
        paths.sort();
        for (const auto &path : paths) {
            if (path == stateFile)
                continue;
            const auto config = QJsonDocument::fromJson(files.value(path)).object();
            const auto name = config.value("project").toString();
            const auto mode = config.value("mysqlMode").toString();
            if (!onlyFields(config, {"$schema", "version", "project", "services", "mysqlMode", "nginx"}) ||
                config.value("version") != 1 || name.trimmed().isEmpty() ||
                (config.contains("$schema") && !config.value("$schema").isString()) ||
                (path == sharedFile) != (name == sharedServicesProject) || loadedFiles.contains(name) ||
                !config.value("services").isArray() ||
                (config.contains("mysqlMode") && mode != "local" && mode != "docker")) {
                error = QStringLiteral("%1 的版本、项目名、MySQL 模式或服务列表不正确，项目名也不能重复。").arg(path);
                return false;
            }
            if (!decodeServices(config.value("services").toArray(), {name}, loadedServices, name, &error)) {
                error.prepend(path + " · ");
                return false;
            }
            loadedFiles.insert(name, path);
            loadedProjects.append(name);
            if (mode == "docker")
                loadedModes.insert(name, mode);
            if (config.contains("nginx")) {
                const auto nginx = config.value("nginx").toObject();
                loadedNginxExe = nginx.value("executable").toString();
                loadedNginxFile = nginx.value("config").toString();
                if (path != sharedFile || !onlyFields(nginx, {"executable", "config"}) ||
                    !transferLocalPath(loadedNginxExe) || !transferLocalPath(loadedNginxFile)) {
                    error = QStringLiteral("%1 的 nginx 仅支持公共服务文件中的本机绝对路径。").arg(path);
                    return false;
                }
            }
        }
        QSet<QString> ids;
        for (const auto &s : loadedServices) {
            if (ids.contains(s.id)) {
                error = QStringLiteral("%1 · 服务 ID “%2”在多个项目中重复。").arg(loadedFiles.value(s.project), s.id);
                return false;
            }
            ids.insert(s.id);
        }
    } else if (useLegacy) {
        if (QFileInfo::exists(legacy)) {
            QByteArray bytes;
            if (!readBytes(legacy, bytes, error, configLimit))
                return false;
            o = QJsonDocument::fromJson(bytes).object();
            if (o.value("version") != 1 || !o.value("projects").isArray() || !o.value("services").isArray()) {
                error = QStringLiteral("旧版 projects.json 配置损坏或版本不受支持。");
                return false;
            }
        }
        if (QFileInfo::exists(legacyNginx)) {
            const QSettings settings(legacyNginx, QSettings::IniFormat);
            loadedNginxExe = settings.value("executable").toString();
            loadedNginxFile = settings.value("config").toString();
            if (!localPath(loadedNginxExe) || !localPath(loadedNginxFile)) {
                if (!migrate && (settings.status() != QSettings::NoError ||
                                  !loadedNginxExe.isEmpty() || !loadedNginxFile.isEmpty())) {
                    error = QStringLiteral("nginx.ini 损坏或包含无效的本机路径。");
                    return false;
                }
                loadedNginxExe.clear();
                loadedNginxFile.clear();
            }
        }
    }
    QStringList order;
    for (const auto &item : o.value("projects").toArray()) {
        if (!item.isString() || item.toString().trimmed().isEmpty() || order.contains(item.toString())) {
            error = QStringLiteral("%1 的项目列表包含无效或重复名称。").arg(useLegacy ? "projects.json" : stateFile);
            return false;
        }
        order.append(item.toString());
    }
    if (useLegacy) {
        loadedProjects = order;
        if (!decodeServices(o.value("services").toArray(), loadedProjects, loadedServices)) {
            error = QStringLiteral("旧版项目配置包含无效服务。");
            return false;
        }
        const auto modes = o.value("mysqlModes").toObject();
        for (auto it = modes.begin(); it != modes.end(); ++it)
            if (loadedProjects.contains(it.key()) && it.value() == "docker")
                loadedModes.insert(it.key(), "docker");
        if (!loadedNginxExe.isEmpty() && !loadedNginxFile.isEmpty() && !loadedProjects.contains(sharedServicesProject))
            loadedProjects.append(sharedServicesProject);
    } else if (!order.isEmpty()) {
        QStringList sorted;
        for (const auto &name : order)
            if (loadedProjects.removeOne(name))
                sorted.append(name);
        loadedProjects = sorted + loadedProjects;
    } else if (files.isEmpty()) {
        loadedProjects.append(QStringLiteral("本机项目"));
    }
    if (o.contains("trash") && !o.value("trash").isArray()) {
        error = QStringLiteral("%1 的草稿箱配置无效。").arg(useLegacy ? "projects.json" : stateFile);
        return false;
    }
    QList<TrashEntry> loadedTrash;
    QSet<QString> trashIds;
    for (const auto &item : o.value("trash").toArray()) {
        const auto v = item.toObject();
        TrashEntry entry{v.value("id").toString(), v.value("project").toString(), {},
                         v.value("mysqlMode").toString(), v.value("wholeProject").toBool()};
        const auto nginx = v.value("nginx").toObject();
        entry.nginxExecutable = nginx.value("executable").toString();
        entry.nginxConfig = nginx.value("config").toString();
        if (entry.id.isEmpty() || trashIds.contains(entry.id) || entry.project.isEmpty() || !v.value("services").isArray() ||
            !decodeServices(v.value("services").toArray(), {entry.project}, entry.services) ||
            (!entry.wholeProject && entry.services.size() != 1)) {
            error = QStringLiteral("%1 的草稿箱包含无效条目。").arg(useLegacy ? "projects.json" : stateFile);
            return false;
        }
        trashIds.insert(entry.id);
        loadedTrash.append(std::move(entry));
    }
    // Keep the tab order and the per-project service order across migration and reload.
    std::stable_sort(loadedServices.begin(), loadedServices.end(), [&](const Service &a, const Service &b) {
        return loadedProjects.indexOf(a.project) < loadedProjects.indexOf(b.project);
    });
    const auto oldExe = nginxExe;
    const auto oldFile = nginxFile;
    nginxExe = loadedNginxExe;
    nginxFile = loadedNginxFile;
    if (useLegacy && migrate && !saveCatalog(loadedProjects, loadedServices, loadedTrash, loadedModes, error)) {
        nginxExe = oldExe;
        nginxFile = oldFile;
        return false;
    }
    if (useLegacy && migrate)
        return true;
    projects = loadedProjects;
    services = loadedServices;
    archived = loadedTrash;
    mysqlModes = loadedModes;
    projectFiles = loadedFiles;
    diskFiles = files;
    return true;
}

bool Store::save(const QStringList &newProjects, const QList<Service> &newServices, QString &error)
{
    return saveCatalog(newProjects, newServices, archived, mysqlModes, error);
}

bool Store::saveCommands(const Service &before, const Service &after, QString &backup, QString &error)
{
    const auto entry = std::find(services.begin(), services.end(), before);
    const auto path = projectFiles.value(before.project);
    const QDir directory(configDirectory());
    if (entry == services.end() || path.isEmpty() || !withinConfig(directory, path)) {
        error = QStringLiteral("服务来源已改变。请重新加载配置后再编辑。");
        return false;
    }
    QLockFile lock(directory.filePath(writeLockFile));
    if (!lock.tryLock()) {
        error = QStringLiteral("配置正在写入，请稍后重试。");
        return false;
    }
    QHash<QString, QByteArray> current;
    if (!readLayout(directory, current, error))
        return false;
    if (current != diskFiles || QFileInfo::exists(directory.filePath(pendingFile))) {
        error = QStringLiteral("磁盘配置已更改。请取消并重新加载配置后再编辑。");
        return false;
    }
    if (before == after)
        return true;
    auto document = QJsonDocument::fromJson(current.value(path)).object();
    auto entries = document.value("services").toArray();
    for (qsizetype i = 0; i < entries.size(); ++i) {
        auto item = entries.at(i).toObject();
        if (item.value("id") != before.id)
            continue;
        if (before.directory != after.directory)
            item.insert("directory", after.directory);
        for (const auto &[key, command] : {std::pair{"start", &Service::start}, {"stop", &Service::stop},
                                              {"build", &Service::build}, {"restart", &Service::restart}}) {
            if (before.*command == after.*command)
                continue;
            if ((after.*command).present())
                item.insert(key, encode(after.*command));
            else
                item.remove(key);
        }
        entries.replace(i, item);
        break;
    }
    document.insert("services", entries);
    const auto replacement = QJsonDocument(document).toJson();
    const auto folder = backupDirectory();
    if (replacement.size() > configLimit || !transferLocalPath(folder) || !QDir().mkpath(folder)) {
        error = QStringLiteral("配置过大或无法创建本机备份目录。");
        return false;
    }
    backup = QDir(folder).filePath(QStringLiteral("before-commands-%1.json").arg(QUuid::createUuid().toString(QUuid::WithoutBraces)));
    if (!writeBackup(backup, error)) {
        backup.clear();
        return false;
    }
    QByteArray original;
    if (!readConfig(directory, path, original, error) || original != current.value(path)) {
        if (error.isEmpty())
            error = QStringLiteral("备份时服务文件被外部修改。请重新加载配置。");
        return false;
    }
    if (!writeBytes(directory.filePath(path), replacement, error))
        return false;
    diskFiles.insert(path, replacement);
    *entry = after;
    return true;
}

QJsonObject Store::projectDocument(const QString &project) const
{
    if (projectFiles.contains(project))
        return QJsonDocument::fromJson(diskFiles.value(projectFiles.value(project))).object();
    QList<Service> entries;
    for (const auto &service : services)
        if (service.project == project)
            entries.append(service);
    QJsonObject config{{"version", 1}, {"project", project}, {"services", encodeServices(entries, false)}};
    if (mysqlMode(project) == "docker")
        config.insert("mysqlMode", "docker");
    if (project == sharedServicesProject && !nginxExe.isEmpty())
        config.insert("nginx", QJsonObject{{"executable", nginxExe}, {"config", nginxFile}});
    return config;
}

QString Store::backupDirectory() const
{
    return QDir(root).filePath("backups/config");
}

bool Store::sameCatalog(const Store &other) const
{
    return root == other.root && diskFiles == other.diskFiles && projects == other.projects &&
           services == other.services && nginxExe == other.nginxExe && nginxFile == other.nginxFile &&
           mysqlModes == other.mysqlModes && encodeTrash(archived) == encodeTrash(other.archived);
}

bool Store::writeBackup(const QString &path, QString &error) const
{
    const auto normalized = QDir::cleanPath(QDir::fromNativeSeparators(path));
    const auto base = QDir::cleanPath(root) + '/';
    if (!transferLocalPath(path) ||
        (normalized.startsWith(base, Qt::CaseInsensitive) &&
         !normalized.startsWith(backupDirectory() + '/', Qt::CaseInsensitive))) {
        error = QStringLiteral("请选择本机备份文件，或使用应用的配置备份目录。");
        return false;
    }
    QJsonArray items;
    QJsonValue shared = QJsonValue::Null;
    QSet<QString> occupied;
    for (const auto &project : projects)
        if (projectFiles.contains(project) && project != sharedServicesProject)
            occupied.insert(projectFiles.value(project).section('/', 1, 1));
    for (const auto &project : projects) {
        const auto config = projectDocument(project);
        if (project == sharedServicesProject) {
            shared = config;
            continue;
        }
        auto slug = projectFiles.value(project).section('/', 1, 1);
        if (slug.isEmpty()) {
            slug = projectSlug(project);
            for (int i = 2; occupied.contains(slug); ++i)
                slug = projectSlug(project) + '-' + QString::number(i);
        }
        occupied.insert(slug);
        items.append(QJsonObject{{"slug", slug}, {"config", config}});
    }
    const auto bytes = QJsonDocument(QJsonObject{{"format", "pm-config-backup"}, {"version", 1},
        {"projects", items}, {"shared", shared}}).toJson(QJsonDocument::Compact) + '\n';
    if (bytes.size() > backupLimit) {
        error = QStringLiteral("备份超过 64 MiB 上限。");
        return false;
    }
    return writeBytes(normalized, bytes, error);
}

bool Store::planTransfer(const QString &path, bool restore, Store &candidate, QString &preview, QString &error,
                         const std::function<bool()> &cancelled) const
{
    QByteArray bytes;
    if (!transferLocalPath(path)) {
        error = QStringLiteral("请选择本机磁盘上的配置文件，且路径不能经过重解析点。");
        return false;
    }
    if (!readBytes(path, bytes, error, backupLimit) || (cancelled && cancelled()))
        return false;
    const auto json = QJsonDocument::fromJson(bytes);
    if (!QByteArrayView(bytes).isValidUtf8() || !json.isObject() || !uniqueJsonKeys(bytes)) {
        error = QStringLiteral("文件必须是 UTF-8 JSON 对象，且不能包含重复键。");
        return false;
    }
    const auto source = json.object();
    QList<QPair<QString, QJsonObject>> incoming;
    const bool isBackup = source.contains("format");
    if (isBackup) {
        if (source.value("format") != "pm-config-backup" || source.value("version") != 1 ||
            !onlyFields(source, {"format", "version", "projects", "shared"}) ||
            !source.value("projects").isArray() || (!source.value("shared").isNull() && !source.value("shared").isObject())) {
            error = QStringLiteral("备份的格式、版本或项目列表不受支持。");
            return false;
        }
        QSet<QString> slugs;
        for (const auto &item : source.value("projects").toArray()) {
            const auto project = item.toObject();
            const auto slug = project.value("slug").toString();
            const auto config = project.value("config").toObject();
            if (!onlyFields(project, {"slug", "config"}) || !safeFolder(slug) || slugs.contains(slug) ||
                config.isEmpty() || config.value("project") == sharedServicesProject) {
                error = QStringLiteral("备份中有无效或重复的项目目录，公共服务必须放在 shared。");
                return false;
            }
            slugs.insert(slug);
            incoming.append({projectFile(slug), config});
        }
        if (source.value("shared").isObject()) {
            const auto config = source.value("shared").toObject();
            if (config.value("project") != sharedServicesProject) {
                error = QStringLiteral("shared 配置必须使用保留名称“公共服务”。");
                return false;
            }
            incoming.append({sharedFile, config});
        }
    } else if (restore) {
        error = QStringLiteral("恢复备份需要选择 pm-config-backup v1 全量备份。");
        return false;
    } else {
        if (bytes.size() > configLimit) {
            error = QStringLiteral("单项目配置超过 4 MiB 上限。");
            return false;
        }
        incoming.append({QString{}, source});
    }

    QHash<QString, QByteArray> next;
    auto order = restore ? QStringList{} : projects;
    auto byName = restore ? QHash<QString, QString>{} : projectFiles;
    auto archivedState = QJsonDocument::fromJson(diskFiles.value(stateFile)).object();
    if (!archivedState.contains("trash"))
        archivedState.insert("trash", encodeTrash(archived));
    QSet<QString> named;
    QSet<QString> occupied;
    if (!restore) {
        for (const auto &project : projects) {
            auto target = byName.value(project);
            if (target.isEmpty()) {
                target = project == sharedServicesProject ? sharedFile : projectFile(projectSlug(project));
                for (int suffix = 2; byName.values().contains(target); ++suffix)
                    target = projectFile(projectSlug(project) + '-' + QString::number(suffix));
                byName.insert(project, target);
            }
            occupied.insert(target);
            next.insert(target, diskFiles.contains(target) ? diskFiles.value(target) :
                QJsonDocument(projectDocument(project)).toJson());
        }
    }
    for (const auto &[requested, config] : incoming) {
        if (cancelled && cancelled())
            return false;
        const auto name = config.value("project").toString();
        if (name.trimmed().isEmpty() || named.contains(name) || name.contains(u'\0')) {
            error = QStringLiteral("导入文件包含无效或重复的项目名。");
            return false;
        }
        named.insert(name);
        auto target = byName.value(name);
        if (!requested.isEmpty() && occupied.contains(requested) && requested != target) {
            error = QStringLiteral("备份目录与本机另一项目冲突。请检查备份中的 slug 和项目名。");
            return false;
        }
        if (target.isEmpty()) {
            target = requested;
            if (target.isEmpty()) {
                target = name == sharedServicesProject ? sharedFile : projectFile(projectSlug(name));
                for (int suffix = 2; occupied.contains(target); ++suffix)
                    target = projectFile(projectSlug(name) + '-' + QString::number(suffix));
            }
            byName.insert(name, target);
        }
        if (!order.contains(name))
            order.append(name);
        occupied.insert(target);
        const auto raw = diskFiles.value(target);
        const auto data = QJsonDocument::fromJson(raw).object() == config ? raw :
            QJsonDocument(config).toJson(QJsonDocument::Compact) + '\n';
        if (data.size() > configLimit) {
            error = QStringLiteral("备份中的单项目配置超过 4 MiB 上限。");
            return false;
        }
        next.insert(target, data);
    }
    if (restore && order.removeOne(sharedServicesProject)) {
        const auto oldIndex = projects.indexOf(sharedServicesProject);
        order.insert(oldIndex < 0 ? order.size() : qMin(oldIndex, order.size()), sharedServicesProject);
    }
    archivedState.insert("version", 1);
    archivedState.insert("projects", QJsonArray::fromStringList(order));
    const auto state = QJsonDocument::fromJson(diskFiles.value(stateFile)).object() == archivedState ?
        diskFiles.value(stateFile) : QJsonDocument(archivedState).toJson();
    if (state.size() > configLimit) {
        error = QStringLiteral("项目索引超过 4 MiB 上限。");
        return false;
    }
    next.insert(stateFile, state);
    if (!candidate.loadLayout(next, error, false))
        return false;

    auto lines = QStringList{restore ?
        QStringLiteral("恢复会按备份替换项目和公共服务。以下列出变更。") :
        QStringLiteral("导入会合并项目。已有同名项目整项覆盖，其余项目保留。")};
    lines.append(QStringLiteral("命令预览隐藏自定义程序名、参数与环境变量值。\n"));
    for (const auto &entry : candidate.services) {
        if (cancelled && cancelled())
            return false;
        auto problem = validateService(entry, true);
        if (problem.isEmpty() && (entry.id.contains(u'\0') || entry.name.contains(u'\0') ||
            !validCommandShape(entry.start) || !validCommandShape(entry.stop) || !validCommandShape(entry.build) ||
            !validCommandShape(entry.restart)))
            problem = QStringLiteral("服务标识、名称或命令无效。");
        if (!problem.isEmpty()) {
            error = QStringLiteral("候选配置中服务“%1 / %2” · %3").arg(entry.project, entry.id, problem);
            return false;
        }
    }
    const auto describeCommand = [](const Command &command) {
        if (!command.present())
            return QStringLiteral("无");
        const auto base = QFileInfo(QDir::fromNativeSeparators(command.program)).fileName().toLower();
        static const QStringList known{"java", "java.exe", "node", "node.exe", "python", "python.exe",
            "docker", "docker.exe", "cmd", "cmd.exe", "powershell", "powershell.exe", "pwsh", "pwsh.exe"};
        return QStringLiteral("%1（%2 个参数，%3 个环境变量）")
            .arg(known.contains(base) ? base : QStringLiteral("自定义程序")).arg(command.arguments.size()).arg(command.environment.size());
    };
    auto all = candidate.projects;
    QHash<QString, const Service *> oldServices;
    for (const auto &service : services)
        oldServices.insert(service.id, &service);
    for (const auto &name : projects)
        if (!all.contains(name))
            all.append(name);
    for (const auto &name : all) {
        if (cancelled && cancelled())
            return false;
        const bool had = projects.contains(name);
        const bool has = candidate.projects.contains(name);
        const auto status = !had ? QStringLiteral("新增") : !has ? QStringLiteral("移除") :
            projectDocument(name) == candidate.projectDocument(name) &&
            projectFiles.value(name) == candidate.projectFiles.value(name) ? QStringLiteral("保留") : QStringLiteral("覆盖");
        lines.append(QStringLiteral("%1 · %2").arg(status, name));
        if (status == QStringLiteral("保留"))
            continue;
        if (had && has && projectFiles.contains(name) && projectFiles.value(name) != candidate.projectFiles.value(name))
            lines.append(QStringLiteral("  配置目录 · %1 → %2").arg(projectFiles.value(name), candidate.projectFiles.value(name)));
        for (const auto *snapshot : {this, static_cast<const Store *>(&candidate)}) {
            for (const auto &entry : snapshot->services) {
                if (entry.project != name)
                    continue;
                lines.append(QStringLiteral("  %1 %2（%3） · 端口 %4 · 启动 %5 · 停止 %6 · 构建 %7 · 重启 %8")
                    .arg(snapshot == this ? QStringLiteral("原有") : QStringLiteral("写入"), entry.name, entry.id)
                    .arg(entry.port).arg(describeCommand(entry.start), describeCommand(entry.stop), describeCommand(entry.build),
                                         entry.restart.present() ? describeCommand(entry.restart) : QStringLiteral("先停止再启动")));
                if (const auto *old = oldServices.value(entry.id); snapshot != this && old) {
                    QStringList changes;
                    if (old->start != entry.start)
                        changes.append(QStringLiteral("启动"));
                    if (old->stop != entry.stop)
                        changes.append(QStringLiteral("停止"));
                    if (old->build != entry.build)
                        changes.append(QStringLiteral("构建"));
                    if (old->restart != entry.restart)
                        changes.append(QStringLiteral("重启"));
                    if (old->maven != entry.maven)
                        changes.append(QStringLiteral("Maven 选项"));
                    if (!changes.isEmpty())
                        lines.append(QStringLiteral("    命令已更改 · %1").arg(changes.join(QStringLiteral("、"))));
                }
                if (snapshot != this && entry.maven.value("enabled").toBool())
                    lines.append(QStringLiteral("    当前配置启用 Maven。选择导入或恢复只会写入配置。"));
                if (snapshot != this && !entry.observe && entry.windowsService.isEmpty() && !QFileInfo(entry.directory).isDir())
                    lines.append(QStringLiteral("    本机工作目录尚不可用。运行前需要配置有效路径。"));
            }
        }
    }
    if (order != projects)
        lines.append(QStringLiteral("\n项目顺序 · %1").arg(order.join(QStringLiteral(" → "))));
    if (nginxExe != candidate.nginxExe || nginxFile != candidate.nginxFile)
        lines.append(QStringLiteral("公共服务的 Nginx 绑定将变更。"));
    lines.append(QStringLiteral("当前草稿箱保留。"));
    preview = lines.join('\n');
    return true;
}

bool Store::commitTransfer(const Store &candidate, bool restore, QString &backup, QString &error) const
{
    if (root != candidate.root) {
        error = QStringLiteral("配置预览的数据目录已改变。");
        return false;
    }
    if (sameCatalog(candidate) && !restore)
        return true;
    const QDir config(configDirectory());
    if (!QDir().mkpath(config.absolutePath())) {
        error = QStringLiteral("无法创建配置目录。");
        return false;
    }
    QLockFile lock(config.filePath(writeLockFile));
    if (!lock.tryLock()) {
        error = QStringLiteral("配置正在写入，请稍后重试。");
        return false;
    }
    QHash<QString, QByteArray> current;
    if (!readLayout(QDir(configDirectory()), current, error))
        return false;
    if (current != diskFiles) {
        error = QStringLiteral("磁盘配置自预览后已改变。请重新加载后再预览。");
        return false;
    }
    const auto folder = backupDirectory();
    if (!transferLocalPath(folder) || !QDir().mkpath(folder)) {
        error = QStringLiteral("无法创建本机自动备份目录。");
        return false;
    }
    backup = QDir(folder).filePath(QStringLiteral("before-%1-%2.json")
        .arg(QDateTime::currentDateTimeUtc().toString("yyyyMMdd-HHmmss-zzz"),
             QUuid::createUuid().toString(QUuid::WithoutBraces)));
    if (!writeBackup(backup, error)) {
        backup.clear();
        return false;
    }
    return writeTransfer(QDir(configDirectory()), diskFiles, candidate.diskFiles, error);
}

bool Store::saveCatalog(const QStringList &newProjects, const QList<Service> &newServices, const QList<TrashEntry> &newTrash,
                        const QHash<QString, QString> &newModes, QString &error)
{
    if (!localPath(root) || !QDir().mkpath(root)) {
        error = QStringLiteral("无法创建本机数据目录。");
        return false;
    }
    QHash<QString, QString> files;
    QHash<QString, QByteArray> payload;
    QSet<QString> occupied;
    for (const auto &path : projectFiles)
        occupied.insert(path);
    const auto add = [&](const QString &path, const QJsonObject &document) {
        const auto previous = diskFiles.value(path);
        payload.insert(path, QJsonDocument::fromJson(previous).object() == document
            ? previous : QJsonDocument(document).toJson());
    };
    for (const auto &project : newProjects) {
        auto path = project == sharedServicesProject ? sharedFile : projectFiles.value(project);
        if (path.isEmpty()) {
            const auto slug = projectSlug(project);
            path = QStringLiteral("projects/%1/config.json").arg(slug);
            for (int i = 2; occupied.contains(path); ++i)
                path = QStringLiteral("projects/%1-%2/config.json").arg(slug).arg(i);
        }
        occupied.insert(path);
        files.insert(project, path);
        QList<Service> entries;
        for (const auto &s : newServices)
            if (s.project == project)
                entries.append(s);
        auto document = QJsonDocument::fromJson(diskFiles.value(path)).object();
        QList<Service> oldEntries;
        const bool sameServices = document.value("services").isArray() &&
            decodeServices(document.value("services").toArray(), {project}, oldEntries, project) && oldEntries == entries;
        document.insert("version", 1);
        document.insert("project", project);
        if (!sameServices)
            document.insert("services", encodeServices(entries, false));
        if (newModes.value(project) == "docker")
            document.insert("mysqlMode", "docker");
        else if (document.value("mysqlMode") == "docker")
            document.insert("mysqlMode", "local");
        if (project == sharedServicesProject && !nginxExe.isEmpty() && !nginxFile.isEmpty())
            document.insert("nginx", QJsonObject{{"executable", nginxExe}, {"config", nginxFile}});
        add(path, document);
    }
    add(stateFile, QJsonObject{{"version", 1}, {"projects", QJsonArray::fromStringList(newProjects)}, {"trash", encodeTrash(newTrash)}});
    if (!writeLayout(QDir(configDirectory()), diskFiles, payload, error))
        return false;
    projects = newProjects;
    services = newServices;
    archived = newTrash;
    mysqlModes = newModes;
    diskFiles = payload;
    projectFiles = files;
    return true;
}

bool Store::saveNginx(const QString &executable, const QString &config, QString &error)
{
    if (!localPath(executable) || !localPath(config)) {
        error = QStringLiteral("Nginx 需要本机程序及配置文件。");
        return false;
    }
    if (executable == nginxExe && config == nginxFile && projectFiles.contains(sharedServicesProject))
        return true;
    auto names = projects;
    if (!names.contains(sharedServicesProject))
        names.append(sharedServicesProject);
    const auto oldExe = nginxExe;
    const auto oldFile = nginxFile;
    nginxExe = executable;
    nginxFile = config;
    if (save(names, services, error))
        return true;
    nginxExe = oldExe;
    nginxFile = oldFile;
    return false;
}

bool Store::archiveProject(const QString &name, QString &error)
{
    auto nextProjects = projects;
    if (!nextProjects.removeOne(name)) {
        error = QStringLiteral("项目已不存在。");
        return false;
    }
    TrashEntry entry{QUuid::createUuid().toString(QUuid::WithoutBraces), name, {}, mysqlMode(name), true};
    if (name == sharedServicesProject) {
        entry.nginxExecutable = nginxExe;
        entry.nginxConfig = nginxFile;
    }
    auto nextServices = services;
    nextServices.removeIf([&](const Service &s) {
        if (s.project != name)
            return false;
        entry.services.append(s);
        return true;
    });
    auto nextModes = mysqlModes;
    nextModes.remove(name);
    if (!saveCatalog(nextProjects, nextServices, archived + QList{entry}, nextModes, error))
        return false;
    if (name == sharedServicesProject) {
        nginxExe.clear();
        nginxFile.clear();
    }
    return true;
}

bool Store::archiveService(const QString &id, QString &error)
{
    auto nextServices = services;
    const auto found = std::find_if(nextServices.begin(), nextServices.end(), [&](const Service &s) { return s.id == id; });
    if (found == nextServices.end()) {
        error = QStringLiteral("服务已不存在。");
        return false;
    }
    const TrashEntry entry{QUuid::createUuid().toString(QUuid::WithoutBraces), found->project, {*found}, {}, false};
    nextServices.erase(found);
    return saveCatalog(projects, nextServices, archived + QList{entry}, mysqlModes, error);
}

bool Store::restore(const QString &id, QString &project, QString &error)
{
    auto nextTrash = archived;
    const auto found = std::find_if(nextTrash.begin(), nextTrash.end(), [&](const TrashEntry &item) { return item.id == id; });
    if (found == nextTrash.end()) {
        error = QStringLiteral("该草稿箱条目已不存在。");
        return false;
    }
    auto entry = *found;
    nextTrash.erase(found);
    auto nextProjects = projects;
    auto nextModes = mysqlModes;
    auto name = entry.project;
    if (entry.wholeProject) {
        if (name == sharedServicesProject && nextProjects.contains(name)) {
            error = QStringLiteral("公共服务目录已有配置。归档的配置保留在草稿箱。");
            return false;
        }
        for (int i = 1; nextProjects.contains(name); ++i)
            name = QStringLiteral("%1（恢复 %2）").arg(entry.project).arg(i);
        nextProjects.append(name);
        if (entry.mysqlMode == "docker")
            nextModes.insert(name, entry.mysqlMode);
    } else if (!nextProjects.contains(name)) {
        error = QStringLiteral("请先从草稿箱恢复所属项目“%1”。").arg(name);
        return false;
    }
    for (auto &s : entry.services) {
        if (std::any_of(services.cbegin(), services.cend(), [&](const Service &active) { return active.id == s.id; })) {
            error = QStringLiteral("已有同标识服务“%1”，完整配置仍保留在草稿箱。").arg(s.name);
            return false;
        }
        s.project = name;
    }
    const auto oldExe = nginxExe;
    const auto oldFile = nginxFile;
    if (name == sharedServicesProject && entry.wholeProject) {
        nginxExe = entry.nginxExecutable;
        nginxFile = entry.nginxConfig;
    }
    if (!saveCatalog(nextProjects, services + entry.services, nextTrash, nextModes, error)) {
        nginxExe = oldExe;
        nginxFile = oldFile;
        return false;
    }
    project = name;
    return true;
}

QString Store::mysqlMode(const QString &project) const
{
    return mysqlModes.value(project, "local");
}

bool Store::hasMysqlSource(const QString &project, const QString &mode) const
{
    return std::any_of(services.cbegin(), services.cend(), [&](const Service &s) {
        return s.mysqlRole == mode && (s.project == project || (mode == "local" && s.project == sharedServicesProject))
            && validate(s).isEmpty();
    });
}

bool Store::selectMysql(const QString &project, const QString &mode, QString &error)
{
    if (!projects.contains(project) || (mode != "local" && mode != "docker") || !hasMysqlSource(project, mode)) {
        error = QStringLiteral("项目未配置此 MySQL 服务。");
        return false;
    }
    const auto previous = mysqlModes;
    mysqlModes.insert(project, mode);
    if (save(projects, services, error))
        return true;
    mysqlModes = previous;
    return false;
}

QList<Service> Store::activeServices() const
{
    QHash<QString, int> ports;
    int sharedMysqlPort = 0;
    QList<Service> active;
    for (const auto &s : services) {
        if (s.mysqlRole == "local" || s.mysqlRole == "docker") {
            if (s.project == sharedServicesProject && s.mysqlRole == "local")
                sharedMysqlPort = s.port;
            else if (s.mysqlRole != mysqlMode(s.project))
                continue;
            else
                ports.insert(s.project, s.port);
        }
        active.append(s);
    }
    for (auto &s : active) {
        if (s.mysqlRole == "client")
            s.mysqlPort = ports.value(s.project, mysqlMode(s.project) == "local" ? sharedMysqlPort : 0);
    }
    return active;
}
}
