#include "window.h"
#include "maven_lock.h"
#include "pmc_build_version.h"

#include <QApplication>
#include <QCommandLineParser>
#include <QDir>
#include <QFileInfo>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QMessageBox>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QStandardPaths>
#include <QSslSocket>
#include <QTimer>
#include <windows.h>
#include <cstdio>

namespace {
void writeResult(FILE *stream, const QJsonObject &object)
{
    QFile output;
    if (output.open(stream, QIODevice::WriteOnly)) {
        output.write(QJsonDocument(object).toJson(QJsonDocument::Compact) + "\n");
        output.flush();
    }
}

QString verifiedUpdateReceipt(const QString &path)
{
    const QFileInfo requested(path);
    const QFileInfo stage(requested.absolutePath());
    const auto parent = QFileInfo(stage.absolutePath()).canonicalFilePath();
    const auto temporaryRoot = QFileInfo(QDir::tempPath()).canonicalFilePath();
    const auto stageName = stage.fileName();
    const QRegularExpression pattern("^pmc-update-[A-Za-z0-9]{6}$");
    if (!QDir::isAbsolutePath(path) || requested.fileName() != "application-ready.json" ||
        requested.exists() || requested.isSymLink() || temporaryRoot.isEmpty() ||
        parent.compare(temporaryRoot, Qt::CaseInsensitive) != 0 ||
        !pattern.match(stageName).hasMatch() || !stage.isDir() ||
        !lp::localPathWithoutLinks(stage.absoluteFilePath())) {
        return {};
    }
    return requested.absoluteFilePath();
}

int checkConfig(const QString &root)
{
    lp::Store store(root);
    QString error;
    QJsonArray issues;
    if (!lp::localPath(root))
        issues.append(QJsonObject{{"error", QStringLiteral("数据目录必须位于本机磁盘。")}});
    else if (!store.load(error, false))
        issues.append(QJsonObject{{"error", error}});
    else {
        QList<lp::NginxRoute> routes;
        for (const auto &issue : lp::validateConfiguration(store, routes)) {
            QJsonObject entry{{"file", issue.file}, {"project", issue.project}, {"error", issue.error}};
            if (!issue.service.isEmpty())
                entry.insert("service", issue.service);
            if (!issue.field.isEmpty())
                entry.insert("field", issue.field);
            issues.append(entry);
        }
    }
    const QJsonObject result{{"ok", issues.isEmpty()}, {"version", QCoreApplication::applicationVersion()},
        {"configDirectory", store.configDirectory()}, {"projects", QJsonArray::fromStringList(store.projects)},
        {"serviceCount", store.services.size()}, {"issues", issues},
        {"workspaces", issues.isEmpty() ? lp::remoteWorkspaces(store) : QJsonArray{}}};
    writeResult(stdout, result);
    return issues.isEmpty() ? 0 : 1;
}
}

