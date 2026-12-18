#pragma once

#include <QList>
#include <QString>
#include <optional>

namespace lp {

struct NginxProfile {
    QString executable, config;
};

struct NginxMapping {
    QString address;
    int external = 0, internal = 0;
    bool operator==(const NginxMapping &) const = default;
};

struct NginxRoute {
    QString address, location, target, source;
    int port = 0;
    std::optional<NginxMapping> mapping;
};

enum class NginxAction { Check, Start, Stop, Reload, Restart };
std::optional<NginxProfile> discoverNginx();
QString inspectNginx(const NginxProfile &profile, QList<NginxRoute> &routes);
quint32 nginxPid(const NginxProfile &profile);
QString runNginx(const NginxProfile &profile, NginxAction action);
QString saveNginxMapping(const NginxProfile &profile, const QString &backupDirectory,
                         const std::optional<NginxMapping> &before, const std::optional<NginxMapping> &after);
QList<QPair<QString, QString>> lanInterfaces();
QString updateNginxFirewall(const NginxProfile &profile, const QString &address, const QString &adapter,
                            int port, bool allow);

}
