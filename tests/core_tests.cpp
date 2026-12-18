#include "runtime.h"
#include "docker_monitor.h"
#include "nginx.h"
#include "workspace.h"

#include <QDir>
#include <QCryptographicHash>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QScopeGuard>
#include <QSettings>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimer>
#include <QUuid>
#include <QtTest>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

using namespace lp;

namespace {
QString fixture()
{
    return QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
}

Service example(const QString &directory)
{
    Service s;
    s.id = "synthetic";
    s.name = "synthetic";
    s.project = "fixture project";
    s.type = "Native";
    s.directory = directory;
    s.start = {fixture(), {"serve", "0"}};
    return s;
}

int freePort()
{
    QTcpServer socket;
    return socket.listen(QHostAddress::LocalHost, 0) ? socket.serverPort() : 0;
}

bool runGit(const QString &directory, const QStringList &args)
{
    QProcess process;
    auto s = example(directory);
    QString error;
    if (!prepareProcess(process, s, {"git.exe", QStringList{"-c", "core.hooksPath=NUL"} + args}, error))
        return false;
    process.start();
    return process.waitForFinished(5000) && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
}

QPair<bool, QString> runDocker(const Service &service, const QStringList &args)
{
    QProcess process;
    QString error;
    if (!prepareProcess(process, service, {"docker.exe", args}, error))
        return {false, error};
    process.start();
    const bool done = process.waitForFinished(6000);
    if (!done) {
        process.kill();
        process.waitForFinished(1000);
    }
    const bool ok = done && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
    return {ok, QString::fromUtf8(ok ? process.readAllStandardOutput() : process.readAllStandardError()).trimmed()};
}
}

class CoreTests : public QObject {
    Q_OBJECT
private slots:
    void persistence();
    void projectConfigMigration();
    void trashRecovery();
    void managedLifecycle();
    void managedLifecyclePolling();
    void managedHttpReadiness();
    void managedSurvivesRestart_data();
    void managedSurvivesRestart();
    void buildAndStartHistory();
    void nginxLifecycle();
    void observedListenerHasNoControl();
    void externalProcessTermination();
    void sharedPortOwnership();
    void windowsServiceConfiguration();
    void serialBatch();
    void configurationBackupAndConflict();
    void catalogTransfer();
    void interruptedCatalogTransfer();
    void mavenBuildsAndLocks();
    void realMavenAndJar();
    void mavenDevelopmentLifecycle();
    void realMavenBenchmark();
    void exportSyntheticCatalog();
    void environmentDrift();
    void localGit();
    void nativeTools_data();
    void nativeTools();
    void dockerLifecycle();
    void commandEditingAndRestart();
    void commandCancellation();
    void logPrivacy();
    void encodedLogs();
};

void CoreTests::encodedLogs()
{
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    auto service = example(directory.path());
    service.port = 0;
    service.build = {fixture(), {"encoded-logs"}};
    Runtime runtime;
    runtime.setHistoryPath(directory.filePath("service-history.json"));
    runtime.setServices({service});
    QSignalSpy done(&runtime, &Runtime::operationFinished);
    runtime.request(service, Action::Build);
    QTRY_COMPARE(done.size(), 1);
    QVERIFY(done.constFirst().at(1).toBool());
    const auto word = QStringLiteral("中文");
    const auto logs = runtime.logs();
    for (const auto *stream : {"stdout", "stderr"}) {
        QVERIFY(std::any_of(logs.cbegin(), logs.cend(), [&](const auto &entry) {
            return entry.stream == stream && entry.text == word;
        }));
    }
    const auto liveHistory = searchLogHistory(directory.path(), {service}, {word, {}, {}});
    QCOMPARE(liveHistory.total, 2);
    service.logFile = directory.filePath("legacy.log");
    QString problem;
    QVERIFY2(writeBytes(service.logFile, QByteArray::fromHex("d6d0cec40a"), problem), qPrintable(problem));
    const auto history = searchLogHistory(directory.path(), {service}, {word, {}, {}});
    QCOMPARE(history.total, 3);
    const auto file = std::find_if(history.files.cbegin(), history.files.cend(), [&](const auto &log) {
        return log.path == service.logFile;
    });
    QVERIFY(file != history.files.cend());
    const auto preview = prepareLogFile(*file, directory.path());
    QByteArray output;
    QVERIFY2(readBytes(preview, output, problem), qPrintable(problem));
    QCOMPARE(output, word.toUtf8() + '\n');

    const auto wrapper = directory.filePath("relay.ps1");
    auto native = QDir::toNativeSeparators(fixture());
    native.replace(u'\'', "''");
    QVERIFY(writeBytes(wrapper, QString("& '%1' encoded-logs\nexit $LASTEXITCODE\n").arg(native).toUtf8(), problem));
    QProcess relay;
    relay.start("powershell.exe", {"-NoProfile", "-NonInteractive", "-File", wrapper});
    QVERIFY(relay.waitForFinished(5000));
    QCOMPARE(relay.exitCode(), 0);
    QVERIFY(relay.readAllStandardOutput().contains(word.toUtf8()));
    QVERIFY(relay.readAllStandardError().contains(QByteArray::fromHex("d6d0cec4")));
}

void CoreTests::logPrivacy()
{
    QTemporaryDir root;
    QTemporaryDir previews;
    QVERIFY(root.isValid() && previews.isValid());
    QString error;
    auto service = example(root.path());
    service.logFile = root.filePath("external.log");
    const QByteArray original =
        "ordinary line\nAuthorization: Bearer demo-hidden\n"
        "{\"password\":\"demo-hidden with spaces\"}\n"
        "https://name:demo-hidden@example.invalid/path\n"
        "query?access_token=demo-hidden\nSet-Cookie: session=demo-hidden\n";
    QVERIFY(writeBytes(service.logFile, original, error));
    const auto matches = searchLogHistory(root.path(), {service}, {"ordinary line", {}, {}});
    QCOMPARE(matches.total, 1);
    QCOMPARE(searchLogHistory(root.path(), {service}, {"demo-hidden", {}, {}}).total, 0);
    const auto file = matches.files.at(matches.matches.first().source);
    const auto preview = prepareLogFile(file, previews.path());
    QVERIFY(!preview.isEmpty() && preview != service.logFile);
    QByteArray bytes;
    QVERIFY(readBytes(preview, bytes, error));
    QVERIFY(bytes.contains("ordinary line") && !bytes.contains("demo-hidden"));
    QCOMPARE(bytes.count('\n'), original.count('\n'));
    QVERIFY(readBytes(service.logFile, bytes, error));
    QCOMPARE(bytes, original);

    LogArchive archive;
    archive.setRoot(root.path());
    archive.append(QDateTime::currentDateTime(), "example", "demo", "example", "INFO", "stdout", "api_key=demo-hidden");
    QVERIFY(readBytes(archive.currentFile(), bytes, error));
    QVERIFY(!bytes.contains("demo-hidden") && bytes.contains("[redacted]"));
    OperationHistory history(root.path());
    history.finish(history.start("build", "token=demo-hidden"), true);
    QVERIFY(readBytes(root.filePath("operation-history.json"), bytes, error));
    QVERIFY(!bytes.contains("demo-hidden"));

    Command command{fixture(), {"--endpoint=http://100.64.0.1"}};
    QVERIFY(!validCommandShape(command));
    command.arguments.clear();
    command.environment.insert("ENDPOINT", "100.127.255.254");
    QVERIFY(!validCommandShape(command));
    command.environment.insert("ENDPOINT", "127.0.0.1");
    QVERIFY(validCommandShape(command));
}

void CoreTests::commandEditingAndRestart()
{
    QTemporaryDir data;
    QVERIFY(data.isValid());
    QVERIFY(QDir(data.path()).mkdir(QStringLiteral("合成 项目")));
    auto s = example(data.filePath(QStringLiteral("合成 项目")));
    s.port = freePort();
    QVERIFY(s.port);
    const auto gate = data.filePath("restart-gate");
    const auto restarted = data.filePath("restart-complete");
    const auto arguments = data.filePath("arguments.json");
    const QStringList special{QStringLiteral("中文 空格"), QStringLiteral("embedded \"quote\""), QString{}, QStringLiteral("ends with \\")};
    s.start.arguments = QStringList{"serve-command", QString::number(s.port), arguments, gate, restarted} + special;
    const auto record = data.filePath("commands.txt");
    s.build = {fixture(), {"record", record, "build"}};
    s.stop = {fixture(), {"record", record, "stop"}};
    auto edited = s;
    edited.restart = {fixture(), {"restart-command", gate, restarted}, {{"SYNTHETIC_TOKEN", "mock-secret-value"}}};
    Store store(data.path());
    QString error, backup;
    QVERIFY2(store.save({s.project}, {s}, error), qPrintable(error));
    {
        QLockFile lock(QDir(store.configDirectory()).filePath(".catalog-write.lock"));
        QVERIFY(lock.tryLock());
        QVERIFY(!store.saveCommands(s, edited, backup, error));
        QVERIFY(backup.isEmpty());
    }
    error.clear();
    QVERIFY2(store.saveCommands(s, edited, backup, error), qPrintable(error));
    Store reloaded(data.path());
    QVERIFY2(reloaded.load(error), qPrintable(error));
    QCOMPARE(reloaded.services, QList{edited});
    Store before(data.path());
    QString preview;
    QVERIFY2(reloaded.planTransfer(backup, true, before, preview, error), qPrintable(error));
    QCOMPARE(before.services, QList{s});
    QVERIFY(!preview.contains("mock-secret-value"));
    QVERIFY(!store.saveCommands(s, edited, backup, error));
    const auto exported = QDir(reloaded.backupDirectory()).filePath("synthetic-roundtrip.json");
    error.clear();
    QVERIFY2(reloaded.writeBackup(exported, error), qPrintable(error));
    Store restored(data.path());
    QVERIFY2(reloaded.planTransfer(exported, true, restored, preview, error), qPrintable(error));
    QCOMPARE(restored.services, QList{edited});

    Runtime runtime;
    runtime.setHistoryPath(data.filePath("history.json"));
    runtime.setServices({edited});
    QTimer probe;
    connect(&probe, &QTimer::timeout, &runtime, &Runtime::sample);
    probe.start(50);
    QSignalSpy actions(&runtime, &Runtime::operationFinished);
    const auto cleanup = qScopeGuard([&] {
        if (runtime.status(edited).active) {
            runtime.request(edited, Action::Stop);
            QElapsedTimer wait;
            wait.start();
            while (runtime.status(edited).active && wait.elapsed() < 5000)
                QTest::qWait(50);
        }
    });
    runtime.request(edited, Action::Restart);
    QCOMPARE(actions.size(), 1);
    QCOMPARE(actions.takeFirst().at(1).toBool(), false);
    QVERIFY(!QFile::exists(gate));
    runtime.request(edited, Action::Build);
    QTRY_COMPARE(actions.size(), 1);
    QVERIFY(actions.takeFirst().at(1).toBool());
    runtime.request(edited, Action::Start);
    QTRY_COMPARE(actions.size(), 1);
    QVERIFY(actions.takeFirst().at(1).toBool());
    const auto pid = runtime.status(edited).pid;
    QVERIFY(pid);
    QByteArray bytes;
    QVERIFY(readBytes(arguments, bytes, error));
    QCOMPARE(QJsonDocument::fromJson(bytes).array(), QJsonArray::fromStringList(special));
    QVERIFY(!runtime.reloadConflict({s}, true).isEmpty());
    auto buildOnly = edited;
    buildOnly.build.arguments.append("another value");
    QVERIFY(runtime.reloadConflict({buildOnly}, true).isEmpty());

    runtime.request(edited, Action::Restart);
    QTRY_COMPARE(actions.size(), 1);
    QVERIFY(actions.takeFirst().at(1).toBool());
    QVERIFY(QFile::exists(restarted));
    QCOMPARE(runtime.status(edited).pid, pid);
    QVERIFY(std::any_of(runtime.logs().cbegin(), runtime.logs().cend(), [](const LogEntry &log) {
        return log.text.contains("restart marker [redacted]");
    }));
    QVERIFY(std::none_of(runtime.logs().cbegin(), runtime.logs().cend(), [](const LogEntry &log) {
        return log.text.contains("mock-secret-value");
    }));
    auto failing = edited;
    failing.restart = {fixture(), {"record", data.filePath("failed-restart"), "tried", "7"}};
    runtime.request(failing, Action::Restart);
    QTRY_COMPARE(actions.size(), 1);
    QVERIFY(!actions.takeFirst().at(1).toBool());
    QCOMPARE(runtime.status(edited).pid, pid);
    QVERIFY(QFile::exists(data.filePath("failed-restart")));
    runtime.request(edited, Action::Stop);
    QTRY_COMPARE(actions.size(), 1);
    QVERIFY(actions.takeFirst().at(1).toBool());
    QVERIFY(!runtime.status(edited).active);
    {
        QTcpServer external;
        QVERIFY(external.listen(QHostAddress::LocalHost, quint16(s.port)));
        runtime.sample();
        runtime.request(edited, Action::Restart);
        QCOMPARE(actions.size(), 1);
        QVERIFY(!actions.takeFirst().at(1).toBool());
        QVERIFY(external.isListening());
        QVERIFY(!QFile::exists(gate));
    }

    runtime.setServices({s});
    runtime.request(s, Action::Start);
    QTRY_COMPARE(actions.size(), 1);
    QVERIFY(actions.takeFirst().at(1).toBool());
    const auto oldPid = runtime.status(s).pid;
    runtime.request(s, Action::Restart);
    QTRY_COMPARE(actions.size(), 1);
    QVERIFY(actions.takeFirst().at(1).toBool());
    QVERIFY(runtime.status(s).pid && runtime.status(s).pid != oldPid);
    runtime.request(s, Action::Stop);
    QTRY_COMPARE(actions.size(), 1);
    QVERIFY(actions.takeFirst().at(1).toBool());
    QVERIFY(readBytes(record, bytes, error));
    QCOMPARE(bytes, QByteArray("buildstopstopstop"));
}