int main(int argc, char **argv)
{
    QApplication app(argc, argv);
    app.setApplicationName("LocalPulse");
    const auto legacyRoot = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    app.setApplicationName("pmc");
    QSslSocket::setActiveBackend("openssl");
    app.setApplicationVersion(LOCALPULSE_VERSION);
    app.setStyle("Fusion");
    QCommandLineParser parser;
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption dataOption("data-dir", "Use an isolated local data directory.", "directory");
    QCommandLineOption smokeOption("smoke-test", "Open the GUI and exit after the first event-loop pass.");
    QCommandLineOption checkOption("check-config", "Validate the selected configuration and write one JSON result. No services are started.");
    QCommandLineOption listenOption("listen", "Start the configured mTLS listener when pmc opens.");
    QCommandLineOption serverOption("server", "Run the configured mTLS listener without opening the main window.");
    QCommandLineOption isolatedOption("isolated", "Use a separate instance in an existing temporary data directory with loopback-only remote access.");
    QCommandLineOption mavenLockOption("test-maven-lock", "Acquire the Maven reactor lock and hold it for the requested test duration.", "directory");
    QCommandLineOption holdOption("hold-ms", "Test lock hold duration from 0 through 60000 ms.", "milliseconds", "0");
    QCommandLineOption receiptOption("update-receipt", "Record that the updated window opened.", "file");
    receiptOption.setFlags(QCommandLineOption::HiddenFromHelp);
    parser.addOption(dataOption);
    parser.addOption(smokeOption);
    parser.addOption(checkOption);
    parser.addOption(listenOption);
    parser.addOption(serverOption);
    parser.addOption(isolatedOption);
    parser.addOption(mavenLockOption);
    parser.addOption(holdOption);
    parser.addOption(receiptOption);
    parser.process(app);

    if (parser.isSet(mavenLockOption)) {
        bool valid = false;
        const auto duration = parser.value(holdOption).toInt(&valid);
        if (!valid || duration < 0 || duration > 60000)
            return 2;
        const auto directory = parser.value(mavenLockOption);
        QString error;
        const auto lock = lp::MavenLock::acquire(directory, error);
        if (!lock) {
            writeResult(stderr, {{"acquired", false}, {"error", error}});
            return 1;
        }
        const auto key = lp::mavenLockKey(lp::normalizeMavenLockPath(lp::finalMavenPath(directory)));
        writeResult(stdout, {{"acquired", true}, {"key", key}});
        QTimer::singleShot(duration, &app, &QCoreApplication::quit);
        return app.exec();
    }

    auto root = QDir::cleanPath(parser.isSet(dataOption)
        ? QFileInfo(parser.value(dataOption)).absoluteFilePath()
        : legacyRoot);
    if (parser.isSet(checkOption))
        return checkConfig(root);

    const bool smoke = parser.isSet(smokeOption);
    const bool server = parser.isSet(serverOption);
    const bool listen = parser.isSet(listenOption) || server;
    const bool isolated = parser.isSet(isolatedOption);
    const auto updateReceipt = parser.isSet(receiptOption) ? verifiedUpdateReceipt(parser.value(receiptOption)) : QString{};
    if (parser.isSet(receiptOption) && (updateReceipt.isEmpty() || smoke || server))
        return 1;
    if (listen && smoke)
        return 1;
    if (isolated) {
        const QFileInfo requested(root);
        const auto canonical = requested.canonicalFilePath();
        const auto temp = QFileInfo(QDir::tempPath()).canonicalFilePath();
        if (!parser.isSet(dataOption) || !requested.isDir() || temp.isEmpty() ||
            !canonical.startsWith(temp + '/', Qt::CaseInsensitive) || !lp::localPath(canonical)) {
            writeResult(stderr, {{"error", QStringLiteral("隔离实例需要临时目录内已存在的独立数据子目录。")}});
            return 1;
        }
        root = canonical;
    }
    const auto instance = isolated ? nullptr : CreateMutexW(nullptr, FALSE, L"Global\\LocalPulse.Manager");
    const auto instanceStatus = GetLastError();
    auto closeInstance = qScopeGuard([&] { if (instance) CloseHandle(instance); });
    bool duplicate = !isolated && (!instance || instanceStatus == ERROR_ALREADY_EXISTS);
    if (!isolated && !duplicate && !smoke) {
        // Older builds only locked their data directory. Detect them before taking over.
        const auto processes = lp::processNames();
        for (auto it = processes.cbegin(); it != processes.cend(); ++it) {
            if (it.key() == GetCurrentProcessId() || it.value().compare("LocalPulse.exe", Qt::CaseInsensitive) != 0)
                continue;
            duplicate = true;
            break;
        }
    }
    if (duplicate) {
        if (instance) {
            CloseHandle(instance);
            closeInstance.dismiss();
        }
        const auto message = QStringLiteral("本机已有管理器，或无法取得本机实例锁。请从任务栏或托盘打开已有窗口。");
        if (server)
            writeResult(stderr, {{"error", message}});
        else if (!smoke)
            QMessageBox::information(nullptr, "pmc", message);
        return 2;
    }

    if (!lp::localPath(root) || !QDir().mkpath(root)) {
        const auto message = QStringLiteral("无法创建本机数据目录。");
        if (server)
            writeResult(stderr, {{"error", message}});
        else
            QMessageBox::critical(nullptr, "pmc", message);
        return 1;
    }
    QLockFile lock(QDir(root).filePath("localpulse.lock"));
    lock.setStaleLockTime(0);
    if (!lock.tryLock()) {
        const auto message = QStringLiteral("该数据目录已有管理器实例，或当前用户无法写入。");
        if (server)
            writeResult(stderr, {{"error", message}});
        else
            QMessageBox::critical(nullptr, "pmc", message);
        return 2;
    }
    bool restart = false;
    int result = 0;
    {
        MainWindow window(root, isolated);
        if (listen) {
            QString error;
            if (!window.startRemoteListener(error)) {
                if (server)
                    writeResult(stderr, {{"error", error}});
                else
                    QMessageBox::critical(nullptr, "pmc", error);
                return 1;
            }
            writeResult(stdout, {{"product", "pmc"}, {"address", window.remoteAddress()}, {"tls", true}});
        }
        if (server)
            app.setQuitOnLastWindowClosed(false);
        else
            window.show();
        if (!updateReceipt.isEmpty()) {
            QTimer::singleShot(0, &window, [&] {
                const QJsonObject ready{{"version", app.applicationVersion()}, {"pid", app.applicationPid()}};
                QString error;
                if (!lp::writeBytes(updateReceipt, QJsonDocument(ready).toJson(QJsonDocument::Compact), error))
                    app.exit(1);
            });
        }
        if (smoke)
            QTimer::singleShot(300, &app, &QCoreApplication::quit);
        result = app.exec();
        restart = window.shouldRestart();
    }
    if (restart) {
        lock.unlock();
        if (instance) {
            CloseHandle(instance);
            closeInstance.dismiss();
        }
        QStringList arguments{"--data-dir", root};
        if (isolated)
            arguments.append("--isolated");
        if (!QProcess::startDetached(app.applicationFilePath(), arguments)) {
            QMessageBox::warning(nullptr, "pmc", QStringLiteral("无法重新打开管理端。服务仍在运行，请从开始菜单再次打开。"));
            return 1;
        }
    }
    return result;
}
