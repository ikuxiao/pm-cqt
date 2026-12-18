#include "operation_history.h"
#include "log_archive.h"
#include "storage.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <algorithm>

namespace lp {
namespace {
constexpr int maxRecords = 2000;
constexpr int maxLabelLength = 128;
constexpr qint64 maxBytes = 8 * 1024 * 1024;

QString resultKey(OperationResult result)
{
    switch (result) {
    case OperationResult::Running: return "running";
    case OperationResult::Success: return "success";
    case OperationResult::Failed: return "failed";
    case OperationResult::Cancelled: return "cancelled";
    case OperationResult::Timeout: return "timeout";
    case OperationResult::Interrupted: return "interrupted";
    case OperationResult::Skipped: return "skipped";
    }
    return {};
}
}

QString operationResultText(OperationResult result)
{
    switch (result) {
    case OperationResult::Running: return QStringLiteral("进行中");
    case OperationResult::Success: return QStringLiteral("成功");
    case OperationResult::Failed: return QStringLiteral("失败");
    case OperationResult::Cancelled: return QStringLiteral("已取消");
    case OperationResult::Timeout: return QStringLiteral("超时");
    case OperationResult::Interrupted: return QStringLiteral("已中断");
    case OperationResult::Skipped: return QStringLiteral("已跳过");
    }
    return {};
}

QString operationDuration(qint64 milliseconds)
{
    const auto seconds = milliseconds / 1000;
    if (!seconds)
        return QStringLiteral("%1 毫秒").arg(milliseconds);
    if (seconds < 60)
        return QStringLiteral("%1 秒").arg(double(milliseconds) / 1000, 0, 'f', 1);
    return QStringLiteral("%1:%2:%3").arg(seconds / 3600, 2, 10, u'0')
        .arg(seconds / 60 % 60, 2, 10, u'0').arg(seconds % 60, 2, 10, u'0');
}

OperationHistory::OperationHistory(const QString &directory)
    : path(QDir(directory).filePath("operation-history.json"))
{
    if (!localPathWithoutLinks(path)) {
        readable = false;
        problem = QStringLiteral("操作记录必须保存在本机数据目录。");
        return;
    }
    if (!QFileInfo::exists(path))
        return;
    QByteArray bytes;
    QJsonObject saved;
    if (readBytes(path, bytes, problem, maxBytes))
        saved = QJsonDocument::fromJson(bytes).object();
    if (saved.value("version") != 1 || !saved.value("records").isArray()) {
        readable = false;
        problem = QStringLiteral("无法读取操作记录，已保留原文件。");
        return;
    }
    for (const auto &item : saved.value("records").toArray()) {
        if (records.size() >= maxRecords)
            break;
        const auto row = item.toObject();
        OperationRecord record;
        record.id = ++nextId;
        record.action = redactLogText(row.value("action").toString()).left(maxLabelLength);
        record.target = redactLogText(row.value("target").toString()).left(maxLabelLength);
        record.started = QDateTime::fromString(row.value("started").toString(), Qt::ISODateWithMs);
        record.ended = QDateTime::fromString(row.value("ended").toString(), Qt::ISODateWithMs);
        record.durationMs = row.value("durationMs").toInteger(-1);
        for (const auto result : {OperationResult::Success, OperationResult::Failed, OperationResult::Cancelled,
                                  OperationResult::Timeout, OperationResult::Interrupted, OperationResult::Skipped})
            if (row.value("result") == resultKey(result))
                record.result = result;
        if (record.started.isValid() && record.ended.isValid() && record.durationMs >= 0 &&
            record.result != OperationResult::Running)
            records.append(record);
    }
}

OperationHistory::~OperationHistory()
{
    if (running.isEmpty())
        return;
    while (!running.isEmpty())
        complete(running.constFirst().id, OperationResult::Interrupted);
    save();
}

quint64 OperationHistory::start(const QString &action, const QString &target, const QString &project, const QString &service)
{
    OperationRecord record;
    record.id = ++nextId;
    record.action = redactLogText(action).left(maxLabelLength);
    record.target = redactLogText(target).left(maxLabelLength);
    record.project = project;
    record.service = service;
    record.started = QDateTime::currentDateTimeUtc();
    record.timer.start();
    running.prepend(record);
    emit changed();
    return record.id;
}

bool OperationHistory::complete(quint64 id, OperationResult result)
{
    const auto active = std::find_if(running.begin(), running.end(), [id](const auto &record) { return record.id == id; });
    if (active == running.end())
        return false;
    auto record = *active;
    running.erase(active);
    record.durationMs = record.timer.elapsed();
    record.timer.invalidate();
    record.ended = QDateTime::currentDateTimeUtc();
    record.result = result;
    records.prepend(record);
    if (records.size() > maxRecords)
        records.removeLast();
    return true;
}

void OperationHistory::finish(quint64 id, OperationResult result)
{
    if (!complete(id, result))
        return;
    save();
    emit finished(records.constFirst());
    emit changed();
}

void OperationHistory::save()
{
    if (!readable)
        return;
    QJsonArray rows;
    for (const auto &record : records)
        rows.append(QJsonObject{{"action", record.action}, {"target", record.target},
            {"started", record.started.toString(Qt::ISODateWithMs)}, {"ended", record.ended.toString(Qt::ISODateWithMs)},
            {"durationMs", record.durationMs}, {"result", resultKey(record.result)}});
    QString error;
    if (localPathWithoutLinks(path) &&
        writeBytes(path, QJsonDocument(QJsonObject{{"version", 1}, {"records", rows}}).toJson(QJsonDocument::Compact), error))
        problem.clear();
    else
        problem = QStringLiteral("暂时无法保存本机操作记录。");
}

} // namespace lp
