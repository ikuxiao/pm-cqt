#include "runtime.h"
#include <QUuid>
#include <QCryptographicHash>

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QNetworkAccessManager>
#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QStandardPaths>
#include <QTimeZone>
#include <QTimer>
#include <algorithm>
#include <limits>
#include <utility>
#include <windows.h>

namespace lp {
namespace {
constexpr int maxLogs = 4000;
constexpr int maxLine = 16384;

QString actionName(Action action)
{
    switch (action) {
    case Action::Start: return QStringLiteral("启动");
    case Action::Stop: return QStringLiteral("停止");
    case Action::Restart: return QStringLiteral("重启");
    case Action::Build: return QStringLiteral("构建");
    }
    return {};
}

QDateTime processStartedAt(quint64 creation)
{
    constexpr quint64 unixEpoch = 116444736000000000ULL;
    return creation >= unixEpoch
        ? QDateTime::fromMSecsSinceEpoch(qint64((creation - unixEpoch) / 10000), QTimeZone(0)) : QDateTime{};
}

QString classify(const QString &text, const QString &fallback)
{
    static const QRegularExpression level(QStringLiteral("\\b(FATAL|ERROR|WARNING|WARN|INFO|DEBUG|TRACE)\\b"),
                                          QRegularExpression::CaseInsensitiveOption);
    const auto token = level.match(text).captured(1).toUpper();
    if (token == "FATAL")
        return "ERROR";
    if (token == "WARNING")
        return "WARN";
    return token.isEmpty() ? fallback : token;
}

void silenceConsole(QProcess &process)
{
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags &= ~CREATE_NEW_CONSOLE;
        args->flags |= CREATE_NO_WINDOW;
    });
}

bool checksDockerHealth(const Service &s)
{
    return s.type == "Docker" && s.start.arguments.contains("--health-cmd");
}

bool isDockerProxy(const QString &name)
{
    return name.compare("com.docker.backend.exe", Qt::CaseInsensitive) == 0 ||
           name.compare("docker-proxy.exe", Qt::CaseInsensitive) == 0;
}

bool referencesDirectory(const QString &evidence, const QString &directory)
{
    if (directory.isEmpty())
        return false;
    const auto path = QDir::cleanPath(QDir::fromNativeSeparators(directory));
    if (path.size() <= 3)
        return false;
    const QRegularExpression pattern(QStringLiteral(R"((?<![\w/])%1(?=$|[/";\s]))")
        .arg(QRegularExpression::escape(path)), QRegularExpression::CaseInsensitiveOption);
    return pattern.match(evidence).hasMatch();
}

int startupTimeout(const Service &s)
{
    if (checksDockerHealth(s) && s.mysqlRole == "docker")
        return 900000;
    if (s.type == "Docker")
        return 600000;
    return s.type == "Java" ? 90000 : 20000;
}

bool sameListenerBinding(const Service &a, const Service &b)
{
    return a.port == b.port && a.type == b.type && a.directory == b.directory && a.repository == b.repository;
}

bool sameRuntimeBinding(const Service &a, const Service &b)
{
    return sameListenerBinding(a, b) && a.observe == b.observe && a.windowsService == b.windowsService &&
        a.start == b.start && a.stop == b.stop && a.restart == b.restart &&
        a.mysqlRole == b.mysqlRole && a.mysqlPort == b.mysqlPort &&
        a.requiresPort == b.requiresPort && a.readinessPath == b.readinessPath &&
        a.maven.value("jar") == b.maven.value("jar");
}

bool sameJarContents(const QString &a, const QString &b)
{
    if (!localPath(a) || !localPath(b))
        return false;
    QFile left(a), right(b);
    if (!left.open(QIODevice::ReadOnly) || !right.open(QIODevice::ReadOnly) || left.size() != right.size())
        return false;
    QCryptographicHash lhs(QCryptographicHash::Sha256), rhs(QCryptographicHash::Sha256);
    return lhs.addData(&left) && rhs.addData(&right) && lhs.result() == rhs.result();
}

QHash<QString, const Service *> servicesById(const QList<Service> &services)
{
    QHash<QString, const Service *> result;
    for (const auto &service : services)
        result.insert(service.id, &service);
    return result;
}
}

QString resolveProgram(const QString &program)
{
    const auto explicitPath = QFileInfo(program).isAbsolute();
    if (program.isEmpty() || (!explicitPath && QFileInfo(program).fileName() != program))
        return {};
    if (explicitPath && !localPath(program))
        return {};
    const auto path = explicitPath ? program : QStandardPaths::findExecutable(program);
    if (path.isEmpty() || !localPath(path) || !QFileInfo(path).isFile())
        return {};
    return QDir::toNativeSeparators(path);
}

bool prepareProcess(QProcess &process, const Service &s, const Command &c, QString &error)
{
    if (!validCommandShape(c)) {
        error = QStringLiteral("命令参数或环境变量无效。请使用本机程序和有效且唯一的变量名。");
        return false;
    }
    const auto path = resolveProgram(c.program);
    if (path.isEmpty() || QFileInfo(path).suffix().compare("exe", Qt::CaseInsensitive) != 0) {
        error = QStringLiteral("找不到本机 .exe 程序。运行脚本时请显式配置解释器和参数。");
        return false;
    }
    if (!localPath(s.directory) || !QFileInfo(s.directory).isDir()) {
        error = QStringLiteral("本机工作目录不存在。");
        return false;
    }
    const auto docker = s.type == "Docker" || QFileInfo(path).fileName().compare("docker.exe", Qt::CaseInsensitive) == 0;
    const auto verb = c.arguments.value(0) == "container" ? c.arguments.value(1) : c.arguments.value(0);
    // run and create own the -c shorthand for CPU shares. After the image it can also be a container argument.
    const bool containerCpuOption = verb == "run" || verb == "create";
    static const QRegularExpression shortHost(QStringLiteral("^-D*H"));
    static const QRegularExpression shortContext(QStringLiteral("^-D*c"));
    auto environment = QProcessEnvironment::systemEnvironment();
    for (auto it = c.environment.cbegin(); it != c.environment.cend(); ++it)
        environment.insert(it.key(), it.value());
    environment.remove("DOCKER_CONTEXT");
    environment.remove("DOCKER_HOST");
    if (docker)
        environment.insert("DOCKER_HOST", "npipe:////./pipe/docker_engine");
    for (const auto &arg : c.arguments) {
        if (docker && (arg == "--host" || arg.startsWith("--host=") || arg == "--context" ||
                       arg.startsWith("--context=") || shortHost.match(arg).hasMatch() ||
                       (!containerCpuOption && shortContext.match(arg).hasMatch()))) {
            error = QStringLiteral("服务命令必须使用本机开发环境和本机 Docker 引擎。");
            return false;
        }
    }
    silenceConsole(process);
    process.setProgram(path);
    process.setArguments(c.arguments);
    process.setWorkingDirectory(s.directory);
    process.setProcessEnvironment(environment);
    return true;
}

QStringList sensitiveCommandValues(const Command &command, bool allEnvironment)
{
    static const QRegularExpression option(
        "^(?:[-/]+)?[\\w.-]*(?:password|passwd|pwd|token|secret|api[-_]?key|private[-_]?key|access[-_]?key|credential|authorization|cookie)"
        "[\\w.-]*(?:[=:](.*))?\\z", QRegularExpression::CaseInsensitiveOption);
    QStringList values;
    for (auto it = command.environment.cbegin(); it != command.environment.cend(); ++it)
        if (allEnvironment || option.match(it.key()).hasMatch())
            values.append(it.value());
    static const QRegularExpression userInfo(R"([A-Za-z][A-Za-z0-9+.-]*://([^/\s@]+)@)");
    for (qsizetype i = 0; i < command.arguments.size(); ++i) {
        const auto &argument = command.arguments.at(i);
        const auto found = option.match(argument);
        if (found.hasMatch()) {
            if (found.capturedStart(1) >= 0)
                values.append(found.captured(1));
            else if (argument.startsWith(u'-') || argument.startsWith(u'/')) {
                if (i + 1 < command.arguments.size())
                    values.append(command.arguments.at(i + 1));
            }
        }
        const auto auth = userInfo.match(argument);
        if (auth.hasMatch())
            values.append(auth.captured(1));
        if (!found.hasMatch() && redactLogText(argument) != argument)
            values.append(argument);
    }
    values.removeAll(QString{});
    values.removeDuplicates();
    std::sort(values.begin(), values.end(), [](const QString &a, const QString &b) { return a.size() > b.size(); });
    return values;
}

QString maskCommandValues(QString text, const QStringList &values, const QString &replacement)
{
    for (const auto &value : values)
        text.replace(value, replacement);
    return text;
}

QList<LogEntry> filterLogs(const QList<LogEntry> &entries, const QString &service,
                           const QString &level, const QString &search)
{
    QList<LogEntry> result;
    for (const auto &entry : entries) {
        if ((service.isEmpty() || entry.service == service) &&
            (level.isEmpty() || entry.level == level) &&
            (entry.text.contains(search, Qt::CaseInsensitive) || entry.name.contains(search, Qt::CaseInsensitive)))
            result.append(entry);
    }
    return result;
}

Runtime::Runtime(QObject *parent) : QObject(parent)
{
    clock.start();
    logSequence = QDateTime::currentMSecsSinceEpoch() * 1000;
    processTimer.setInterval(200);
    connect(&processTimer, &QTimer::timeout, this, &Runtime::inspectProcesses);
    connect(this, &Runtime::operationFinished, this, [this](const QString &id, bool success) {
        auto it = runs.find(id);
        if (it != runs.end() && it->jarStarting) {
            it->jarStarting = false;
            const bool rollback = std::exchange(it->jarRollingBack, false);
            const auto service = std::find_if(configured.cbegin(), configured.cend(), [&](const Service &s) { return s.id == id; });
            if (!rollback && service != configured.cend() && service->maven.value("recordDuration").toBool())
                recordMavenDuration(id, false, success, clock.elapsed() - it->jarStarted, it->error);
            if (success) {
                it->runningJar = it->stagedJar;
                it->runningJarBuiltAt = it->pendingJarBuiltAt;
                if (rollback && service != configured.cend())
                    append(*service, "INFO", QStringLiteral("已恢复上一个 JAR。"));
            } else if (it->main) {
                // The replacement passed creation but missed readiness. Stop only its owned process.
                it->main->terminate();
            }
            it->stagedJar.clear();
            if (!success && !rollback && !it->runningJar.isEmpty() && service != configured.cend()) {
                it->stagedJar = it->runningJar;
                it->pendingJarBuiltAt = it->runningJarBuiltAt;
                it->jarRollbackPending = true;
                processTimer.start();
                append(*service, "WARN", QStringLiteral("新 JAR 未就绪，正在恢复上一个 JAR。"));
            } else {
                it->mavenLock.reset();
            }
        }
        if (id == remoteOperation)
            remoteOperation.clear();
        if (batching && batchAction != Action::Build && id == batchCurrent)
            advanceBatch(success);
    });
}

void Runtime::setHistoryPath(const QString &path)
{
    historyPath = path;
    logArchive.setRoot(QFileInfo(path).absolutePath());
    QByteArray bytes;
    QString error;
    if (!readBytes(path, bytes, error))
        return;
    const auto root = QJsonDocument::fromJson(bytes).object();
    mavenHistory = root.value("maven").toObject();
    for (const auto &[name, times] : {std::pair{"builds", &buildTimes}, std::pair{"starts", &startTimes}}) {
        const auto values = root.value(name).toObject();
        for (auto i = values.constBegin(); i != values.constEnd(); ++i) {
            const auto timestamp = QDateTime::fromString(i.value().toString(), Qt::ISODateWithMs);
            if (timestamp.isValid())
                times->insert(i.key(), timestamp);
        }
    }
}

