#pragma once

#include <QByteArray>
#include <QHash>
#include <QList>
#include <QJsonObject>
#include <QStringList>
#include <functional>

namespace lp {

inline const QString sharedServicesProject = QStringLiteral("公共服务");

struct Command {
    QString program;
    QStringList arguments;
    QHash<QString, QString> environment;
    bool present() const { return !program.isEmpty(); }
    bool operator==(const Command &) const = default;
};

struct Service {
    QString id;
    QString project;
    QString name;
    QString type = QStringLiteral("Java");
    int layer = 1;
    int port = 0;
    int requiresPort = 0;
    bool observe = false;
    QString directory;
    Command start, stop, build, restart;
    QJsonObject maven;
    QString configFile, logFile, repository;
    QString readinessPath;
    QString mysqlRole, windowsService;
    int mysqlPort = 0;
    bool developmentEnabled() const {
        return !observe && type == "Java" && windowsService.isEmpty() &&
               maven.value("developmentEnabled").toBool();
    }
    bool canBuild() const {
        return !observe && windowsService.isEmpty() &&
               (build.present() || developmentEnabled() || (type == "Java" && maven.value("enabled").toBool()));
    }
    bool operator==(const Service &) const = default;
};

struct TrashEntry {
    QString id, project;
    QList<Service> services;
    QString mysqlMode;
    bool wholeProject = false;
    QString nginxExecutable, nginxConfig;
};

QString layerName(int layer);
bool localPath(const QString &path);
bool localPathWithoutLinks(const QString &path);
QString validate(const Service &service);
bool commandConfigured(const Command &command);
bool validCommandShape(const Command &command);
bool readBytes(const QString &path, QByteArray &data, QString &error, qint64 limit = 1024 * 1024);
bool writeBytes(const QString &path, const QByteArray &data, QString &error);

class Store {
public:
    explicit Store(QString directory);
    bool load(QString &error, bool migrate = true);
    bool save(const QStringList &projects, const QList<Service> &services, QString &error);
    bool saveCommands(const Service &before, const Service &after, QString &backup, QString &error);
    bool archiveProject(const QString &name, QString &error);
    bool archiveService(const QString &id, QString &error);
    bool restore(const QString &id, QString &project, QString &error);
    const QList<TrashEntry> &trash() const { return archived; }
    QString mysqlMode(const QString &project) const;
    bool hasMysqlSource(const QString &project, const QString &mode) const;
    bool selectMysql(const QString &project, const QString &mode, QString &error);
    QList<Service> activeServices() const;
    QString directory() const { return root; }
    QString configDirectory() const;
    QString projectConfigPath(const QString &project) const;
    QString nginxExecutable() const { return nginxExe; }
    QString nginxConfig() const { return nginxFile; }
    bool saveNginx(const QString &executable, const QString &config, QString &error);
    bool writeBackup(const QString &path, QString &error) const;
    QString backupDirectory() const;
    bool planTransfer(const QString &path, bool restore, Store &candidate, QString &preview, QString &error,
                      const std::function<bool()> &cancelled = {}) const;
    bool commitTransfer(const Store &candidate, bool restore, QString &backup, QString &error) const;
    bool sameCatalog(const Store &other) const;
    QStringList projects{QStringLiteral("本机项目")};
    QList<Service> services;
private:
    bool loadLayout(const QHash<QString, QByteArray> &files, QString &error, bool migrate, bool useLegacy = false);
    QJsonObject projectDocument(const QString &project) const;
    bool saveCatalog(const QStringList &projects, const QList<Service> &services, const QList<TrashEntry> &trash,
                     const QHash<QString, QString> &modes, QString &error);
    QString root;
    QString nginxExe, nginxFile;
    QHash<QString, QString> projectFiles;
    QHash<QString, QByteArray> diskFiles;
    QHash<QString, QString> mysqlModes;
    QList<TrashEntry> archived;
};

}
