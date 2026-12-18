#include "remote.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHostInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QNetworkProxy>
#include <QRegularExpression>
#include <QSet>
#include <QSslCertificate>
#include <QSslConfiguration>
#include <QSslKey>
#include <QSslServer>
#include <QUrlQuery>
#include <QUuid>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <algorithm>
#include <memory>

namespace lp {
namespace {

constexpr int maxHeader = 16 * 1024;
constexpr int maxRequest = 8 * 1024;
constexpr int maxResponse = 512 * 1024;
constexpr int maxTasks = 2048;
constexpr qint64 maxRevision = 9007199254740991LL;
const QStringList actions{"start", "stop", "restart"};
const QRegularExpression slugPattern("^[a-z0-9][a-z0-9_-]{0,63}$");
const QRegularExpression targetPattern("^[A-Za-z0-9._:-]{1,128}$");
const QRegularExpression keyPattern("^[A-Za-z0-9._:-]{8,128}$");

QString utc(const QDateTime &time = QDateTime::currentDateTimeUtc())
{
    return time.toUTC().toString(Qt::ISODateWithMs);
}

QString freshId()
{
    return QUuid::createUuid().toString(QUuid::Id128);
}

QByteArray pin(const QSslCertificate &certificate)
{
    return certificate.digest(QCryptographicHash::Sha256);
}

bool privateAddress(const QHostAddress &address)
{
    if (address.isLoopback())
        return true;
    bool ipv4 = false;
    const auto v = address.toIPv4Address(&ipv4);
    if (ipv4)
        return (v >> 24) == 10 || (v >> 20) == 0xac1 || (v >> 16) == 0xc0a8;
    return address.protocol() == QAbstractSocket::IPv6Protocol && (address.toIPv6Address()[0] & 0xfe) == 0xfc;
}

bool useOpenSsl()
{
    return QSslSocket::activeBackend() == "openssl";
}

bool certificateUsable(const QSslCertificate &certificate, bool server, const QString &host = {})
{
    const auto now = QDateTime::currentDateTimeUtc();
    if (certificate.isNull() || certificate.effectiveDate() > now || certificate.expiryDate() <= now)
        return false;
    const auto der = certificate.toDer();
    auto *data = reinterpret_cast<const unsigned char *>(der.constData());
    const std::unique_ptr<X509, decltype(&X509_free)> x509(d2i_X509(nullptr, &data, der.size()), X509_free);
    if (!x509)
        return false;
    const std::unique_ptr<EXTENDED_KEY_USAGE, decltype(&EXTENDED_KEY_USAGE_free)> usage(
        static_cast<EXTENDED_KEY_USAGE *>(X509_get_ext_d2i(x509.get(), NID_ext_key_usage, nullptr, nullptr)),
        EXTENDED_KEY_USAGE_free);
    bool purpose = false;
    if (usage)
        for (int i = 0; i < sk_ASN1_OBJECT_num(usage.get()); ++i)
            purpose |= OBJ_obj2nid(sk_ASN1_OBJECT_value(usage.get(), i)) == (server ? NID_server_auth : NID_client_auth);
    if (!purpose || host.isEmpty())
        return purpose;
    const auto name = QHostAddress(host).isNull() ? QUrl::toAce(host) : host.toLatin1();
    if (!QHostAddress(host).isNull())
        return X509_check_ip_asc(x509.get(), name.constData(), 0) == 1;
    return X509_check_host(x509.get(), name.constData(), name.size(), X509_CHECK_FLAG_NEVER_CHECK_SUBJECT, nullptr) == 1;
}

bool readObject(const QString &file, QJsonObject &object, QString &error, qint64 limit = 1024 * 1024)
{
    QByteArray bytes;
    if (!readBytes(file, bytes, error, limit)) {
        error.prepend(QFileInfo(file).fileName() + QStringLiteral("："));
        return false;
    }
    QJsonParseError parse;
    const auto doc = QJsonDocument::fromJson(bytes, &parse);
    if (!doc.isObject()) {
        error = QFileInfo(file).fileName() + QStringLiteral(" 无效 JSON：") + parse.errorString();
        return false;
    }
    object = doc.object();
    return true;
}

bool pem(const QDir &root, const QJsonValue &value, QByteArray &bytes)
{
    const auto file = root.absoluteFilePath(value.toString());
    QString error;
    return value.isString() && !value.toString().isEmpty() && localPath(file) &&
        readBytes(file, bytes, error, 64 * 1024);
}

QSslCertificate certificate(const QDir &root, const QJsonValue &value)
{
    QByteArray bytes;
    if (!pem(root, value, bytes))
        return QSslCertificate();
    const auto certs = QSslCertificate::fromData(bytes);
    return certs.size() == 1 ? certs.constFirst() : QSslCertificate{};
}

QSslConfiguration tls(const QDir &root, const QJsonObject &object, const QList<QSslCertificate> &peers, bool server)
{
    auto config = QSslConfiguration::defaultConfiguration();
    const auto cert = certificate(root, object.value("certificate"));
    QByteArray bytes;
    if (!useOpenSsl() || !certificateUsable(cert, server) || !pem(root, object.value("privateKey"), bytes))
        return {};
    QSslKey key(bytes, cert.publicKey().algorithm());
    const auto der = cert.toDer();
    auto *encoded = reinterpret_cast<const unsigned char *>(der.constData());
    const std::unique_ptr<X509, decltype(&X509_free)> x509(d2i_X509(nullptr, &encoded, der.size()), X509_free);
    const std::unique_ptr<BIO, decltype(&BIO_free)> input(BIO_new_mem_buf(bytes.constData(), bytes.size()), BIO_free);
    const std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> privateKey(
        input ? PEM_read_bio_PrivateKey(input.get(), nullptr, [](char *, int, int, void *) { return 0; }, nullptr) : nullptr,
        EVP_PKEY_free);
    if (key.isNull() || !x509 || !privateKey || X509_check_private_key(x509.get(), privateKey.get()) != 1)
        return {};
    config.setLocalCertificate(cert);
    config.setPrivateKey(key);
    config.setCaCertificates(peers);
    config.setPeerVerifyMode(QSslSocket::VerifyPeer);
    config.setProtocol(QSsl::TlsV1_2OrLater);
    config.setSslOption(QSsl::SslOptionDisableSessionTickets, true);
    return config;
}

QJsonObject command(const Command &value)
{
    QJsonObject environment;
    for (auto i = value.environment.cbegin(); i != value.environment.cend(); ++i)
        environment.insert(i.key(), i.value());
    return {{"program", value.program}, {"arguments", QJsonArray::fromStringList(value.arguments)}, {"environment", environment}};
}

struct Work {
    QString id, name;
    qint64 revision;
    QList<Service> services;
};

QList<Work> workspaces(const Store &store)
{
    const auto active = store.activeServices();
    QList<Work> result;
    for (const auto &name : store.projects) {
        const QFileInfo file(store.projectConfigPath(name));
        const auto directory = file.dir();
        const auto id = directory.dirName();
        if (name == sharedServicesProject || file.fileName() != "config.json" || id == "shared" ||
            QFileInfo(directory.absolutePath()).dir().dirName() != "projects" || !slugPattern.match(id).hasMatch())
            continue;
        Work work{id, name, 0, {}};
        QJsonArray input;
        for (const auto &service : active) {
            if (service.project != name)
                continue;
            work.services.append(service);
            QJsonObject identity{{"id", service.id}, {"name", service.name}, {"type", service.type},
                {"layer", service.layer}, {"port", service.port}, {"requiresPort", service.requiresPort},
                {"observe", service.observe}, {"directory", service.directory}, {"start", command(service.start)},
                {"stop", command(service.stop)}, {"build", command(service.build)}, {"configFile", service.configFile},
                {"logFile", service.logFile}, {"repository", service.repository}, {"mysqlRole", service.mysqlRole},
                {"mysqlPort", service.mysqlPort}, {"windowsService", service.windowsService}};
            if (service.restart.present())
                identity.insert("restart", command(service.restart));
            input.append(identity);
        }
        const auto bytes = QJsonDocument(QJsonObject{{"name", name}, {"id", id}, {"services", input}})
                               .toJson(QJsonDocument::Compact);
        const auto digest = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256);
        quint64 revision = 0;
        for (int i = 0; i < 8; ++i)
            revision = (revision << 8) | quint8(digest.at(i));
        work.revision = qMax<qint64>(1, revision & maxRevision);
        result.append(work);
    }
    return result;
}

QJsonObject workspaceObject(const Work &work)
{
    return {{"id", work.id}, {"name", work.name}, {"revision", work.revision}};
}

struct Http {
    QByteArray method, target, body;
    QHash<QByteArray, QByteArray> headers;
};

enum class Read { Waiting, Ready, Invalid };

Read readHttp(const QByteArray &bytes, Http &http, int maxBody, bool response)
{
    const auto boundary = bytes.indexOf("\r\n\r\n");
    if (boundary == -1)
        return bytes.size() > maxHeader ? Read::Invalid : Read::Waiting;
    if (boundary > maxHeader)
        return Read::Invalid;
    const auto fields = bytes.left(boundary).split('\n');
    const auto request = fields.constFirst().trimmed().split(' ');
    if (request.size() < 3)
        return Read::Invalid;
    if (response ? (request[0] != "HTTP/1.0" && request[0] != "HTTP/1.1")
                 : (request.size() != 3 || (request[2] != "HTTP/1.0" && request[2] != "HTTP/1.1")))
        return Read::Invalid;
    http.method = request[0];
    http.target = request[1];
    for (qsizetype i = 1; i < fields.size(); ++i) {
        const auto index = fields[i].indexOf(':');
        if (index <= 0)
            return Read::Invalid;
        const auto name = fields[i].left(index).toLower();
        if (name != name.trimmed() || http.headers.contains(name))
            return Read::Invalid;
        http.headers.insert(name, fields[i].mid(index + 1).trimmed());
    }
    if (http.headers.contains("transfer-encoding"))
        return Read::Invalid;
    auto payload = bytes.mid(boundary + 4);
    bool ok = false;
    const auto length = http.headers.value("content-length", "0").toInt(&ok);
    if (!ok || length < 0 || length > maxBody || payload.size() > maxBody)
        return Read::Invalid;
    if (response && !http.headers.contains("content-length")) {
        http.body = std::move(payload);
        return Read::Waiting;
    }
    if (payload.size() != length)
        return payload.size() < length ? Read::Waiting : Read::Invalid;
    http.body = std::move(payload);
    return Read::Ready;
}

bool knownState(const QString &state)
{
    return state == "queued" || state == "running";
}

bool exactActionFields(const QByteArray &bytes)
{
    // The parsed fields are scalars. Count member names in the source as Qt collapses duplicate names.
    static const QRegularExpression token(R"("(?:[^"\\]|\\.)*"(\s*:)? )",
        QRegularExpression::ExtendedPatternSyntaxOption | QRegularExpression::DotMatchesEverythingOption);
    auto tokens = token.globalMatch(QString::fromUtf8(bytes));
    int keys = 0;
    while (tokens.hasNext())
        keys += tokens.next().hasCaptured(1);
    return keys == 4;
}

QString stateName(const ServiceStatus &status)
{
    if (status.portBlocked)
        return "blocked";
    if (status.external)
        return "external";
    if (status.busy && status.buildState != BuildState::Building && !status.starting)
        return "stopping";
    if (status.failed)
        return "failed";
    if (status.starting)
        return "starting";
    return status.active ? "ready" : "stopped";
}

QString redact(QString line, const Service &service)
{
    const auto placeholder = QStringLiteral("[redacted]");
    const QRegularExpression sensitive("(?i)password|passwd|secret|token|credential|authorization|api[-_]?key|private[-_]?key|bearer");
    static const QRegularExpression privateData(
        R"((?:[A-Za-z]:[\\/]|\\\\)[^\s"'<>]+|\b(?:https?|ssh|jdbc):\S+|[A-Za-z0-9+/=_-]{32,})");
    if (sensitive.match(line).hasMatch() || line.contains("-----BEGIN") || line.contains("-----END"))
        return placeholder;
    for (const auto *configured : {&service.start, &service.stop, &service.build, &service.restart}) {
        for (auto i = configured->environment.cbegin(); i != configured->environment.cend(); ++i)
            if (!i.value().isEmpty() && (i.value().size() >= 4 || sensitive.match(i.key()).hasMatch()))
                line.replace(i.value(), placeholder);
        if (!configured->program.isEmpty())
            line.replace(configured->program, placeholder, Qt::CaseInsensitive);
        for (qsizetype i = 0; i < configured->arguments.size(); ++i) {
            const auto &argument = configured->arguments[i];
            const auto key = argument.indexOf('=');
            if (key >= 0 && sensitive.match(argument.left(key)).hasMatch() && key + 1 < argument.size())
                line.replace(argument.mid(key + 1), placeholder);
            if (i && !argument.isEmpty() && sensitive.match(configured->arguments[i - 1]).hasMatch())
                line.replace(argument, placeholder);
        }
    }
    return line.replace(privateData, placeholder).left(1024);
}

}

QJsonArray remoteWorkspaces(const Store &store)
{
    QJsonArray result;
    for (const auto &work : workspaces(store))
        result.append(workspaceObject(work));
    return result;
}

struct RemoteListener::State {
    struct Approval {
        qint64 revision = 0;
        QHash<QString, QSet<QString>> services;
    };
    struct Peer {
        QDateTime expires;
        QHash<QString, Approval> workspaces;
    };

    State(RemoteListener &owner, const Store &store, Runtime &runtime, bool loopbackOnly)
        : owner(owner), store(store), runtime(runtime), server(&owner), loopbackOnly(loopbackOnly)
    {
        server.setProxy(QNetworkProxy::NoProxy);
        server.setHandshakeTimeout(5000);
        QObject::connect(&server, &QSslServer::startedEncryptionHandshake, &owner, [this](QSslSocket *socket) {
            if (sockets.size() >= 32) {
                QTimer::singleShot(0, socket, [socket] { socket->abort(); socket->deleteLater(); });
                return;
            }
            sockets.insert(socket);
            QObject::connect(socket, &QObject::destroyed, &this->owner, [this, socket] { sockets.remove(socket); });
            QObject::connect(socket, &QSslSocket::disconnected, socket, &QObject::deleteLater);
            socket->setReadBufferSize(maxHeader + maxRequest + 8);
            QTimer::singleShot(10000, socket, &QSslSocket::abort);
        });
        QObject::connect(&server, &QSslServer::pendingConnectionAvailable, &owner, [this] {
            while (auto *socket = qobject_cast<QSslSocket *>(server.nextPendingConnection())) {
                if (!sockets.contains(socket) || !server.isListening() || !socket->isEncrypted() ||
                    !peers.contains(pin(socket->peerCertificate())) || !certificateUsable(socket->peerCertificate(), false)) {
                    socket->abort();
                    socket->deleteLater();
                    continue;
                }
                auto bytes = std::make_shared<QByteArray>();
                auto consume = [this, socket, bytes] {
                    if (socket->property("handled").toBool())
                        return;
                    *bytes += socket->readAll();
                    Http request;
                    const auto result = readHttp(*bytes, request, maxRequest, false);
                    if (result == Read::Waiting)
                        return;
                    socket->setProperty("handled", true);
                    if (result == Read::Invalid)
                        fail(socket, 400, "invalid_request", QStringLiteral("无效的 HTTP 请求。"));
                    else
                        dispatch(socket, request);
                };
                QObject::connect(socket, &QSslSocket::readyRead, &this->owner, consume);
                consume();
            }
        });
        QObject::connect(&runtime, &Runtime::operationFinished, &owner, [this](const QString &id, bool ok) {
            if (id != activeService || activeTask.isEmpty())
                return;
            auto task = tasks.value(activeTask).toObject();
            auto result = task.value("task").toObject();
            result.insert("state", ok ? "succeeded" : "failed");
            if (!ok)
                result.insert("message", QStringLiteral("节点操作失败，请查看目标服务日志。"));
            task.insert("task", result);
            tasks.insert(activeTask, task);
            if (!save()) {
                result.insert("state", "interrupted");
                result.insert("message", QStringLiteral("节点无法保存任务结果。"));
                task.insert("task", result);
                tasks.insert(activeTask, task);
            }
            activeService.clear();
            activeTask.clear();
        });
    }

    ~State()
    {
        QObject::disconnect(&runtime, nullptr, &owner, nullptr);
        stop();
        for (auto *socket : server.findChildren<QSslSocket *>())
            QObject::disconnect(socket, nullptr, &owner, nullptr);
    }

    QString taskFile() const { return QDir(store.directory()).filePath("pmc-remote-tasks.json"); }
    bool save() const
    {
        QString error;
        return writeBytes(taskFile(), QJsonDocument(tasks).toJson(QJsonDocument::Compact), error);
    }

    bool loadTasks(QString &error)
    {
        if (tasksLoaded)
            return true;
        QJsonObject loaded;
        if (QFileInfo::exists(taskFile()) && !readObject(taskFile(), loaded, error, 4 * 1024 * 1024))
            return false;
        bool interrupted = false;
        for (auto entry = loaded.begin(); entry != loaded.end(); ++entry) {
            auto record = entry.value().toObject();
            auto task = record.value("task").toObject();
            if (!knownState(task.value("state").toString()))
                continue;
            task.insert("state", "interrupted");
            task.insert("message", QStringLiteral("节点重启，任务结果未确认。"));
            record.insert("task", task);
            entry.value() = record;
            interrupted = true;
        }
        tasks = loaded;
        if (interrupted && !save()) {
            error = QStringLiteral("无法保存中断的远程任务。");
            return false;
        }
        tasksLoaded = true;
        return true;
    }

    bool start(QString &error)
    {
        if (server.isListening())
            return true;
        const QDir root(store.directory());
        QJsonObject config;
        if (!useOpenSsl()) {
            error = QStringLiteral("远程监听需要 Qt OpenSSL 后端。");
            return false;
        }
        if (!readObject(root.filePath("listener.json"), config, error))
            return false;
        const auto addressText = config.value("address").toString("127.0.0.1:0");
        const auto endpoint = QUrl::fromEncoded("https://" + addressText.toUtf8(), QUrl::StrictMode);
        const QHostAddress ip(endpoint.host());
        if (!endpoint.isValid() || !endpoint.path().isEmpty() || endpoint.hasQuery() || endpoint.hasFragment() ||
            !endpoint.userInfo().isEmpty() || endpoint.port() < 0 || !privateAddress(ip) ||
            (loopbackOnly && !ip.isLoopback())) {
            error = QStringLiteral("listener.json 的 address 必须是允许的回环或私网 IP 和端口。");
            return false;
        }
        QHash<QByteArray, Peer> approved;
        QList<QSslCertificate> trusted;
        const QSet<QString> possible{"view", "logs", "start", "stop", "restart"};
        const auto peerList = config.value("peers").toArray();
        if (peerList.isEmpty() || peerList.size() > 64) {
            error = QStringLiteral("listener.json 需要登记 1 到 64 个设备证书。");
            return false;
        }
        for (const auto &item : peerList) {
            const auto object = item.toObject();
            const auto cert = certificate(root, object.value("certificate"));
            const auto expiresText = object.value("expires").toString();
            Peer peer{QDateTime::fromString(expiresText, Qt::ISODate), {}};
            const auto workspaces = object.value("workspaces").toObject();
            if (!certificateUsable(cert, false) || approved.contains(pin(cert)) || !peer.expires.isValid() ||
                !expiresText.endsWith('Z') || !object.value("workspaces").isObject()) {
                error = QStringLiteral("listener.json 包含无效或重复的设备证书、到期时间或工作区。");
                return false;
            }
            for (auto w = workspaces.begin(); w != workspaces.end(); ++w) {
                const auto grant = w.value().toObject();
                Approval approval{grant.value("revision").toInteger(), {}};
                if (!slugPattern.match(w.key()).hasMatch() || w.key() == "shared" ||
                    approval.revision < 1 || approval.revision > maxRevision || !grant.value("services").isObject()) {
                    error = QStringLiteral("listener.json 包含无效的工作区授权。");
                    return false;
                }
                const auto services = grant.value("services").toObject();
                for (auto s = services.begin(); s != services.end(); ++s) {
                    QSet<QString> allowed;
                    for (const auto &p : s.value().toArray())
                        allowed.insert(p.toString());
                    if (s.key().isEmpty() || !s.value().isArray() || !possible.contains(allowed)) {
                        error = QStringLiteral("listener.json 包含无效的服务权限。");
                        return false;
                    }
                    approval.services.insert(s.key(), allowed);
                }
                peer.workspaces.insert(w.key(), approval);
            }
            trusted.append(cert);
            approved.insert(pin(cert), peer);
        }
        const auto configuration = tls(root, config, trusted, true);
        if (configuration.isNull()) {
            error = QStringLiteral("listener.json 的本机 TLS 证书或私钥不可用。");
            return false;
        }
        if (!loadTasks(error))
            return false;
        server.setSslConfiguration(configuration);
        peers = std::move(approved);
        if (!server.listen(ip, quint16(endpoint.port()))) {
            error = server.errorString();
            peers.clear();
            return false;
        }
        emit owner.changed();
        return true;
    }

    void stop()
    {
        if (!server.isListening() && sockets.isEmpty())
            return;
        server.close();
        for (auto *socket : std::as_const(sockets)) {
            QObject::disconnect(socket, nullptr, &owner, nullptr);
            socket->abort();
            socket->deleteLater();
        }
        sockets.clear();
        while (auto *socket = server.nextPendingConnection())
            socket->deleteLater();
        peers.clear();
    }

    QString address() const
    {
        if (!server.isListening())
            return {};
        const auto ip = server.serverAddress();
        const auto host = ip.protocol() == QAbstractSocket::IPv6Protocol ? "[" + ip.toString() + "]" : ip.toString();
        return host + ":" + QString::number(server.serverPort());
    }

    static void send(QSslSocket *socket, int code, const QJsonObject &object)
    {
        auto body = QJsonDocument(object).toJson(QJsonDocument::Compact);
        socket->write("HTTP/1.1 " + QByteArray::number(code) +
                      " Response\r\nContent-Type: application/json; charset=utf-8\r\nCache-Control: no-store\r\n"
                      "Connection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body);
        socket->disconnectFromHost();
    }

    static void fail(QSslSocket *socket, int status, const QString &code, const QString &message)
    {
        send(socket, status, {{"code", code}, {"message", message}, {"requestId", freshId()}});
    }

    static void denied(QSslSocket *socket)
    {
        fail(socket, 403, "forbidden", QStringLiteral("设备、工作区或服务动作未获授权。"));
    }

    static void stale(QSslSocket *socket)
    {
        fail(socket, 409, "revision_changed", QStringLiteral("目标配置已变化，请在节点重新审批。"));
    }

    QJsonArray serviceActions(const Service &service, const ServiceStatus &status, const QSet<QString> &permissions) const
    {
        QJsonArray result;
        if (service.observe || status.busy || status.starting || status.portBlocked || status.external)
            return result;
        const bool runnable = service.start.present() || !service.windowsService.isEmpty();
        if (!status.active && runnable && permissions.contains("start"))
            result.append("start");
        if (status.active && permissions.contains("stop"))
            result.append("stop");
        if (status.active && runnable && !service.restart.present() && permissions.contains("restart"))
            result.append("restart");
        return result;
    }

    void dispatch(QSslSocket *socket, const Http &request)
    {
        const auto device = pin(socket->peerCertificate());
        const auto peer = peers.constFind(device);
        if (peer == peers.cend() || peer->expires <= QDateTime::currentDateTimeUtc() ||
            !certificateUsable(socket->peerCertificate(), false))
            return denied(socket);
        const auto url = QUrl::fromEncoded(request.target, QUrl::StrictMode);
        if (!url.isValid() || !url.isRelative() || !url.authority().isEmpty() || url.hasFragment())
            return fail(socket, 400, "invalid_request", QStringLiteral("无效的请求路径。"));
        const auto path = url.path(QUrl::FullyEncoded);
        const bool get = request.method == "GET" && request.body.isEmpty();
        if (get && path == "/v1/capabilities" && !url.hasQuery())
            return send(socket, 200, {{"protocolVersion", 1}, {"os", "windows"}, {"arch", "amd64"}, {"product", "pmc"},
                {"actions", QJsonArray::fromStringList(actions)}, {"listener", QJsonObject{{"address", address()}, {"tls", true}}}});
        const auto current = workspaces(store);
        if (get && path == "/v1/workspaces" && !url.hasQuery()) {
            QJsonArray visible;
            for (const auto &work : current)
                if (peer->workspaces.value(work.id).revision == work.revision)
                    visible.append(workspaceObject(work));
            return send(socket, 200, {{"workspaces", visible}});
        }
        const auto parts = path.split('/');
        const bool taskRequest = get && !url.hasQuery() && parts.size() == 4 && parts[1] == "v1" && parts[2] == "tasks";
        const auto record = taskRequest ? tasks.value(parts[3]).toObject() : QJsonObject{};
        if (taskRequest && record.value("device").toString().toLatin1() != device.toHex())
            return denied(socket);
        if (!taskRequest && (parts.size() != 5 || parts[1] != "v1" || parts[2] != "workspaces"))
            return fail(socket, 404, "not_found", QStringLiteral("未知接口。"));
        const auto workspace = taskRequest ? record.value("workspace").toString() : parts[3];
        const auto approval = peer->workspaces.constFind(workspace);
        if (approval == peer->workspaces.cend())
            return denied(socket);
        const auto work = std::find_if(current.cbegin(), current.cend(), [&](const Work &w) { return w.id == workspace; });
        if (work == current.cend() || work->revision != approval->revision)
            return stale(socket);
        if (taskRequest) {
            const auto action = record.value("request").toObject();
            if (!approval->services.value(action.value("serviceId").toString()).contains(action.value("action").toString()))
                return denied(socket);
            return send(socket, 200, record.value("task").toObject());
        }
        if (get && parts[4] == "status" && !url.hasQuery()) {
            auto status = workspaceObject(*work);
            QJsonArray visible;
            for (const auto &s : work->services) {
                const auto permissions = approval->services.value(s.id);
                if (!permissions.contains("view"))
                    continue;
                const auto value = runtime.status(s);
                visible.append(QJsonObject{{"id", s.id}, {"name", s.name}, {"type", s.type}, {"layer", s.layer},
                    {"port", s.port}, {"pid", qint64(value.pid)}, {"state", stateName(value)},
                    {"actions", serviceActions(s, value, permissions)}});
            }
            status.insert("observedAt", utc());
            status.insert("services", visible);
            return send(socket, 200, status);
        }
        const auto serviceById = [&](const QString &id) {
            return std::find_if(work->services.cbegin(), work->services.cend(), [&](const Service &s) { return s.id == id; });
        };
        if (get && parts[4] == "logs") {
            const QUrlQuery query(url);
            const auto id = query.queryItemValue("serviceId", QUrl::FullyDecoded);
            const auto service = serviceById(id);
            if (service == work->services.cend() || !approval->services.value(id).contains("logs"))
                return denied(socket);
            bool valid = false;
            const auto after = (query.hasQueryItem("after") ? query.queryItemValue("after") : "0").toLongLong(&valid);
            if (!valid || after < 0)
                return fail(socket, 400, "invalid_request", QStringLiteral("无效的日志游标。"));
            QJsonArray lines;
            for (const auto &line : runtime.logs()) {
                if (line.service != id || line.sequence <= after)
                    continue;
                // Internal diagnostics can contain commands, paths or other service names.
                lines.append(QJsonObject{{"id", line.sequence}, {"time", utc(line.time)}, {"serviceId", id},
                    {"stream", line.stream.isEmpty() ? QStringLiteral("system") : line.stream},
                    {"text", line.stream.isEmpty() ? QStringLiteral("[%1]").arg(line.level) : redact(line.text, *service)}});
                if (lines.size() == 80)
                    break;
            }
            return send(socket, 200, {{"lines", lines}});
        }
        if (request.method != "POST" || parts[4] != "actions" || url.hasQuery())
            return fail(socket, 404, "not_found", QStringLiteral("未知接口。"));

        const auto key = QString::fromLatin1(request.headers.value("idempotency-key"));
        const auto body = QJsonDocument::fromJson(request.body).object();
        const auto action = body.value("action").toString();
        const auto id = body.value("serviceId").toString();
        const auto revision = body.value("revision").toInteger();
        if (!keyPattern.match(key).hasMatch() || request.headers.value("content-type").split(';').constFirst().trimmed().toLower() != "application/json"
            || body.size() != 4 || !exactActionFields(request.body) || body.value("scope") != "service" || !actions.contains(action) || id.isEmpty() ||
            revision < 1 || revision > maxRevision)
            return fail(socket, 400, "invalid_request", QStringLiteral("需要有效的幂等键和预定义服务动作。"));
        const auto service = serviceById(id);
        if (service == work->services.cend() || !approval->services.value(id).contains(action))
            return denied(socket);
        if (revision != work->revision)
            return stale(socket);
        const auto deviceId = QString::fromLatin1(device.toHex());
        const auto cutoff = QDateTime::currentDateTimeUtc().addDays(-1);
        for (auto i = tasks.begin(); i != tasks.end();) {
            const auto prior = i.value().toObject();
            if (!knownState(prior.value("task").toObject().value("state").toString()) &&
                QDateTime::fromString(prior.value("acceptedAt").toString(), Qt::ISODate) < cutoff) {
                i = tasks.erase(i);
                continue;
            }
            if (prior.value("device") == deviceId && prior.value("key") == key) {
                if (prior.value("workspace") != workspace || prior.value("request") != body)
                    return fail(socket, 409, "idempotency_conflict", QStringLiteral("幂等键已用于其他操作。"));
                return send(socket, 202, prior.value("task").toObject());
            }
            ++i;
        }
        if (tasks.size() >= maxTasks)
            return fail(socket, 429, "rate_limited", QStringLiteral("节点任务额度已满。"));
        const auto status = runtime.status(*service);
        if (!activeTask.isEmpty() || !runtime.canRequestRemote(*service) || status.busy || status.starting ||
            status.external || status.portBlocked)
            return fail(socket, 409, "conflict", QStringLiteral("本机操作进行中或服务被外部进程占用。"));
        if (service->observe || (action != "stop" && !service->start.present() && service->windowsService.isEmpty()))
            return fail(socket, 422, "unavailable", QStringLiteral("服务配置或动作不可用。"));
        const auto taskId = "task_" + freshId();
        const QJsonObject accepted{{"taskId", taskId}, {"state", "queued"}, {"revision", revision}};
        auto running = accepted;
        running.insert("state", "running");
        tasks.insert(taskId, QJsonObject{{"device", deviceId}, {"key", key}, {"workspace", workspace},
            {"request", body}, {"task", running}, {"acceptedAt", utc()}});
        if (!save()) {
            tasks.remove(taskId);
            return fail(socket, 503, "store_unavailable", QStringLiteral("无法保存节点任务。"));
        }
        activeTask = taskId;
        activeService = id;
        send(socket, 202, accepted);
        runtime.requestRemote(*service, action == "start" ? Action::Start : action == "stop" ? Action::Stop : Action::Restart);
    }

    RemoteListener &owner;
    const Store &store;
    Runtime &runtime;
    QSslServer server;
    const bool loopbackOnly;
    QSet<QSslSocket *> sockets;
    QHash<QByteArray, Peer> peers;
    QJsonObject tasks;
    QString activeTask, activeService;
    bool tasksLoaded = false;
};

RemoteListener::RemoteListener(const Store &store, Runtime &runtime, bool loopbackOnly, QObject *parent)
    : QObject(parent), state(std::make_unique<State>(*this, store, runtime, loopbackOnly))
{
}
RemoteListener::~RemoteListener() = default;
bool RemoteListener::start(QString &error) { return state->start(error); }
QString RemoteListener::address() const { return state->address(); }
void RemoteListener::stop()
{
    state->stop();
    emit changed();
}

struct RemoteClient::State {
    explicit State(QString root, bool loopbackOnly) : root(std::move(root)), loopbackOnly(loopbackOnly) {}

    QJsonArray targets(QString &error) const
    {
        const auto file = root.filePath("connections.json");
        QJsonObject settings;
        if (!QFileInfo::exists(file))
            return {};
        if (!readObject(file, settings, error))
            return {};
        if (!settings.value("targets").isArray() || settings.value("targets").toArray().size() > 100) {
            error = QStringLiteral("connections.json 需要有效的 targets 数组。");
            return {};
        }
        const auto entries = settings.value("targets").toArray();
        QSet<QString> ids;
        for (const auto &entry : entries) {
            const auto name = entry.toObject().value("id").toString();
            if (!targetPattern.match(name).hasMatch() || ids.contains(name)) {
                error = QStringLiteral("connections.json 的目标 ID 无效或重复。");
                return {};
            }
            ids.insert(name);
        }
        return entries;
    }

    QDir root;
    const bool loopbackOnly;
    QUrl destination;
    QSslCertificate peer;
    QSslConfiguration identity;
    QSet<QSslSocket *> sockets;
};

RemoteClient::RemoteClient(QString dataDirectory, bool loopbackOnly, QObject *parent)
    : QObject(parent), state(std::make_unique<State>(std::move(dataDirectory), loopbackOnly))
{
}

RemoteClient::~RemoteClient()
{
    disconnectTarget();
}

QJsonArray RemoteClient::targets(QString &error) const
{
    return state->targets(error);
}

bool RemoteClient::selectTarget(const QString &id, QString &error)
{
    disconnectTarget();
    if (!useOpenSsl()) {
        error = QStringLiteral("远程连接需要 Qt OpenSSL 后端。");
        return false;
    }
    const auto entries = targets(error);
    if (!error.isEmpty())
        return false;
    for (const auto &entry : entries) {
        const auto object = entry.toObject();
        if (object.value("id") != id)
            continue;
        const QUrl destination(object.value("url").toString(), QUrl::StrictMode);
        if (!destination.isValid() || destination.scheme() != "https" || destination.host().isEmpty() ||
            !destination.userInfo().isEmpty() || (!destination.path().isEmpty() && destination.path() != "/") ||
            destination.port(443) <= 0 || destination.hasQuery() || destination.hasFragment()) {
            error = QStringLiteral("目标 URL 必须是 HTTPS 主机和端口。");
            return false;
        }
        const QHostAddress address(destination.host());
        if (state->loopbackOnly && !address.isLoopback()) {
            error = QStringLiteral("隔离实例的目标必须使用回环 IP。");
            return false;
        }
        if (!address.isNull() && !privateAddress(address)) {
            error = QStringLiteral("远程目标必须使用允许的私网或回环地址。");
            return false;
        }
        const auto peer = certificate(state->root, object.value("serverCertificate"));
        const auto identity = tls(state->root, object, {peer}, false);
        if (!certificateUsable(peer, true, destination.host()) || identity.isNull()) {
            error = QStringLiteral("目标证书的有效期、用途或 SAN 不符，或本机身份不可用。");
            return false;
        }
        state->destination = destination;
        state->peer = peer;
        state->identity = identity;
        return true;
    }
    error = QStringLiteral("目标未登记。");
    return false;
}

void RemoteClient::disconnectTarget()
{
    state->destination = QUrl();
    for (auto *socket : std::as_const(state->sockets)) {
        QObject::disconnect(socket, nullptr, this, nullptr);
        socket->abort();
        socket->deleteLater();
    }
    state->sockets.clear();
    state->identity = {};
    state->peer = QSslCertificate();
}

bool RemoteClient::connectedTarget() const
{
    return !state->destination.isEmpty();
}

void RemoteClient::request(const QByteArray &path, Done done, const QJsonObject &body, const QByteArray &key)
{
    if (!connectedTarget() || !path.startsWith("/v1/") || path.contains('\r') || path.contains('\n') ||
        (!key.isEmpty() && !keyPattern.match(QString::fromLatin1(key)).hasMatch()) || state->sockets.size() >= 8) {
        done(503, {{"message", QStringLiteral("远程目标不可用。")}});
        return;
    }
    auto *socket = new QSslSocket(this);
    socket->setProxy(QNetworkProxy::NoProxy);
    socket->setSslConfiguration(state->identity);
    socket->setReadBufferSize(maxHeader + maxResponse + 8);
    state->sockets.insert(socket);
    const QPointer<QSslSocket> guard(socket);
    const auto destination = state->destination;
    const auto certificatePin = pin(state->peer);
    auto finish = [this, guard, done = std::move(done)](int status, const QJsonObject &result) {
        if (!guard || !state->sockets.remove(guard))
            return;
        QObject::disconnect(guard, nullptr, this, nullptr);
        guard->abort();
        guard->deleteLater();
        done(status, result);
    };
    auto unavailable = [finish] {
        finish(503, {{"message", QStringLiteral("离线：远程连接、TLS 身份或超时校验失败。")}});
    };
    auto buffer = std::make_shared<QByteArray>();
    auto read = [guard, buffer, finish, unavailable](bool closed) {
        if (!guard)
            return;
        *buffer += guard->readAll();
        Http response;
        const auto result = readHttp(*buffer, response, maxResponse, true);
        if (result == Read::Invalid || (closed && result == Read::Waiting &&
            (response.method.isEmpty() || response.headers.contains("content-length")))) {
            unavailable();
            return;
        }
        if (result == Read::Waiting && !closed)
            return;
        const auto status = response.target.toInt();
        const auto json = QJsonDocument::fromJson(response.body);
        if (status < 200 || status >= 600 || !json.isObject())
            unavailable();
        else
            finish(status, json.object());
    };
    connect(socket, &QSslSocket::readyRead, this, [read] { read(false); });
    connect(socket, &QSslSocket::disconnected, this, [read] { read(true); });
    connect(socket, &QSslSocket::errorOccurred, this, [unavailable](QAbstractSocket::SocketError error) {
        if (error != QAbstractSocket::RemoteHostClosedError)
            unavailable();
    });
    QTimer::singleShot(6500, socket, [this, guard, unavailable] {
        if (guard && state->sockets.contains(guard))
            unavailable();
    });
    connect(socket, &QSslSocket::encrypted, this, [socket, destination, certificatePin, path, body, key, unavailable] {
        const auto cert = socket->peerCertificate();
        if (pin(cert) != certificatePin || !certificateUsable(cert, true, destination.host())) {
            unavailable();
            return;
        }
        const auto host = destination.authority(QUrl::FullyEncoded).toLatin1();
        const bool post = !key.isEmpty();
        auto message = (post ? "POST " : "GET ") + path + " HTTP/1.0\r\nHost: " + host +
            "\r\nConnection: close\r\nAccept: application/json\r\n";
        if (post) {
            const auto payload = QJsonDocument(body).toJson(QJsonDocument::Compact);
            message += "Content-Type: application/json\r\nIdempotency-Key: " + key + "\r\nContent-Length: " +
                QByteArray::number(payload.size()) + "\r\n\r\n" + payload;
        } else {
            message += "\r\n";
        }
        socket->write(message);
    });
    auto connectToAddress = [this, guard, destination, unavailable](const QList<QHostAddress> &addresses) {
        if (!guard || !state->sockets.contains(guard))
            return;
        if (addresses.isEmpty() || !std::all_of(addresses.cbegin(), addresses.cend(), privateAddress)) {
            unavailable();
            return;
        }
        guard->setPeerVerifyName(destination.host());
        guard->connectToHostEncrypted(addresses.constFirst().toString(), quint16(destination.port(443)));
    };
    const QHostAddress ip(destination.host());
    if (ip.isNull())
        QHostInfo::lookupHost(destination.host(), socket, [connectToAddress](const QHostInfo &info) {
            connectToAddress(info.addresses());
        });
    else
        connectToAddress({ip});
}

}