void Runtime::setOperationHistory(OperationHistory &history)
{
    operationHistory = &history;
    connect(&history, &OperationHistory::finished, this, [this](const OperationRecord &record) {
        const auto level = record.result == OperationResult::Success ? "INFO" :
            record.result == OperationResult::Failed || record.result == OperationResult::Timeout ? "ERROR" : "WARN";
        logArchive.append(record.ended.toLocalTime(), record.project, record.service, record.target, level, "operation",
            QStringLiteral("%1 · %2 · %3 毫秒").arg(record.action, operationResultText(record.result)).arg(record.durationMs));
    });
}

void Runtime::saveHistory()
{
    if (historyPath.isEmpty())
        return;
    QJsonObject root;
    if (!mavenHistory.isEmpty())
        root.insert("maven", mavenHistory);
    for (const auto &[name, times] : {std::pair{"builds", &buildTimes}, std::pair{"starts", &startTimes}}) {
        QJsonObject values;
        for (auto i = times->constBegin(); i != times->constEnd(); ++i)
            values.insert(i.key(), i.value().toUTC().toString(Qt::ISODateWithMs));
        root.insert(name, values);
    }
    QString error;
    if (!writeBytes(historyPath, QJsonDocument(root).toJson(QJsonDocument::Compact), error))
        qWarning().noquote() << error;
}

Runtime::~Runtime()
{
    closing = true;
    const auto children = findChildren<QProcess *>(QString(), Qt::FindDirectChildrenOnly);
    for (auto *process : children) {
        disconnect(process, nullptr, this, nullptr);
        if (process->state() != QProcess::NotRunning)
            process->kill();
    }
    for (auto *process : children) {
        if (process->state() != QProcess::NotRunning)
            process->waitForFinished(1000);
    }
}

void Runtime::setServices(const QList<Service> &services)
{
    const auto next = servicesById(services);
    const auto previous = servicesById(configured);
    QSet<int> changedPorts;
    for (const auto &s : configured) {
        const auto candidate = next.value(s.id);
        if (!candidate || !sameListenerBinding(s, *candidate))
            changedPorts.insert(s.port);
    }
    for (const auto &s : services) {
        const auto old = previous.value(s.id);
        if (!old || !sameListenerBinding(*old, s))
            changedPorts.insert(s.port);
    }
    for (const auto &listener : tcp.listeners) {
        if (changedPorts.contains(listener.port))
            attributions.remove(listener.pid);
    }
    configured = services;
    for (const auto &service : configured)
        restoreProcess(service);
    for (auto it = tails.begin(); it != tails.end();) {
        const auto found = std::find_if(services.cbegin(), services.cend(), [&](const Service &s) {
            return s.id == it.key() && s.logFile == it->path;
        });
        it = found == services.cend() ? tails.erase(it) : std::next(it);
    }
}

bool Runtime::sharedPort(int port) const
{
    QString project;
    for (const auto &s : configured) {
        if (s.port != port)
            continue;
        if (!project.isEmpty() && s.project != project)
            return true;
        project = s.project;
    }
    return false;
}

const Service *Runtime::listenerOwner(int port, quint32 pid) const
{
    const auto metric = metrics.constFind(pid);
    const auto dockerProxy = metric != metrics.cend() && isDockerProxy(metric->process.name);
    const Service *owner = nullptr;
    for (const auto &s : configured) {
        if (s.port != port)
            continue;
        const auto run = runs.constFind(s.id);
        if (run == runs.cend() || !run->main || run->main->exitCode())
            continue;
        if (run->main->identity().pid == pid)
            return &s;
        if (dockerProxy && s.type == "Docker") {
            if (owner)
                return nullptr;
            owner = &s;
        }
    }
    if (owner)
        return owner;
    const auto cached = attributions.constFind(pid);
    if (cached == attributions.cend() || metric == metrics.cend() ||
        cached->creation != metric->process.creation)
        return nullptr;
    const auto id = cached->services.value(port);
    const auto found = std::find_if(configured.cbegin(), configured.cend(),
        [&](const Service &s) { return s.id == id; });
    return found == configured.cend() ? nullptr : &*found;
}

void Runtime::identifyExternalListeners()
{
    if (listenerProbe || closing)
        return;
    QHash<quint32, quint64> targets;
    QStringList filters;
    for (const auto &listener : tcp.listeners) {
        const auto pid = listener.pid;
        const auto info = metrics.value(pid).process;
        if (!info.creation || targets.contains(pid) || attributions.contains(pid) ||
            !sharedPort(listener.port) || listenerOwner(listener.port, pid))
            continue;
        targets.insert(pid, info.creation);
        filters.append(QStringLiteral("ProcessId=%1").arg(pid));
    }
    if (targets.isEmpty())
        return;
    auto *probe = new QProcess(this);
    listenerProbe = probe;
    silenceConsole(*probe);
    const auto finish = [this, probe, targets] {
        probe->deleteLater();
        if (listenerProbe != probe)
            return;
        listenerProbe = nullptr;
        for (auto it = targets.cbegin(); it != targets.cend(); ++it)
            attributions.insert(it.key(), ListenerAttribution{it.value(), {}, {}});
        const auto json = QJsonDocument::fromJson(probe->readAllStandardOutput()).array();
        for (const auto &value : json) {
            const auto row = value.toObject();
            const auto pid = quint32(row.value("ProcessId").toInteger());
            auto cached = attributions.find(pid);
            if (cached == attributions.end() || !targets.contains(pid) ||
                row.value("Creation").toString().toULongLong() / 10 != cached->creation / 10)
                continue;
            const auto command = QDir::fromNativeSeparators(row.value("CommandLine").toString());
            if (command.contains("/idea_rt.jar", Qt::CaseInsensitive))
                cached->launcher = QStringLiteral("IntelliJ IDEA");
            const auto executable = QDir::fromNativeSeparators(metrics.value(pid).process.executable);
            for (const auto &listener : tcp.listeners) {
                if (listener.pid != pid)
                    continue;
                QString owner;
                for (const auto &s : configured) {
                    const auto &workspace = s.repository.isEmpty() ? s.directory : s.repository;
                    if (s.port != listener.port ||
                        (!referencesDirectory(executable, workspace) && !referencesDirectory(command, workspace)))
                        continue;
                    if (!owner.isEmpty()) {
                        owner.clear();
                        break;
                    }
                    owner = s.id;
                }
                if (!owner.isEmpty())
                    cached->services.insert(listener.port, owner);
            }
        }
        sample();
    };
    connect(probe, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), this, finish);
    connect(probe, &QProcess::errorOccurred, this, [finish](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            finish();
    });
    QTimer::singleShot(10000, probe, [probe] { if (probe->state() != QProcess::NotRunning) probe->kill(); });
    const auto command = QStringLiteral(
        "[Console]::OutputEncoding=[Text.Encoding]::UTF8;"
        "$rows=@(Get-CimInstance Win32_Process -Filter '%1' | Select-Object ProcessId,CommandLine,"
        "@{Name='Creation';Expression={$_.CreationDate.ToFileTimeUtc().ToString()}});"
        "ConvertTo-Json -InputObject $rows -Compress").arg(filters.join(" OR "));
    probe->start(windowsPowerShell(), {"-NoProfile", "-NonInteractive", "-Command", command});
}

ServiceStatus Runtime::status(const Service &s) const
{
    ServiceStatus result;
    result.builtAt = buildTimes.value(s.id);
    result.startedAt = startTimes.value(s.id);
    const auto it = runs.constFind(s.id);
    if (s.canBuild()) {
        result.buildState = it == runs.cend() ? BuildState::Ready : it->buildState;
        if (it != runs.cend())
            result.buildError = it->buildError;
        if (result.buildState == BuildState::Ready && result.builtAt.isValid())
            result.buildState = BuildState::Succeeded;
    }
    if (s.maven.value("recordDuration").toBool()) {
        const auto history = mavenHistory.value(s.id).toObject();
        QStringList details;
        for (const auto &[key, label] : {std::pair{"build", QStringLiteral("构建")}, std::pair{"ready", QStringLiteral("就绪")}}) {
            const auto timing = history.value(key).toObject();
            const auto successful = timing.value("successful").toInteger();
            const auto failed = timing.value("failed").toInteger();
            if (!successful && !failed)
                continue;
            details << QStringLiteral("%1 · 最近 %2 ms · 平均 %3 ms · 成功 %4 / 失败 %5")
                .arg(label).arg(timing.value("lastMs").toInteger())
                .arg(timing.value("totalMs").toInteger() / (successful + failed)).arg(successful).arg(failed);
            const auto reason = timing.value("failure").toString();
            if (!reason.isEmpty())
                details << reason;
        }
        if (it != runs.cend() && it->main && it->runningJarBuiltAt.isValid())
            details << QStringLiteral("运行 JAR 构建时间 %1").arg(it->runningJarBuiltAt.toLocalTime().toString(Qt::ISODate));
        if (history.contains("build"))
            details << QStringLiteral("编译及打包分项不可用");
        result.mavenDetails = details.join(u'\n');
    }
    if (it != runs.cend()) {
        result.active = bool(it->main);
        result.busy = it->auxiliary || it->commandProcess || it->mavenLock || it->jarStarting || it->stopping || it->restartChecking;
        if (result.active)
            result.pid = it->main->identity().pid;
    }
    for (const auto &listener : tcp.listeners) {
        if (s.port && listener.port == s.port && !result.listeners.contains(listener.pid))
            result.listeners.append(listener.pid);
    }
    if (!s.windowsService.isEmpty()) {
        const auto system = windowsStates.value(s.windowsService);
        const auto state = system.state;
        result.active = state == WindowsServiceState::Running;
        result.busy = result.busy || state == WindowsServiceState::Starting || state == WindowsServiceState::Stopping ||
                      (it != runs.cend() && it->windowsAction.has_value());
        result.starting = state == WindowsServiceState::Starting ||
                          (it != runs.cend() && it->windowsAction && *it->windowsAction != Action::Stop);
        if (state == WindowsServiceState::Unavailable)
            result.error = QStringLiteral("无法读取 Windows 服务 %1。").arg(s.windowsService);
        else if (it != runs.cend())
            result.error = it->error;
        result.failed = !result.error.isEmpty();
        if (result.starting)
            result.state = QStringLiteral("启动中");
        else if (result.busy)
            result.state = QStringLiteral("停止中");
        else if (result.failed)
            result.state = QStringLiteral("命令失败");
        else if (result.active)
            result.state = result.listeners.isEmpty() ? QStringLiteral("等待监听") : QStringLiteral("运行中");
        else if (state == WindowsServiceState::Paused)
            result.state = QStringLiteral("服务已暂停");
        else
            result.state = QStringLiteral("已停止");
        result.starting = result.starting || (result.active && result.listeners.isEmpty() && !result.failed);
        result.pid = system.pid;
        if (state == WindowsServiceState::Starting || state == WindowsServiceState::Stopping ||
            (it != runs.cend() && it->windowsAction)) {
            result.health = ServiceHealth::Transitioning;
        } else if (result.failed && (state != WindowsServiceState::Unavailable ||
                                    (it != runs.cend() && !it->error.isEmpty()))) {
            result.health = ServiceHealth::Fault;
        } else if (result.active) {
            if (!s.port || (tcp.complete && result.pid && result.listeners.contains(result.pid))) {
                result.health = ServiceHealth::Ready;
            } else if (tcp.complete) {
                result.health = ServiceHealth::Fault;
                result.state = result.listeners.isEmpty() ? QStringLiteral("未监听") : QStringLiteral("端口被占用");
                result.healthDetail = QStringLiteral("Windows 服务进程未监听配置的端口 %1。").arg(s.port);
            } else {
                result.state = QStringLiteral("监听待确认");
                result.healthDetail = QStringLiteral("暂时无法确认本机 TCP 监听状态。");
            }
        }
    } else {
        const bool contested = s.port && sharedPort(s.port);
        if (result.active)
            result.source = s.project + QStringLiteral(" · pmc");
        QStringList sources;
        for (const auto pid : result.listeners) {
            const auto owner = listenerOwner(s.port, pid);
            if (owner && owner->id != s.id && owner->project != s.project)
                result.portBlocked = true;
            else if (!owner && contested)
                result.portBlocked = true;
            const auto metric = metrics.value(pid).process;
            const auto cached = attributions.value(pid);
            const auto observed = cached.creation == metric.creation && !cached.launcher.isEmpty()
                ? cached.launcher : metric.name;
            const bool managed = owner && runs.value(owner->id).main;
            const auto launcher = managed ? QStringLiteral("pmc") :
                (observed.isEmpty() ? QStringLiteral("外部") : observed);
            const auto project = owner ? owner->project :
                (contested ? QStringLiteral("归属待确认") : QStringLiteral("外部进程"));
            const auto source = project + QStringLiteral(" · ") + launcher;
            if (!sources.contains(source))
                sources.append(source);
        }
        if (!sources.isEmpty() && (!result.active || result.portBlocked))
            result.source = sources.join(QStringLiteral(" / "));
        result.external = !result.portBlocked && !result.active && !result.listeners.isEmpty();
        result.starting = it != runs.cend() && it->pendingStart;
        if (it != runs.cend())
            result.error = it->error;
        result.failed = !result.error.isEmpty() && !result.external;
    }
    if (!s.windowsService.isEmpty() && result.active)
        result.source = QStringLiteral("Windows 服务 · %1").arg(s.windowsService);
    if ((result.external || result.portBlocked) && !result.active && result.listeners.size() == 1)
        result.pid = result.listeners.constFirst();
    const auto metric = metrics.constFind(result.pid);
    const auto system = windowsStates.value(s.windowsService).state;
    const bool live = result.active || result.external || system == WindowsServiceState::Paused;
    if (live && !result.portBlocked && s.type != "Docker" && metric != metrics.cend() && !isDockerProxy(metric->process.name)) {
        result.cpu = metric->cpu;
        result.memory = metric->process.memory;
    }
    if (!s.windowsService.isEmpty())
        return result;
    if (result.portBlocked) {
        result.state = QStringLiteral("端口被占用");
        if (!result.active)
            result.startedAt = {};
    } else if (s.observe)
        result.state = result.listeners.isEmpty() ? QStringLiteral("观察 · 无监听") : QStringLiteral("外部监听");
    else if (it != runs.cend() && it->stopping)
        result.state = QStringLiteral("停止中");
    else if (it != runs.cend() && it->pendingStart)
        result.state = s.readinessPath.isEmpty() || !result.listeners.contains(result.pid)
            ? QStringLiteral("等待监听") : QStringLiteral("等待 HTTP 就绪");
    else if (result.failed)
        result.state = QStringLiteral("命令失败");
    else if (result.active && checksDockerHealth(s) && !it->healthy)
        result.state = QStringLiteral("容器健康检查未通过");
    else if (result.active)
        result.state = QStringLiteral("运行中");
    else if (result.external)
        result.state = QStringLiteral("外部监听");
    else
        result.state = QStringLiteral("已停止");
    if (it != runs.cend() && (it->stopping || it->pendingStart)) {
        result.health = ServiceHealth::Transitioning;
    } else if (result.failed || result.portBlocked) {
        result.health = ServiceHealth::Fault;
    } else if (result.active && !s.observe) {
        const bool ownsListener = std::any_of(result.listeners.cbegin(), result.listeners.cend(), [&](quint32 pid) {
            const auto owner = s.type == "Docker" ? listenerOwner(s.port, pid) : nullptr;
            return pid == result.pid || (owner && owner->id == s.id);
        });
        if (checksDockerHealth(s) && !it->healthy) {
            result.health = ServiceHealth::Fault;
        } else if (!s.port || (tcp.complete && ownsListener)) {
            result.health = ServiceHealth::Ready;
        } else if (tcp.complete) {
            result.health = ServiceHealth::Fault;
            result.state = result.listeners.isEmpty() ? QStringLiteral("监听已丢失") : QStringLiteral("端口被占用");
            result.healthDetail = QStringLiteral("托管进程未监听配置的端口 %1。").arg(s.port);
        } else {
            result.state = QStringLiteral("监听待确认");
        }
    }
    if (result.external)
        result.healthDetail = QStringLiteral("检测到外部监听，就绪状态未确认。");
    else if (s.port && !tcp.complete && result.health == ServiceHealth::Inactive)
        result.healthDetail = QStringLiteral("暂时无法确认本机 TCP 监听状态。");
    return result;
}

