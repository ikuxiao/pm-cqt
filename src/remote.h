#pragma once

#include "runtime.h"

#include <QJsonObject>
#include <QJsonArray>
#include <QPointer>
#include <QUrl>
#include <functional>
#include <memory>

class QSslServer;
class QSslSocket;

namespace lp {

QJsonArray remoteWorkspaces(const Store &store);

class RemoteListener : public QObject {
    Q_OBJECT
public:
    RemoteListener(const Store &store, Runtime &runtime, bool loopbackOnly = false, QObject *parent = nullptr);
    ~RemoteListener() override;
    bool start(QString &error);
    void stop();
    QString address() const;
signals:
    void changed();
private:
    struct State;
    std::unique_ptr<State> state;
};

class RemoteClient : public QObject {
    Q_OBJECT
public:
    explicit RemoteClient(QString dataDirectory, bool loopbackOnly = false, QObject *parent = nullptr);
    ~RemoteClient() override;
    QJsonArray targets(QString &error) const;
    bool selectTarget(const QString &id, QString &error);
    void disconnectTarget();
    using Done = std::function<void(int status, const QJsonObject &body)>;
    void request(const QByteArray &path, Done done, const QJsonObject &body = {}, const QByteArray &key = {});
    bool connectedTarget() const;
private:
    struct State;
    std::unique_ptr<State> state;
};

}