void CoreTests::commandCancellation()
{
    QTemporaryDir data;
    QVERIFY(data.isValid());
    auto s = example(data.path());
    s.port = freePort();
    QVERIFY(s.port);
    const auto gate = data.filePath("gate");
    const auto completed = data.filePath("completed");
    const auto commandStarted = data.filePath("child-pid");
    const Command command{fixture(), {"spawn-command", commandStarted, completed, gate}};
    s.start.arguments = {"serve-gated", QString::number(s.port), gate};
    s.build = s.stop = s.restart = command;

    Runtime runtime;
    runtime.setHistoryPath(data.filePath("history.json"));
    runtime.setServices({s});
    QTimer probe;
    connect(&probe, &QTimer::timeout, &runtime, &Runtime::sample);
    probe.start(100);
    QSignalSpy actions(&runtime, &Runtime::operationFinished);
    const auto cleanup = qScopeGuard([&] {
        if (const auto pid = runtime.status(s).pid)
            if (const auto info = queryProcess(pid))
                if (const auto process = ManagedProcess::attach({pid, info->creation, info->executable}))
                    process->terminate();
    });

    runtime.request(s, Action::Start);
    const auto startPid = runtime.status(s).pid;
    QVERIFY(startPid);
    QVERIFY(runtime.canCancelOperation(s));
    runtime.cancelOperation(s);
    QVERIFY(!runtime.canCancelOperation(s));
    QTRY_COMPARE(actions.size(), 1);
    QVERIFY(!actions.takeFirst().at(1).toBool());
    QVERIFY(!runtime.status(s).active);
    QVERIFY(!processNames().contains(startPid));

    s.start = {fixture(), {"serve", QString::number(s.port)}};
    runtime.setServices({s});
    runtime.request(s, Action::Start);
    QTRY_COMPARE(actions.size(), 1);
    QVERIFY(actions.takeFirst().at(1).toBool());
    const auto owner = runtime.status(s).pid;
    QVERIFY(owner);
    QVERIFY(!runtime.canCancelOperation(s));
    for (const auto action : {Action::Build, Action::Stop, Action::Restart}) {
        runtime.request(s, action);
        QTRY_VERIFY(QFileInfo(commandStarted).size() > 0);
        QByteArray value;
        QString problem;
        QVERIFY(readBytes(commandStarted, value, problem));
        const auto child = value.toUInt();
        QVERIFY(child && processNames().contains(child));
        QVERIFY(runtime.canCancelOperation(s));
        runtime.cancelOperation(s);
        QVERIFY(!runtime.canCancelOperation(s));
        QTRY_COMPARE(actions.size(), 1);
        QVERIFY(!actions.takeFirst().at(1).toBool());
        QVERIFY(!processNames().contains(child));
        QCOMPARE(runtime.status(s).pid, owner);
        QVERIFY(runtime.status(s).listeners.contains(owner));
        QVERIFY(QFile::remove(commandStarted));
        QVERIFY(writeBytes(gate, "released", problem));
        QVERIFY(!QFile::exists(completed));
        QVERIFY(QFile::remove(gate));
    }
    QVERIFY(std::any_of(runtime.logs().cbegin(), runtime.logs().cend(), [](const LogEntry &entry) {
        return entry.stream == "stderr" && entry.text.contains("synthetic child waiting");
    }));
    s.stop = {};
    runtime.setServices({s});
    runtime.request(s, Action::Stop);
    QTRY_COMPARE(actions.size(), 1);
    QVERIFY(actions.takeFirst().at(1).toBool());
}

void CoreTests::mavenBuildsAndLocks()
{
    QCOMPARE(mavenLockKey(normalizeMavenLockPath(QStringLiteral(R"(\\?\C:\Work\Demo\)"))),
             QStringLiteral("38830859fba14c7801134404a737a84f8208174ffe36f672b5b6ad2ace88b2a9"));
    QCOMPARE(mavenLockKey(normalizeMavenLockPath(QStringLiteral(R"(\\?\UNC\Host\Share\Demo\)"))),
             QStringLiteral("6d20c19b38b249d4d93da05700f3461ff6ba961be46aaa355dd463d27de6ba81"));
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto oldLockDir = qgetenv("PM_MAVEN_LOCK_DIRECTORY");
    qputenv("PM_MAVEN_LOCK_DIRECTORY", temp.filePath("locks").toUtf8());
    const auto restoreEnv = qScopeGuard([&] {
        if (oldLockDir.isNull())
            qunsetenv("PM_MAVEN_LOCK_DIRECTORY");
        else
            qputenv("PM_MAVEN_LOCK_DIRECTORY", oldLockDir);
    });
    QVERIFY(QDir(temp.path()).mkpath("reactor/sub"));
    QVERIFY(QDir(temp.path()).mkpath("separate"));
    QString error;
    auto s = example(temp.filePath("reactor/sub"));
    s.type = "Java";
    const auto root = temp.filePath("reactor");
    QVERIFY(writeBytes(temp.filePath("reactor/pom.xml"), "<project><modules><module>sub</module></modules></project>", error));
    QVERIFY(writeBytes(temp.filePath("reactor/sub/pom.xml"), "<project/>", error));
    const auto mvn = temp.filePath("mvn.exe");
    QVERIFY(QFile::copy(fixture(), mvn));
    const auto gate = temp.filePath("gate");
    const auto commandRecord = temp.filePath("args");
    s.build = {mvn, {"-Pfixture", "-pl", "sub", "-am", "-DskipTests=false", "clean", "package"},
               {{"PMC_TEST_MAVEN_GATE", gate}, {"PMC_TEST_MAVEN_ARGS", commandRecord}}};
    s.maven = {{"enabled", true}, {"executable", mvn}, {"recordDuration", true},
               {"repository", temp.filePath("repo")}, {"settings", temp.filePath("settings.xml")}};
    MavenInvocation invocation;
    QVERIFY2(prepareMavenInvocation(s, MavenBuild::Incremental, invocation, error), qPrintable(error));
    QCOMPARE(invocation.root, root);
    QVERIFY(!invocation.command.arguments.contains("clean"));
    QVERIFY(invocation.command.arguments.contains("-DskipTests=false"));
    QVERIFY(invocation.command.arguments.contains("-Pfixture"));
    QVERIFY(invocation.command.arguments.contains("-pl"));
    QVERIFY(invocation.command.arguments.contains("-am"));
    QCOMPARE(invocation.command.arguments.last(), QString("1"));
    QVERIFY2(prepareMavenInvocation(s, MavenBuild::Default, invocation, error), qPrintable(error));
    QCOMPARE(invocation.command.arguments.last(), QString("4"));
    QVERIFY(invocation.command.arguments.contains("package"));
    auto installing = s;
    installing.maven.insert("installLocally", true);
    QVERIFY2(prepareMavenInvocation(installing, MavenBuild::Default, invocation, error), qPrintable(error));
    QVERIFY(invocation.command.arguments.contains("install"));
    QVERIFY(!invocation.command.arguments.contains("package"));
    QVERIFY(invocation.command.arguments.contains("-DskipTests=false"));
    QVERIFY2(prepareMavenInvocation(s, MavenBuild::Full, invocation, error), qPrintable(error));
    QVERIFY(invocation.command.arguments.contains("clean"));
    {
        auto fallback = s;
        fallback.maven.insert("executable", "mvnd");
        const auto previousPath = qgetenv("PATH");
        qputenv("PATH", temp.path().toUtf8());
        const auto restorePath = qScopeGuard([&] { qputenv("PATH", previousPath); });
        QVERIFY2(prepareMavenInvocation(fallback, MavenBuild::Incremental, invocation, error), qPrintable(error));
        QCOMPARE(QDir::fromNativeSeparators(invocation.command.program), mvn);
        QVERIFY(!invocation.notice.isEmpty());
        QVERIFY(invocation.daemonLauncher.isEmpty());
    }
    {
        const auto mvnd = temp.filePath("mvnd.exe");
        QVERIFY(QFile::copy(fixture(), mvnd));
        auto daemon = s;
        daemon.maven.insert("executable", mvnd);
        daemon.build.arguments << "-Dmvnd.daemonStorage=shared" << "-D" << "mvnd.registry=shared"
                               << "--define=mvnd.daemonStorage=shared" << "--define" << "mvnd.registry=shared"
                               << "-Dmvnd.daemonStorageHint=kept";
        QVERIFY2(prepareMavenInvocation(daemon, MavenBuild::Incremental, invocation, error), qPrintable(error));
        QCOMPARE(QDir::fromNativeSeparators(invocation.daemonLauncher), mvnd);
        const auto privateDirectory = temp.filePath("private registry");
        QVERIFY2(isolateMavenDaemon(invocation, privateDirectory, error), qPrintable(error));
        QCOMPARE(invocation.command.arguments.first(), "-Dmvnd.daemonStorage=" + privateDirectory);
        QVERIFY(invocation.command.arguments.contains("-Dmvnd.daemonStorageHint=kept"));
        QVERIFY(!invocation.command.arguments.join(' ').contains("=shared"));
        QVERIFY(invocation.command.arguments.contains("-DskipTests=false"));
    }

    Store store(temp.filePath("app"));
    QVERIFY2(store.save({s.project}, {s}, error), qPrintable(error));
    Store reloaded(temp.filePath("app"));
    QVERIFY2(reloaded.load(error, false), qPrintable(error));
    QCOMPARE(reloaded.services.first().maven, s.maven);
    const auto backup = temp.filePath("maven-backup.json");
    QVERIFY2(reloaded.writeBackup(backup, error), qPrintable(error));
    Store receiver(temp.filePath("receiver"));
    Store candidate(temp.filePath("receiver"));
    QString preview;
    QVERIFY2(receiver.planTransfer(backup, true, candidate, preview, error), qPrintable(error));
    QCOMPARE(candidate.services.first().maven, s.maven);
    const auto invalid = temp.filePath("bad.json");
    QByteArray bundle;
    QVERIFY(readBytes(backup, bundle, error));
    QVERIFY(bundle.contains("\"enabled\":true"));
    bundle.replace("\"enabled\":true", "\"enabled\":\"true\"");
    QVERIFY(writeBytes(invalid, bundle, error));
    QVERIFY(!receiver.planTransfer(invalid, true, candidate, preview, error));

    Runtime runtime;
    runtime.setHistoryPath(temp.filePath("history.json"));
    runtime.setServices({s});
    QSignalSpy done(&runtime, &Runtime::operationFinished);
    runtime.requestMavenBuild(s, MavenBuild::Incremental);
    QTRY_COMPARE(runtime.status(s).buildState, BuildState::Building);
    QVERIFY(!MavenLock::acquire(root, error));
    auto distinct = MavenLock::acquire(temp.filePath("separate"), error);
    QVERIFY2(distinct, qPrintable(error));
    runtime.cancelMavenBuild(s);
    QTRY_COMPARE(done.size(), 1);
    QVERIFY(!done.first().at(1).toBool());
    auto acquired = MavenLock::acquire(root, error);
    QVERIFY2(acquired, qPrintable(error));
    acquired.reset();
    QVERIFY(writeBytes(gate, "", error));
    runtime.requestMavenBuild(s, MavenBuild::Full);
    QTRY_COMPARE(done.size(), 2);
    QVERIFY(done.last().at(1).toBool());
    QByteArray arguments;
    QVERIFY(readBytes(commandRecord, arguments, error));
    QVERIFY(arguments.contains("clean\npackage"));
}

