#pragma once

#include <QHash>
#include <QList>
#include <QString>
#include <optional>

namespace lp {

struct Listener {
    int port;
    quint32 pid;
    QString address;
};

struct ProcessInfo {
    QString name, executable;
    quint64 creation = 0;
    quint64 cpuTicks = 0;
    std::optional<quint64> memory;
};

struct ExternalProcess {
    quint32 pid;
    quint64 creation;
    QString name;
    bool operator==(const ExternalProcess &) const = default;
};

struct TcpSnapshot {
    QList<Listener> listeners;
    bool complete = false;
};

enum class WindowsServiceState { Unavailable, Stopped, Starting, Running, Stopping, Paused };
struct WindowsServiceStatus {
    WindowsServiceState state = WindowsServiceState::Unavailable;
    quint32 pid = 0;
};
WindowsServiceStatus windowsServiceStatus(const QString &name);
QString windowsPowerShell();
TcpSnapshot tcpListeners();
QHash<quint32, QString> processNames();
std::optional<ProcessInfo> queryProcess(quint32 pid);
QString endListeningProcess(int port, const ExternalProcess &target);
unsigned processorCount();

}
