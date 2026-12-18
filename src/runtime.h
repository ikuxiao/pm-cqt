#pragma once

#include "maven.h"
#include "maven_lock.h"
#include "win_probe.h"
#include "managed_process.h"
#include "operation_history.h"
#include "log_archive.h"

#include <QDateTime>
#include <QElapsedTimer>
#include <QHash>
#include <QObject>
#include <QProcess>
#include <QTemporaryDir>
#include <QTimer>

class QNetworkAccessManager;
class QNetworkReply;

namespace lp {

enum class Action { Start, Stop, Restart, Build };
enum class BuildState { Unconfigured, Ready, Building, Succeeded, Failed };
enum class ServiceHealth { Ready, Transitioning, Fault, Inactive };

struct LogEntry {
    QDateTime time;
    QString service, name, level, text;
    qint64 sequence = 0;
    QString stream;
    bool operator==(const LogEntry &) const = default;
};

struct ServiceStatus {
    QString state, error, source;
    ServiceHealth health = ServiceHealth::Inactive;
    QString healthDetail;
    BuildState buildState = BuildState::Unconfigured;
    QString buildError;
    QDateTime builtAt, startedAt;
    QString mavenDetails;
    quint32 pid = 0;
    QList<quint32> listeners;
    std::optional<double> cpu;
    std::optional<quint64> memory;
    bool active = false;
    bool busy = false;
    bool external = false;
    bool portBlocked = false;
    bool starting = false;
    bool failed = false;
};

QString resolveProgram(const QString &program);
bool prepareProcess(QProcess &process, const Service &service, const Command &command, QString &error);
QStringList sensitiveCommandValues(const Command &command, bool allEnvironment = true);
QString maskCommandValues(QString text, const QStringList &values, const QString &replacement = QStringLiteral("••••"));
QList<LogEntry> filterLogs(const QList<LogEntry> &entries, const QString &service,
                           const QString &level, const QString &search);

class Runtime : public QObject {
    Q_OBJECT
public:
    explicit Runtime(QObject *parent = nullptr);
    ~Runtime() override;
    void setHistoryPath(const QString &path);
    void setOperationHistory(OperationHistory &history);
    const LogArchive &archive() const { return logArchive; }
    void setServices(const QList<Service> &services);
    void request(const Service &service, Action action);
    void requestMavenBuild(const Service &service, MavenBuild mode);
    void requestMavenJar(const Service &service, bool restart, std::optional<MavenBuild> build = {});
    void cancelMavenBuild(const Service &service);
    bool canCancelOperation(const Service &service) const;
    void cancelOperation(const Service &service);
    bool canRequestRemote(const Service &service) const;
    void requestRemote(const Service &service, Action action);
    void batch(QList<Service> services, Action action, const QString &project = {});
    void sample();
    ServiceStatus status(const Service &service) const;
    std::optional<ExternalProcess> externalProcess(const Service &service) const;
    QString endExternalProcess(const Service &service, const ExternalProcess &target);
    const QList<LogEntry> &logs() const { return entries; }
    void clearLogs();
    bool hasWork() const;
    bool hasOperations() const;
    bool reloadBusy() const;
    QString reloadConflict(const QList<Service> &services, bool preserveFileBindings = false) const;
    void suspendControls(bool suspend) { controlsSuspended = suspend; }
    bool batchActive() const { return batching || !remoteOperation.isEmpty(); }
signals:
    void changed();
    void logsChanged();
    void operationFinished(const QString &id, bool success);
    void batchFinished(bool success);
private:
    OperationHistory *operationHistory = nullptr;
    LogArchive logArchive;
    quint64 batchOperation = 0;
    quint64 track(const Service &s, const QString &action);
    void finishTracked(quint64 &operation, OperationResult result);
    void finishLifecycle(const Service &s, bool success, OperationResult failure = OperationResult::Failed);
    bool controlsSuspended = false;
    struct Tail {
        QString path;
        qint64 offset = -1;
        QByteArray partial;
        QDateTime created;
    };
    struct Run {
        quint64 serviceOperation = 0, buildOperation = 0;
        std::shared_ptr<ManagedProcess> main;
        std::shared_ptr<MavenLock> mavenLock;
        std::shared_ptr<QTemporaryDir> mavenDaemon;
        std::shared_ptr<ManagedProcess> mavenBuild;
        bool mavenCancelled = false;
        QByteArray mavenOutput, mavenLogPending;
        QString mavenFailure;
        bool mavenJarProduced = false;
        bool mavenAnotherJarProduced = false, mavenCompilerUnchanged = false, mavenJarGoalRan = false;
        bool mavenReuseAllowed = false;
        QString mavenReuseModule, verifiedJarSource;
        QString verifiedMavenNativeArguments, currentMavenNativeArguments;
        Command verifiedMavenCommand, currentMavenCommand;
        qint64 mavenStarted = 0;
        qint64 jarStarted = 0;
        QDateTime mavenStartedAt, runningJarBuiltAt, pendingJarBuiltAt;
        QString stagedJar, runningJar;
        bool jarAfterBuild = false, jarStarting = false, jarRollingBack = false, jarRollbackPending = false;
        QString developmentArtifact;
        bool launchAfterDevelopment = false;
        QProcess *auxiliary = nullptr;
        QProcess *healthProbe = nullptr;
        QNetworkReply *readinessProbe = nullptr;
        std::shared_ptr<ManagedProcess> commandProcess;
        Action commandAction = Action::Build;
        QByteArray commandOutput, commandErrors;
        qint64 commandDeadline = 0, restartDeadline = 0;
        bool commandCancelled = false, commandTimedOut = false;
        Tail stdoutTail, stderrTail;
        bool stopping = false;
        bool restarting = false;
        bool restartChecking = false;
        bool pendingStart = false;
        bool newStart = false, startCancelled = false;
        bool stopFailed = false;
        bool healthy = false;
        QElapsedTimer launchTimer, stopTimer;
        BuildState buildState = BuildState::Ready;
        QString buildError;
        std::optional<Action> windowsAction;
        qint64 readyDeadline = 0;
        qint64 nextHealthProbe = 0;
        QString error;
    };
    struct Sample {
        ProcessInfo process;
        qint64 time = 0;
        std::optional<double> cpu;
    };
    struct ListenerAttribution {
        quint64 creation = 0;
        QHash<int, QString> services;
        QString launcher;
    };
    bool sharedPort(int port) const;
    const Service *listenerOwner(int port, quint32 pid) const;
    void identifyExternalListeners();
    void execute(const Service &service, Action action, MavenBuild mode = MavenBuild::Default, bool continued = false);
    void start(const Service &service);
    void requestWindowsService(const Service &service, Action action);
    void finishWindowsService(const Service &service, const QString &error);
    void stop(const Service &service);
    void restartCustom(const Service &service);
    void finishCustomRestart(const Service &service, const QString &error, OperationResult failure = OperationResult::Failed);
    void verifyCustomRestart(const Service &service);
    void finishStop(const Service &service);
    void finishBuild(const Service &service, bool success, const QString &message, OperationResult failure = OperationResult::Failed);
    void startMavenBuild(const Service &service, const MavenInvocation &invocation);
    void startMavenDevelopment(const Service &service, bool launch);
    bool stageJar(const Service &service, QString &error);
    void switchJar(const Service &service);
    void recordMavenDuration(const QString &id, bool build, bool success, qint64 duration, const QString &reason = {});
    void runCommand(const Service &service, const Command &command, Action action);
    void finishCommand(const Service &service, Action action, bool success, const QString &message);
    void probeDockerHealth(const Service &service);
    QString processDirectory(const Service &service) const;
    void restoreProcess(const Service &service);
    void inspectProcesses();
    void verifyStartup(const Service &service, const ServiceStatus &state, qint64 now);
    void probeHttpReadiness(const Service &service, qint64 now);
    void completeStartup(const Service &service, bool ready);
    bool ownsReadinessPort(const Service &service, quint32 pid) const;
    void readTail(const Service &service, Tail &tail, const QString &fallback, bool flush = false, const QString &stream = {});
    void readOutput(QProcess *process, const Service &service, bool flush);
    void consume(const Service &service, QByteArray &pending, const QByteArray &data, const QString &fallback, bool flush,
                 const QString &stream = {}, bool archivedSource = false);
    void append(const Service &service, const QString &level, const QString &message,
                const QString &stream = {}, bool archivedSource = false);
    void advanceBatch(bool success);
    void saveHistory();

    QList<Service> configured, queue;
    QHash<QString, Run> runs;
    QHash<QString, Tail> tails;
    QHash<quint32, Sample> metrics;
    QHash<quint32, ListenerAttribution> attributions;
    QProcess *listenerProbe = nullptr;
    QHash<QString, QDateTime> buildTimes, startTimes;
    QJsonObject mavenHistory;
    QString historyPath;
    QHash<QString, WindowsServiceStatus> windowsStates;
    TcpSnapshot tcp;
    QElapsedTimer clock;
    QTimer processTimer;
    QNetworkAccessManager *readinessNetwork = nullptr;
    QList<LogEntry> entries;
    QString batchCurrent;
    QString remoteOperation;
    qint64 logSequence = 0;
    Action batchAction = Action::Start;
    bool batching = false;
    bool batchOk = true;
    bool closing = false;
};

}