void CoreTests::realMavenAndJar()
{
    const auto mvn = qEnvironmentVariable("PMC_TEST_REAL_MVN");
    const auto java = qEnvironmentVariable("PMC_TEST_REAL_JAVA");
    const auto testJar = qEnvironmentVariable("PMC_TEST_REAL_JAR");
    if (mvn.isEmpty() || java.isEmpty() || testJar.isEmpty())
        QSKIP("Use tests/verify-maven-runtime.ps1 to supply the isolated real Maven and Java fixture.");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto oldLockDir = qgetenv("PM_MAVEN_LOCK_DIRECTORY");
    qputenv("PM_MAVEN_LOCK_DIRECTORY", temp.filePath("locks").toUtf8());
    const auto restoreEnv = qScopeGuard([&] {
        if (oldLockDir.isNull())
            qunsetenv("PM_MAVEN_LOCK_DIRECTORY");
        else
            qputenv("PM_MAVEN_LOCK_DIRECTORY", oldLockDir);
    });
    auto s = example(temp.path());
    s.type = "Java";
    s.port = freePort();
    QVERIFY(s.port);
    const auto jar = temp.filePath("service.jar");
    const auto settings = temp.filePath("settings.xml");
    const auto globalSettings = temp.filePath("global-settings.xml");
    QString error;
    for (const auto &file : {settings, globalSettings})
        QVERIFY(writeBytes(file, "<settings><offline>true</offline></settings>", error));
    QVERIFY(QDir(temp.path()).mkpath("module"));
    QVERIFY(writeBytes(temp.filePath("pom.xml"),
        "<project><modelVersion>4.0.0</modelVersion><groupId>fixture</groupId><artifactId>parent</artifactId>"
        "<version>1</version><packaging>pom</packaging><modules><module>module</module></modules>"
        "<profiles><profile><id>fixture</id></profile></profiles></project>", error));
    QVERIFY(writeBytes(temp.filePath("module/pom.xml"),
        "<project><modelVersion>4.0.0</modelVersion><groupId>fixture</groupId><artifactId>module</artifactId>"
        "<version>1</version><packaging>pom</packaging></project>", error));
    s.maven = {{"enabled", true}, {"root", temp.path()}, {"executable", mvn},
               {"repository", temp.filePath("repo")}, {"settings", settings}, {"jar", jar}, {"recordDuration", true}};
    s.build = {mvn, {"-o", "-gs", globalSettings, "-Pfixture", "-pl", "module", "-am"},
               {{"JAVA_HOME", QFileInfo(QFileInfo(java).absolutePath()).absolutePath()}, {"MAVEN_SKIP_RC", "true"}, {"MAVEN_ARGS", ""}}};
    s.start = {java, {"-jar", jar, QString::number(s.port)}};
    Runtime runtime;
    runtime.setHistoryPath(temp.filePath("history.json"));
    runtime.setServices({s});
    QTimer sample;
    sample.setInterval(50);
    connect(&sample, &QTimer::timeout, &runtime, &Runtime::sample);
    sample.start();
    QSignalSpy finished(&runtime, &Runtime::operationFinished);
    runtime.requestMavenBuild(s, MavenBuild::Incremental);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 15000);
    QVERIFY2(finished.last().at(1).toBool(), qPrintable(runtime.status(s).buildError));
    qInfo() << "Real offline Maven executed profile and selected module reactor package";
    const auto wrapper = temp.filePath("mvnw.cmd");
    const auto wrapperCode = "@echo off\r\ncall \"" + QDir::toNativeSeparators(mvn).toUtf8() + "\" %*\r\nexit /b %errorlevel%\r\n";
    QVERIFY(writeBytes(wrapper, wrapperCode, error));
    s.maven.insert("executable", "auto");
    runtime.setServices({s});
    runtime.requestMavenBuild(s, MavenBuild::Incremental);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 2, 15000);
    QVERIFY2(finished.last().at(1).toBool(), qPrintable(runtime.status(s).buildError));
    finished.removeLast();
    qInfo() << "Synthetic project Wrapper was selected ahead of the configured Maven, then executed real offline Maven";

    QVERIFY2(executableJar(testJar, error), qPrintable(error));
    QVERIFY(QFile::copy(testJar, jar));
    auto cleanup = qScopeGuard([&] {
        runtime.request(s, Action::Stop);
        if (!QTest::qWaitFor([&] { return !runtime.status(s).active; }, 5000))
            qWarning() << "Could not stop dedicated Java fixture";
    });
    runtime.requestMavenJar(s, false);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 2, 10000);
    QVERIFY2(finished.last().at(1).toBool(), qPrintable(runtime.status(s).error));
    const auto first = runtime.status(s).pid;
    QVERIFY(first);

    const auto simulatedMaven = temp.filePath("mvn.exe");
    QVERIFY(QFile::copy(fixture(), simulatedMaven));
    const auto gate = temp.filePath("gate");
    const auto recorded = temp.filePath("fake-build-args");
    QVERIFY(writeBytes(gate, "", error));
    s.maven.insert("executable", simulatedMaven);
    s.build = {simulatedMaven, {}, {{"PMC_TEST_MAVEN_GATE", gate}, {"PMC_TEST_MAVEN_ARGS", recorded},
               {"PMC_TEST_MAVEN_EXIT", "7"}, {"PMC_TEST_MAVEN_ARTIFACT_SOURCE", testJar}, {"PMC_TEST_MAVEN_ARTIFACT_DESTINATION", jar}}};
    runtime.setServices({s});
    runtime.requestMavenJar(s, true);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 3, 10000);
    QVERIFY(finished.last().at(1).toBool());
    QVERIFY(runtime.status(s).pid != first);
    QVERIFY(!QFileInfo::exists(recorded));
    const auto beforeFailure = runtime.status(s).pid;
    runtime.requestMavenJar(s, true, MavenBuild::Full);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 4, 10000);
    QVERIFY(!finished.last().at(1).toBool());
    QCOMPARE(runtime.status(s).pid, beforeFailure);
    s.build.environment.insert("PMC_TEST_MAVEN_EXIT", "0");
    runtime.setServices({s});
    runtime.requestMavenJar(s, true, MavenBuild::Full);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 5, 10000);
    QVERIFY2(finished.last().at(1).toBool(), qPrintable(runtime.status(s).error + runtime.status(s).buildError));
    QVERIFY(runtime.status(s).pid != beforeFailure);
    qInfo() << "Real Java loopback readiness, zero-build quick restart, simulated Maven failure preservation and successful JAR switch";
    const auto failingJar = qEnvironmentVariable("PMC_TEST_FAILING_JAR");
    QVERIFY(!failingJar.isEmpty());
    s.build.environment.insert("PMC_TEST_MAVEN_ARTIFACT_SOURCE", failingJar);
    runtime.setServices({s});
    runtime.requestMavenJar(s, true, MavenBuild::Full);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 7, 15000);
    QVERIFY(!finished.at(5).at(1).toBool());
    QVERIFY(finished.at(6).at(1).toBool());
    QVERIFY(runtime.status(s).active);
    qInfo() << "A real Java process exited before readiness and the previous JAR recovered";
}

void CoreTests::mavenDevelopmentLifecycle()
{
    const auto repository = qEnvironmentVariable("PMC_TEST_DEVELOPMENT_REPOSITORY");
    if (repository.isEmpty())
        QSKIP("Supply the local offline Maven fixtures to run the development lifecycle.");
    const auto maven = qEnvironmentVariable("PMC_TEST_REAL_MVN");
    const auto java = qEnvironmentVariable("PMC_TEST_REAL_JAVA");
    QVERIFY(QFileInfo(maven).isFile() && QFileInfo(java).isFile() && QFileInfo(repository).isDir());
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto locks = qgetenv("PM_MAVEN_LOCK_DIRECTORY");
    qputenv("PM_MAVEN_LOCK_DIRECTORY", temp.filePath("locks").toUtf8());
    const auto restoreLocks = qScopeGuard([&] {
        if (locks.isNull())
            qunsetenv("PM_MAVEN_LOCK_DIRECTORY");
        else
            qputenv("PM_MAVEN_LOCK_DIRECTORY", locks);
    });
    auto service = example(temp.path());
    service.type = "Java";
    service.port = freePort();
    QVERIFY(service.port);
    service.start = {java, {"-version"}};
    const auto recipePath = temp.filePath("recipe.json");
    const QJsonObject recipe = {{"version", 1}, {"maven", maven}, {"repository", repository},
        {"module", "."}, {"profiles", ""}, {"properties", QJsonArray{}}, {"mainClass", "example.App"},
        {"jvmArguments", QJsonArray{}}, {"arguments", QJsonArray{QString::number(service.port)}}};
    service.maven = {{"root", temp.path()}, {"developmentEnabled", true}, {"developmentRecipe", recipePath}};
    const auto sources = temp.filePath("src/main/java/example");
    QVERIFY(QDir().mkpath(sources));
    QString error;
    QVERIFY(writeBytes(recipePath, QJsonDocument(recipe).toJson(), error));
    QVERIFY(writeBytes(temp.filePath("pom.xml"), R"(
<project><modelVersion>4.0.0</modelVersion><groupId>example</groupId><artifactId>pmc-lifecycle</artifactId><version>1</version>
<properties><maven.compiler.release>17</maven.compiler.release><project.build.sourceEncoding>UTF-8</project.build.sourceEncoding></properties>
<build><plugins><plugin><groupId>org.apache.maven.plugins</groupId><artifactId>maven-compiler-plugin</artifactId><version>3.14.1</version></plugin></plugins></build>
</project>)", error));
    const auto sourcePath = QDir(sources).filePath("App.java");
    const QByteArray good = R"(
package example;
import java.net.InetAddress;
import java.net.ServerSocket;
public final class App {
    public static void main(String[] args) throws Exception {
        try (var listener = new ServerSocket(Integer.parseInt(args[0]), 16, InetAddress.getByName("127.0.0.1"))) {
            while (true) {
                try (var client = listener.accept()) { client.getOutputStream().write(79); }
            }
        }
    }
})";
    QVERIFY(writeBytes(sourcePath, good, error));
    Runtime runtime;
    runtime.setHistoryPath(temp.filePath("history.json"));
    runtime.setServices({service});
    QTimer timer;
    timer.setInterval(50);
    connect(&timer, &QTimer::timeout, &runtime, &Runtime::sample);
    timer.start();
    const auto stop = qScopeGuard([&] {
        runtime.request(service, Action::Stop);
        QTest::qWaitFor([&] { return !runtime.status(service).active; }, 7000);
    });
    QSignalSpy finished(&runtime, &Runtime::operationFinished);
    QElapsedTimer elapsed;
    elapsed.start();
    runtime.request(service, Action::Build);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 90000);
    QVERIFY2(finished.last().at(1).toBool(), qPrintable(runtime.status(service).buildError));
    qInfo() << "Cold build ms" << elapsed.restart();
    QVERIFY(!runtime.status(service).active);
    runtime.request(service, Action::Start);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 2, 30000);
    QVERIFY2(finished.last().at(1).toBool(), qPrintable(runtime.status(service).error));
    qInfo() << "Warm start to listener ms" << elapsed.restart();
    const auto previous = runtime.status(service).pid;
    QVERIFY(previous);
    runtime.request(service, Action::Restart);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 3, 30000);
    QVERIFY2(finished.last().at(1).toBool(), qPrintable(runtime.status(service).error));
    qInfo() << "Warm restart to listener ms" << elapsed.restart();
    const auto beforeFailure = runtime.status(service).pid;
    QVERIFY(beforeFailure && beforeFailure != previous);
    QVERIFY(writeBytes(sourcePath, "broken source", error));
    runtime.request(service, Action::Restart);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 4, 45000);
    QVERIFY(!finished.last().at(1).toBool());
    QCOMPARE(runtime.status(service).pid, beforeFailure);
    QVERIFY(writeBytes(sourcePath, "package example; public class App { public static void main(String[] args) { System.exit(42); } }", error));
    runtime.request(service, Action::Restart);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 6, 45000);
    QVERIFY(!finished.at(4).at(1).toBool());
    QVERIFY(finished.at(5).at(1).toBool());
    QVERIFY(runtime.status(service).active);
    qInfo() << "Compile failure preserved the live process; failed readiness relaunched the last working classes";
}