std::optional<ExternalProcess> Runtime::externalProcess(const Service &s) const
{
    if (closing || batching || !tcp.complete || std::find(configured.cbegin(), configured.cend(), s) == configured.cend())
        return {};
    const auto state = status(s);
    if (!state.external || state.busy || !state.pid || state.pid == GetCurrentProcessId())
        return {};
    for (const auto &entry : configured) {
        const auto other = status(entry);
        const bool usesPid = other.pid == state.pid || other.listeners.contains(state.pid);
        if (usesPid && (entry.type == "Docker" || !entry.windowsService.isEmpty() ||
                        entry.mysqlRole == "local" || entry.mysqlRole == "docker" || other.active || other.busy))
            return {};
    }
    const auto metric = metrics.constFind(state.pid);
    if (metric == metrics.cend() || !metric->process.creation || metric->process.name.isEmpty() ||
        isDockerProxy(metric->process.name))
        return {};
    return ExternalProcess{state.pid, metric->process.creation, metric->process.name};
}

QString Runtime::endExternalProcess(const Service &s, const ExternalProcess &target)
{
    if (controlsSuspended)
        return QStringLiteral("配置正在写入，请稍后重试。");
    sample();
    const auto current = externalProcess(s);
    const auto error = current && *current == target ? endListeningProcess(s.port, target)
        : QStringLiteral("服务或监听进程已变更，或该进程受保护。请检查当前状态。");
    sample();
    if (error.isEmpty()) {
        append(s, "INFO", QStringLiteral("已结束外部进程 %1（PID %2，TCP %3）。")
            .arg(target.name).arg(target.pid).arg(s.port));
        if (!status(s).listeners.isEmpty())
            append(s, "WARN", QStringLiteral("端口 %1 目前仍有监听，请检查原工具是否自动重启了服务。").arg(s.port));
    } else {
        append(s, "WARN", error);
    }
    return error;
}

void Runtime::request(const Service &s, Action action)
{
    if (!controlsSuspended && s.id != remoteOperation)
        execute(s, action);
}

quint64 Runtime::track(const Service &s, const QString &action)
{
    return operationHistory ? operationHistory->start(action, s.project + QStringLiteral(" / ") + s.name, s.project, s.id) : 0;
}

void Runtime::finishTracked(quint64 &operation, OperationResult result)
{
    const auto id = std::exchange(operation, 0);
    if (operationHistory && id)
        operationHistory->finish(id, result);
}

void Runtime::finishLifecycle(const Service &s, bool success, OperationResult failure)
{
    auto &run = runs[s.id];
    if (run.launchTimer.isValid()) {
        append(s, success ? "INFO" : "WARN", QStringLiteral("启动进程至%1：%2 ms")
            .arg(success ? (checksDockerHealth(s) ? QStringLiteral("容器健康") :
                !s.readinessPath.isEmpty() ? QStringLiteral("确认 HTTP 就绪") :
                s.port ? QStringLiteral("确认本机 TCP 监听") : QStringLiteral("创建进程"))
                : QStringLiteral("启动失败")).arg(run.launchTimer.elapsed()));
        run.launchTimer.invalidate();
    }
    finishTracked(run.serviceOperation, success ? OperationResult::Success : failure);
    emit operationFinished(s.id, success);
}

bool Runtime::canRequestRemote(const Service &s) const
{
    return !controlsSuspended && !closing && remoteOperation.isEmpty() && !reloadBusy() &&
        std::find(configured.cbegin(), configured.cend(), s) != configured.cend();
}

void Runtime::requestRemote(const Service &s, Action action)
{
    if (!canRequestRemote(s) || action == Action::Build || (action == Action::Restart && s.restart.present()))
        return;
    remoteOperation = s.id;
    execute(s, action);
}

void Runtime::requestMavenBuild(const Service &s, MavenBuild mode)
{
    if (!controlsSuspended && !batching && remoteOperation.isEmpty() && s.type == "Java" && s.maven.value("enabled").toBool())
        execute(s, Action::Build, mode);
}

void Runtime::requestMavenJar(const Service &s, bool restart, std::optional<MavenBuild> build)
{
    if (controlsSuspended || batching || closing || !remoteOperation.isEmpty() || !s.canBuild() ||
        s.type != "Java" || !s.maven.value("enabled").toBool() || s.maven.value("jar").toString().isEmpty())
        return;
    auto &run = runs[s.id];
    if (run.stopping || run.pendingStart || run.auxiliary || run.commandProcess || run.mavenLock || run.restartChecking)
        return;
    if (run.main && !restart && !build)
        return;
    run.buildOperation = track(s, build
        ? (*build == MavenBuild::Incremental ? QStringLiteral("增量构建并启动 JAR") : QStringLiteral("完整构建并启动 JAR"))
        : restart ? QStringLiteral("重启已有 JAR") : QStringLiteral("启动已有 JAR"));
    if (run.main && run.runningJar.isEmpty()) {
        append(s, "WARN", QStringLiteral("当前进程缺少可回退的 JAR。请先停止并通过「启动已有 JAR」托管。"));
        finishTracked(run.buildOperation, OperationResult::Failed);
        return;
    }

    QString error;
    Command command;
    const auto artifact = mavenJarPath(s);
    if (!s.port || !jarLaunchCommand(s, artifact, command, error)) {
        finishBuild(s, false, error.isEmpty() ? QStringLiteral("JAR 操作需要配置用于就绪检查的 TCP 端口。") : error);
        return;
    }
    if (build) {
        MavenInvocation invocation;
        if (!prepareMavenInvocation(s, *build, invocation, error)) {
            finishBuild(s, false, error);
            return;
        }
        run.jarAfterBuild = true;
        run.mavenReuseAllowed = *build == MavenBuild::Incremental && !s.maven.value("parallelEnabled").toBool();
        run.mavenReuseModule = run.mavenReuseAllowed ? mavenJarModule(s) : QString{};
        startMavenBuild(s, invocation);
        if (!run.mavenBuild)
            run.jarAfterBuild = false;
        return;
    }
    const auto root = mavenReactor(s, error);
    if (!root.isEmpty())
        run.mavenLock = MavenLock::acquire(root, error);
    if (!run.mavenLock) {
        append(s, "ERROR", error);
        finishTracked(run.buildOperation, OperationResult::Failed);
        return;
    }
    if (!stageJar(s, error)) {
        run.mavenLock.reset();
        append(s, "ERROR", error);
        finishTracked(run.buildOperation, OperationResult::Failed);
        return;
    }
    append(s, "INFO", QStringLiteral("使用现有 JAR（%1）。未编译的变更不会生效。")
           .arg(run.pendingJarBuiltAt.toLocalTime().toString(Qt::ISODate)));
    switchJar(s);
}

