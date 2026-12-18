#include "window.h"

#include <QComboBox>
#include <QCryptographicHash>
#include <QEventLoop>
#include <QFile>
#include <QJsonDocument>
#include <QLabel>
#include <QListWidget>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkProxy>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QSslCertificate>
#include <QSslSocket>
#include <QTableWidget>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QtTest>
#include <algorithm>

using namespace lp;

namespace {
const QString openssl = QStringLiteral(PMC_TEST_OPENSSL);

bool file(const QString &path, const QJsonObject &data)
{
    QDir().mkpath(QFileInfo(path).absolutePath());
    QString error;
    return writeBytes(path, QJsonDocument(data).toJson(), error);
}

bool generate(const QString &root, const QString &agent = {}, const QString &purpose = "serverAuth,clientAuth")
{
    if (!QDir().mkpath(root))
        return false;
    QProcess process;
    const auto args = agent.isEmpty() ? QStringList{"req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
        "-nodes", "-days", "2", "-subj", "/CN=synthetic", "-addext", "subjectAltName=IP:127.0.0.1",
        "-addext", "extendedKeyUsage=" + purpose, "-keyout", root + "/key.pem", "-out", root + "/cert.pem"} :
        QStringList{"identity", "--dir", root, "--name", "synthetic", "--san", "127.0.0.1"};
    process.start(agent.isEmpty() ? openssl : agent, args);
    if (!process.waitForFinished(12000))
        return false;
    if (process.exitCode() != 0)
        qWarning().noquote() << process.readAllStandardError();
    return process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}

int freePort()
{
    QTcpServer server;
    return server.listen(QHostAddress::LocalHost, 0) ? server.serverPort() : 0;
}

QString fixture()
{
    return QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
}

bool configure(const QString &root, int port, const QString &name = "Demo", bool gate = false)
{
    const auto make = [&](const QString &id) {
        Service s;
        s.id = id;
        s.name = id == "api" ? "Synthetic API" : "Hidden synthetic";
        s.project = name;
        s.type = "Native";
        s.directory = root;
        s.port = id == "api" ? port : 0;
        s.start = {fixture(), {"serve", QString::number(port)}, {{"PMC_SYNTHETIC_REMOTE_VALUE", "A1-synthetic-probe-992"}}};
        if (id == "api" && gate)
            s.start.arguments = {"serve-gated", QString::number(port), root + "/gate"};
        s.build = {fixture(), {"record", root + "/build-only", "build"}};
        return s;
    };
    QString error;
    Store store(root);
    return store.save({name}, {make("api"), make("hidden")}, error);
}

bool configureGo(const QString &root, int port)
{
    const auto service = [&](const QString &id, int listenPort) {
        return QJsonObject{{"id", id}, {"name", id}, {"type", "Native"}, {"layer", 1}, {"port", listenPort},
            {"directory", root}, {"start", QJsonObject{{"program", fixture()},
                {"arguments", QJsonArray{"serve", QString::number(port)}}}}};
    };
    return file(root + "/config/projects/demo/config.json", {{"version", 1}, {"project", "Demo"},
        {"services", QJsonArray{service("api", port), service("hidden", 0)}}});
}

qint64 revision(const QString &root)
{
    Store store(root);
    QString error;
    return store.load(error, false) ? remoteWorkspaces(store).at(0).toObject().value("revision").toInteger() : 0;
}

bool listener(const QString &root, const QString &peer, qint64 revision,
              const QString &workspace = "demo", const QJsonArray &permissions = {"view", "logs", "start", "stop", "restart"},
              const QString &expires = QDateTime::currentDateTimeUtc().addDays(1).toString(Qt::ISODate),
              const QString &address = "127.0.0.1:0")
{
    const QJsonObject grants{{workspace, QJsonObject{{"revision", revision}, {"services", QJsonObject{{"api", permissions}}}}}};
    return file(root + "/listener.json", {{"address", address}, {"certificate", "identity/cert.pem"}, {"privateKey", "identity/key.pem"},
        {"peers", QJsonArray{QJsonObject{{"expires", expires}, {"certificate", peer + "/identity/cert.pem"}, {"workspaces", grants}}}}});
}

bool connections(const QString &root, const QString &peer, const QString &address,
                 const QString &identity = "identity")
{
    return file(root + "/connections.json", {{"targets", QJsonArray{QJsonObject{{"id", "peer"}, {"name", "Synthetic peer"},
        {"url", "https://" + address}, {"serverCertificate", peer + "/identity/cert.pem"},
        {"certificate", identity + "/cert.pem"}, {"privateKey", identity + "/key.pem"}}}}});
}

struct Reply {
    int code = 0;
    QJsonObject object;
};

Reply remote(RemoteClient &client, const QByteArray &path, const QJsonObject &body = {}, const QByteArray &key = {})
{
    QEventLoop loop;
    Reply result;
    client.request(path, [&](int code, const QJsonObject &object) {
        result = {code, object};
        loop.quit();
    }, body, key);
    if (!result.code)
        loop.exec();
    return result;
}

QJsonObject action(qint64 rev, const QString &name, const QString &id = "api")
{
    return {{"scope", "service"}, {"serviceId", id}, {"action", name}, {"revision", rev}};
}

template<class T>
T *widget(MainWindow &window, const char *name)
{
    return window.findChild<T *>(QString::fromLatin1(name));
}

void click(MainWindow &window, const char *name)
{
    QTest::mouseClick(widget<QPushButton>(window, name), Qt::LeftButton);
}

void remotePage(MainWindow &window)
{
    auto *navigation = widget<QListWidget>(window, "navigation");
    auto *item = navigation->item(navigation->count() - 1);
    QTest::mouseClick(navigation->viewport(), Qt::LeftButton, Qt::NoModifier, navigation->visualItemRect(item).center());
}

bool screenshot(MainWindow &window, const QString &name)
{
    const auto target = qEnvironmentVariable("LOCALPULSE_SCREENSHOTS");
    return target.isEmpty() || (QDir().mkpath(target) && window.grab().save(target + "/" + name + ".png"));
}

QString taskState(RemoteClient &client, const QString &id)
{
    return remote(client, "/v1/tasks/" + id.toLatin1()).object.value("state").toString();
}

Reply console(QNetworkAccessManager &network, const QUrl &base, const QString &path,
              const QJsonObject &body = {}, const QByteArray &csrf = {}, const QByteArray &key = {})
{
    QNetworkRequest request(base.resolved(QUrl(path)));
    request.setTransferTimeout(8000);
    request.setRawHeader("Origin", base.toString(QUrl::RemovePath | QUrl::RemoveFragment).toLatin1());
    request.setRawHeader("X-CSRF-Token", csrf);
    request.setRawHeader("Idempotency-Key", key);
    request.setHeader(QNetworkRequest::ContentTypeHeader, "application/json");
    auto *reply = body.isEmpty() ? network.get(request) : network.post(request, QJsonDocument(body).toJson());
    QEventLoop loop;
    QObject::connect(reply, &QNetworkReply::finished, &loop, &QEventLoop::quit);
    loop.exec();
    const Reply result{reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt(),
        QJsonDocument::fromJson(reply->readAll()).object()};
    reply->deleteLater();
    return result;
}

Reply goConfig(const QString &agent, const QString &root)
{
    QProcess check;
    check.start(agent, {"--data-dir", root, "--check-config"});
    if (!check.waitForFinished(12000) || check.exitCode() != 0) {
        qWarning().noquote() << check.readAllStandardError();
        return {};
    }
    return {200, QJsonDocument::fromJson(check.readAllStandardOutput()).array().at(0).toObject()};
}

void stopSynthetic(QProcess &process)
{
    if (process.state() != QProcess::NotRunning) {
        process.kill();
        process.waitForFinished(5000);
    }
}

bool controlPmc(const QProcess &process, const QString &name, const QString &mode = "Invoke")
{
    QElapsedTimer deadline;
    deadline.start();
    QByteArray error;
    while (process.state() != QProcess::NotRunning && deadline.elapsed() < 12000) {
        QProcess control;
        control.start(windowsPowerShell(), {"-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File",
            QStringLiteral(PMC_TEST_UI_AUTOMATION), "-ProcessId", QString::number(process.processId()), "-Name", name, "-Mode", mode});
        if (!control.waitForFinished(3000)) {
            stopSynthetic(control);
        } else if (control.exitStatus() == QProcess::NormalExit && control.exitCode() == 0) {
            return true;
        }
        error = control.readAllStandardError();
        QTest::qWait(100);
    }
    if (!error.isEmpty())
        qWarning().noquote() << error.trimmed();
    return false;
}

void stopQtFixture(MainWindow &window, const QString &root)
{
    QFile gate(root + "/gate");
    if (!gate.exists() && gate.open(QIODevice::WriteOnly))
        gate.close();
    auto *runtime = window.findChild<Runtime *>();
    Store store(root);
    QString error;
    if (!runtime || !store.load(error, false))
        return;
    const auto all = store.activeServices();
    const auto api = std::find_if(all.cbegin(), all.cend(), [](const Service &s) { return s.id == "api"; });
    if (api == all.cend())
        return;
    QElapsedTimer timeout;
    timeout.start();
    while (runtime->reloadBusy() && timeout.elapsed() < 15000)
        QTest::qWait(50);
    if (!runtime->status(*api).active)
        return;
    runtime->request(*api, Action::Stop);
    timeout.restart();
    while (runtime->status(*api).active && timeout.elapsed() < 7000)
        QTest::qWait(50);
}
}

class RemoteTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase()
    {
        qputenv("LOCALPULSE_NO_TRAY", "1");
        QApplication::setStyle("Fusion");
        QVERIFY(QSslSocket::setActiveBackend("openssl"));
        QVERIFY(QSslSocket::supportsSsl());
    }
    void nativeControls();
    void persistedTasks();
    void goInteroperability();
};

void RemoteTests::nativeControls()
{
    QTemporaryDir test;
    QVERIFY(test.isValid());
    const auto node = test.filePath("node");
    const auto controller = test.filePath("controller");
    const auto port = freePort();
    QVERIFY(port > 0);
    QVERIFY(configure(node, port, "Demo", true));
    QVERIFY(generate(node + "/identity"));
    QVERIFY(generate(controller + "/identity"));
    QVERIFY(generate(controller + "/wrong"));
    QVERIFY(generate(controller + "/wrong-eku", {}, "serverAuth"));

    const auto rev = revision(node);
    QVERIFY(rev > 0);
    QVERIFY(listener(node, controller, rev));
    MainWindow server(node);
    const auto helpCleanup = qScopeGuard([&] { stopQtFixture(server, node); });
    server.resize(1480, 900);
    server.show();
    remotePage(server);
    auto *bound = widget<QLabel>(server, "remoteListenerStatus");
    QVERIFY(bound);
    QVERIFY(server.remoteAddress().isEmpty());
    click(server, "remoteListen");
    QVERIFY2(!server.remoteAddress().isEmpty(), qPrintable(bound->text()));
    const auto address = server.remoteAddress();
    QVERIFY(connections(controller, node, address));
    MainWindow desktop(controller);
    desktop.resize(1480, 900);
    desktop.show();
    remotePage(desktop);
    click(desktop, "remoteConnect");
    auto *services = widget<QTableWidget>(desktop, "remoteServices");
    auto *start = widget<QPushButton>(desktop, "remote-start");
    auto *task = widget<QLabel>(desktop, "remoteTaskStatus");
    auto *logs = widget<QPlainTextEdit>(desktop, "remoteLogs");
    QVERIFY(services && start && task && logs);
    QTRY_VERIFY2_WITH_TIMEOUT(start->isEnabled(), qPrintable(widget<QLabel>(desktop, "remoteConnectionStatus")->text()), 10000);
    QCOMPARE(services->rowCount(), 1);
    QCOMPARE(services->item(0, 3)->text().toInt(), port);

    RemoteClient client(controller);
    QString error;
    QVERIFY2(client.selectTarget("peer", error), qPrintable(error));
    QCOMPARE(remote(client, "/v1/capabilities").object.value("product").toString(), "pmc");
    QCOMPARE(remote(client, "/v1/workspaces/demo/logs?serviceId=hidden").code, 403);
    const auto path = "/v1/workspaces/demo/actions";
    QCOMPARE(remote(client, path, action(rev, "start", "hidden"), "not-granted").code, 403);
    QCOMPARE(remote(client, path, action(rev == 1 ? 2 : 1, "start"), "stale-revision").code, 409);
    QCOMPARE(remote(client, path, action(rev, "build"), "local-build").code, 400);
    auto override = action(rev, "start");
    override.insert("program", "not accepted");
    QCOMPARE(remote(client, path, override, "unexpected").code, 400);

    QVERIFY(connections(controller, node, address, "wrong"));
    RemoteClient wrong(controller);
    error.clear();
    QVERIFY(wrong.selectTarget("peer", error));
    QCOMPARE(remote(wrong, "/v1/capabilities").code, 503);
    QVERIFY(connections(controller, node, address, "wrong-eku"));
    error.clear();
    QVERIFY(!wrong.selectTarget("peer", error));
    QVERIFY(connections(controller, node, QString(address).replace("127.0.0.1", "127.0.0.2")));
    error.clear();
    QVERIFY(!wrong.selectTarget("peer", error)); // SAN rejected before opening a socket.
    QVERIFY(connections(controller, node, address));

    click(desktop, "remote-start");
    QTRY_VERIFY_WITH_TIMEOUT(task->text().contains("running"), 8000);
    QCOMPARE(remote(client, path, action(rev, "start"), "busy-runtime").code, 409);
    QFile gate(node + "/gate");
    QVERIFY(gate.open(QIODevice::WriteOnly));
    gate.close();
    QTRY_VERIFY_WITH_TIMEOUT(task->text().contains("succeeded"), 10000);
    QTRY_COMPARE(services->item(0, 5)->text(), "ready");
    const auto startedPid = services->item(0, 4)->text().toInt();
    QVERIFY(startedPid > 0);
    click(desktop, "remoteReadLogs");
    QTRY_VERIFY_WITH_TIMEOUT(logs->toPlainText().contains("fixture listening"), 8000);
    auto readRedacted = [&] {
        if (logs->toPlainText().contains("fixture value [redacted]"))
            return true;
        click(desktop, "remoteReadLogs");
        return false;
    };
    QTRY_VERIFY_WITH_TIMEOUT(readRedacted(), 8000);
    QVERIFY(!logs->toPlainText().contains("A1-synthetic-probe-992"));
    QVERIFY(!QFile::exists(node + "/build-only"));
    QVERIFY(screenshot(desktop, "pmc-native-remote"));

    const auto restart = remote(client, path, action(rev, "restart"), "repeat-key");
    QCOMPARE(restart.code, 202);
    const auto id = restart.object.value("taskId").toString();
    QVERIFY(!id.isEmpty());
    QCOMPARE(remote(client, path, action(rev, "restart"), "repeat-key").object.value("taskId").toString(), id);
    QCOMPARE(remote(client, path, action(rev, "stop"), "repeat-key").code, 409);
    QTRY_COMPARE_WITH_TIMEOUT(taskState(client, id), "succeeded", 10000);
    QTRY_VERIFY_WITH_TIMEOUT(services->item(0, 4)->text().toInt() > 0 &&
                             services->item(0, 4)->text().toInt() != startedPid, 8000);
    click(server, "remoteListen");
    QVERIFY(server.remoteAddress().isEmpty());
    QTRY_VERIFY_WITH_TIMEOUT(widget<QLabel>(desktop, "remoteConnectionStatus")->text().contains(QStringLiteral("离线")), 8000);
    QVERIFY(services->item(0, 4)->text().toInt() > 0);
    QVERIFY(listener(node, controller, rev, "demo", {"view", "logs", "start", "stop", "restart"},
        QDateTime::currentDateTimeUtc().addDays(1).toString(Qt::ISODate), address));
    click(server, "remoteListen");
    QTRY_COMPARE_WITH_TIMEOUT(remote(client, "/v1/capabilities").code, 200, 8000);
    QTRY_VERIFY_WITH_TIMEOUT(widget<QPushButton>(desktop, "remote-stop")->isEnabled(), 8000);
    click(desktop, "remote-stop");
    QTRY_VERIFY_WITH_TIMEOUT(task->text().contains("succeeded"), 8000);
    QTRY_COMPARE_WITH_TIMEOUT(services->item(0, 5)->text(), "stopped", 8000);

    const auto config = QDir(node).filePath("config/projects/demo/config.json");
    QFile configFile(config);
    QVERIFY(configFile.open(QIODevice::ReadOnly));
    auto edited = QJsonDocument::fromJson(configFile.readAll()).object();
    configFile.close();
    auto rows = edited.value("services").toArray();
    auto entry = rows.at(0).toObject();
    entry.insert("name", "Renamed synthetic");
    rows[0] = entry;
    edited.insert("services", rows);
    QVERIFY(file(config, edited));
    click(server, "reloadConfiguration");
    QTRY_COMPARE_WITH_TIMEOUT(remote(client, "/v1/workspaces/demo/status").code, 409, 8000);
    QCOMPARE(remote(client, "/v1/workspaces").object.value("workspaces").toArray().size(), 0);
    click(server, "remoteListen");
}