void CoreTests::realMavenBenchmark()
{
    const auto root = qEnvironmentVariable("PMC_TEST_BENCHMARK_ROOT");
    if (root.isEmpty())
        QSKIP("A private copy of the isolated Maven benchmark project and repository is required.");
    const auto mvn = qEnvironmentVariable("PMC_TEST_REAL_MVN");
    const auto java = qEnvironmentVariable("PMC_TEST_REAL_JAVA");
    QVERIFY(localPath(root) && localPath(mvn) && localPath(java));
    QDir project(root);
    const auto oldLockDir = qgetenv("PM_MAVEN_LOCK_DIRECTORY");
    qputenv("PM_MAVEN_LOCK_DIRECTORY", project.filePath("locks").toUtf8());
    const auto restoreEnv = qScopeGuard([&] {
        if (oldLockDir.isNull())
            qunsetenv("PM_MAVEN_LOCK_DIRECTORY");
        else
            qputenv("PM_MAVEN_LOCK_DIRECTORY", oldLockDir);
    });
    auto s = example(root);
    s.type = "Java";
    s.port = freePort();
    const auto artifact = project.filePath("target/pm-fixture-1.0.jar");
    const auto settings = project.filePath("settings.xml");
    const auto repository = project.filePath("repository");
    const auto globalSettings = project.filePath("global-settings.xml");
    QString error;
    QVERIFY(writeBytes(globalSettings, "<settings><offline>true</offline></settings>", error));
    s.maven = {{"enabled", true}, {"root", root}, {"executable", mvn}, {"repository", repository},
               {"settings", settings}, {"jar", artifact}, {"recordDuration", true}};
    s.build = {mvn, {"-o", "-gs", globalSettings, "-Pisolated", "-DskipTests"},
               {{"JAVA_HOME", QFileInfo(QFileInfo(java).absolutePath()).absolutePath()}, {"MAVEN_SKIP_RC", "true"}, {"MAVEN_ARGS", ""}}};
    s.start = {java, {"-jar", artifact, QString::number(s.port)}};
    Runtime runtime;
    runtime.setHistoryPath(project.filePath("history.json"));
    runtime.setServices({s});
    QTimer sample;
    sample.setInterval(50);
    connect(&sample, &QTimer::timeout, &runtime, &Runtime::sample);
    sample.start();
    auto cleanup = qScopeGuard([&] {
        runtime.request(s, Action::Stop);
        if (!QTest::qWaitFor([&] { return !runtime.status(s).active; }, 5000))
            qWarning() << "Dedicated benchmark service did not exit";
    });
    QSignalSpy finished(&runtime, &Runtime::operationFinished);
    const auto measure = [&](const char *mode, int run, const std::function<void()> &request) {
        finished.clear();
        QElapsedTimer watch;
        watch.start();
        request();
        if (!QTest::qWaitFor([&]{ return !finished.isEmpty(); }, 30000) || !finished.first().at(1).toBool()) {
            qWarning().noquote() << mode << runtime.status(s).buildError << runtime.status(s).error;
            return false;
        }
        qInfo().noquote() << QStringLiteral("BENCH,%1,%2,%3").arg(QString::fromLatin1(mode)).arg(run).arg(watch.elapsed());
        return true;
    };
    const auto stop = [&] { runtime.request(s, Action::Stop); };
    const auto full = [&] { runtime.requestMavenBuild(s, MavenBuild::Full); };
    const auto incremental = [&] { runtime.requestMavenBuild(s, MavenBuild::Incremental); };
    const auto quick = [&] { runtime.requestMavenJar(s, true); };
    QVERIFY(measure("warmup_full", 0, full));
    QVERIFY(measure("warmup_jar", 0, quick));
    for (int iteration = 1; iteration <= 5; ++iteration) {
        QVERIFY(measure("quick_restart", iteration, quick));
        QVERIFY(measure("stop_before_baseline", iteration, stop));
        QVERIFY(measure("baseline_full", iteration, full));
        QVERIFY(measure("baseline_start", iteration, quick));
        QVERIFY(measure("optimized_full", iteration, [&] {
            runtime.requestMavenJar(s, true, MavenBuild::Full);
        }));
        s.maven.insert("parallelEnabled", true);
        s.maven.insert("threads", 2);
        runtime.setServices({s});
        QVERIFY(measure("full_two_threads", iteration, full));
        s.maven.insert("parallelEnabled", false);
        runtime.setServices({s});
        QVERIFY(measure("incremental_no_change", iteration, incremental));
        QFile source(project.filePath("src/main/java/demo/App.java"));
        QVERIFY(source.open(QIODevice::WriteOnly | QIODevice::Append));
        QCOMPARE(source.write("\n"), 1);
        source.close();
        QVERIFY(measure("incremental_changed", iteration, incremental));
        QVERIFY(source.open(QIODevice::WriteOnly | QIODevice::Append));
        QCOMPARE(source.write("\n"), 1);
        source.close();
        QVERIFY(measure("incremental_build_start", iteration, [&] {
            runtime.requestMavenJar(s, true, MavenBuild::Incremental);
        }));
        QVERIFY(measure("incremental_build_start_no_change", iteration, [&] {
            runtime.requestMavenJar(s, true, MavenBuild::Incremental);
        }));
    }
}

void CoreTests::catalogTransfer()
{
    QTemporaryDir test;
    QVERIFY(test.isValid());
    const auto data = test.filePath("data");
    Store source(data);
    QString problem;
    Service kept = example(test.path());
    kept.id = "kept";
    kept.project = "Keep";
    Service draft = kept;
    draft.id = "draft";
    const auto live = test.filePath("sentinel");
    draft.project = "Draft";
    QVERIFY2(source.save({"Keep", "Draft"}, {kept, draft}, problem), qPrintable(problem));
    QVERIFY2(source.archiveProject("Draft", problem), qPrintable(problem));
    const auto path = test.filePath("input.json");
    Store candidate(data);
    QString preview, backup;
    const auto config = QJsonObject{{"version", 1}, {"project", "Demo"}, {"services", QJsonArray{
        QJsonObject{{"id", "new"}, {"name", "Synthetic Demo"}, {"type", "Native"}, {"layer", 1}, {"port", 0},
            {"directory", test.path()}, {"start", QJsonObject{{"program", fixture()},
            {"arguments", QJsonArray{"record", live, "SECRET_TEST_ARGUMENT"}},
            {"environment", QJsonObject{{"TOKEN", "SECRET_TEST_VALUE"}}}}},
            {"build", QJsonObject{{"program", ""}, {"arguments", QJsonArray{}}, {"environment", QJsonObject{}}}}}}}};
    const auto shared = QJsonObject{{"version", 1}, {"project", sharedServicesProject}, {"services", QJsonArray{
        QJsonObject{{"id", "shared"}, {"name", "Dependency"}, {"type", "Native"}, {"layer", 0}, {"port", 38190}, {"observe", true}}}}};
    const auto envelope = [&](const QJsonObject &project, const QString &slug = "demo") {
        return QJsonObject{{"format", "pm-config-backup"}, {"version", 1},
            {"projects", QJsonArray{QJsonObject{{"slug", slug}, {"config", project}}}}, {"shared", shared}};
    };
    const auto write = [&](const QJsonObject &object) { return writeBytes(path, QJsonDocument(object).toJson(), problem); };
    QVERIFY(write(envelope(config, "../escape")));
    QVERIFY(!source.planTransfer(path, false, candidate, preview, problem));
    QVERIFY(writeBytes(path, R"({"version":1,"\u0076ersion":1,"project":"Demo","services":[]})", problem));
    QVERIFY(!source.planTransfer(path, false, candidate, preview, problem));
    auto duplicate = config;
    auto services = config.value("services").toArray();
    auto service = services[0].toObject();
    service.insert("id", "kept");
    duplicate.insert("services", QJsonArray{service});
    QVERIFY(write(envelope(duplicate)));
    QVERIFY(!source.planTransfer(path, false, candidate, preview, problem));
    auto badVersion = config;
    badVersion.insert("version", 2);
    QVERIFY(write(badVersion));
    QVERIFY(!source.planTransfer(path, false, candidate, preview, problem));
    QVERIFY(write(envelope(config)));
    QVERIFY2(source.planTransfer(path, false, candidate, preview, problem), qPrintable(problem));
    QVERIFY(preview.contains("Synthetic Demo"));
    QVERIFY(!preview.contains("SECRET_TEST"));
    QVERIFY(!QFileInfo::exists(live));
    Store before(data);
    QVERIFY(before.load(problem, false));
    QVERIFY(before.sameCatalog(source));
    QVERIFY2(source.commitTransfer(candidate, false, backup, problem), qPrintable(problem));
    QVERIFY(QFileInfo::exists(backup));
    Store imported(data);
    QVERIFY2(imported.load(problem, false), qPrintable(problem));
    QCOMPARE(imported.projects, (QStringList{"Keep", "Demo", sharedServicesProject}));
    QCOMPARE(imported.trash().size(), 1);
    QVERIFY(!QFileInfo::exists(live));
    const auto exported = test.filePath("exported.json");
    QVERIFY2(imported.writeBackup(exported, problem), qPrintable(problem));
    QByteArray bytes;
    QVERIFY(readBytes(exported, bytes, problem));
    const auto document = QJsonDocument::fromJson(bytes).object();
    QCOMPARE(document.value("shared").toObject(), shared);
    QCOMPARE(document.value("projects").toArray()[1].toObject().value("config").toObject(), config);
    QVERIFY(!document.contains("trash"));
    Store restored(data);
    QVERIFY2(imported.planTransfer(backup, true, restored, preview, problem), qPrintable(problem));
    QVERIFY(preview.contains(QStringLiteral("移除 · Demo")));
    QVERIFY2(imported.commitTransfer(restored, true, backup, problem), qPrintable(problem));
    Store final(data);
    QVERIFY2(final.load(problem, false), qPrintable(problem));
    QCOMPARE(final.projects, QStringList{"Keep"});
    QCOMPARE(final.trash().size(), 1);
    QCOMPARE(final.services, QList{kept});
}

