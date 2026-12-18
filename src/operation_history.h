#pragma once

#include <QDateTime>
#include <QElapsedTimer>
#include <QList>
#include <QObject>

namespace lp {

enum class OperationResult { Running, Success, Failed, Cancelled, Timeout, Interrupted, Skipped };

struct OperationRecord {
    quint64 id = 0;
    QString action, target, project, service;
    QDateTime started, ended;
    qint64 durationMs = 0;
    OperationResult result = OperationResult::Running;
    QElapsedTimer timer;
    qint64 elapsed() const { return timer.isValid() ? timer.elapsed() : durationMs; }
};

class OperationHistory : public QObject {
    Q_OBJECT
public:
    explicit OperationHistory(const QString &directory);
    ~OperationHistory() override;
    quint64 start(const QString &action, const QString &target, const QString &project = {}, const QString &service = {});
    void finish(quint64 id, OperationResult result);
    void finish(quint64 id, bool success) { finish(id, success ? OperationResult::Success : OperationResult::Failed); }
    const QList<OperationRecord> &active() const { return running; }
    const QList<OperationRecord> &completed() const { return records; }
    QString error() const { return problem; }
signals:
    void changed();
    void finished(const lp::OperationRecord &record);
private:
    bool complete(quint64 id, OperationResult result);
    void save();
    QString path, problem;
    QList<OperationRecord> running, records;
    quint64 nextId = 0;
    bool readable = true;
};

QString operationResultText(OperationResult result);
QString operationDuration(qint64 milliseconds);

} // namespace lp
