#include "runtime.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QProcess>
#include <QProcessEnvironment>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <cstdio>

namespace {
bool awaitGate(const QString &file)
{
    if (file.isEmpty())
        return true;
    QElapsedTimer timer;
    timer.start();
    while (!QFile::exists(file) && timer.elapsed() < 12000)
        QThread::msleep(20);
    return QFile::exists(file);
}

int monitorDocker(const QStringList &args)
{
    QFile scenario(qEnvironmentVariable("PMC_TEST_DOCKER_SCENARIO"));
    if (scenario.fileName().isEmpty() || !scenario.open(QIODevice::ReadOnly))
        return 9;
    const auto mode = scenario.readAll().trimmed();
    const bool listing = args.value(6) == "ls";
    const auto format = args.value(10);
    const auto configPath = args.value(2);
    const auto expected = QStringList{"--config", configPath, "--host", "npipe:////./pipe/docker_engine", "container",
        listing ? "ls" : "stats", listing ? "--all" : "--no-stream", "--no-trunc", "--format", format};
    if (args.mid(1) != expected || !format.contains("json .ID") || format.contains(".Labels") ||
        format.contains(".Config") || (listing && !format.contains("com.docker.compose.service")) ||
        (!listing && !format.contains("json .MemUsage")) || !lp::localPath(configPath) ||
        QDir(configPath).absolutePath() != QDir::currentPath() ||
        !QDir(configPath).entryList(QDir::AllEntries | QDir::NoDotAndDotDot).isEmpty())
        return 9;
    for (const auto &key : QProcessEnvironment::systemEnvironment().keys())
        if (key.startsWith("DOCKER_", Qt::CaseInsensitive))
            return 9;
    QFile audit(qEnvironmentVariable("PMC_TEST_DOCKER_AUDIT"));
    if (!audit.open(QIODevice::Append) || audit.write(listing ? "ls\n" : "stats\n") < 0)
        return 9;
    audit.close();
    if (mode == "unavailable" || mode == "denied") {
        std::fputs(mode == "denied" ? "open local endpoint: Access is denied.\n"
                                   : "Cannot connect to the Docker daemon.\n", stderr);
        return 1;
    }
    if (mode == "hang" || (mode == "stats-hang" && !listing)) {
        QThread::sleep(30);
        return 1;
    }
    if (mode == "empty")
        return 0;
    if (mode == "list-failed" && listing) {
        std::puts("invalid inventory");
        return 0;
    }
    if (listing) {
        if (mode != "removed") {
            if (mode == "stopped") {
                std::puts(R"json({"id":"aaaaaaaaaaaa1111","name":"cache-local","image":"redis:demo","state":"exited","status":"Exited (0)","ports":"6379/tcp"})json");
            } else {
                std::puts(R"json({"id":"aaaaaaaaaaaa1111","name":"cache-local","image":"redis:demo","state":"running","status":"Up 4 minutes (healthy)","ports":"127.0.0.1:6380->6379/tcp","composeProject":"demo","composeService":"cache","composeOneOff":"False"})json");
            }
        }
        std::puts(R"json({"id":"bbbbbbbbbbbb2222","name":"worker-local","image":"worker:demo","state":"paused","status":"Up 2 minutes (Paused)","ports":"","composeProject":"demo","composeService":"cache","composeOneOff":"False"})json");
        std::puts(R"json({"id":"cccccccccccc3333","name":"retired-local","image":"python:demo","state":"exited","status":"Exited (0)","ports":""})json");
        std::puts(R"json({"id":"dddddddddddd4444","name":"job-oneoff","image":"worker:demo","state":"running","status":"Up 10 seconds (unhealthy)","ports":"127.0.0.1:8181->80/tcp","composeProject":"demo","composeService":"cache","composeOneOff":"True"})json");
    } else if (mode == "stats-failed") {
        std::puts("invalid stats");
    } else {
        if (mode != "removed" && mode != "stopped" && mode != "partial")
            std::puts(R"({"id":"aaaaaaaaaaaa1111","cpu":"25.00%","memory":"64MiB / 1GiB"})");
        std::puts(R"({"id":"bbbbbbbbbbbb2222","cpu":"0.00%","memory":"4MiB"})");
        std::puts(R"({"id":"dddddddddddd4444","cpu":"2.00%","memory":"8MiB / 512MiB"})");
    }
    return 0;
}
}

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    const auto args = app.arguments();
    if (args.value(1) == "encoded-logs") {
        // The last character straddles both the process writes and the application's size limit.
        const QByteArray prefix(16 * 1024 - 1, 'x');
        for (const auto &[channel, name] : {std::pair{stdout, "e4b8ade69687"}, std::pair{stderr, "d6d0cec4"}}) {
            const auto word = QByteArray::fromHex(name);
            std::fwrite(prefix.constData(), 1, prefix.size(), channel);
            std::fwrite(word.constData(), 1, 1, channel);
            std::fflush(channel);
            QThread::msleep(250);
            std::fwrite(word.constData() + 1, 1, word.size() - 1, channel);
            std::fputs("\n", channel);
            std::fflush(channel);
        }
        return 0;
    }
    if (QFileInfo(args.value(0)).fileName().compare("docker.exe", Qt::CaseInsensitive) == 0 && args.value(1) == "--config")
        return monitorDocker(args);
    if (QFileInfo(args.value(0)).fileName().compare("mvn.exe", Qt::CaseInsensitive) == 0) {
        if (!awaitGate(qEnvironmentVariable("PMC_TEST_MAVEN_GATE")))
            return 5;
        QFile record(qEnvironmentVariable("PMC_TEST_MAVEN_ARGS"));
        const auto data = args.sliced(1).join(u'\n').toUtf8();
        if (!record.open(QIODevice::WriteOnly) || record.write(data) != data.size())
            return 5;
        const auto exit = qEnvironmentVariableIntValue("PMC_TEST_MAVEN_EXIT");
        const auto source = qEnvironmentVariable("PMC_TEST_MAVEN_ARTIFACT_SOURCE");
        if (!exit && !source.isEmpty()) {
            const auto destination = qEnvironmentVariable("PMC_TEST_MAVEN_ARTIFACT_DESTINATION");
            if (destination.isEmpty())
                return 5;
            QFile::remove(destination);
            if (!QFile::copy(source, destination))
                return 5;
            QFile created(destination);
            if (!created.open(QIODevice::ReadWrite) || !created.setFileTime(QDateTime::currentDateTimeUtc(), QFileDevice::FileModificationTime))
                return 5;
            std::printf("[INFO] Building jar: %s\n", destination.toUtf8().constData());
        }
        return exit;
    }
    if (args.value(1) == "inspect" && args.value(2) == "--format" && args.value(3) == "{{.State.Health.Status}}") {
        QFile health(args.value(4));
        if (qgetenv("DOCKER_HOST") != "npipe:////./pipe/docker_engine" || !health.open(QIODevice::ReadOnly))
            return 9;
        std::puts(health.readAll().constData());
        return 0;
    }
    if (args.value(1) == "desktop") {
        QFile state(qEnvironmentVariable("LOCALPULSE_TEST_DOCKER_STATE"));
        const auto verb = args.value(2);
        if (state.fileName().isEmpty() || qgetenv("DOCKER_HOST") != "npipe:////./pipe/docker_engine")
            return 9;
        if (verb == "status") {
            if (!state.open(QIODevice::ReadOnly))
                return 9;
            std::printf("{\"Status\":\"%s\"}\n", state.readAll().constData());
            return 0;
        }
        if ((verb != "start" && verb != "stop") || !state.open(QIODevice::WriteOnly | QIODevice::Truncate))
            return 9;
        const QByteArray value = verb == "start" ? "running" : "stopped";
        return state.write(value) == value.size() ? 0 : 9;
    }
    if (args.value(1) == "manager-start" && args.size() == 3) {
        lp::Store store(args[2]);
        QString error;
        if (!store.load(error) || store.services.size() != 1)
            return 6;
        const auto service = store.services.constFirst();
        lp::Runtime manager;
        manager.setHistoryPath(QDir(args[2]).filePath("service-history.json"));
        manager.setServices({service});
        QTimer sampler;
        sampler.setInterval(50);
        QObject::connect(&sampler, &QTimer::timeout, &manager, &lp::Runtime::sample);
        sampler.start();
        bool complete = false;
        bool started = false;
        bool timedOut = false;
        QObject::connect(&manager, &lp::Runtime::operationFinished, &app, [&](const QString &, bool ok) {
            complete = true;
            started = ok;
            app.exit(timedOut ? 8 : ok ? 0 : 7);
        });
        manager.request(service, lp::Action::Start);
        if (complete)
            return started ? 0 : 7;
        QTimer::singleShot(8000, &app, [&] {
            timedOut = true;
            manager.request(service, lp::Action::Stop);
        });
        return app.exec();
    }
    if (args.value(1) == "bulk-logs" && args.size() == 3) {
        const auto first = QStringLiteral("中文历史锚点").toUtf8();
        const auto last = QStringLiteral("中文追加锚点").toUtf8();
        std::puts(first.constData());
        std::puts(qgetenv("SYNTHETIC_TOKEN").constData());
        std::puts("Authorization: Bearer synthetic-unconfigured-value");
        for (int i = 0; i < 4100; ++i)
            std::printf("synthetic line %d\n", i);
        std::fflush(stdout);
        if (!awaitGate(args.at(2)))
            return 5;
        std::puts(last.constData());
        return 0;
    }
    if (args.value(1) == "record-build-threads" && args.size() == 4) {
        QFile record(args.at(2));
        const auto value = qgetenv("PMC_LOCAL_MAVEN_THREADS") + '\n';
        return record.open(QIODevice::Append) && record.write(value) == value.size() ? 0 : 2;
    }
    if (args.value(1) == "record" && args.size() >= 4 && args.size() <= 6) {
        bool valid = false;
        const int code = args.value(4, "0").toInt(&valid);
        if (!valid || code < 0 || code > 255 || !awaitGate(args.value(5)))
            return 5;
        QFile file(args[2]);
        const auto bytes = args[3].toUtf8();
        if (!file.open(QIODevice::WriteOnly | QIODevice::Append) || file.write(bytes) != bytes.size())
            return 5;
        std::puts("INFO fixture command complete");
        return code;
    }
    if (args.value(1) == "spawn-command" && args.size() == 5) {
        QProcess child;
        child.start(app.applicationFilePath(), {"record", args.at(3), "child completed", "0", args.at(4)});
        if (!child.waitForStarted(3000))
            return 5;
        QFile started(args.at(2));
        if (!started.open(QIODevice::WriteOnly) || started.write(QByteArray::number(child.processId())) <= 0)
            return 5;
        started.close();
        std::fputs("ERROR synthetic child waiting\n", stderr);
        std::fflush(stderr);
        return child.waitForFinished(10000) ? child.exitCode() : 5;
    }
    if (args.value(1) == "restart-command" && args.size() == 4) {
        QFile request(args.at(2));
        if (!request.open(QIODevice::WriteOnly))
            return 5;
        request.close();
        if (qEnvironmentVariableIsSet("SYNTHETIC_TOKEN"))
            std::printf("INFO restart marker %s\n", qgetenv("SYNTHETIC_TOKEN").constData());
        return awaitGate(args.at(3)) ? 0 : 5;
    }
    if (args.value(1) == "serve-gated") {
        if (!awaitGate(args.value(3)))
            return 2;
    } else if (args.value(1) != "serve" && args.value(1) != "serve-command" && args.value(1) != "serve-http") {
        return 2;
    }
    bool ok = false;
    const auto port = args.value(2).toUShort(&ok);
    QTcpServer server;
    if (!ok || !server.listen(QHostAddress::LocalHost, port))
        return 3;
    QTimer command;
    if (args.value(1) == "serve-http") {
        QObject::connect(&server, &QTcpServer::newConnection, &app, [&] {
            auto *socket = server.nextPendingConnection();
            QObject::connect(socket, &QTcpSocket::disconnected, socket, &QObject::deleteLater);
            QObject::connect(socket, &QTcpSocket::readyRead, socket, [socket, gate = args.value(3)] {
                if (!socket->canReadLine())
                    return;
                const auto request = socket->readLine();
                QFile checked(gate + ".checked");
                if (checked.open(QIODevice::Append))
                    checked.write(request);
                const bool redirect = request.startsWith("GET /ready ") && !QFile::exists(gate);
                socket->write(redirect ? "HTTP/1.1 302 Found\r\nLocation: /other\r\nContent-Length: 0\r\n\r\n"
                                       : "HTTP/1.1 200 OK\r\nContent-Length: 0\r\n\r\n");
                socket->disconnectFromHost();
            });
        });
    }
    if (args.value(1) == "serve-command") {
        QFile record(args.value(3));
        if (!record.open(QIODevice::WriteOnly) ||
            record.write(QJsonDocument(QJsonArray::fromStringList(args.mid(6))).toJson()) < 0)
            return 5;
        command.setInterval(20);
        QObject::connect(&command, &QTimer::timeout, &app, [&] {
            if (!QFile::remove(args.value(4)))
                return;
            server.close();
            QTimer::singleShot(120, &app, [&] {
                if (!server.listen(QHostAddress::LocalHost, port))
                    app.exit(6);
                QFile done(args.value(5));
                if (done.open(QIODevice::WriteOnly))
                    done.write("restart verified");
            });
        });
        command.start();
    }
    std::puts("INFO fixture listening");
    if (qEnvironmentVariableIsSet("PMC_SYNTHETIC_REMOTE_VALUE"))
        std::printf("INFO fixture value %s\n", qgetenv("PMC_SYNTHETIC_REMOTE_VALUE").constData());
    std::puts("WARN fixture synthetic warning");
    std::fputs("ERROR fixture synthetic failure marker\n", stderr);
    std::fflush(stdout);
    std::fflush(stderr);
    return app.exec();
}