void CoreTests::interruptedCatalogTransfer()
{
    QTemporaryDir test;
    QVERIFY(test.isValid());
    const auto data = test.filePath("data");
    Store source(data);
    QString problem;
    QVERIFY2(source.save({"Z-Locked"}, {}, problem), qPrintable(problem));
    const auto originalPath = source.projectConfigPath("Z-Locked");
    const auto incoming = test.filePath("incoming.json");
    const auto z = QJsonObject{{"version", 1}, {"project", "Z-Locked"}, {"services", QJsonArray{}}, {"mysqlMode", "docker"}};
    const auto a = QJsonObject{{"version", 1}, {"project", "A-New"}, {"services", QJsonArray{}}};
    QVERIFY(writeBytes(incoming, QJsonDocument(QJsonObject{{"format", "pm-config-backup"}, {"version", 1},
        {"projects", QJsonArray{QJsonObject{{"slug", "a-new"}, {"config", a}},
                               QJsonObject{{"slug", "z-locked"}, {"config", z}}}}, {"shared", QJsonValue::Null}}).toJson(), problem));
    Store candidate(data);
    QString preview, backup;
    QVERIFY2(source.planTransfer(incoming, false, candidate, preview, problem), qPrintable(problem));
    {
        const auto native = QDir::toNativeSeparators(originalPath);
        const auto handle = CreateFileW(reinterpret_cast<LPCWSTR>(native.utf16()), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        QVERIFY(handle != INVALID_HANDLE_VALUE);
        const auto close = qScopeGuard([&] { CloseHandle(handle); });
        QVERIFY(!source.commitTransfer(candidate, false, backup, problem));
    }
    Store reloaded(data);
    QVERIFY2(reloaded.load(problem, false), qPrintable(problem));
    QVERIFY(reloaded.sameCatalog(source));
    QVERIFY(!QFileInfo::exists(candidate.projectConfigPath("A-New")));

    QByteArray old;
    QVERIFY(readBytes(originalPath, old, problem));
    const auto newBytes = QJsonDocument(z).toJson();
    const auto newDigest = QString::fromLatin1(QCryptographicHash::hash(newBytes, QCryptographicHash::Sha256).toHex());
    const auto journal = QJsonObject{{"version", 2}, {"changes", QJsonObject{
        {"projects/z-locked/config.json", QJsonObject{
            {"original", QString::fromLatin1(old.toBase64())}, {"replacement", newDigest}}}}}};
    QVERIFY(writeBytes(QDir(source.configDirectory()).filePath("pending.json"), QJsonDocument(journal).toJson(), problem));
    QVERIFY(writeBytes(originalPath, newBytes, problem));
    QVERIFY(!reloaded.load(problem, false));
    QVERIFY2(reloaded.load(problem, true), qPrintable(problem));
    QVERIFY(reloaded.sameCatalog(source));
}

void CoreTests::exportSyntheticCatalog()
{
    const auto output = qEnvironmentVariable("PMC_CONFIG_TRANSFER_EVIDENCE");
    if (output.isEmpty())
        QSKIP("Set PMC_CONFIG_TRANSFER_EVIDENCE to write a synthetic cross-version backup.");
    const auto samples = QDir(qEnvironmentVariable("PMC_CONFIG_TRANSFER_FIXTURES"));
    QTemporaryDir test;
    QVERIFY(test.isValid());
    Store source(test.filePath("data"));
    QString problem, preview, backup;
    QVERIFY2(source.save({}, {}, problem), qPrintable(problem));
    for (const auto &file : {"demo.config.json", "shared.config.json"}) {
        Store next(source.directory());
        QVERIFY2(source.planTransfer(samples.filePath(file), false, next, preview, problem), qPrintable(problem));
        QVERIFY2(source.commitTransfer(next, false, backup, problem), qPrintable(problem));
        source = next;
    }
    QCOMPARE(source.projects, (QStringList{"Demo Services", sharedServicesProject}));
    QVERIFY2(source.writeBackup(QDir(output).filePath("pmc-exported-backup.json"), problem), qPrintable(problem));
    Store target(test.filePath("restore"));
    Store restored(target.directory());
    QVERIFY2(target.planTransfer(QDir(output).filePath("pmc-exported-backup.json"), true, restored, preview, problem), qPrintable(problem));
    QVERIFY2(target.commitTransfer(restored, true, backup, problem), qPrintable(problem));
    QVERIFY2(target.load(problem, false), qPrintable(problem));
    QCOMPARE(target.services, source.services);
}

void CoreTests::persistence()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    auto s = example(temp.path());
    s.layer = 2;
    s.start.arguments = {"serve", "0", QStringLiteral("空 格"), ""};
    s.configFile = temp.filePath("fixture.env");
    s.logFile = temp.filePath("fixture.log");
    s.repository = temp.filePath("repo");
    QVERIFY2(validate(s).isEmpty(), qPrintable(validate(s)));
    QString error;
    Store store(temp.path());
    QVERIFY2(store.save({s.project, "secondary"}, {s}, error), qPrintable(error));
    Store restored(temp.path());
    QVERIFY2(restored.load(error), qPrintable(error));
    QCOMPARE(restored.projects, QStringList({s.project, "secondary"}));
    QCOMPARE(restored.services, QList<Service>{s});
    QVERIFY(writeBytes(temp.filePath("config/projects/fixture-project/config.json"), "broken", error));
    QVERIFY(!restored.load(error));
    QCOMPARE(restored.services, QList<Service>{s});
}

void CoreTests::projectConfigMigration()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const QJsonObject service{{"id", "demo-web"}, {"project", "Demo"}, {"name", "Web"}, {"type", "Native"},
                              {"layer", 2}, {"port", 18080}, {"observe", true}};
    const auto legacy = QJsonDocument(QJsonObject{{"version", 1},
        {"projects", QJsonArray{"Demo", sharedServicesProject}},
        {"services", QJsonArray{service}},
        {"mysqlModes", QJsonObject{{"Demo", "docker"}}}}).toJson();
    QString error;
    QVERIFY(writeBytes(temp.filePath("projects.json"), legacy, error));
    const auto nginxExe = temp.filePath("nginx.exe");
    const auto nginxConf = temp.filePath("nginx.conf");
    {
        QSettings nginx(temp.filePath("nginx.ini"), QSettings::IniFormat);
        nginx.setValue("executable", nginxExe);
        nginx.setValue("config", nginxConf);
    }
    Store store(temp.path());
    QVERIFY2(store.load(error, false), qPrintable(error));
    QVERIFY(!QFileInfo::exists(temp.filePath("config")));
    QVERIFY2(store.load(error), qPrintable(error));
    QCOMPARE(store.projects, QStringList({"Demo", sharedServicesProject}));
    QCOMPARE(store.mysqlMode("Demo"), QString("docker"));
    QCOMPARE(store.nginxExecutable(), nginxExe);
    QCOMPARE(store.nginxConfig(), nginxConf);
    QByteArray raw;
    QVERIFY(readBytes(temp.filePath("projects.json"), raw, error));
    QCOMPARE(raw, legacy);
    QVERIFY(readBytes(temp.filePath("config/projects/demo/config.json"), raw, error));
    QCOMPARE(QJsonDocument::fromJson(raw).object().value("services").toArray().size(), 1);
    QVERIFY(readBytes(temp.filePath("config/shared/config.json"), raw, error));
    QCOMPARE(QJsonDocument::fromJson(raw).object().value("nginx").toObject().value("config").toString(), nginxConf);

    QVERIFY(QDir(temp.path()).mkpath("config/projects/generated"));
    const auto generated = temp.filePath("config/projects/generated/config.json");
    QVERIFY(writeBytes(generated, R"({"version":1,"project":"Generated","services":[]})", error));
    QVERIFY(!store.save(store.projects, store.services, error));
    Store reloaded(temp.path());
    QVERIFY2(reloaded.load(error), qPrintable(error));
    QCOMPARE(reloaded.projects, QStringList({"Demo", sharedServicesProject, "Generated"}));
    QVERIFY2(reloaded.archiveProject(sharedServicesProject, error), qPrintable(error));
    QVERIFY(reloaded.nginxConfig().isEmpty());
    QVERIFY(!QFileInfo::exists(temp.filePath("config/shared/config.json")));
    QString restoredProject;
    QVERIFY2(reloaded.restore(reloaded.trash().first().id, restoredProject, error), qPrintable(error));
    QCOMPARE(restoredProject, sharedServicesProject);
    QCOMPARE(reloaded.nginxConfig(), nginxConf);

    QVERIFY(writeBytes(generated, QJsonDocument(QJsonObject{{"version", 1}, {"project", "Generated"},
        {"services", QJsonArray{QJsonObject{{"id","demo-web"}, {"name","Another Web"}, {"type","Native"},
                                            {"layer",2}, {"port",18081}, {"observe",true}}}}}).toJson(), error));
    QVERIFY(!reloaded.load(error));
    QVERIFY(error.contains("demo-web"));
}

void CoreTests::trashRecovery()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    auto s = example(temp.path());
    auto other = s;
    other.id = "other";
    other.name = "second";
    QString error, project;
    Store store(temp.path());
    QVERIFY(store.save({s.project}, {s, other}, error));
    QVERIFY(store.archiveService(other.id, error));
    QVERIFY(store.archiveProject(s.project, error));
    QVERIFY(store.projects.isEmpty());
    QVERIFY(store.services.isEmpty());
    Store reload(temp.path());
    QVERIFY2(reload.load(error), qPrintable(error));
    QCOMPARE(reload.trash().size(), 2);
    const auto serviceId = reload.trash().first().id;
    const auto projectId = reload.trash().last().id;
    QVERIFY(!reload.restore(serviceId, project, error));
    QVERIFY(reload.restore(projectId, project, error));
    QCOMPARE(project, s.project);
    QVERIFY(reload.restore(serviceId, project, error));
    QCOMPARE(reload.services, (QList<Service>{s, other}));
    QVERIFY(reload.trash().isEmpty());
}

void CoreTests::managedLifecyclePolling()
{
    QTemporaryDir data;
    QVERIFY(data.isValid());
    auto service = example(data.path());
    service.port = freePort();
    QVERIFY(service.port > 0);
    service.start.arguments = {"serve", QString::number(service.port)};
    Runtime runtime;
    runtime.setHistoryPath(data.filePath("service-history.json"));
    runtime.setServices({service});
    QSignalSpy finished(&runtime, &Runtime::operationFinished);
    const auto cleanup = qScopeGuard([&] {
        if (runtime.status(service).active) {
            runtime.request(service, Action::Stop);
            QElapsedTimer wait;
            wait.start();
            while (runtime.status(service).active && wait.elapsed() < 5000)
                QTest::qWait(50);
        }
    });
    runtime.request(service, Action::Start);
    QVERIFY(runtime.status(service).starting);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 3000);
    QVERIFY(finished.takeFirst().at(1).toBool());
    const auto oldPid = runtime.status(service).pid;
    QVERIFY(oldPid && runtime.status(service).listeners.contains(oldPid));
    runtime.request(service, Action::Restart);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 3000);
    QVERIFY(finished.takeFirst().at(1).toBool());
    const auto newPid = runtime.status(service).pid;
    QVERIFY(newPid && newPid != oldPid && runtime.status(service).listeners.contains(newPid));
    QCOMPARE(filterLogs(runtime.logs(), service.id, "INFO", QStringLiteral("等待旧进程退出")).size(), 1);
    QCOMPARE(filterLogs(runtime.logs(), service.id, "INFO", QStringLiteral("确认本机 TCP 监听")).size(), 2);
    runtime.request(service, Action::Stop);
    QTRY_COMPARE_WITH_TIMEOUT(finished.size(), 1, 3000);
    QVERIFY(finished.takeFirst().at(1).toBool());
    QVERIFY(!runtime.status(service).active);
}

void CoreTests::managedHttpReadiness()
{
    QTemporaryDir data;
    QVERIFY(data.isValid());
    auto service = example(data.path());
    service.port = freePort();
    QVERIFY(service.port > 0);
    service.readinessPath = "/ready";
    const auto gate = data.filePath("ready");
    service.start.arguments = {"serve-http", QString::number(service.port), gate};
    QVERIFY(validate(service).isEmpty());
    auto invalid = service;
    invalid.readinessPath = "//example.invalid/ready";
    QVERIFY(!validate(invalid).isEmpty());
    invalid = service;
    invalid.restart = service.start;
    QVERIFY(!validate(invalid).isEmpty());
    QString error;
    Store store(data.path());
    QVERIFY2(store.save({service.project}, {service}, error), qPrintable(error));
    Store persisted(data.path());
    QVERIFY2(persisted.load(error), qPrintable(error));
    QCOMPARE(persisted.services, QList{service});

    Runtime runtime;
    runtime.setHistoryPath(data.filePath("service-history.json"));
    runtime.setServices({service});
    QSignalSpy done(&runtime, &Runtime::operationFinished);
    const auto cleanup = qScopeGuard([&] {
        if (runtime.status(service).active) {
            runtime.request(service, Action::Stop);
            QElapsedTimer wait;
            wait.start();
            while (runtime.status(service).active && wait.elapsed() < 5000)
                QTest::qWait(50);
        }
    });
    runtime.request(service, Action::Start);
    QTRY_VERIFY(QFile::exists(gate + ".checked"));
    QTest::qWait(600);
    QVERIFY(runtime.status(service).starting);
    QCOMPARE(done.size(), 0);
    QVERIFY(writeBytes(gate, "fixture ready", error));
    QTRY_COMPARE(done.size(), 1);
    QVERIFY(done.takeFirst().at(1).toBool());
    QVERIFY(QFile::remove(gate));
    QVERIFY(QFile::remove(gate + ".checked"));
    runtime.request(service, Action::Restart);
    QTRY_VERIFY(QFile::exists(gate + ".checked"));
    QTest::qWait(600);
    QVERIFY(runtime.status(service).starting);
    QCOMPARE(done.size(), 0);
    QVERIFY(writeBytes(gate, "fixture ready", error));
    QTRY_COMPARE(done.size(), 1);
    QVERIFY(done.takeFirst().at(1).toBool());
    QCOMPARE(filterLogs(runtime.logs(), service.id, "INFO", QStringLiteral("确认 HTTP 就绪")).size(), 2);
    runtime.request(service, Action::Stop);
    QTRY_COMPARE(done.size(), 1);
    QVERIFY(done.takeFirst().at(1).toBool());
}