void Runtime::execute(const Service &s, Action action, MavenBuild mode, bool continued)
{
    if (closing)
        return;
    auto operation = continued ? 0 : track(s, mode == MavenBuild::Incremental ? QStringLiteral("增量构建") :
        mode == MavenBuild::Full ? QStringLiteral("完整构建") : actionName(action));
    const auto reject = [&](const QString &error) {
        finishTracked(continued ? runs[s.id].serviceOperation : operation, OperationResult::Failed);
        append(s, "WARN", error);
        emit operationFinished(s.id, false);
    };
    if (action == Action::Build && s.canBuild()) {
        auto &run = runs[s.id];
        if (run.buildState == BuildState::Building) {
            reject(QStringLiteral("服务构建正在执行。"));
            return;
        }
        run.buildOperation = operation;
        if (run.stopping || run.auxiliary || run.commandProcess || run.mavenLock || run.jarStarting || run.restartChecking || run.startCancelled) {
            finishBuild(s, false, QStringLiteral("服务操作正在执行。"));
            return;
        }
        const bool install = mode == MavenBuild::Default && s.maven.value("installLocally").toBool();
        if (mode == MavenBuild::Default && s.developmentEnabled() && !install) {
            startMavenDevelopment(s, false);
            return;
        }
        MavenInvocation maven;
        QString error;
        if (!prepareMavenInvocation(s, mode, maven, error)) {
            finishBuild(s, false, error);
            return;
        }
        if (install && !maven.native && s.build.environment.value("PMC_LOCAL_MAVEN_GOAL") != "install") {
            finishBuild(s, false, QStringLiteral("当前构建命令不支持本地 Maven install。请关闭安装开关，或配置兼容的 Maven 构建。"));
            return;
        }
        if (install)
            append(s, "INFO", QStringLiteral("Maven 构建目标：install（本地仓库）"));
        if (!maven.root.isEmpty()) {
            startMavenBuild(s, maven);
            return;
        }
        if (s.type == "Java" && !s.repository.isEmpty() &&
            std::any_of(configured.cbegin(), configured.cend(), [&](const Service &other) {
                return other.id != s.id && other.type == "Java" && other.repository == s.repository &&
                       status(other).buildState == BuildState::Building;
            })) {
            finishBuild(s, false, QStringLiteral("同一 Maven 工作区有构建在执行，请等待它完成。"));
            return;
        }
        runCommand(s, s.build, Action::Build);
        return;
    }
    if (!s.windowsService.isEmpty()) {
        if (runs[s.id].windowsAction) {
            reject(QStringLiteral("Windows 服务操作正在执行。"));
            return;
        }
        runs[s.id].serviceOperation = operation;
        requestWindowsService(s, action);
        return;
    }
    if (s.observe) {
        reject(QStringLiteral("观察服务仅允许读取本机监听信息。"));
        return;
    }
    auto &run = runs[s.id];
    if (run.stopping || run.auxiliary || run.commandProcess || run.mavenLock || run.jarStarting || run.restartChecking || run.startCancelled) {
        reject(QStringLiteral("服务操作正在执行。"));
        return;
    }
    if (s.mysqlRole == "docker" && (action == Action::Stop || action == Action::Restart) &&
        std::any_of(configured.cbegin(), configured.cend(), [&](const Service &client) {
            return client.project == s.project && client.mysqlRole == "client" && status(client).active;
        })) {
        reject(QStringLiteral("请先停止使用此数据库的后端服务。"));
        return;
    }
    if (s.project == sharedServicesProject && s.port && (action == Action::Stop || action == Action::Restart)) {
        for (const auto &client : configured) {
            if (client.requiresPort != s.port)
                continue;
            const auto state = status(client);
            if (state.active || state.external) {
                reject(QStringLiteral("请先停止依赖此端口的 %1 / %2。").arg(client.project, client.name));
                return;
            }
        }
    }
    if (action == Action::Build) {
        reject(QStringLiteral("请先设置构建程序。"));
        return;
    }
    if (!continued && run.pendingStart) {
        if (action == Action::Start) {
            finishTracked(operation, OperationResult::Skipped);
            return;
        }
        if (action == Action::Restart && s.restart.present()) {
            reject(QStringLiteral("独立重启需要已就绪的本机托管进程及其监听归属。"));
            return;
        }
        finishTracked(run.serviceOperation, OperationResult::Cancelled);
    }
    if (!continued)
        run.serviceOperation = operation;
    run.error.clear();
    if (s.developmentEnabled() && (action == Action::Restart || (action == Action::Start && !run.main && !run.pendingStart))) {
        if (run.pendingStart || (run.main && run.runningJar.isEmpty())) {
            run.error = QStringLiteral("当前进程还无法回退。请先完成启动，或停止后再首次启动开发模式。");
            append(s, "WARN", run.error);
            finishLifecycle(s, false);
            return;
        }
        run.buildOperation = std::exchange(run.serviceOperation, 0);
        startMavenDevelopment(s, true);
        return;
    }
    switch (action) {
    case Action::Start:
        if (!run.main)
            start(s);
        else if (!run.pendingStart)
            finishLifecycle(s, true);
        break;
    case Action::Build:
        break;
    case Action::Restart:
        if (s.restart.present()) {
            restartCustom(s);
            break;
        }
        run.restarting = bool(run.main);
        if (!run.restarting) {
            start(s);
            break;
        }
        [[fallthrough]];
    case Action::Stop:
        stop(s);
        break;
    }
}

void Runtime::finishWindowsService(const Service &s, const QString &error)
{
    auto &run = runs[s.id];
    run.windowsAction.reset();
    run.error = error;
    append(s, error.isEmpty() ? "INFO" : "ERROR",
           error.isEmpty() ? QStringLiteral("Windows 服务操作完成。") : error);
    finishLifecycle(s, error.isEmpty());
    emit changed();
}

void Runtime::requestWindowsService(const Service &s, Action action)
{
    auto &run = runs[s.id];
    const auto problem = validate(s);
    const auto system = windowsServiceStatus(s.windowsService);
    const auto state = system.state;
    windowsStates.insert(s.windowsService, system);
    if (!problem.isEmpty() || action == Action::Build || state == WindowsServiceState::Unavailable) {
        finishWindowsService(s, problem.isEmpty() ? QStringLiteral("无法执行此 Windows 服务操作。") : problem);
        return;
    }
    if ((action == Action::Start && state == WindowsServiceState::Running && !status(s).listeners.isEmpty()) ||
        (action == Action::Stop && state == WindowsServiceState::Stopped)) {
        finishWindowsService(s, {});
        return;
    }
    const auto verb = action == Action::Start ? "Start" : action == Action::Stop ? "Stop" : "Restart";
    const auto target = action == Action::Stop ? "Stopped" : "Running";
    const auto script = QStringLiteral(
        "try { %1-Service -Name '%2' -ErrorAction Stop; "
        "(Get-Service -Name '%2' -ErrorAction Stop).WaitForStatus('%3', [TimeSpan]::FromSeconds(40)); "
        "exit 0 } catch { exit 1 }").arg(verb, s.windowsService, target);
    const auto body = QByteArray(reinterpret_cast<const char *>(script.utf16()), script.size() * 2).toBase64();
    const auto command = QStringLiteral(
        "try { $p = Start-Process -FilePath '%1' -ArgumentList '-NoProfile','-NonInteractive','-EncodedCommand','%2' "
        "-Verb RunAs -WindowStyle Hidden -Wait -PassThru -ErrorAction Stop; exit $p.ExitCode } "
        "catch { [Console]::Error.WriteLine($_.Exception.Message); exit 2 }")
        .arg(windowsPowerShell(), QString::fromLatin1(body));
    const auto encoded = QByteArray(reinterpret_cast<const char *>(command.utf16()), command.size() * 2).toBase64();
    auto *process = new QProcess(this);
    QString error;
    if (!prepareProcess(*process, s, {windowsPowerShell(), {"-NoProfile", "-NonInteractive", "-EncodedCommand",
                                                         QString::fromLatin1(encoded)}}, error)) {
        process->deleteLater();
        finishWindowsService(s, error);
        return;
    }
    run.error.clear();
    run.windowsAction = action;
    run.auxiliary = process;
    append(s, "INFO", QStringLiteral("正在操作 Windows 服务 %1。").arg(s.windowsService));
    connect(process, &QProcess::finished, this, [=, this](int code, QProcess::ExitStatus exit) {
        readOutput(process, s, true);
        auto &current = runs[s.id];
        current.auxiliary = nullptr;
        process->deleteLater();
        if (code || exit != QProcess::NormalExit) {
            finishWindowsService(s, QStringLiteral("Windows 服务 %1 操作失败，退出码 %2。")
                                 .arg(s.windowsService).arg(code));
            return;
        }
        current.readyDeadline = clock.elapsed() + 45000;
        sample();
    });
    connect(process, &QProcess::errorOccurred, this, [=, this](QProcess::ProcessError problem) {
        if (problem != QProcess::FailedToStart)
            return;
        runs[s.id].auxiliary = nullptr;
        finishWindowsService(s, process->errorString());
        process->deleteLater();
    });
    process->start();
    emit changed();
}

void Runtime::start(const Service &s)
{
    auto &run = runs[s.id];
    if (run.jarStarting) {
        run.jarStarted = clock.elapsed();
        run.error.clear();
    }
    auto command = s.start;
    if (run.jarStarting && !jarLaunchCommand(s, run.stagedJar, command, run.error)) {
        append(s, "ERROR", run.error);
        finishLifecycle(s, false);
        return;
    }
    if (s.requiresPort) {
        tcp = tcpListeners();
        const bool ready = tcp.complete && std::any_of(tcp.listeners.cbegin(), tcp.listeners.cend(),
            [&](const Listener &listener) { return listener.port == s.requiresPort; });
        if (!ready) {
            run.error = QStringLiteral("依赖端口 %1 尚未监听，请先启动对应中间件。").arg(s.requiresPort);
            append(s, "ERROR", run.error);
            emit changed();
            finishLifecycle(s, false);
            return;
        }
    }
    if (s.mysqlRole == "client") {
        tcp = tcpListeners();
        auto provider = std::find_if(configured.cbegin(), configured.cend(), [&](const Service &db) {
            return db.project == s.project && db.port == s.mysqlPort &&
                   (db.mysqlRole == "local" || db.mysqlRole == "docker");
        });
        if (provider == configured.cend()) {
            provider = std::find_if(configured.cbegin(), configured.cend(), [&](const Service &db) {
                return db.project == sharedServicesProject && db.port == s.mysqlPort && db.mysqlRole == "local";
            });
        }
        const auto db = provider == configured.cend() ? ServiceStatus{} : status(*provider);
        if (provider == configured.cend() || !tcp.complete || db.listeners.isEmpty() ||
            (!provider->windowsService.isEmpty() && !db.active) ||
            (provider->mysqlRole == "docker" && (!db.active || db.busy || !runs.value(provider->id).healthy))) {
            run.error = QStringLiteral("所选 MySQL 尚未就绪，请先启动数据库。");
            append(s, "ERROR", run.error);
            emit changed();
            finishLifecycle(s, false);
            return;
        }
        command.arguments.append("--MYSQL_HOST=127.0.0.1");
        command.arguments.append(QStringLiteral("--MYSQL_PORT=%1").arg(s.mysqlPort));
    }
    if (s.type == "Docker" && !s.stop.present()) {
        run.error = QStringLiteral("请为 Docker 服务配置停止命令。");
        append(s, "ERROR", run.error);
        emit changed();
        finishLifecycle(s, false);
        return;
    }
    if (s.port) {
        tcp = tcpListeners();
        const auto used = std::any_of(tcp.listeners.cbegin(), tcp.listeners.cend(),
                                      [&](const Listener &l) { return l.port == s.port; });
        if (!tcp.complete || used) {
            const auto source = used ? status(s).source : QString{};
            run.error = !used ? QStringLiteral("无法完整读取本机 TCP 监听表。")
                : source.isEmpty() ? QStringLiteral("端口 %1 已有监听。").arg(s.port)
                : QStringLiteral("端口 %1 已被 %2 占用。").arg(s.port).arg(source);
            append(s, "WARN", run.error);
            emit changed();
            finishLifecycle(s, false);
            return;
        }
    }
    const auto failed = [&] {
        append(s, "ERROR", run.error);
        emit changed();
        finishLifecycle(s, false);
    };
    QProcess prepared;
    if (!prepareProcess(prepared, s, command, run.error)) {
        failed();
        return;
    }
    const QDir directory(processDirectory(s));
    if (historyPath.isEmpty() || !localPathWithoutLinks(directory.absolutePath()) || !QDir().mkpath(directory.absolutePath())) {
        run.error = QStringLiteral("无法建立本机服务状态目录。");
        failed();
        return;
    }
    const auto record = directory.filePath("process.json");
    if (QFileInfo::exists(record)) {
        run.error = QStringLiteral("此服务仍有进程记录。请重新打开管理端以重新识别该进程。");
        failed();
        return;
    }
    const bool captureOutput = sensitiveCommandValues(command, false).isEmpty();
    const auto capture = captureOutput ? QUuid::createUuid().toString(QUuid::Id128) : QString{};
    run.stdoutTail = {captureOutput ? directory.filePath("stdout-" + capture + ".log") : QString{}, 0};
    run.stderrTail = {captureOutput ? directory.filePath("stderr-" + capture + ".log") : QString{}, 0};
    if (captureOutput) {
        const auto metadata = directory.filePath("log-service.json");
        QString trackingProblem;
        if (!localPathWithoutLinks(metadata) || !writeBytes(metadata, QJsonDocument(QJsonObject{
                {"id", s.id}, {"project", s.project}, {"name", s.name}}).toJson(QJsonDocument::Compact), trackingProblem)) {
            run.error = QStringLiteral("无法登记本机服务日志。");
            failed();
            return;
        }
    }
    bool saved = false;
    run.launchTimer.start();
    run.main = ManagedProcess::start(prepared, run.stdoutTail.path, run.stderrTail.path, [&](const auto &identity) {
        const QJsonObject data{{"pid", qint64(identity.pid)}, {"creation", QString::number(identity.creation)},
                               {"executable", identity.executable}, {"jar", run.stagedJar},
                               {"jarBuiltAt", run.pendingJarBuiltAt.toString(Qt::ISODateWithMs)},
                               {"captureOutput", captureOutput}, {"capture", capture}};
        saved = writeBytes(record, QJsonDocument(data).toJson(QJsonDocument::Compact), run.error);
        return saved;
    }, run.error);
    if (!run.main) {
        if (saved)
            QFile::remove(record);
        failed();
        return;
    }
    if (!run.jarStarting) {
        run.runningJar.clear();
        run.runningJarBuiltAt = {};
    }
    run.pendingStart = s.port > 0;
    run.newStart = run.pendingStart;
    run.healthy = false;
    run.nextHealthProbe = 0;
    run.readyDeadline = clock.elapsed() + startupTimeout(s);
    startTimes.insert(s.id, processStartedAt(run.main->identity().creation));
    saveHistory();
    processTimer.start();
    append(s, "INFO", QStringLiteral("启动 PID %1").arg(run.main->identity().pid));
    if (!captureOutput)
        append(s, "INFO", QStringLiteral("启动命令含敏感值，已关闭此进程的标准输出及错误日志采集。"));
    if (!run.pendingStart)
        finishLifecycle(s, true);
    emit changed();
}