void RemoteTests::goInteroperability()
{
    const auto agent = qEnvironmentVariable("PMC_INTEROP_AGENT");
    const auto pmg = qEnvironmentVariable("PMC_INTEROP_PMG");
    const auto pmc = qEnvironmentVariable("PMC_INTEROP_PMC");
    if (agent.isEmpty() || pmg.isEmpty())
        QSKIP("Set PMC_INTEROP_AGENT and PMC_INTEROP_PMG to opt in to real Go peers.");
    QTemporaryDir test;
    QVERIFY(test.isValid());
    const auto qtRoot = test.filePath("qt");
    const auto qtNodeRoot = pmc.isEmpty() ? qtRoot : test.filePath("qt-node");
    const auto goRoot = test.filePath("go-agent");
    const auto desktopRoot = test.filePath("go-desktop");
    const auto cppPort = freePort();
    const auto goPort = freePort();
    QVERIFY(cppPort > 0 && goPort > 0 && cppPort != goPort);
    QVERIFY(configure(qtNodeRoot, cppPort));
    QVERIFY(configureGo(goRoot, goPort));
    QVERIFY(generate(qtRoot + "/identity", agent));
    if (qtNodeRoot != qtRoot)
        QVERIFY(generate(qtNodeRoot + "/identity", agent));
    QVERIFY(generate(goRoot + "/identity", agent));
    QVERIFY(generate(desktopRoot + "/identity", agent));
    const auto qtRevision = revision(qtNodeRoot);
    QVERIFY(qtRevision > 0);
    const auto goCheck = goConfig(agent, goRoot);
    QVERIFY(goCheck.code == 200);
    const auto goRevision = goCheck.object.value("revision").toInteger();
    QVERIFY(goRevision > 0);
    QVERIFY(listener(qtNodeRoot, desktopRoot, qtRevision));
    QVERIFY(listener(goRoot, qtRoot, goRevision));

    QProcess goNode;
    goNode.start(agent, {"--data-dir", goRoot, "--listen"});
    const auto goCleanup = qScopeGuard([&] { stopSynthetic(goNode); });
    QVERIFY(goNode.waitForStarted());
    QByteArray startup;
    auto ready = [&] { startup += goNode.readAllStandardOutput(); return startup.contains('\n'); };
    QTRY_VERIFY2_WITH_TIMEOUT(ready(), goNode.readAllStandardError().constData(), 10000);
    QVERIFY(startup.startsWith("mTLS 127.0.0.1:"));
    QVERIFY(connections(qtRoot, goRoot, QString::fromLatin1(startup.trimmed().mid(5))));

    MainWindow qt(qtRoot);
    const auto qtCleanup = qScopeGuard([&] { stopQtFixture(qt, qtRoot); });
    qt.resize(1480, 900);
    qt.show();
    remotePage(qt);
    QProcess qtNode;
    const auto qtNodeCleanup = qScopeGuard([&] { stopSynthetic(qtNode); });
    QString qtAddress;
    if (pmc.isEmpty()) {
        click(qt, "remoteListen");
        qtAddress = qt.remoteAddress();
    } else {
        qtNode.start(pmc, {"--isolated", "--data-dir", qtNodeRoot, "--server"});
        QVERIFY(qtNode.waitForStarted());
        QByteArray nodeStartup;
        auto qtReady = [&] { nodeStartup += qtNode.readAllStandardOutput(); return nodeStartup.contains('\n'); };
        QTRY_VERIFY2_WITH_TIMEOUT(qtReady(), qtNode.readAllStandardError().constData(), 10000);
        const auto status = QJsonDocument::fromJson(nodeStartup.trimmed()).object();
        QCOMPARE(status.value("product").toString(), "pmc");
        QVERIFY(status.value("tls").toBool());
        qtAddress = status.value("address").toString();
        QVERIFY(qtAddress.startsWith("127.0.0.1:"));
        QProcess duplicate;
        duplicate.start(pmc, {"--isolated", "--data-dir", qtNodeRoot, "--server"});
        QVERIFY(duplicate.waitForFinished(10000));
        QCOMPARE(duplicate.exitCode(), 2);
    }
    QVERIFY(!qtAddress.isEmpty());
    click(qt, "remoteConnect");
    auto *routes = widget<QTableWidget>(qt, "remoteServices");
    auto *task = widget<QLabel>(qt, "remoteTaskStatus");
    QTRY_VERIFY2_WITH_TIMEOUT(widget<QPushButton>(qt, "remote-start")->isEnabled(),
        qPrintable(widget<QLabel>(qt, "remoteConnectionStatus")->text()), 10000);
    QCOMPARE(routes->rowCount(), 1);
    QCOMPARE(routes->item(0, 3)->text().toInt(), goPort);
    click(qt, "remote-start");
    QTRY_VERIFY2_WITH_TIMEOUT(task->text().contains("succeeded"), qPrintable(task->text()), 12000);
    QTRY_COMPARE_WITH_TIMEOUT(routes->item(0, 5)->text(), "ready", 8000);
    const auto firstGo = routes->item(0, 4)->text().toInt();
    QVERIFY(firstGo > 0);
    click(qt, "remoteReadLogs");
    auto *logs = widget<QPlainTextEdit>(qt, "remoteLogs");
    QTRY_VERIFY_WITH_TIMEOUT(logs->toPlainText().contains("fixture listening"), 8000);
    QVERIFY(screenshot(qt, "pmc-to-pmg-agent"));
    QTRY_VERIFY(widget<QPushButton>(qt, "remote-restart")->isEnabled());
    click(qt, "remote-restart");
    QTRY_VERIFY2_WITH_TIMEOUT(task->text().contains("succeeded"), qPrintable(task->text()), 12000);
    QTRY_VERIFY_WITH_TIMEOUT(routes->item(0, 4)->text().toInt() > 0 &&
                             routes->item(0, 4)->text().toInt() != firstGo, 10000);
    click(qt, "remote-stop");
    QTRY_VERIFY2_WITH_TIMEOUT(task->text().contains("succeeded"), qPrintable(task->text()), 12000);
    QTRY_COMPARE_WITH_TIMEOUT(routes->item(0, 5)->text(), "stopped", 8000);

    RemoteClient denied(qtRoot);
    QString error;
    QVERIFY2(denied.selectTarget("peer", error), qPrintable(error));
    QCOMPARE(remote(denied, "/v1/workspaces/demo/actions", action(goRevision, "start", "hidden"), "denied-service").code, 403);
    if (!pmc.isEmpty()) {
        const auto guiRoot = test.filePath("qt-gui");
        // The test node approves the existing Qt identity. Keep runtime data separate from the QtTest GUI.
        QVERIFY(QDir().mkpath(guiRoot + "/identity"));
        QVERIFY(QFile::copy(qtRoot + "/identity/cert.pem", guiRoot + "/identity/cert.pem"));
        QVERIFY(QFile::copy(qtRoot + "/identity/key.pem", guiRoot + "/identity/key.pem"));
        QVERIFY(connections(guiRoot, goRoot, QString::fromLatin1(startup.trimmed().mid(5))));
        QProcess gui;
        gui.start(pmc, {"--isolated", "--data-dir", guiRoot});
        const auto guiCleanup = qScopeGuard([&] { stopSynthetic(gui); });
        QVERIFY(gui.waitForStarted());
        QVERIFY(controlPmc(gui, QStringLiteral("远程服务管理"), "Select"));
        QVERIFY(controlPmc(gui, QStringLiteral("连接")));
        QVERIFY(controlPmc(gui, QStringLiteral("已连接 · pmg"), "Observe"));
        QVERIFY(controlPmc(gui, QStringLiteral("启动")));
        const auto serviceStatus = [&] {
            return remote(denied, "/v1/workspaces/demo/status").object.value("services").toArray().at(0).toObject();
        };
        QTRY_COMPARE_WITH_TIMEOUT(serviceStatus().value("state").toString(), "ready", 10000);
        const auto started = serviceStatus().value("pid").toInt();
        QVERIFY(started > 0);
        QVERIFY(controlPmc(gui, QStringLiteral("读取所选服务日志")));
        QVERIFY(controlPmc(gui, QStringLiteral("已读取"), "Observe"));
        QVERIFY(controlPmc(gui, QStringLiteral("重启")));
        QTRY_VERIFY_WITH_TIMEOUT(serviceStatus().value("state") == "ready" && serviceStatus().value("pid").toInt() != started, 10000);
        QVERIFY(controlPmc(gui, QStringLiteral("停止")));
        QTRY_COMPARE_WITH_TIMEOUT(serviceStatus().value("state").toString(), "stopped", 10000);
        stopSynthetic(goNode);
        QVERIFY(controlPmc(gui, QStringLiteral("离线"), "Observe"));
    }
    stopSynthetic(goNode);
    QTRY_VERIFY_WITH_TIMEOUT(widget<QLabel>(qt, "remoteConnectionStatus")->text().contains(QStringLiteral("离线")), 8000);

    QVERIFY(connections(desktopRoot, qtNodeRoot, qtAddress));
    const auto urlPath = test.filePath("one-time-url");
    QProcess goDesktop;
    goDesktop.start(pmg, {"--data-dir", desktopRoot, "--no-browser", "--url-file", urlPath});
    const auto desktopCleanup = qScopeGuard([&] { stopSynthetic(goDesktop); });
    QVERIFY(goDesktop.waitForStarted());
    QTRY_VERIFY2_WITH_TIMEOUT(QFile::exists(urlPath), goDesktop.readAllStandardError().constData(), 10000);
    QFile urlFile(urlPath);
    QVERIFY(urlFile.open(QIODevice::ReadOnly));
    const auto base = QUrl::fromEncoded(urlFile.readAll().trimmed());
    QVERIFY(base.host() == "127.0.0.1" && !base.fragment().isEmpty());
    QNetworkAccessManager browser;
    browser.setProxy(QNetworkProxy::NoProxy);
    QCOMPARE(console(browser, base, "/").code, 200);
    const auto session = console(browser, base, "/session", {{"token", base.fragment()}});
    QCOMPARE(session.code, 200);
    const auto csrf = session.object.value("csrf").toString().toLatin1();
    QVERIFY(!csrf.isEmpty());
    const auto target = QStringLiteral("/api/targets/peer");
    QCOMPARE(console(browser, base, target + "/capabilities").object.value("product").toString(), "pmc");
    const auto list = console(browser, base, target + "/workspaces");
    QCOMPARE(list.code, 200);
    QCOMPARE(list.object.value("workspaces").toArray().size(), 1);
    const auto workspace = target + "/workspaces/demo";
    auto snapshot = [&] { return console(browser, base, workspace + "/status").object.value("services").toArray().at(0).toObject(); };
    QCOMPARE(snapshot().value("port").toInt(), cppPort);
    QCOMPARE(console(browser, base, workspace + "/actions", action(qtRevision, "stop", "hidden"), csrf, "hidden-service").code, 403);
    QCOMPARE(console(browser, base, workspace + "/actions", action(qtRevision == 1 ? 2 : 1, "start"), csrf, "old-revision").code, 409);
    int cppPid = 0;
    for (const auto &verb : {"start", "restart", "stop"}) {
        const auto response = console(browser, base, workspace + "/actions", action(qtRevision, verb), csrf,
            "lifecycle-" + QByteArray(verb));
        QCOMPARE(response.code, 202);
        const auto id = response.object.value("taskId").toString();
        QVERIFY(!id.isEmpty());
        const auto taskUrl = target + "/tasks/" + id;
        QTRY_COMPARE_WITH_TIMEOUT(console(browser, base, taskUrl).object.value("state").toString(), "succeeded", 10000);
        const auto pid = snapshot().value("pid").toInt();
        if (QString::fromLatin1(verb) == "stop") {
            QTRY_COMPARE_WITH_TIMEOUT(snapshot().value("pid").toInt(), 0, 8000);
        } else {
            QVERIFY(pid > 0 && pid != cppPid);
            cppPid = pid;
            QTRY_VERIFY_WITH_TIMEOUT(QJsonDocument(console(browser, base, workspace + "/logs?serviceId=api&after=0").object)
                .toJson().contains("fixture listening"), 8000);
        }
    }
    QVERIFY(!QFile::exists(qtNodeRoot + "/build-only"));
    QVERIFY(!QFile::exists(goRoot + "/build-only"));
    if (pmc.isEmpty())
        click(qt, "remoteListen");
    else
        stopSynthetic(qtNode);
    QTRY_COMPARE_WITH_TIMEOUT(console(browser, base, target + "/capabilities").code, 503, 8000);
}