void CoreTests::managedLifecycle()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    auto s = example(temp.path());
    s.port = freePort();
    QVERIFY(s.port > 0);
    s.start.arguments = {"serve", QString::number(s.port)};
    s.logFile = temp.filePath("tail.log");
    const auto record = temp.filePath("with space.txt");
    s.build = {fixture(), {"record", record, "build with spaces\n"}};
    s.stop = {fixture(), {"record", record, "stop\n"}};
    QString error;
    QVERIFY(writeBytes(s.logFile, "WARN file tail fixture\n", error));
    Runtime runtime;
    runtime.setHistoryPath(temp.filePath("service-history.json"));
    runtime.setServices({s});
    QSignalSpy done(&runtime, &Runtime::operationFinished);
    QTimer sampler;
    connect(&sampler, &QTimer::timeout, &runtime, &Runtime::sample);
    sampler.start(60);
    runtime.request(s, Action::Start);
    QVERIFY(runtime.status(s).starting);
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 6500);
    QVERIFY(done.at(0).at(1).toBool());
    const auto firstPid = runtime.status(s).pid;
    QVERIFY(firstPid > 0);
    QVERIFY(runtime.status(s).listeners.contains(firstPid));
    QTRY_VERIFY(runtime.status(s).cpu.has_value());
    QVERIFY(runtime.status(s).memory.value_or(0) > 0);
    QTRY_COMPARE(filterLogs(runtime.logs(), s.id, "ERROR", "SYNTHETIC FAILURE").size(), 1);
    QCOMPARE(filterLogs(runtime.logs(), s.id, "WARN", "file tail").size(), 1);
    QFile tail(s.logFile);
    QVERIFY(tail.open(QIODevice::Append));
    QCOMPARE(tail.write("INFO appended"), 13);
    tail.close();
    QTest::qWait(120);
    QCOMPARE(filterLogs(runtime.logs(), s.id, "INFO", "appended").size(), 0);
    QVERIFY(tail.open(QIODevice::Append));
    QCOMPARE(tail.write(" tail\n"), 6);
    tail.close();
    QTRY_COMPARE(filterLogs(runtime.logs(), s.id, "INFO", "appended tail").size(), 1);

    runtime.request(s, Action::Build);
    QTRY_COMPARE(done.size(), 2);
    QVERIFY(done.at(1).at(1).toBool());
    runtime.request(s, Action::Restart);
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 3, 9000);
    QVERIFY(done.at(2).at(1).toBool());
    QVERIFY(runtime.status(s).pid != firstPid);
    runtime.request(s, Action::Stop);
    QTRY_COMPARE(done.size(), 4);
    QVERIFY(done.at(3).at(1).toBool());
    QTRY_VERIFY(runtime.status(s).listeners.isEmpty());
    QVERIFY(!runtime.hasWork());
    QByteArray data;
    QVERIFY(readBytes(record, data, error));
    QCOMPARE(data, QByteArray("build with spaces\nstop\nstop\n"));
    const auto history = searchLogHistory(temp.path(), {s}, {QStringLiteral("fixture listening"), s.project, s.id});
    QCOMPARE(history.total, 2);
    QVERIFY(history.matches.at(0).source != history.matches.at(1).source);
    QVERIFY(history.files.at(history.matches.at(0).source).path != history.files.at(history.matches.at(1).source).path);
    QCOMPARE(searchLogHistory(temp.path(), {s}, {QStringLiteral("fixture synthetic failure marker"), s.project, s.id}).total, 2);
    runtime.clearLogs();
    QVERIFY(runtime.logs().isEmpty());
    s.start = {fixture(), {"invalid"}};
    runtime.request(s, Action::Start);
    QTRY_COMPARE(done.size(), 5);
    QVERIFY(!done.at(4).at(1).toBool());
    QVERIFY(!runtime.status(s).active);
    QVERIFY(runtime.status(s).failed);
    QCOMPARE(filterLogs(runtime.logs(), s.id, "ERROR", QStringLiteral("退出码 2")).size(), 1);
}

void CoreTests::managedSurvivesRestart_data()
{
    QTest::addColumn<QString>("type");
    QTest::newRow("native") << QString("Native");
    QTest::newRow("java") << QString("Java");
    QTest::newRow("node") << QString("Node");
}

void CoreTests::managedSurvivesRestart()
{
    QFETCH(QString, type);
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    auto s = example(temp.path());
    s.port = freePort();
    QVERIFY(s.port);
    s.start.arguments = {"serve", QString::number(s.port)};
    s.type = type;
    if (type == "Java") {
        if (resolveProgram("java.exe").isEmpty() || resolveProgram("javac.exe").isEmpty())
            QSKIP("Java and javac must be on PATH for the Java continuity test.");
        QString error;
        QVERIFY(writeBytes(temp.filePath("Continuity.java"), R"(
import java.net.*;
public class Continuity {
    public static void main(String[] args) throws Exception {
        try (var server = new ServerSocket(Integer.parseInt(args[0]), 16, InetAddress.getByName("127.0.0.1"))) {
            System.err.println("ERROR fixture synthetic failure marker");
            while (true) server.accept().close();
        }
    }
}
)", error));
        QProcess compiler;
        const Command compile{"javac.exe", {"Continuity.java"}};
        QVERIFY2(prepareProcess(compiler, s, compile, error), qPrintable(error));
        compiler.start();
        QVERIFY(compiler.waitForFinished(15000));
        QCOMPARE(compiler.exitCode(), 0);
        s.start = {"java.exe", {"-cp", temp.path(), "Continuity", QString::number(s.port)}};
    } else if (type == "Node") {
        if (resolveProgram("node.exe").isEmpty())
            QSKIP("Node must be on PATH for the Node continuity test.");
        QString error;
        QVERIFY(writeBytes(temp.filePath("continuity.cjs"), R"(
require('node:net').createServer(socket => socket.end())
  .listen(Number(process.argv[2]), '127.0.0.1', () => console.error('ERROR fixture synthetic failure marker'));
)", error));
        s.start = {"node.exe", {"continuity.cjs", QString::number(s.port)}};
    }
    const auto history = temp.filePath("service-history.json");
    ProcessIdentity identity;
    const auto cleanup = qScopeGuard([&] {
        if (identity.pid) {
            if (const auto leftover = ManagedProcess::attach(identity))
                leftover->terminate();
        }
    });
    QString saveError;
    Store store(temp.path());
    QVERIFY2(store.save({s.project}, {s}, saveError), qPrintable(saveError));
    {
        QProcess manager;
        manager.start(fixture(), {"manager-start", temp.path()});
        QVERIFY(manager.waitForFinished(12000));
        QCOMPARE(manager.exitStatus(), QProcess::NormalExit);
        QCOMPARE(manager.exitCode(), 0);
    }
    const auto listeners = tcpListeners();
    const auto listener = std::find_if(listeners.listeners.cbegin(), listeners.listeners.cend(),
        [&](const auto &row) { return row.port == s.port && row.address == "127.0.0.1"; });
    QVERIFY(listener != listeners.listeners.cend());
    const auto actual = queryProcess(listener->pid);
    QVERIFY(actual && actual->creation);
    QCOMPARE(actual->name.compare(QFileInfo(s.start.program).fileName(), Qt::CaseInsensitive), 0);
    identity = {listener->pid, actual->creation, actual->executable};
    QTcpSocket client;
    client.connectToHost(QHostAddress::LocalHost, s.port);
    QVERIFY(client.waitForConnected(2000));
    client.abort();

    Runtime restarted;
    restarted.setHistoryPath(history);
    restarted.setServices({s});
    restarted.sample();
    const auto adopted = restarted.status(s);
    QVERIFY(adopted.active);
    QVERIFY(!adopted.external);
    QCOMPARE(adopted.pid, identity.pid);
    QVERIFY(adopted.listeners.contains(identity.pid));
    const auto restored = queryProcess(adopted.pid);
    QVERIFY(restored);
    QCOMPARE(restored->creation, identity.creation);
    QTRY_COMPARE(filterLogs(restarted.logs(), s.id, "ERROR", "fixture synthetic failure marker").size(), 1);
    QSignalSpy done(&restarted, &Runtime::operationFinished);
    restarted.request(s, Action::Stop);
    QTRY_COMPARE(done.size(), 1);
    QVERIFY(done.first().at(1).toBool());
    QVERIFY(!restarted.status(s).active);
    QVERIFY(!ManagedProcess::attach(identity));
}

void CoreTests::buildAndStartHistory()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    auto s = example(temp.path());
    s.port = freePort();
    QVERIFY(s.port);
    s.build = {fixture(), {"record", temp.filePath("build.txt"), "success"}};
    const auto history = temp.filePath("service-history.json");
    Runtime runtime;
    runtime.setHistoryPath(history);
    auto other = s;
    other.id = "different-service";
    other.port = 0;
    runtime.setServices({s, other});
    QProcess external;
    external.start(fixture(), {"serve", QString::number(s.port)});
    QVERIFY(external.waitForStarted());
    const auto cleanup = qScopeGuard([&] { external.kill(); external.waitForFinished(3000); });
    const auto listenerReady = [&] { runtime.sample(); return runtime.status(s).external; };
    QTRY_VERIFY(listenerReady());
    const auto started = runtime.status(s).startedAt;
    QVERIFY(started.isValid());
    QVERIFY(!runtime.status(s).builtAt.isValid());
    QSignalSpy done(&runtime, &Runtime::operationFinished);
    runtime.request(s, Action::Build);
    QTRY_COMPARE(done.size(), 1);
    QVERIFY(done.at(0).at(1).toBool());
    const auto built = runtime.status(s).builtAt;
    QVERIFY(built >= started);
    QCOMPARE(runtime.status(s).buildState, BuildState::Succeeded);
    QVERIFY(!runtime.status(other).builtAt.isValid());
    QCOMPARE(runtime.status(s).startedAt, started);
    s.build = {fixture(), {"invalid"}};
    runtime.request(s, Action::Build);
    QTRY_COMPARE(done.size(), 2);
    QVERIFY(!done.at(1).at(1).toBool());
    QCOMPARE(runtime.status(s).state, QStringLiteral("外部监听"));
    QCOMPARE(runtime.status(s).buildState, BuildState::Failed);
    QVERIFY(runtime.status(s).buildError.contains('2'));
    QCOMPARE(runtime.status(s).builtAt, built);
    Runtime restored;
    restored.setHistoryPath(history);
    QCOMPARE(restored.status(s).builtAt, built);
    QCOMPARE(restored.status(s).buildState, BuildState::Succeeded);
    QCOMPARE(restored.status(s).startedAt, started);
}

void CoreTests::nginxLifecycle()
{
    const auto executable = qEnvironmentVariable("LOCALPULSE_TEST_NGINX");
    if (executable.isEmpty())
        QSKIP("Set LOCALPULSE_TEST_NGINX to a native Windows nginx.exe.");
    const auto interfaces = lanInterfaces();
    QVERIFY(!interfaces.isEmpty());
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QDir root(temp.path());
    QVERIFY(root.mkpath("conf"));
    QVERIFY(root.mkpath("logs"));
    QVERIFY(root.mkpath("html"));
    QVERIFY(root.mkpath("temp"));
    const NginxProfile p{temp.filePath("nginx.exe"), temp.filePath("conf/nginx.conf")};
    QVERIFY(QFile::copy(executable, p.executable));
    const auto upstream = freePort();
    QTcpServer reserved;
    QVERIFY(reserved.listen(QHostAddress(interfaces.first().first), 0));
    const auto external = reserved.serverPort();
    reserved.close();
    const NginxMapping mapping{interfaces.first().first, external, upstream};
    QString error;
    const QByteArray main = "worker_processes 1;\r\nevents { worker_connections 32; }\r\nhttp {\r\n    include existing.conf;\r\n}\r\n";
    QVERIFY(writeBytes(p.config, main, error));
    const auto existing = temp.filePath("conf/existing.conf");
    const QByteArray original = QString("server { listen 127.0.0.1:%1; location / { root html; } }\n").arg(upstream).toUtf8();
    QVERIFY(writeBytes(existing, original, error));
    QVERIFY(writeBytes(temp.filePath("html/index.html"), "localpulse-nginx-fixture", error));
    const auto clean = qScopeGuard([&] {
        QProcess::execute(p.executable, {"-p", temp.path() + '/', "-c", p.config, "-s", "quit"});
        for (int i = 0; i < 30 && nginxPid(p); ++i)
            QTest::qWait(100);
    });
    QList<NginxRoute> routes;
    error = inspectNginx(p, routes);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(routes.size(), 1);
    QCOMPARE(routes.first().port, upstream);
    QCOMPARE(routes.first().source, existing);
    error = runNginx(p, NginxAction::Start);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    const auto firstPid = nginxPid(p);
    QVERIFY(firstPid);
    error = saveNginxMapping(p, temp.filePath("backups"), {}, mapping);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(nginxPid(p), firstPid);
    const auto response = [&](const QString &address, int port) {
        QProcess curl;
        curl.setProcessChannelMode(QProcess::MergedChannels);
        curl.start("curl.exe", {"--silent", "--show-error", "--noproxy", "*", "--max-time", "2", "--include",
            QString("http://%1:%2/").arg(address).arg(port)});
        if (!curl.waitForFinished(4000)) {
            curl.kill();
            curl.waitForFinished(1000);
        }
        return curl.readAll();
    };
    QByteArray reply;
    const auto diagnosis = [&] {
        QByteArray log;
        QString ignored;
        readBytes(temp.filePath("logs/error.log"), log, ignored);
        return "HTTP response: " + reply + "\nUpstream: " + response("127.0.0.1", upstream) + "\nNginx log: " + log;
    };
    QTRY_VERIFY2_WITH_TIMEOUT((reply = response(mapping.address, mapping.external)).contains("localpulse-nginx-fixture"), diagnosis().constData(), 6000);
    error = runNginx(p, NginxAction::Restart);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(nginxPid(p) && nginxPid(p) != firstPid);
    QTRY_VERIFY(response(mapping.address, mapping.external).contains("200 OK"));
    QByteArray originalMappings, current;
    const auto sidecar = temp.filePath("conf/localpulse-lan.conf");
    QVERIFY(readBytes(sidecar, originalMappings, error));
    QVERIFY(writeBytes(existing, original + "unknown_fixture_directive on;\n", error));
    error = saveNginxMapping(p, temp.filePath("backups"), mapping, {});
    QVERIFY2(error.contains("unknown_fixture_directive"), qPrintable(error));
    QVERIFY(readBytes(sidecar, current, error));
    QCOMPARE(current, originalMappings);
    QVERIFY(writeBytes(existing, original, error));
    error = saveNginxMapping(p, temp.filePath("backups"), mapping, {});
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QVERIFY(readBytes(existing, current, error));
    QCOMPARE(current, original);
    QVERIFY(inspectNginx(p, routes).isEmpty());
    QCOMPARE(routes.size(), 1);
    error = runNginx(p, NginxAction::Stop);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QCOMPARE(nginxPid(p), 0u);
    QTcpSocket closed;
    closed.connectToHost(QHostAddress::LocalHost, upstream);
    QVERIFY(!closed.waitForConnected(1000));
    QVERIFY(runNginx(p, NginxAction::Stop).isEmpty());
}

void CoreTests::observedListenerHasNoControl()
{
    QTemporaryDir temp;
    QTcpServer socket;
    QVERIFY(socket.listen(QHostAddress::LocalHost, 0));
    auto s = example(temp.path());
    s.port = socket.serverPort();
    s.observe = true;
    Runtime runtime;
    runtime.setServices({s});
    runtime.sample();
    QCOMPARE(runtime.status(s).pid, quint32(QCoreApplication::applicationPid()));
    QSignalSpy done(&runtime, &Runtime::operationFinished);
    for (auto action : {Action::Start, Action::Stop, Action::Restart, Action::Build})
        runtime.request(s, action);
    QCOMPARE(done.size(), 4);
    for (const auto &result : done)
        QVERIFY(!result.at(1).toBool());
    auto managed = s;
    managed.id = "managed";
    managed.observe = false;
    runtime.setServices({s, managed});
    runtime.sample();
    QVERIFY(runtime.status(managed).external);
    QVERIFY(!runtime.status(managed).active);
    QCOMPARE(runtime.status(managed).pid, quint32(QCoreApplication::applicationPid()));
    QVERIFY(!runtime.externalProcess(s));
    QVERIFY(!runtime.externalProcess(managed));
    QTRY_VERIFY(runtime.status(managed).memory.has_value());
    runtime.request(managed, Action::Start);
    QCOMPARE(done.size(), 5);
    QVERIFY(!done.last().at(1).toBool());
    runtime.request(managed, Action::Stop);
    QCOMPARE(done.size(), 6);
    QVERIFY(done.last().at(1).toBool());
    QVERIFY(socket.isListening());
    QVERIFY(!runtime.hasWork());
}

void CoreTests::externalProcessTermination()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    auto service = example(temp.path());
    service.port = freePort();
    QVERIFY(service.port > 0);
    QProcess fixtureProcess;
    fixtureProcess.start(fixture(), {"serve", QString::number(service.port)});
    QVERIFY(fixtureProcess.waitForStarted());
    QVERIFY(fixtureProcess.waitForReadyRead());
    const auto pid = quint32(fixtureProcess.processId());

    Runtime runtime;
    runtime.setServices({service});
    runtime.sample();
    const auto target = runtime.externalProcess(service);
    QVERIFY(target.has_value());
    QCOMPARE(target->pid, pid);
    auto stale = *target;
    --stale.creation;
    QVERIFY(!runtime.endExternalProcess(service, stale).isEmpty());
    QVERIFY(!endListeningProcess(service.port, stale).isEmpty());
    QVERIFY(!endListeningProcess(service.port == 65535 ? service.port - 1 : service.port + 1, *target).isEmpty());

    auto shared = service;
    shared.id = "shared-db";
    shared.mysqlRole = "local";
    runtime.setServices({service, shared});
    QVERIFY(!runtime.externalProcess(service));
    QVERIFY(!runtime.endExternalProcess(service, *target).isEmpty());
    runtime.setServices({service});
    QSignalSpy batch(&runtime, &Runtime::batchFinished);
    runtime.batch({service}, Action::Stop);
    QTRY_COMPARE(batch.size(), 1);
    QVERIFY(batch.first().at(0).toBool());
    QCOMPARE(fixtureProcess.state(), QProcess::Running);
    QCOMPARE(runtime.status(service).listeners, QList<quint32>{pid});

    const auto error = runtime.endExternalProcess(service, *target);
    QVERIFY2(error.isEmpty(), qPrintable(error));
    QTRY_COMPARE(fixtureProcess.state(), QProcess::NotRunning);
    QTRY_VERIFY((runtime.sample(), runtime.status(service).listeners.isEmpty()));
    QVERIFY(!runtime.externalProcess(service));
}

