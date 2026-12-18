#pragma once

#include "storage.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>
#include <memory>
#include <optional>

namespace lp {

struct DockerContainer {
    QString id, name, image, state, status, ports;
    QString composeProject, composeService;
    bool composeOneOff = false;
    std::optional<double> cpu;
    std::optional<quint64> memory, limit;
    bool cpuPerCore = false;
    bool canSample() const { return state == "running" || state == "paused"; }
};

class DockerMonitor : public QObject {
    Q_OBJECT
public:
    enum class State { Idle, Ready, Partial, Empty, CliMissing, Unavailable, Denied, ListFailed, StatsFailed, Timeout, Cancelled };
    explicit DockerMonitor(QObject *parent = nullptr);
    ~DockerMonitor() override;
    const QList<DockerContainer> &containers() const { return rows; }
    State state() const { return current; }
    bool busy() const { return phase != Phase::Idle; }
    bool stale() const;
    bool freshSamples() const;
    QDateTime sampledAt() const { return lastSample; }
    void setActive(bool active);
    void refresh();
    void cancel();
signals:
    void changed();
    void refreshed(State state);
private:
    enum class Phase { Idle, Inventory, Statistics };
    void start(Phase next);
    void drain();
    void complete(bool ok);
    void publish(State state);
    bool readInventory();
    State readStats();

    std::unique_ptr<QTemporaryDir> config;
    QProcess command;
    QTimer poll, timeout, deferred, expiry, sampleExpiry;
    QElapsedTimer clock;
    Phase phase = Phase::Idle;
    State current = State::Idle;
    std::optional<State> interruption;
    QList<DockerContainer> rows;
    QByteArray output, diagnostic;
    QDateTime lastSample;
    qint64 lastStart = -1000, inventoryAt = -1, samplesAt = -1;
    bool inventoryFresh = false;
};

QList<const DockerContainer *> configuredContainers(const Service &service, const QList<DockerContainer> &rows);
bool hasContainerBinding(const Service &service);

} // namespace lp
