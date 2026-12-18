#pragma once

#include "nginx.h"
#include "storage.h"
#include <QJsonObject>

namespace lp {

struct ConfigFile {
    QString path;
    QByteArray bytes;
    QString text;
    bool bom = false;
    bool crlf = false;
};

bool loadConfig(const QString &path, ConfigFile &config, QString &error);
QByteArray configBytes(const ConfigFile &config, QString text);
QStringList configDiff(const ConfigFile &before, const ConfigFile &after);
bool saveConfig(const QString &root, const ConfigFile &before, const QByteArray &bytes, QString &error);
bool lastBackup(const QString &root, const ConfigFile &before, ConfigFile &backup, QString &error);

struct ConfigurationIssue {
    QString file, project, service, field, error;
};

QList<ConfigurationIssue> validateConfiguration(const Store &store, QList<NginxRoute> &routes);

struct Environment {
    QJsonObject values;
    bool complete = true;
};

Environment scanEnvironment(const QList<Service> &services, bool scanTools = true);
QStringList differences(const QJsonObject &baseline, const QJsonObject &current);
bool loadBaseline(const QString &root, const QString &project, QJsonObject &baseline, QString &error);
bool saveBaseline(const QString &root, const QString &project, const QJsonObject &baseline, QString &error);

struct GitState {
    QString directory, branch, commit, upstream, error;
    QStringList branches;
    bool dirty = false;
};

GitState inspectGit(const QString &directory);
bool switchGit(const QString &directory, const QString &branch, QString &error);

}