void CoreTests::sharedPortOwnership()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    auto first = example(temp.path());
    first.repository = temp.filePath("first-worktree");
    first.port = freePort();
    QVERIFY(first.port);
    first.start.arguments[1] = QString::number(first.port);
    auto second = first;
    second.id = "other";
    second.project = "second project";
    second.repository = temp.filePath("second-worktree");
    const auto history = temp.filePath("history.json");
    Runtime runtime;
    runtime.setHistoryPath(history);
    runtime.setServices({first, second});
    const auto cleanup = qScopeGuard([&] {
        const auto pid = runtime.status(second).pid;
        if (const auto info = queryProcess(pid)) {
            if (const auto process = ManagedProcess::attach({pid, info->creation, info->executable}))
                process->terminate();
        }
    });
    runtime.request(second, Action::Start);
    QTRY_VERIFY((runtime.sample(), runtime.status(second).listeners.contains(runtime.status(second).pid)));
    QVERIFY(runtime.status(second).active);
    const auto pid = runtime.status(second).pid;
    const auto occupied = runtime.status(first);
    QVERIFY(!occupied.active && !occupied.external);
    QVERIFY(occupied.portBlocked);
    QVERIFY(occupied.source.contains(second.project));
    QVERIFY(!occupied.startedAt.isValid());
    QCOMPARE(occupied.listeners, QList<quint32>{pid});
    QVERIFY(!runtime.externalProcess(first));
    QSignalSpy batch(&runtime, &Runtime::batchFinished);
    runtime.batch({first}, Action::Start);
    QTRY_COMPARE(batch.size(), 1);
    QVERIFY(!batch.first().at(0).toBool());
    runtime.request(first, Action::Stop);
    QVERIFY(runtime.status(second).active);
    runtime.request(second, Action::Stop);
    QTRY_VERIFY((runtime.sample(), !runtime.status(second).active));
    QVERIFY(runtime.status(first).listeners.isEmpty());

    QProcess external;
    external.start(fixture(), first.start.arguments);
    QVERIFY(external.waitForStarted());
    QVERIFY(external.waitForReadyRead());
    const auto externalCleanup = qScopeGuard([&] { external.kill(); external.waitForFinished(3000); });
    runtime.sample();
    QVERIFY(runtime.status(first).portBlocked);
    QVERIFY(runtime.status(second).portBlocked);
    QVERIFY(!runtime.externalProcess(first));
    QVERIFY(!runtime.externalProcess(second));
    external.kill();
    QVERIFY(external.waitForFinished(3000));
    runtime.sample();

    const auto evidence = QDir::toNativeSeparators(second.repository + "/service.jar");
    external.start(fixture(), second.start.arguments + QStringList{evidence});
    QVERIFY(external.waitForStarted());
    QVERIFY(external.waitForReadyRead());
    QTRY_VERIFY_WITH_TIMEOUT((runtime.sample(), runtime.status(second).external), 15000);
    QVERIFY(runtime.status(second).source.contains(second.project));
    QVERIFY(runtime.status(first).portBlocked);
    QVERIFY(!runtime.externalProcess(first));
    QVERIFY(runtime.externalProcess(second));
}

void CoreTests::windowsServiceConfiguration()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    auto service = example(temp.path());
    service.type = "Native";
    service.layer = 0;
    service.port = freePort();
    service.start = {};
    service.mysqlRole = "local";
    service.windowsService = "LocalPulse-Nonexistent-Service-Test";
    QString error;
    Store store(temp.path());
    QVERIFY2(store.save({service.project}, {service}, error), qPrintable(error));
    QVERIFY2(store.load(error), qPrintable(error));
    QCOMPARE(store.services.constFirst(), service);
    auto invalid = service;
    invalid.windowsService += "';";
    QVERIFY(!validate(invalid).isEmpty());
    Runtime runtime;
    runtime.setServices(store.activeServices());
    runtime.sample();
    QVERIFY(runtime.status(service).failed);
    QSignalSpy batched(&runtime, &Runtime::batchFinished);
    QSignalSpy operation(&runtime, &Runtime::operationFinished);
    runtime.batch({service}, Action::Stop);
    QCOMPARE(batched.size(), 1);
    QVERIFY(operation.isEmpty());
    runtime.request(service, Action::Start);
    QCOMPARE(operation.size(), 1);
    QVERIFY(!operation.constFirst().at(1).toBool());
}

void CoreTests::serialBatch()
{
    QTemporaryDir temp;
    auto lower = example(temp.path()), upper = example(temp.path());
    QTcpServer listener;
    QVERIFY(listener.listen(QHostAddress::LocalHost, 0));
    auto external = example(temp.path());
    external.id = "external";
    external.layer = 1;
    external.port = listener.serverPort();
    lower.id = "lower";
    upper.id = "upper";
    lower.layer = 0;
    upper.layer = 2;
    Runtime runtime;
    runtime.setHistoryPath(temp.filePath("service-history.json"));
    runtime.setServices({upper, external, lower});
    QSignalSpy done(&runtime, &Runtime::operationFinished);
    QSignalSpy batch(&runtime, &Runtime::batchFinished);
    runtime.batch({upper, external, lower}, Action::Start);
    QTRY_COMPARE(batch.size(), 1);
    QVERIFY(batch.last().at(0).toBool());
    QCOMPARE(done[0][0].toString(), lower.id);
    QCOMPARE(done[1][0].toString(), external.id);
    QCOMPARE(done[2][0].toString(), upper.id);
    QVERIFY(runtime.status(external).external);
    runtime.batch({lower, upper}, Action::Stop);
    QTRY_COMPARE(batch.size(), 2);
    QVERIFY(batch.last().at(0).toBool());
    QCOMPARE(done[3][0].toString(), upper.id);
    QCOMPARE(done[4][0].toString(), lower.id);
    QVERIFY(listener.isListening());
    QVERIFY(!runtime.hasWork());
}