static bool ownsRestartTarget(const Service &s, const std::shared_ptr<ManagedProcess> &owner)
{
    if (!owner || owner->exitCode())
        return false;
    if (!s.port)
        return true;
    const auto listeners = tcpListeners();
    bool owned = false;
    for (const auto &listener : listeners.listeners) {
        if (listener.port == s.port) {
            if (listener.pid != owner->identity().pid)
                return false;
            owned = true;
        }
    }
    return listeners.complete && owned;
}

void Runtime::restartCustom(const Service &s)
{
    auto &run = runs[s.id];
    if (s.type == "Docker" || run.pendingStart || !ownsRestartTarget(s, run.main)) {
        finishCustomRestart(s, QStringLiteral("独立重启需要已就绪的本机托管进程及其监听归属。"));
        return;
    }
    run.restartChecking = true;
    runCommand(s, s.restart, Action::Restart);
}

void Runtime::verifyCustomRestart(const Service &s)
{
    const auto &run = runs[s.id];
    if (!run.main || run.main->exitCode()) {
        finishCustomRestart(s, QStringLiteral("原托管进程已退出，无法确认新进程归属。"));
    } else if (ownsRestartTarget(s, run.main)) {
        finishCustomRestart(s, {});
    } else if (clock.elapsed() >= run.restartDeadline) {
        finishCustomRestart(s, QStringLiteral("原托管进程未恢复本机端口监听。"), OperationResult::Timeout);
    }
}

void Runtime::finishCustomRestart(const Service &s, const QString &error, OperationResult failure)
{
    auto &run = runs[s.id];
    run.restartChecking = false;
    run.restartDeadline = 0;
    run.error = error;
    append(s, error.isEmpty() ? "INFO" : "ERROR",
           error.isEmpty() ? QStringLiteral("独立重启完成，已核验托管进程和监听。") : error);
    finishLifecycle(s, error.isEmpty(), failure);
    emit changed();
}

void Runtime::stop(const Service &s)
{
    auto &run = runs[s.id];
    if (!run.main) {
        if (s.port && !status(s).listeners.isEmpty())
            append(s, "INFO", QStringLiteral("已跳过外部监听进程。"));
        finishLifecycle(s, true);
        return;
    }
    run.pendingStart = false;
    run.newStart = false;
    run.launchTimer.invalidate();
    if (run.readinessProbe)
        std::exchange(run.readinessProbe, nullptr)->abort();
    if (run.healthProbe)
        run.healthProbe->kill();
    run.stopping = true;
    run.stopFailed = false;
    run.stopTimer.start();
    if (s.stop.present())
        runCommand(s, s.stop, Action::Stop);
    else
        finishStop(s);
    emit changed();
}

void Runtime::finishStop(const Service &s)
{
    auto &run = runs[s.id];
    if (run.commandProcess)
        return;
    if (run.stopFailed) {
        run.stopTimer.invalidate();
        run.stagedJar.clear();
        run.mavenLock.reset();
        run.stopping = false;
        run.restarting = false;
        finishLifecycle(s, false);
        return;
    }
    if (run.main) {
        const auto process = run.main;
        const auto closePosted = process->requestClose();
        if (!closePosted && !s.stop.present() && process->terminate())
            return;
        QTimer::singleShot(1500, this, [this, s, process] {
            auto &current = runs[s.id];
            if (current.main != process || process->terminate())
                return;
            current.stopFailed = true;
            current.error = QStringLiteral("无法停止托管进程 PID %1。").arg(process->identity().pid);
            append(s, "ERROR", current.error);
            finishStop(s);
            emit changed();
        });
        return;
    }
    if (run.stopTimer.isValid()) {
        append(s, "INFO", QStringLiteral("等待旧进程退出：%1 ms").arg(run.stopTimer.elapsed()));
        run.stopTimer.invalidate();
    }
    if (!run.stagedJar.isEmpty()) {
        run.stopping = false;
        run.jarStarting = true;
        start(s);
    } else if (std::exchange(run.restarting, false)) {
        QTimer::singleShot(0, this, [=, this] {
            runs[s.id].stopping = false;
            execute(s, Action::Start, MavenBuild::Default, true);
        });
    } else {
        run.stopping = false;
        finishLifecycle(s, true);
    }
}

void Runtime::runCommand(const Service &s, const Command &command, Action action)
{
    auto &run = runs[s.id];
    QProcess prepared;
    QString problem;
    if (prepareProcess(prepared, s, command, problem)) {
        run.commandProcess = ManagedProcess::start(prepared, {}, {}, [](const ProcessIdentity &) { return true; },
                                                   problem, ManagedProcess::Mode::SeparateOutput);
    }
    if (!run.commandProcess) {
        finishCommand(s, action, false, problem);
        return;
    }
    run.commandAction = action;
    run.commandOutput.clear();
    run.commandErrors.clear();
    run.commandCancelled = false;
    run.commandTimedOut = false;
    run.commandDeadline = action == Action::Build ? 0 : clock.elapsed() + (s.type == "Docker" ? 135000 : 15000);
    if (action == Action::Build) {
        run.buildState = BuildState::Building;
        run.buildError.clear();
        append(s, "INFO", QStringLiteral("开始构建。"));
        const auto threads = command.environment.value("PMC_LOCAL_MAVEN_THREADS");
        if (!threads.isEmpty())
            append(s, "INFO", QStringLiteral("已向 Maven 包装命令传入线程数：%1").arg(threads));
    } else if (action == Action::Restart) {
        append(s, "INFO", QStringLiteral("执行独立重启命令，托管 PID %1。").arg(run.main->identity().pid));
    }
    processTimer.start();
    emit changed();
}

void Runtime::finishCommand(const Service &s, Action action, bool success, const QString &message)
{
    auto &run = runs[s.id];
    if (action == Action::Build) {
        finishBuild(s, success, message);
    } else if (action == Action::Restart) {
        if (success)
            run.restartDeadline = clock.elapsed() + 10000;
        else
            finishCustomRestart(s, message);
    } else {
        if (!success)
            run.error = message;
        append(s, success ? "INFO" : "ERROR", message);
        run.stopFailed = !success;
        finishStop(s);
        emit changed();
    }
}

void Runtime::finishBuild(const Service &s, bool success, const QString &message, OperationResult failure)
{
    auto &run = runs[s.id];
    run.buildState = success ? BuildState::Succeeded : BuildState::Failed;
    run.buildError = success ? QString() : message;
    if (success) {
        buildTimes.insert(s.id, QDateTime::currentDateTimeUtc());
        saveHistory();
    }
    append(s, success ? "INFO" : "ERROR", message);
    finishTracked(run.buildOperation, success ? OperationResult::Success : failure);
    emit operationFinished(s.id, success);
    if (batching && batchAction == Action::Build && batchCurrent == s.id)
        advanceBatch(success);
    emit changed();
}

void Runtime::cancelMavenBuild(const Service &s)
{
    auto &run = runs[s.id];
    if (run.mavenBuild && run.mavenBuild->terminate())
        run.mavenCancelled = true;
}

bool Runtime::canCancelOperation(const Service &s) const
{
    if (controlsSuspended || s.observe || !s.windowsService.isEmpty() || s.type == "Docker" ||
        (batching && batchCurrent == s.id) || remoteOperation == s.id)
        return false;
    const auto run = runs.constFind(s.id);
    return run != runs.cend() && ((run->mavenBuild && !run->mavenCancelled) ||
        (run->commandProcess && !run->commandCancelled && !run->commandTimedOut) ||
        run->restartDeadline || (run->pendingStart && run->newStart && !run->jarStarting && !run->startCancelled));
}

void Runtime::cancelOperation(const Service &s)
{
    if (!canCancelOperation(s))
        return;
    auto &run = runs[s.id];
    if (run.mavenBuild) {
        cancelMavenBuild(s);
    } else if (run.commandProcess) {
        run.commandCancelled = !run.commandProcess->exitCode() && run.commandProcess->terminateTree();
    } else if (run.restartDeadline) {
        finishCustomRestart(s, QStringLiteral("已取消等待独立重启就绪。"), OperationResult::Cancelled);
        return;
    } else if (run.main && !run.main->exitCode()) {
        run.startCancelled = run.main->terminateTree();
    }
    emit changed();
}