void RemoteTests::persistedTasks()
{
    QTemporaryDir test;
    QVERIFY(test.isValid());
    const auto node = test.filePath("node");
    const auto controller = test.filePath("controller");
    const auto port = freePort();
    QVERIFY(port > 0);
    QVERIFY(configure(node, port));
    QVERIFY(generate(node + "/identity"));
    QVERIFY(generate(controller + "/identity"));
    const auto rev = revision(node);
    QVERIFY(rev > 0);
    QFile peer(controller + "/identity/cert.pem");
    QVERIFY(peer.open(QIODevice::ReadOnly));
    const auto device = QString::fromLatin1(QSslCertificate(peer.readAll()).digest(QCryptographicHash::Sha256).toHex());
    const auto taskFile = node + "/pmc-remote-tasks.json";
    const auto id = QStringLiteral("task_synthetic_interrupted");
    QVERIFY(file(taskFile, {{id, QJsonObject{{"device", device}, {"key", "historical-key"}, {"workspace", "demo"},
        {"request", action(rev, "start")}, {"acceptedAt", QDateTime::currentDateTimeUtc().toString(Qt::ISODate)},
        {"task", QJsonObject{{"taskId", id}, {"state", "running"}, {"revision", rev}}}}}}));
    Store store(node);
    QString error;
    QVERIFY2(store.load(error, false), qPrintable(error));
    Runtime runtime;
    runtime.setServices(store.activeServices());
    RemoteListener server(store, runtime);
    QVERIFY(listener(node, controller, rev, "demo", {"view", "start"},
        QDateTime::currentDateTimeUtc().addDays(-1).toString(Qt::ISODate)));
    QVERIFY2(server.start(error), qPrintable(error));
    QVERIFY(connections(controller, node, server.address()));
    RemoteClient client(controller);
    QVERIFY2(client.selectTarget("peer", error), qPrintable(error));
    QCOMPARE(remote(client, "/v1/capabilities").code, 403);
    server.stop();
    QVERIFY(listener(node, controller, rev, "demo", {"view", "start"}));
    QVERIFY2(server.start(error), qPrintable(error));
    QVERIFY(connections(controller, node, server.address()));
    QVERIFY2(client.selectTarget("peer", error), qPrintable(error));
    QCOMPARE(taskState(client, id), "interrupted");
    const auto duplicate = remote(client, "/v1/workspaces/demo/actions", action(rev, "start"), "historical-key");
    QCOMPARE(duplicate.code, 202);
    QCOMPARE(duplicate.object.value("state").toString(), "interrupted");
    QVERIFY(!runtime.hasWork());
    QTcpServer probe;
    QVERIFY(probe.listen(QHostAddress::LocalHost, port));
}

QTEST_MAIN(RemoteTests)
#include "remote_tests.moc"