void CoreTests::configurationBackupAndConflict()
{
    QTemporaryDir temp;
    const auto file = temp.filePath("fixture.env");
    const QByteArray original("\xef\xbb\xbf" "BIND=localhost\r\nPORT=3210\r\n");
    QString error;
    QVERIFY(writeBytes(file, original, error));
    ConfigFile before, candidate, current, backup;
    QVERIFY2(loadConfig(file, before, error), qPrintable(error));
    candidate = before;
    candidate.text.replace("3210", "8765");
    candidate.bytes = configBytes(candidate, candidate.text);
    const auto diff = configDiff(before, candidate);
    QVERIFY(diff.contains("- PORT=3210"));
    QVERIFY(diff.contains("+ PORT=8765"));
    QVERIFY2(saveConfig(temp.path(), before, candidate.bytes, error), qPrintable(error));
    QVERIFY(loadConfig(file, current, error));
    QCOMPARE(current.bytes, candidate.bytes);
    QVERIFY(current.bom);
    QVERIFY(current.crlf);
    QVERIFY(!saveConfig(temp.path(), before, "stale", error));
    QVERIFY2(lastBackup(temp.path(), current, backup, error), qPrintable(error));
    QCOMPARE(backup.bytes, original);
    QVERIFY(saveConfig(temp.path(), current, backup.bytes, error));
    QVERIFY(loadConfig(file, current, error));
    QCOMPARE(current.bytes, original);
    QVERIFY(writeBytes(file, QByteArray("\xff\xfe"), error));
    QVERIFY(!loadConfig(file, current, error));
}

void CoreTests::environmentDrift()
{
    QTemporaryDir temp;
    auto s = example(temp.path());
    QTcpServer socket;
    QVERIFY(socket.listen(QHostAddress::LocalHost, 0));
    s.port = socket.serverPort();
    QString error;
    QVERIFY(writeBytes(temp.filePath("package.json"), "{\"version\": \"1\"}", error));
    const auto active = scanEnvironment({s}, false);
    QVERIFY(active.complete);
    const auto key = QStringLiteral("TCP %1 · %2").arg(s.port).arg(s.name);
    QVERIFY(active.values.value(key).toString().contains("localpulse_tests.exe", Qt::CaseInsensitive));
    QVERIFY(saveBaseline(temp.path(), s.project, active.values, error));
    QJsonObject baseline;
    QVERIFY(loadBaseline(temp.path(), s.project, baseline, error));
    QCOMPARE(active.values, baseline);
    socket.close();
    QVERIFY(writeBytes(temp.filePath("package.json"), "{\"version\": \"2\"}", error));
    const auto update = scanEnvironment({s}, true);
    QVERIFY(update.complete);
    QVERIFY(update.values.value("Git").toString().contains("git version", Qt::CaseInsensitive));
    QVERIFY(differences(baseline, update.values).contains(key));
    QVERIFY(differences(baseline, update.values).contains(s.name + " / package.json"));
}

void CoreTests::localGit()
{
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QVERIFY(runGit(temp.path(), {"init", "--initial-branch=main"}));
    QString error;
    const auto path = temp.filePath("tracked.txt");
    QVERIFY(writeBytes(path, "synthetic\n", error));
    QVERIFY(runGit(temp.path(), {"add", "tracked.txt"}));
    QVERIFY(runGit(temp.path(), {"-c", "user.name=LocalPulse Fixture", "-c", "user.email=fixture@example.invalid",
                                "commit", "--quiet", "-m", "fixture"}));
    QVERIFY(runGit(temp.path(), {"branch", "fixture-alternate"}));
    const auto state = inspectGit(temp.path());
    QVERIFY2(state.error.isEmpty(), qPrintable(state.error));
    QCOMPARE(state.branch, QString("main"));
    QVERIFY(state.branches.contains("fixture-alternate"));
    QVERIFY(!state.dirty);
    QVERIFY(writeBytes(temp.filePath("untracked"), "keep", error));
    QVERIFY(inspectGit(temp.path()).dirty);
    QVERIFY(!switchGit(temp.path(), "fixture-alternate", error));
    QCOMPARE(inspectGit(temp.path()).branch, QString("main"));
    QVERIFY(QFile::remove(temp.filePath("untracked")));
    QVERIFY(!switchGit(temp.path(), "missing", error));
    QVERIFY2(switchGit(temp.path(), "fixture-alternate", error), qPrintable(error));
    QCOMPARE(inspectGit(temp.path()).branch, QString("fixture-alternate"));
}

void CoreTests::nativeTools_data()
{
    QTest::addColumn<QString>("type");
    QTest::newRow("node") << QString("Node");
    QTest::newRow("java") << QString("Java");
}

void CoreTests::nativeTools()
{
    QFETCH(QString, type);
    const bool node = type == "Node";
    const auto executable = node ? QString("node.exe") : QString("java.exe");
    if (resolveProgram(executable).isEmpty() || (!node && resolveProgram("javac.exe").isEmpty()))
        QSKIP("Optional runtime absent on PATH.");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    auto s = example(temp.path());
    s.type = type;
    s.port = freePort();
    QVERIFY(s.port > 0);
    QString error;
    if (node) {
        QVERIFY(writeBytes(temp.filePath("fixture.cjs"), R"(
const net = require('node:net');
net.createServer().listen(Number(process.argv[2]), '127.0.0.1', () => {
    console.log('INFO node fixture listening');
});
)", error));
        s.start = {executable, {"fixture.cjs", QString::number(s.port)}};
        s.build = {executable, {"--check", "fixture.cjs"}};
    } else {
        QVERIFY(writeBytes(temp.filePath("Fixture.java"), R"(
import java.net.*;
public class Fixture {
    public static void main(String[] args) throws Exception {
        try (var server = new ServerSocket(Integer.parseInt(args[0]), 1, InetAddress.getByName("127.0.0.1"))) {
            System.out.println("INFO java fixture listening");
            Thread.sleep(30_000);
        }
    }
}
)", error));
        s.start = {executable, {"-cp", temp.path(), "Fixture", QString::number(s.port)}};
        s.build = {"javac.exe", {"Fixture.java"}};
    }
    Runtime runtime;
    runtime.setHistoryPath(temp.filePath("service-history.json"));
    runtime.setServices({s});
    QTimer sampler;
    connect(&sampler, &QTimer::timeout, &runtime, &Runtime::sample);
    sampler.start(65);
    QSignalSpy done(&runtime, &Runtime::operationFinished);
    runtime.request(s, Action::Build);
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 16000);
    QVERIFY(done.last().at(1).toBool());
    runtime.request(s, Action::Start);
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 2, 10000);
    QVERIFY(done.last().at(1).toBool());
    auto pid = runtime.status(s).pid;
    QVERIFY(pid > 0);
    QVERIFY(runtime.status(s).listeners.contains(pid));
    QTRY_COMPARE(filterLogs(runtime.logs(), s.id, "INFO", type.toLower() + " fixture listening").size(), 1);
    runtime.request(s, Action::Restart);
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 3, 12000);
    QVERIFY(done.last().at(1).toBool());
    QVERIFY(runtime.status(s).pid != pid);
    runtime.request(s, Action::Stop);
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 4, 7000);
    QVERIFY(done.last().at(1).toBool());
    QTRY_VERIFY(runtime.status(s).listeners.isEmpty());
    QVERIFY(!runtime.hasWork());
}

void CoreTests::dockerLifecycle()
{
    const auto image = qEnvironmentVariable("LOCALPULSE_DOCKER_IMAGE");
    if (image.isEmpty())
        QSKIP("Set LOCALPULSE_DOCKER_IMAGE to a cached Linux image with /bin/sh to use a network-isolated container.");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    auto s = example(temp.path());
    s.type = "Docker";
    QProcess rejected;
    QString message;
    QVERIFY(!prepareProcess(rejected, s, {"docker.exe", {"--context", "unused", "version"}}, message));
    QVERIFY(!prepareProcess(rejected, s, {"docker.exe", {"-Dcexample", "version"}}, message));
    QVERIFY(!prepareProcess(rejected, s, {"docker.exe", {"-DHtcp://127.0.0.1:9", "version"}}, message));
    const auto cached = runDocker(s, {"image", "inspect", "--format", "{{.Id}}", image});
    QVERIFY2(cached.first && cached.second.startsWith("sha256:"), qPrintable(cached.second));
    const auto name = "localpulse-test-" + QUuid::createUuid().toString(QUuid::WithoutBraces);
    const auto tag = name + ":synthetic";
    const auto cleanup = qScopeGuard([&] {
        runDocker(s, {"rm", "-f", name});
        runDocker(s, {"image", "rm", tag});
    });
    QString error;
    QVERIFY(writeBytes(temp.filePath("Dockerfile"), "FROM scratch\nCOPY marker.txt /marker.txt\n", error));
    QVERIFY(writeBytes(temp.filePath("marker.txt"), "isolated Docker build fixture\n", error));
    s.start = {"docker.exe", {"run", "--pull=never", "--rm", "--name", name, "--network", "none", "--cpus=0.10",
                              cached.second, "/bin/sh", "-c", "echo INFO docker fixture listening; "
                              "(while :; do :; done) & worker=$!; (sleep 12; kill \"$worker\") & exec sleep 50"}};
    s.stop = {"docker.exe", {"stop", "--time", "1", name}};
    s.build = {"docker.exe", {"build", "--pull=false", "--network", "none", "--tag", tag, "."}};
    Runtime runtime;
    runtime.setHistoryPath(temp.filePath("service-history.json"));
    runtime.setServices({s});
    QSignalSpy done(&runtime, &Runtime::operationFinished);
    const auto logText = [&] {
        QStringList lines;
        for (const auto &entry : runtime.logs())
            lines.append(entry.text);
        return lines.join(u'\n');
    };
    QElapsedTimer buildTime;
    buildTime.start();
    runtime.request(s, Action::Build);
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 1, 45000);
    QVERIFY2(done.last().at(1).toBool(), qPrintable(logText()));
    qInfo() << "Real local Docker fixture build elapsed milliseconds:" << buildTime.elapsed();
    QVERIFY(runDocker(s, {"image", "inspect", tag}).first);
    runtime.request(s, Action::Start);
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 2, 8000);
    QVERIFY2(done.last().at(1).toBool(), qPrintable(logText()));
    QTRY_COMPARE_WITH_TIMEOUT(filterLogs(runtime.logs(), s.id, "INFO", "docker fixture listening").size(), 1, 10000);
    QCOMPARE(runDocker(s, {"inspect", "--format", "{{.State.Running}}", name}).second, QString("true"));
    DockerMonitor monitor;
    monitor.setActive(true);
    const auto container = [&]() -> const DockerContainer * {
        const auto &rows = monitor.containers();
        const auto found = std::find_if(rows.cbegin(), rows.cend(), [&](const auto &row) { return row.name == name; });
        return found == rows.cend() ? nullptr : &*found;
    };
    QTRY_VERIFY_WITH_TIMEOUT(monitor.freshSamples() && container() && container()->cpu.value_or(0) > 0 &&
                             container()->memory.value_or(0) > 0, 12000);
    QCOMPARE(container()->state, QStringLiteral("running"));
    qInfo() << "Real local Docker fixture CPU percent:" << *container()->cpu << "memory bytes:" << *container()->memory;
    runtime.request(s, Action::Restart);
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 3, 18000);
    QVERIFY2(done.last().at(1).toBool(), qPrintable(logText()));
    QTRY_COMPARE_WITH_TIMEOUT(filterLogs(runtime.logs(), s.id, "INFO", "docker fixture listening").size(), 2, 10000);
    QVERIFY(runtime.status(s).pid > 0);
    runtime.request(s, Action::Stop);
    QTRY_COMPARE_WITH_TIMEOUT(done.size(), 4, 18000);
    QVERIFY2(done.last().at(1).toBool(), qPrintable(logText()));
    QVERIFY(!runDocker(s, {"inspect", name}).first);
    monitor.refresh();
    QTRY_VERIFY_WITH_TIMEOUT(!container(), 12000);
    monitor.setActive(false);
    QVERIFY(!runtime.hasWork());
    const auto removed = runDocker(s, {"image", "rm", tag});
    QVERIFY2(removed.first, qPrintable(removed.second));
}

QTEST_GUILESS_MAIN(CoreTests)
#include "core_tests.moc"