void Runtime::startMavenBuild(const Service &s, const MavenInvocation &invocation)
{
    auto &run = runs[s.id];
    QString error;
    run.mavenLock = MavenLock::acquire(invocation.root, error);
    if (!run.mavenLock) {
        finishBuild(s, false, error);
        return;
    }
    auto launch = invocation;
    std::shared_ptr<QTemporaryDir> daemon;
    if (!launch.daemonLauncher.isEmpty()) {
        // A daemon from another launcher can outlive this Job and keep changing the reactor after cancellation.
        daemon = std::make_shared<QTemporaryDir>(QDir::temp().filePath("pmc-mvnd-XXXXXX"));
        if (!daemon->isValid())
            error = QStringLiteral("无法创建 mvnd 的独立守护进程目录。");
        else
            isolateMavenDaemon(launch, daemon->path(), error);
    }
    QProcess command;
    if (error.isEmpty() && prepareProcess(command, s, launch.command, error)) {
        if (!launch.nativeArguments.isEmpty()) {
            command.setArguments({});
            command.setNativeArguments(launch.nativeArguments);
        }
        run.mavenBuild = ManagedProcess::start(command, {}, {}, [](const ProcessIdentity &) { return true; },
                                               error, ManagedProcess::Mode::CombinedOutput);
    }
    if (!run.mavenBuild) {
        run.mavenLock.reset();
        finishBuild(s, false, error);
        return;
    }
    run.mavenDaemon = std::move(daemon);
    if (!invocation.notice.isEmpty())
        append(s, "WARN", invocation.notice);
    run.mavenCancelled = false;
    run.mavenOutput.clear();
    run.mavenLogPending.clear();
    run.mavenFailure.clear();
    run.mavenJarProduced = false;
    run.mavenAnotherJarProduced = false;
    run.mavenCompilerUnchanged = false;
    run.mavenJarGoalRan = false;
    run.currentMavenCommand = invocation.command;
    run.currentMavenNativeArguments = invocation.nativeArguments;
    run.mavenStarted = clock.elapsed();
    run.mavenStartedAt = QDateTime::currentDateTimeUtc();
    run.buildState = BuildState::Building;
    run.buildError.clear();
    append(s, "INFO", QStringLiteral("开始 Maven 构建。"));
    processTimer.start();
    emit changed();
}

void Runtime::startMavenDevelopment(const Service &s, bool launch)
{
    auto &run = runs[s.id];
    const QDir directory(QDir(processDirectory(s)).filePath("jars"));
    if (!localPath(directory.path()) || !QDir().mkpath(directory.path()) ||
        !localPathWithoutLinks(directory.path())) {
        finishBuild(s, false, QStringLiteral("无法创建本机开发构建产物目录。"));
        return;
    }
    const auto artifact = directory.filePath(QUuid::createUuid().toString(QUuid::WithoutBraces) + ".args");
    MavenInvocation invocation;
    QString error;
    if (!prepareMavenDevelopment(s, artifact, invocation, error)) {
        finishBuild(s, false, error);
        return;
    }
    run.developmentArtifact = artifact;
    run.launchAfterDevelopment = launch;
    startMavenBuild(s, invocation);
    if (!run.mavenBuild) {
        run.developmentArtifact.clear();
        run.launchAfterDevelopment = false;
    }
}

bool Runtime::stageJar(const Service &s, QString &error)
{
    const auto source = mavenJarPath(s);
    const QFileInfo artifact(source);
    auto &run = runs[s.id];
    const QDir directory(QDir(processDirectory(s)).filePath("jars"));
    if (!localPath(source) || !artifact.isFile() || !localPath(directory.path()) || !QDir().mkpath(directory.path())) {
        error = QStringLiteral("找不到指定 JAR 或无法创建本机产物目录。");
        return false;
    }
    const auto destination = directory.filePath(QUuid::createUuid().toString(QUuid::WithoutBraces) + ".jar");
    if (!QFile::copy(source, destination)) {
        error = QStringLiteral("无法复制 JAR，请检查文件占用。");
        return false;
    }
    if (!executableJar(destination, error)) {
        QFile::remove(destination);
        return false;
    }
    run.stagedJar = destination;
    run.pendingJarBuiltAt = artifact.lastModified().toUTC();
    return true;
}

void Runtime::switchJar(const Service &s)
{
    auto &run = runs[s.id];
    run.serviceOperation = std::exchange(run.buildOperation, 0);
    if (!run.runningJar.isEmpty())
        append(s, "INFO", QStringLiteral("上一个运行的 JAR 保留在 %1。").arg(run.runningJar));
    if (run.main)
        stop(s);
    else {
        run.jarStarting = true;
        start(s);
    }
}

void Runtime::recordMavenDuration(const QString &id, bool build, bool success, qint64 duration, const QString &reason)
{
    auto history = mavenHistory.value(id).toObject();
    const auto key = build ? QStringLiteral("build") : QStringLiteral("ready");
    auto timing = history.value(key).toObject();
    const auto result = success ? QStringLiteral("successful") : QStringLiteral("failed");
    timing.insert(result, timing.value(result).toInteger() + 1);
    timing.insert("lastMs", duration);
    timing.insert("totalMs", timing.value("totalMs").toInteger() + duration);
    timing.insert("failure", success ? QString{} : reason);
    history.insert(key, timing);
    mavenHistory.insert(id, history);
    saveHistory();
}

void Runtime::probeDockerHealth(const Service &s)
{
    auto &run = runs[s.id];
    const auto now = clock.elapsed();
    if (run.healthProbe || now < run.nextHealthProbe)
        return;
    run.nextHealthProbe = now + (run.pendingStart ? 1000 : 5000);
    auto *probe = new QProcess(this);
    const auto nameIndex = s.start.arguments.indexOf("--name");
    const auto container = nameIndex < 0 ? QString{} : s.start.arguments.value(nameIndex + 1);
    const Command command{s.start.program, {"inspect", "--format", "{{.State.Health.Status}}", container}};
    QString error;
    if (container.isEmpty() || !prepareProcess(*probe, s, command, error)) {
        probe->deleteLater();
        return;
    }
    run.healthProbe = probe;
    const auto finish = [this, s, probe, main = run.main](bool healthy) {
        auto &current = runs[s.id];
        current.healthProbe = nullptr;
        probe->deleteLater();
        if (current.main != main || current.stopping || current.healthy == healthy)
            return;
        current.healthy = healthy;
        if (healthy && std::exchange(current.pendingStart, false))
            finishLifecycle(s, true);
        emit changed();
    };
    connect(probe, &QProcess::finished, this, [probe, finish](int code, QProcess::ExitStatus exit) {
        finish(code == 0 && exit == QProcess::NormalExit && probe->readAllStandardOutput().trimmed() == "healthy");
    });
    connect(probe, &QProcess::errorOccurred, this, [finish](QProcess::ProcessError problem) {
        if (problem == QProcess::FailedToStart)
            finish(false);
    });
    QTimer::singleShot(4000, probe, [probe] {
        if (probe->state() != QProcess::NotRunning)
            probe->kill();
    });
    probe->start();
}

void Runtime::batch(QList<Service> services, Action action, const QString &project)
{
    if (controlsSuspended || !remoteOperation.isEmpty() || batching || (action == Action::Build && std::any_of(services.cbegin(), services.cend(), [this](const Service &s) {
            return status(s).buildState == BuildState::Building;
        })))
        return;
    if (operationHistory) {
        const auto name = project.isEmpty() ? services.value(0).project : project;
        batchOperation = operationHistory->start(QStringLiteral("项目") + actionName(action), name, name);
    }
    services.removeIf([action](const Service &s) {
        return action == Action::Build ? !s.canBuild() :
               s.observe || (!s.windowsService.isEmpty() && action != Action::Start);
    });
    if (action == Action::Start) {
        for (const auto &entry : configured) {
            if (entry.project != sharedServicesProject || !entry.port || entry.observe ||
                std::any_of(services.cbegin(), services.cend(), [&](const Service &s) { return s.id == entry.id; }))
                continue;
            const bool needed = std::any_of(services.cbegin(), services.cend(), [&](const Service &s) {
                return s.requiresPort == entry.port;
            });
            if (needed)
                services.prepend(entry);
        }
    }
    std::stable_sort(services.begin(), services.end(), [](const Service &a, const Service &b) { return a.layer < b.layer; });
    if (action == Action::Stop)
        std::reverse(services.begin(), services.end());
    queue = std::move(services);
    batchAction = action;
    batching = true;
    batchOk = true;
    advanceBatch(true);
}

void Runtime::advanceBatch(bool success)
{
    batchOk = batchOk && success;
    batchCurrent.clear();
    if (!success && (batchAction == Action::Start || batchAction == Action::Restart))
        queue.clear();
    if (queue.isEmpty()) {
        batching = false;
        finishTracked(batchOperation, batchOk ? OperationResult::Success : OperationResult::Failed);
        emit batchFinished(batchOk);
        emit changed();
        return;
    }
    const auto s = queue.takeFirst();
    QTimer::singleShot(0, this, [=, this] {
        batchCurrent = s.id;
        if ((batchAction == Action::Start || batchAction == Action::Restart) && s.port) {
            tcp = tcpListeners();
            if (tcp.complete && status(s).external) {
                append(s, "INFO", QStringLiteral("端口 %1 由外部进程监听，跳过此服务。").arg(s.port));
                auto skipped = track(s, actionName(batchAction));
                finishTracked(skipped, OperationResult::Skipped);
                emit operationFinished(s.id, true);
                return;
            }
        }
        request(s, batchAction);
    });
    emit changed();
}

bool Runtime::hasWork() const
{
    return batching || std::any_of(runs.cbegin(), runs.cend(), [](const Run &run) {
        return run.main || run.auxiliary || run.commandProcess || run.mavenBuild || run.stopping || run.restartChecking || run.windowsAction.has_value();
    });
}

bool Runtime::hasOperations() const
{
    return !remoteOperation.isEmpty() || batching || std::any_of(runs.cbegin(), runs.cend(), [](const Run &run) {
        return run.auxiliary || run.commandProcess || run.mavenLock || run.jarStarting || run.stopping || run.restartChecking || run.windowsAction.has_value();
    });
}

bool Runtime::reloadBusy() const
{
    return hasOperations() || std::any_of(runs.cbegin(), runs.cend(), [](const Run &run) {
        return run.pendingStart;
    });
}

QString Runtime::reloadConflict(const QList<Service> &services, bool preserveFileBindings) const
{
    const auto next = servicesById(services);
    const auto listeners = tcpListeners();
    for (const auto &previous : configured) {
        const auto candidate = next.value(previous.id);
        const bool sameBinding = candidate && sameRuntimeBinding(previous, *candidate) &&
            (!preserveFileBindings || (previous.project == candidate->project &&
             previous.configFile == candidate->configFile && previous.logFile == candidate->logFile));
        const bool newSharedPort = sameBinding && previous.port && !sharedPort(previous.port) &&
            std::any_of(services.cbegin(), services.cend(), [&](const Service &other) {
                return other.port == previous.port && other.project != candidate->project;
            });
        if (sameBinding && !newSharedPort)
            continue;
        const auto run = runs.constFind(previous.id);
        const bool managed = run != runs.cend() && bool(run->main);
        const auto state = previous.windowsService.isEmpty()
            ? WindowsServiceState::Stopped : windowsServiceStatus(previous.windowsService).state;
        const bool windowsActive = state != WindowsServiceState::Stopped && state != WindowsServiceState::Unavailable;
        const bool listening = previous.port && std::any_of(listeners.listeners.cbegin(), listeners.listeners.cend(),
            [&](const Listener &listener) {
                if (listener.port != previous.port)
                    return false;
                const auto owner = listenerOwner(listener.port, listener.pid);
                return !owner || owner->id == previous.id;
            });
        const auto subject = previous.project + " / " + previous.name + " (" + previous.id + ")";
        if (newSharedPort) {
            if (!managed && !windowsActive && (listening || !listeners.complete))
                return QStringLiteral("“%1”的外部监听端口 %2 将被多个项目共用，现有监听归属可能丢失。请保留端口配置后重试。")
                    .arg(subject).arg(previous.port);
            continue;
        }
        if (!managed && !windowsActive && !listening && (listeners.complete || !previous.port))
            continue;
        const auto reason = candidate ? QStringLiteral("更改运行配置") : QStringLiteral("移除此服务或更换服务 ID");
        return QStringLiteral("“%1”正在运行、有监听，或暂时无法确认监听状态，无法%2。请保留该服务的运行配置后重试。")
            .arg(subject, reason);
    }
    return {};
}

