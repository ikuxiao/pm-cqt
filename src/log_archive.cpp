#include "log_archive.h"
#include "runtime.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QRegularExpression>
#include <QSaveFile>
#include <QStringDecoder>
#include <windows.h>
#include <QUuid>
#include <algorithm>
#include <utility>

namespace lp {
namespace {
constexpr qint64 segmentSize = 16 * 1024 * 1024;

bool logFileIsLocal(const LogFile &file)
{
    return localPathWithoutLinks(file.path) && QFileInfo(file.path).isFile();
}

QStringList serviceSecrets(const Service &service)
{
    QStringList values;
    for (const auto *command : {&service.start, &service.stop, &service.build, &service.restart})
        values += sensitiveCommandValues(*command);
    values.removeDuplicates();
    std::sort(values.begin(), values.end(), [](const auto &a, const auto &b) { return a.size() > b.size(); });
    return values;
}

QList<LogFile> logFiles(const QString &data, const QList<Service> &services)
{
    QList<LogFile> files;
    const QDir archive(QDir(data).filePath("logs"));
    if (localPathWithoutLinks(archive.absolutePath()))
        for (const auto &entry : archive.entryList({"pmc-*.log"}, QDir::Files | QDir::NoSymLinks, QDir::Name | QDir::Reversed))
            files.append({archive.filePath(entry), {}, {}, QStringLiteral("pmc 日志"), {}, true});

    const QDir raw(QDir(data).filePath("service-runtime"));
    if (!localPathWithoutLinks(raw.absolutePath()))
        return files;
    QHash<QString, Service> known;
    for (const auto &s : services) {
        known.insert(QFileInfo(serviceLogDirectory(data, s.id)).fileName(), s);
        if (!s.logFile.isEmpty()) {
            const LogFile bound{s.logFile, s.project, s.id, s.name, serviceSecrets(s)};
            if (logFileIsLocal(bound))
                files.append(bound);
        }
    }
    for (const auto &name : raw.entryList(QDir::Dirs | QDir::NoDotAndDotDot | QDir::NoSymLinks, QDir::Name)) {
        const QDir directory(raw.filePath(name));
        if (!localPathWithoutLinks(directory.absolutePath()))
            continue;
        auto s = known.value(name);
        if (s.id.isEmpty()) {
            QByteArray bytes;
            QString error;
            const auto metadata = directory.filePath("log-service.json");
            if (!localPathWithoutLinks(metadata) || !readBytes(metadata, bytes, error, 16384))
                continue;
            const auto record = QJsonDocument::fromJson(bytes).object();
            s.id = record.value("id").toString();
            s.project = record.value("project").toString();
            s.name = record.value("name").toString();
            if (s.id.isEmpty() || serviceLogDirectory(data, s.id) != directory.absolutePath())
                continue;
        }
        const auto secrets = serviceSecrets(s);
        for (const auto &entry : directory.entryList({"stdout*.log", "stderr*.log"},
                                                    QDir::Files | QDir::NoSymLinks, QDir::Name | QDir::Reversed))
            files.append({directory.filePath(entry), s.project, s.id, s.name, secrets});
    }
    return files;
}

QByteArray readSnapshotLine(QFile &file, qint64 end)
{
    QByteArray line;
    char buffer[8192];
    while (file.pos() < end) {
        const auto count = file.readLine(buffer, qMin<qint64>(sizeof(buffer), end - file.pos() + 1));
        if (count <= 0)
            break;
        line.append(buffer, count);
        if (buffer[count - 1] == '\n')
            break;
    }
    return line;
}
}

QString decodeLogBytes(QByteArrayView bytes, qsizetype *consumed)
{
    if (bytes.empty()) {
        if (consumed)
            *consumed = 0;
        return {};
    }
    const auto size = bytes.size();
    const auto retry = consumed ? std::min<qsizetype>(3, size - 1) : 0;
    for (qsizetype suffix = 0; suffix <= retry; ++suffix) {
        QStringDecoder utf8(QStringDecoder::Utf8, QStringDecoder::Flag::Stateless);
        QString text = utf8.decode(bytes.first(size - suffix));
        if (!utf8.hasError()) {
            if (consumed)
                *consumed = size - suffix;
            return text;
        }
    }
    // GB18030 also accepts GBK and keeps the two encodings consistent across capture and search.
    for (qsizetype suffix = 0; suffix <= retry; ++suffix) {
        const auto count = int(size - suffix);
        const auto length = MultiByteToWideChar(54936, MB_ERR_INVALID_CHARS, bytes.data(), count, nullptr, 0);
        if (length <= 0)
            continue;
        QString text(length, Qt::Uninitialized);
        if (MultiByteToWideChar(54936, MB_ERR_INVALID_CHARS, bytes.data(), count,
                                reinterpret_cast<wchar_t *>(text.data()), length) != length)
            continue;
        if (consumed)
            *consumed = count;
        return text;
    }
    if (consumed)
        *consumed = size;
    return QString::fromUtf8(bytes);
}

QString redactLogText(const QString &text)
{
    // A subprocess may print credentials that never appeared in its command.
    // Suppress the whole line so that quoted values and spaces cannot bypass masking.
    static const QRegularExpression credentials(
        R"((?:password|passwd|pwd|secret|token|credential|authorization|cookie|api[-_]?key|private[-_]?key|access[-_]?key)["']?\s*[:=]|\b(?:bearer|basic)\s+\S+|://[^\s/@]+@|-----BEGIN [^-]*PRIVATE KEY-----|^[A-Za-z0-9+/]{60,}={0,2}\s*$)",
        QRegularExpression::CaseInsensitiveOption);
    if (credentials.match(text).hasMatch())
        return QStringLiteral("[redacted]");
    return text;
}

void LogArchive::setRoot(const QString &dataDirectory)
{
    file.close();
    file.setFileName({});
    directory = QDir(dataDirectory).filePath("logs");
    day.clear();
}

void LogArchive::append(const QDateTime &time, const QString &project, const QString &service, const QString &name,
                        const QString &level, const QString &stream, const QString &message)
{
    if (directory.isEmpty())
        return;
    const auto date = time.date().toString("yyyyMMdd");
    if (!file.isOpen() || day != date || file.size() >= segmentSize) {
        file.close();
        if (!localPathWithoutLinks(directory) || !QDir().mkpath(directory)) {
            problem = QStringLiteral("无法建立本机日志目录。");
            return;
        }
        const QDir root(directory);
        const auto stem = "pmc-" + date + "-";
        const auto previous = root.entryList({stem + "*.log"}, QDir::Files | QDir::NoSymLinks, QDir::Name | QDir::Reversed);
        auto path = previous.isEmpty() ? QString{} : root.filePath(previous.constFirst());
        if (path.isEmpty() || !localPathWithoutLinks(path) || QFileInfo(path).size() >= segmentSize)
            path = root.filePath(stem + QDateTime::currentDateTime().toString("HHmmsszzz-") +
                                 QUuid::createUuid().toString(QUuid::Id128) + ".log");
        file.setFileName(path);
        if (!localPathWithoutLinks(path) || !file.open(QIODevice::WriteOnly | QIODevice::Append)) {
            problem = QStringLiteral("无法打开本机日志文件。");
            return;
        }
        day = date;
    }
    auto bytes = QJsonDocument(QJsonObject{{"time", time.toString(Qt::ISODateWithMs)}, {"project", redactLogText(project)},
        {"service", redactLogText(service)}, {"name", redactLogText(name)}, {"level", level}, {"stream", stream},
        {"message", redactLogText(message)}})
        .toJson(QJsonDocument::Compact) + '\n';
    if (file.write(bytes) != bytes.size() || !file.flush()) {
        problem = QStringLiteral("本机日志写入失败。");
        file.close();
    } else {
        problem.clear();
    }
}

QString serviceLogDirectory(const QString &dataDirectory, const QString &id)
{
    const auto key = QCryptographicHash::hash(id.toUtf8(), QCryptographicHash::Sha256).toHex();
    return QDir(dataDirectory).filePath("service-runtime/" + QString::fromLatin1(key));
}

HistoryResults searchLogHistory(const QString &dataDirectory, const QList<Service> &services, const HistoryQuery &query,
                                const std::atomic_bool *cancelled)
{
    HistoryResults result;
    result.files = logFiles(dataDirectory, services);
    if (query.keyword.isEmpty())
        return result;
    for (qsizetype source = 0; source < result.files.size(); ++source) {
        const auto &entry = result.files.at(source);
        if (!entry.structured && ((!query.project.isEmpty() && entry.project != query.project) ||
                                  (!query.service.isEmpty() && entry.service != query.service)))
            continue;
        QFile file(entry.path);
        if (!logFileIsLocal(entry) || !file.open(QIODevice::ReadOnly)) {
            ++result.unreadable;
            continue;
        }
        const auto end = file.size();
        for (qint64 line = 1; file.pos() < end; ++line) {
            if (cancelled && cancelled->load())
                return result;
            const auto bytes = readSnapshotLine(file, end);
            if (bytes.isEmpty())
                break;
            QString text, target;
            if (entry.structured) {
                const auto object = QJsonDocument::fromJson(bytes).object();
                const auto project = object.value("project").toString();
                const auto service = object.value("service").toString();
                if (object.isEmpty() || (!query.project.isEmpty() && project != query.project) ||
                    (!query.service.isEmpty() && service != query.service))
                    continue;
                text = redactLogText(object.value("message").toString());
                const auto name = object.value("name").toString();
                target = project.isEmpty() || object.value("stream") == QStringLiteral("operation") ? name : project + " / " + name;
            } else {
                text = maskCommandValues(redactLogText(decodeLogBytes(bytes).trimmed()), entry.secrets, "[redacted]");
                target = entry.project + " / " + entry.name;
            }
            if (!text.contains(query.keyword, Qt::CaseInsensitive))
                continue;
            if (result.total++ >= query.offset && result.matches.size() < logPageSize)
                result.matches.append({source, line, redactLogText(target), text.left(1024)});
        }
    }
    return result;
}

QString prepareLogFile(const LogFile &source, const QString &previewDirectory)
{
    if (!logFileIsLocal(source))
        return {};
    if (previewDirectory.isEmpty() || !localPathWithoutLinks(previewDirectory))
        return {};
    QFile input(source.path);
    QSaveFile output(QDir(previewDirectory).filePath(QUuid::createUuid().toString(QUuid::Id128) + ".log"));
    if (!input.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly))
        return {};
    const auto end = input.size();
    while (input.pos() < end) {
        const auto line = readSnapshotLine(input, end);
        if (line.isEmpty())
            return {};
        QByteArray text;
        if (source.structured) {
            auto object = QJsonDocument::fromJson(line).object();
            if (object.isEmpty()) {
                text = "[redacted]\n";
            } else {
                for (auto it = object.begin(); it != object.end(); ++it)
                    if (it.value().isString())
                        it.value() = redactLogText(it.value().toString());
                text = QJsonDocument(object).toJson(QJsonDocument::Compact) + '\n';
            }
        } else {
            text = maskCommandValues(redactLogText(decodeLogBytes(line)), source.secrets, "[redacted]").toUtf8();
            if (line.endsWith('\n') && !text.endsWith('\n'))
                text.append('\n');
        }
        if (output.write(text) != text.size())
            return {};
    }
    return output.commit() ? output.fileName() : QString{};
}

} // namespace lp
