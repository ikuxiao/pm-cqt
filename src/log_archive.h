#pragma once

#include "storage.h"

#include <QDateTime>
#include <QFile>
#include <atomic>

namespace lp {

class LogArchive {
public:
    void setRoot(const QString &dataDirectory);
    void append(const QDateTime &time, const QString &project, const QString &service, const QString &name,
                const QString &level, const QString &stream, const QString &message);
    QString currentFile() const { return file.fileName(); }
    QString error() const { return problem; }
private:
    QString directory, day, problem;
    QFile file;
};

struct LogFile {
    QString path, project, service, name;
    QStringList secrets;
    bool structured = false;
};

struct HistoryQuery {
    QString keyword, project, service;
    qsizetype offset = 0;
};

struct HistoryMatch {
    qsizetype source = 0;
    qint64 line = 0;
    QString target, text;
};

inline constexpr qsizetype logPageSize = 250;
struct HistoryResults {
    QList<LogFile> files;
    QList<HistoryMatch> matches;
    qsizetype total = 0, unreadable = 0;
};

QString serviceLogDirectory(const QString &dataDirectory, const QString &id);
QString redactLogText(const QString &text);
QString decodeLogBytes(QByteArrayView bytes, qsizetype *consumed = nullptr);
HistoryResults searchLogHistory(const QString &dataDirectory, const QList<Service> &services, const HistoryQuery &query,
                                const std::atomic_bool *cancelled = nullptr);
QString prepareLogFile(const LogFile &source, const QString &previewDirectory);

} // namespace lp