QString Runtime::processDirectory(const Service &s) const
{
    return serviceLogDirectory(QFileInfo(historyPath).absolutePath(), s.id);
}

void Runtime::restoreProcess(const Service &s)
{
    if (historyPath.isEmpty() || s.observe || !s.windowsService.isEmpty() || runs.value(s.id).main)
        return;
    const QDir directory(processDirectory(s));
    const auto path = directory.filePath("process.json");
    QByteArray bytes;
    QString error;
    if (!readBytes(path, bytes, error, 16384))
        return;
    const auto record = QJsonDocument::fromJson(bytes).object();
    const auto pid = record.value("pid").toInteger();
    if (pid <= 0 || pid > std::numeric_limits<quint32>::max())
        return;
    const ProcessIdentity saved{quint32(pid), record.value("creation").toString().toULongLong(),
                                record.value("executable").toString()};
    if (!saved.creation || !localPath(saved.executable))
        return;
    const auto actual = queryProcess(saved.pid);
    const auto image = QDir::fromNativeSeparators(resolveProgram(s.start.program));
    const auto sameImage = [](const QString &a, const QString &b) {
        return QDir::fromNativeSeparators(a).compare(QDir::fromNativeSeparators(b), Qt::CaseInsensitive) == 0;
    };
    if ((!actual && !processNames().contains(saved.pid)) ||
        (actual && ((actual->creation && actual->creation != saved.creation) ||
                    (!actual->executable.isEmpty() && !sameImage(actual->executable, saved.executable))))) {
        QFile::remove(path);
        return;
    }
    const auto canonicalImage = QFileInfo(image).canonicalFilePath();
    if (!sameImage(image, saved.executable) && (canonicalImage.isEmpty() ||
        !sameImage(canonicalImage, QFileInfo(saved.executable).canonicalFilePath())))
        return;
    const auto process = ManagedProcess::attach(saved);
    if (!process)
        return;
    auto &run = runs[s.id];
    run.main = process;
    const auto savedJar = record.value("jar").toString();
    if (!savedJar.isEmpty() && QDir::fromNativeSeparators(savedJar).startsWith(directory.filePath("jars/"), Qt::CaseInsensitive) &&
        localPath(savedJar) && QFileInfo(savedJar).isFile()) {
        run.runningJar = savedJar;
        run.runningJarBuiltAt = QDateTime::fromString(record.value("jarBuiltAt").toString(), Qt::ISODateWithMs);
    }
    run.pendingStart = s.port > 0;
    run.readyDeadline = clock.elapsed() + startupTimeout(s);
    if (record.value("captureOutput").toBool(true)) {
        const auto capture = record.value("capture").toString();
        static const QRegularExpression validCapture("^[a-f0-9]{32}\\z");
        const auto suffix = validCapture.match(capture).hasMatch() ? ("-" + capture + ".log") : QString(".log");
        run.stdoutTail = {directory.filePath("stdout" + suffix)};
        run.stderrTail = {directory.filePath("stderr" + suffix)};
    }
    processTimer.start();
    append(s, "INFO", QStringLiteral("已接管托管进程 PID %1").arg(saved.pid));
}

void Runtime::inspectProcesses()
{
    bool changedState = false;
    for (const auto &s : std::as_const(configured)) {
        auto it = runs.find(s.id);
        if (it != runs.end() && it->commandProcess) {
            const auto process = it->commandProcess;
            const auto exit = process->exitCode();
            if (!exit && it->commandDeadline && clock.elapsed() >= it->commandDeadline && !it->commandCancelled)
                it->commandTimedOut = process->terminateTree();
            const bool interrupted = it->commandCancelled || it->commandTimedOut;
            const bool finished = exit && (!interrupted || process->finishJob());
            consume(s, it->commandOutput, process->readOutput(), "INFO", finished, "stdout");
            consume(s, it->commandErrors, process->readOutput(true), "ERROR", finished, "stderr");
            if (finished) {
                const auto action = it->commandAction;
                const QString message = it->commandCancelled ? QStringLiteral("已取消执行命令。") :
                    it->commandTimedOut ? QStringLiteral("命令执行超时。") :
                    (action == Action::Build ? QStringLiteral("构建退出码 %1") : action == Action::Stop ?
                        QStringLiteral("停止命令退出码 %1") : QStringLiteral("独立重启命令退出码 %1")).arg(*exit);
                if (!interrupted && !process->preserveChildren())
                    append(s, "WARN", QStringLiteral("无法保留命令启动的子进程。"));
                it->commandProcess.reset();
                if (interrupted)
                    finishTracked(action == Action::Build ? it->buildOperation : it->serviceOperation,
                        it->commandCancelled ? OperationResult::Cancelled : OperationResult::Timeout);
                finishCommand(s, action, !interrupted && *exit == 0, message);
                it = runs.find(s.id);
            }
        } else if (it != runs.end() && it->restartDeadline) {
            verifyCustomRestart(s);
            it = runs.find(s.id);
        }
        if (it != runs.end() && it->mavenBuild) {
            const auto output = it->mavenBuild->readOutput();
            it->mavenOutput += output;
            consume(s, it->mavenLogPending, output, "INFO", false, "maven");
            qsizetype newline;
            while ((newline = it->mavenOutput.indexOf('\n')) >= 0) {
                const auto line = it->mavenOutput.first(newline);
                it->mavenOutput.remove(0, newline + 1);
                if (line.contains("COMPILATION ERROR") || line.contains("Compilation failure"))
                    it->mavenFailure = QStringLiteral("编译失败");
                else if (line.contains("Could not resolve dependencies") || line.contains("Non-resolvable parent POM"))
                    it->mavenFailure = QStringLiteral("依赖或父 POM 无法解析");
                else if (line.contains("There are test failures"))
                    it->mavenFailure = QStringLiteral("测试失败");
                if (it->jarAfterBuild) {
                    if (!it->mavenReuseModule.isEmpty()) {
                        it->mavenCompilerUnchanged |= line.contains("Nothing to compile - all classes are up to date");
                        it->mavenJarGoalRan |= line.contains("--- jar:") && line.contains(":jar (default-jar) @ " +
                            it->mavenReuseModule.toUtf8() + " ---");
                    }
                    const auto marker = line.indexOf("Building jar: ");
                    if (marker >= 0) {
                        const auto produced = QDir::fromNativeSeparators(decodeLogBytes(line.sliced(marker + 14).trimmed()));
                        const auto expected = QDir::cleanPath(mavenJarPath(s));
                        const bool expectedJar = QDir::cleanPath(produced).compare(expected, Qt::CaseInsensitive) == 0;
                        it->mavenJarProduced |= expectedJar;
                        it->mavenAnotherJarProduced |= !expectedJar;
                    }
                }
            }
            if (it->mavenOutput.size() > 65536)
                it->mavenOutput.clear();
            const auto exit = it->mavenBuild->exitCode();
            if (exit && it->mavenBuild->finishJob()) {
                consume(s, it->mavenLogPending, it->mavenBuild->readOutput(), "INFO", true, "maven");
                it->mavenBuild.reset();
                it->mavenDaemon.reset();
                auto message = it->mavenCancelled ? QStringLiteral("Maven 构建已取消。") :
                    QStringLiteral("Maven 构建退出码 %1。").arg(*exit);
                if (*exit && !it->mavenCancelled && !it->mavenFailure.isEmpty())
                    message += u' ' + it->mavenFailure;
                if (s.maven.value("recordDuration").toBool())
                    message += QStringLiteral(" 总计 %1 ms，编译及打包分项不可用。").arg(clock.elapsed() - it->mavenStarted);
                auto success = !it->mavenCancelled && *exit == 0;
                if (!it->developmentArtifact.isEmpty()) {
                    const auto artifact = std::exchange(it->developmentArtifact, {});
                    const bool launch = std::exchange(it->launchAfterDevelopment, false);
                    const QFileInfo result(artifact);
                    success = success && result.isFile() && result.size() > 0 && localPathWithoutLinks(artifact);
                    if (success && launch) {
                        it->stagedJar = artifact;
                        it->pendingJarBuiltAt = result.lastModified().toUTC();
                        it->buildState = BuildState::Succeeded;
                        buildTimes.insert(s.id, QDateTime::currentDateTimeUtc());
                        if (s.maven.value("recordDuration").toBool())
                            recordMavenDuration(s.id, true, true, clock.elapsed() - it->mavenStarted);
                        saveHistory();
                        switchJar(s);
                        continue;
                    }
                    QFile::remove(artifact);
                    if (!success && *exit == 0 && !it->mavenCancelled)
                        message = QStringLiteral("开发构建未生成可启动的类路径，保留原服务。");
                }
                if (std::exchange(it->jarAfterBuild, false) && success) {
                    const QFileInfo artifact(mavenJarPath(s));
                    const auto fresh = it->mavenJarProduced && artifact.lastModified().toUTC() >= it->mavenStartedAt;
                    const auto reused = !fresh && it->mavenReuseAllowed && it->mavenCompilerUnchanged && it->mavenJarGoalRan &&
                        !it->mavenAnotherJarProduced && it->verifiedJarSource == artifact.absoluteFilePath() &&
                        it->verifiedMavenCommand == it->currentMavenCommand &&
                        it->verifiedMavenNativeArguments == it->currentMavenNativeArguments &&
                        sameJarContents(it->runningJar, artifact.absoluteFilePath());
                    if (!fresh && !reused) {
                        success = false;
                        message = QStringLiteral("无法证实指定 JAR 来自本次构建，继续保留当前服务。");
                    } else if (stageJar(s, message)) {
                        it->verifiedJarSource = artifact.absoluteFilePath();
                        it->verifiedMavenCommand = it->currentMavenCommand;
                        it->verifiedMavenNativeArguments = it->currentMavenNativeArguments;
                        if (reused)
                            append(s, "INFO", QStringLiteral("Maven 确认模块无需重新编译，复用已验证的原 JAR。"));
                        it->buildState = BuildState::Succeeded;
                        buildTimes.insert(s.id, QDateTime::currentDateTimeUtc());
                        if (s.maven.value("recordDuration").toBool())
                            recordMavenDuration(s.id, true, true, clock.elapsed() - it->mavenStarted);
                        saveHistory();
                        switchJar(s);
                        continue;
                    } else {
                        success = false;
                    }
                }
                it->mavenLock.reset();
                if (s.maven.value("recordDuration").toBool())
                    recordMavenDuration(s.id, true, success, clock.elapsed() - it->mavenStarted, message);
                finishBuild(s, success, message, it->mavenCancelled ? OperationResult::Cancelled : OperationResult::Failed);
                it = runs.find(s.id);
            }
        }
        if (it != runs.end() && it->jarRollbackPending && !it->main) {
            it->jarRollbackPending = false;
            it->jarStarting = true;
            it->jarRollingBack = true;
            start(s);
            continue;
        }
        if (it == runs.end() || !it->main)
            continue;
        const auto code = it->main->exitCode();
        readTail(s, it->stdoutTail, "INFO", code.has_value(), "stdout");
        readTail(s, it->stderrTail, "ERROR", code.has_value(), "stderr");
        if (!code || (it->startCancelled && !it->main->finishJob()))
            continue;
        const bool awaiting = std::exchange(it->pendingStart, false);
        const bool cancelled = std::exchange(it->startCancelled, false);
        it->newStart = false;
        if (it->healthProbe)
            it->healthProbe->kill();
        if (it->readinessProbe)
            std::exchange(it->readinessProbe, nullptr)->abort();
        it->main.reset();
        QFile::remove(QDir(processDirectory(s)).filePath("process.json"));
        const bool failed = !it->stopping && (*code != 0 || awaiting);
        const auto summary = cancelled ? QStringLiteral("已取消启动并停止托管进程。") :
                                         QStringLiteral("服务进程已退出，退出码 %1").arg(*code);
        if (failed)
            it->error = summary;
        append(s, failed ? "ERROR" : "INFO", summary);
        if (it->stopping)
            finishStop(s);
        else if (awaiting)
            finishLifecycle(s, false, cancelled ? OperationResult::Cancelled : OperationResult::Failed);
        changedState = true;
    }
    const auto pending = [this](const Service &s) {
        const auto run = runs.constFind(s.id);
        return s.type != "Docker" && run != runs.cend() && run->pendingStart && !run->startCancelled;
    };
    if (std::any_of(configured.cbegin(), configured.cend(), pending)) {
        tcp = tcpListeners();
        const auto now = clock.elapsed();
        for (const auto &s : std::as_const(configured))
            if (pending(s))
                verifyStartup(s, status(s), now);
    }
    if (std::none_of(runs.cbegin(), runs.cend(), [](const Run &run) {
            return run.main || run.commandProcess || run.restartChecking || run.mavenBuild || run.jarRollbackPending;
        }))
        processTimer.stop();
    if (changedState)
        emit changed();
}

void Runtime::verifyStartup(const Service &s, const ServiceStatus &state, qint64 now)
{
    auto it = runs.find(s.id);
    if (it == runs.end() || !it->pendingStart || it->startCancelled || !it->main || it->main->exitCode())
        return;
    const bool dockerHealth = checksDockerHealth(s);
    const bool ready = tcp.complete && !state.portBlocked &&
        (state.listeners.contains(state.pid) || (s.type == "Docker" && !state.listeners.isEmpty()));
    if (!s.readinessPath.isEmpty()) {
        if (now >= it->readyDeadline)
            completeStartup(s, false);
        else if (ready && ownsReadinessPort(s, state.pid))
            probeHttpReadiness(s, now);
        return;
    }
    if (dockerHealth && ready && now < it->readyDeadline) {
        probeDockerHealth(s);
        return;
    }
    if (!ready && now < it->readyDeadline)
        return;
    completeStartup(s, ready && !dockerHealth);
}

bool Runtime::ownsReadinessPort(const Service &s, quint32 pid) const
{
    if (!tcp.complete)
        return false;
    bool found = false;
    for (const auto &listener : tcp.listeners) {
        if (listener.port != s.port || !QStringList{"127.0.0.1", "0.0.0.0"}.contains(listener.address))
            continue;
        if (listener.pid != pid)
            return false;
        found = true;
    }
    return found;
}

void Runtime::probeHttpReadiness(const Service &s, qint64 now)
{
    auto &run = runs[s.id];
    if (run.readinessProbe || now < run.nextHealthProbe)
        return;
    run.nextHealthProbe = now + 500;
    if (!readinessNetwork) {
        readinessNetwork = new QNetworkAccessManager(this);
        readinessNetwork->setProxy(QNetworkProxy::NoProxy);
    }
    QUrl url("http://127.0.0.1");
    url.setPort(s.port);
    url.setPath(s.readinessPath);
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setAttribute(QNetworkRequest::CookieLoadControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::CookieSaveControlAttribute, QNetworkRequest::Manual);
    request.setAttribute(QNetworkRequest::AuthenticationReuseAttribute, QNetworkRequest::Manual);
    request.setRawHeader("Connection", "close");
    auto *reply = readinessNetwork->get(request);
    reply->setReadBufferSize(4097);
    QTimer::singleShot(1000, reply, [reply] { if (!reply->isFinished()) reply->abort(); });
    connect(reply, &QIODevice::readyRead, reply, [reply] {
        if (reply->bytesAvailable() > 4096)
            reply->abort();
    });
    run.readinessProbe = reply;
    connect(reply, &QNetworkReply::finished, this, [this, s, reply] {
        reply->deleteLater();
        auto it = runs.find(s.id);
        if (it == runs.end() || it->readinessProbe != reply)
            return;
        it->readinessProbe = nullptr;
        if (!it->pendingStart || it->startCancelled || !it->main || it->main->exitCode() ||
            clock.elapsed() >= it->readyDeadline || reply->error() != QNetworkReply::NoError ||
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt() != 200)
            return;
        tcp = tcpListeners();
        if (ownsReadinessPort(s, it->main->identity().pid) && !status(s).portBlocked)
            completeStartup(s, true);
    });
}

void Runtime::completeStartup(const Service &s, bool ready)
{
    auto &run = runs[s.id];
    run.pendingStart = false;
    run.newStart = false;
    if (run.readinessProbe)
        std::exchange(run.readinessProbe, nullptr)->abort();
    if (!ready) {
        run.error = !s.readinessPath.isEmpty() ? QStringLiteral("等待本机 HTTP 就绪检查超时，服务进程仍在运行。")
            : checksDockerHealth(s) ? QStringLiteral("等待容器健康检查超时，容器进程仍在运行。")
            : QStringLiteral("等待本机 TCP 监听超时，服务进程仍在运行。");
        append(s, "ERROR", run.error);
    }
    finishLifecycle(s, ready, OperationResult::Timeout);
    emit changed();
}

void Runtime::sample()
{
    tcp = tcpListeners();
    windowsStates.clear();
    for (const auto &s : configured) {
        if (!s.windowsService.isEmpty() && !windowsStates.contains(s.windowsService))
            windowsStates.insert(s.windowsService, windowsServiceStatus(s.windowsService));
    }
    const auto now = clock.elapsed();
    QHash<quint32, Sample> next;
    const auto capture = [&](quint32 pid) {
        if (!pid || next.contains(pid))
            return;
        const auto info = queryProcess(pid);
        if (!info)
            return;
        Sample entry{*info, now, {}};
        const auto previous = metrics.constFind(pid);
        if (previous != metrics.cend() && previous->process.creation &&
            info->creation == previous->process.creation && now > previous->time &&
            info->cpuTicks >= previous->process.cpuTicks) {
            entry.cpu = 100.0 * double(info->cpuTicks - previous->process.cpuTicks) /
                        (double(now - previous->time) * 10000.0 * processorCount());
        }
        next.insert(pid, entry);
    };
    for (const auto &listener : tcp.listeners) {
        if (std::any_of(configured.cbegin(), configured.cend(),
                        [&](const Service &s) { return s.port == listener.port; }))
            capture(listener.pid);
    }
    for (const auto &run : std::as_const(runs)) {
        if (run.main)
            capture(run.main->identity().pid);
    }
    for (const auto &system : std::as_const(windowsStates))
        if (system.state == WindowsServiceState::Running || system.state == WindowsServiceState::Paused)
            capture(system.pid);
    metrics = std::move(next);
    attributions.removeIf([&](const QHash<quint32, ListenerAttribution>::iterator &entry) {
        return entry->creation != metrics.value(entry.key()).process.creation;
    });
    bool historyChanged = false;
    for (const auto &s : configured) {
        const auto state = status(s);
        const auto current = metrics.constFind(state.pid);
        if (current != metrics.cend() && !state.portBlocked && !(state.external && s.type == "Docker")) {
            const auto startedAt = processStartedAt(current->process.creation);
            if (startedAt.isValid() && startedAt != state.startedAt) {
                startTimes.insert(s.id, startedAt);
                historyChanged = true;
            }
        }
        auto it = runs.find(s.id);
        if (it != runs.end() && it->windowsAction && !it->auxiliary) {
            const bool stopped = *it->windowsAction == Action::Stop;
            const auto systemState = windowsStates.value(s.windowsService).state;
            if ((stopped && systemState == WindowsServiceState::Stopped) ||
                (!stopped && systemState == WindowsServiceState::Running && !state.listeners.isEmpty()))
                finishWindowsService(s, {});
            else if (now >= it->readyDeadline) {
                finishTracked(it->serviceOperation, OperationResult::Timeout);
                finishWindowsService(s, QStringLiteral("等待 Windows 服务状态或端口 %1 超时。").arg(s.port));
            }
        }
        if (it != runs.end() && it->main && !it->stopping && checksDockerHealth(s) && !it->pendingStart &&
            it->error.isEmpty())
            probeDockerHealth(s);
        verifyStartup(s, state, now);
        if (s.logFile.isEmpty() || !localPath(s.logFile))
            continue;
        auto &tail = tails[s.id];
        tail.path = s.logFile;
        readTail(s, tail, "INFO", false, "file");
    }
    identifyExternalListeners();
    if (historyChanged)
        saveHistory();
    emit changed();
}

void Runtime::readTail(const Service &s, Tail &tail, const QString &fallback, bool flush, const QString &stream)
{
    QFile file(tail.path);
    if (!QFileInfo(file).isFile() || !file.open(QIODevice::ReadOnly)) {
        if (tail.offset >= 0)
            tail.offset = 0;
        tail.partial.clear();
        return;
    }
    const auto created = QFileInfo(file).birthTime();
    if (tail.offset < 0 || (flush && file.size() - tail.offset > 65536)) {
        tail.offset = std::max<qint64>(0, file.size() - 65536);
        tail.partial.clear();
        if (tail.offset && file.seek(tail.offset))
            tail.offset += file.readLine(maxLine).size();
    } else if (file.size() < tail.offset || (created.isValid() && tail.created.isValid() && created != tail.created)) {
        tail.offset = 0;
        tail.partial.clear();
    }
    tail.created = created;
    if (file.seek(tail.offset)) {
        const bool archivedSource = stream != "file" || localPathWithoutLinks(tail.path);
        consume(s, tail.partial, file.read(65536), fallback, flush, stream, archivedSource);
        tail.offset = file.pos();
    }
}

void Runtime::readOutput(QProcess *process, const Service &s, bool flush)
{
    for (const auto channel : {QProcess::StandardOutput, QProcess::StandardError}) {
        const auto key = channel == QProcess::StandardOutput ? "pendingOut" : "pendingErr";
        auto pending = process->property(key).toByteArray();
        const auto data = channel == QProcess::StandardOutput ? process->readAllStandardOutput() : process->readAllStandardError();
        const bool standard = channel == QProcess::StandardOutput;
        consume(s, pending, data, standard ? "INFO" : "ERROR", flush, standard ? "stdout" : "stderr");
        process->setProperty(key, pending);
    }
}

void Runtime::consume(const Service &s, QByteArray &pending, const QByteArray &data,
                      const QString &fallback, bool flush, const QString &stream, bool archivedSource)
{
    pending.append(data);
    qsizetype start = 0;
    while (start < pending.size()) {
        const auto newline = pending.indexOf('\n', start);
        const auto available = (newline < 0 ? pending.size() : newline) - start;
        if (newline < 0 && available <= maxLine && !flush)
            break;
        auto count = std::min<qsizetype>(available, maxLine);
        auto text = decodeLogBytes(QByteArrayView(pending.constData() + start, count), available > count ? &count : nullptr);
        if (text.endsWith(u'\r'))
            text.chop(1);
        if (!text.isEmpty())
            append(s, classify(text, fallback), text, stream, archivedSource);
        start += count + (newline >= 0 && count == available ? 1 : 0);
    }
    pending.remove(0, start);
}

void Runtime::append(const Service &s, const QString &level, const QString &message, const QString &stream, bool archivedSource)
{
    const auto now = QDateTime::currentDateTime();
    logSequence = qMax(logSequence + 1, now.toMSecsSinceEpoch() * 1000);
    auto display = redactLogText(message);
    if (!stream.isEmpty())
        for (const auto *command : {&s.start, &s.stop, &s.build, &s.restart})
            display = maskCommandValues(display, sensitiveCommandValues(*command), QStringLiteral("[redacted]"));
    if (stream == "maven")
        display = maskCommandValues(display, sensitiveCommandValues(runs[s.id].currentMavenCommand), QStringLiteral("[redacted]"));
    if (!archivedSource)
        logArchive.append(now, s.project, s.id, s.name, level, stream, display);
    entries.append({now, s.id, s.name, level, display, logSequence, stream});
    if (entries.size() > maxLogs)
        entries.removeFirst();
    emit logsChanged();
}

void Runtime::clearLogs()
{
    entries.clear();
    emit logsChanged();
}

}
