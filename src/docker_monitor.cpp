#include "docker_monitor.h"

#include <QDir>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocale>
#include <QRegularExpression>
#include <QSet>
#include <algorithm>
#include <cmath>
#include <utility>
#include <windows.h>

namespace lp {
namespace {
constexpr auto pollingMs = 5000;
constexpr auto deadlineMs = 7500;
constexpr auto expiryMs = 15000;
constexpr auto minimumIntervalMs = 1000;
constexpr auto outputLimit = 2 * 1024 * 1024;
constexpr auto diagnosticLimit = 4096;
const QString pipe = QStringLiteral("npipe:////./pipe/docker_engine");

QString localDocker()
{
    auto locations = qEnvironmentVariable("PATH").split(u';', Qt::SkipEmptyParts);
    const auto programFiles = qEnvironmentVariable("ProgramFiles");
    if (!programFiles.isEmpty())
        locations.append(QDir(programFiles).filePath("Docker/Docker/resources/bin"));
    for (auto directory : locations) {
        if (directory.startsWith(u'"') && directory.endsWith(u'"'))
            directory = directory.mid(1, directory.size() - 2);
        if (!localPath(directory))
            continue;
        const auto path = QDir(directory).filePath("docker.exe");
        if (localPath(path) && QFileInfo(path).isFile())
            return QDir::toNativeSeparators(path);
    }
    return {};
}

std::optional<quint64> bytes(const QString &value)
{
    static const QRegularExpression pattern(R"(^([0-9]+(?:\.[0-9]+)?)\s*(B|[kKMGTPE](?:i)?B)\z)");
    const auto match = pattern.match(value.trimmed());
    if (!match.hasMatch())
        return {};
    const auto amount = QLocale::c().toDouble(match.captured(1));
    const auto unit = match.captured(2);
    const auto power = unit == "B" ? 0 : QStringLiteral("KMGTPE").indexOf(unit.front().toUpper()) + 1;
    const auto result = amount * std::pow(unit.contains(u'i') ? 1024.0 : 1000.0, double(power));
    if (!std::isfinite(result) || result >= std::ldexp(1.0, 64))
        return {};
    return quint64(result);
}

std::optional<double> percent(QString value)
{
    if (!value.endsWith(u'%'))
        return {};
    value.chop(1);
    bool ok = false;
    const auto number = QLocale::c().toDouble(value, &ok);
    return ok && std::isfinite(number) && number >= 0 ? std::optional(number) : std::nullopt;
}

bool validId(const QString &id)
{
    static const QRegularExpression pattern("^[0-9a-f]{12,64}\\z");
    return pattern.match(id).hasMatch();
}

DockerMonitor::State failure(bool stats, const QByteArray &diagnostic)
{
    const auto message = diagnostic.toLower();
    if (message.contains("access is denied") || message.contains("permission denied") ||
        message.contains("access denied") || message.contains("elevated privileges"))
        return DockerMonitor::State::Denied;
    if (message.contains("cannot connect to the docker daemon") || message.contains("connection refused") ||
        message.contains("the system cannot find the file specified") || message.contains("docker engine is not running") ||
        message.contains("error during connect"))
        return DockerMonitor::State::Unavailable;
    return stats ? DockerMonitor::State::StatsFailed : DockerMonitor::State::ListFailed;
}

struct ContainerBinding {
    QString name, project, service;
    bool valid() const { return !name.isEmpty() || (!project.isEmpty() && !service.isEmpty()); }
};

// Read explicit Compose identity without evaluating Compose files or running the plugin.
ContainerBinding composeBinding(const Command &command)
{
    ContainerBinding binding;
    binding.project = command.environment.value("COMPOSE_PROJECT_NAME");
    const auto &args = command.arguments;
    int index = 1;
    while (index < args.size()) {
        const auto option = args.at(index++);
        if (option == "up" || option == "start")
            break;
        const auto equal = option.indexOf(u'=');
        const auto flag = equal < 0 ? option : option.left(equal);
        static const QStringList valueOptions{"-f", "--file", "--env-file", "--profile", "--project-directory",
                                              "-p", "--project-name", "--parallel", "--progress"};
        if (!valueOptions.contains(flag))
            return {};
        const auto value = equal < 0 ? args.value(index++) : option.mid(equal + 1);
        if (flag == "-p" || flag == "--project-name")
            binding.project = value;
    }
    for (; index < args.size(); ++index) {
        const auto &arg = args.at(index);
        if (!arg.startsWith(u'-')) {
            if (index != args.size() - 1)
                return {};
            binding.service = arg;
            break;
        }
        static const QStringList switches{"-d", "--detach", "--no-recreate", "--force-recreate", "--no-deps",
                                          "--build", "--no-build", "--wait", "--remove-orphans", "--quiet-pull"};
        static const QStringList valueOptions{"--pull", "--scale", "--timeout", "-t", "--wait-timeout"};
        if (valueOptions.contains(arg))
            ++index;
        else if (!switches.contains(arg) && !valueOptions.contains(arg.section(u'=', 0, 0)))
            return {};
    }
    return binding;
}
}

DockerMonitor::DockerMonitor(QObject *parent)
    : QObject(parent)
{
    clock.start();
    command.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *args) {
        args->flags |= CREATE_NO_WINDOW;
    });
    poll.setInterval(pollingMs);
    timeout.setSingleShot(true);
    deferred.setSingleShot(true);
    deferred.setTimerType(Qt::PreciseTimer);
    expiry.setSingleShot(true);
    expiry.setTimerType(Qt::PreciseTimer);
    sampleExpiry.setSingleShot(true);
    sampleExpiry.setTimerType(Qt::PreciseTimer);
    connect(&expiry, &QTimer::timeout, this, &DockerMonitor::changed);
    connect(&sampleExpiry, &QTimer::timeout, this, &DockerMonitor::changed);
    connect(&poll, &QTimer::timeout, this, &DockerMonitor::refresh);
    connect(&deferred, &QTimer::timeout, this, &DockerMonitor::refresh);
    connect(&timeout, &QTimer::timeout, this, [this] {
        interruption = State::Timeout;
        command.kill();
    });
    connect(&command, &QProcess::readyReadStandardOutput, this, &DockerMonitor::drain);
    connect(&command, &QProcess::readyReadStandardError, this, &DockerMonitor::drain);
    connect(&command, &QProcess::errorOccurred, this, [this](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            complete(false);
    });
    connect(&command, &QProcess::finished, this, [this](int code, QProcess::ExitStatus status) {
        complete(code == 0 && status == QProcess::NormalExit);
    });
}

DockerMonitor::~DockerMonitor()
{
    command.disconnect(this);
    if (command.state() != QProcess::NotRunning) {
        command.kill();
        command.waitForFinished(500);
    }
}

bool DockerMonitor::stale() const
{
    return inventoryAt >= 0 && (!inventoryFresh || clock.elapsed() - inventoryAt >= expiryMs);
}

bool DockerMonitor::freshSamples() const
{
    return !stale() && samplesAt >= 0 && clock.elapsed() - samplesAt < expiryMs;
}

void DockerMonitor::setActive(bool active)
{
    if (!active) {
        poll.stop();
        cancel();
    } else if (!poll.isActive()) {
        poll.start();
        refresh();
    }
}

void DockerMonitor::refresh()
{
    if (busy())
        return;
    const auto wait = minimumIntervalMs - (clock.elapsed() - lastStart);
    if (wait > 0) {
        if (!deferred.isActive())
            deferred.start(int(wait));
        return;
    }
    lastStart = clock.elapsed();
    const auto program = localDocker();
    if (program.isEmpty()) {
        inventoryFresh = false;
        samplesAt = -1;
        publish(State::CliMissing);
        return;
    }
    if (!config && localPath(QDir::tempPath()))
        config = std::make_unique<QTemporaryDir>(QDir::temp().filePath("pmc-docker-XXXXXX"));
    if (!config || !config->isValid() || !localPath(config->path())) {
        inventoryFresh = false;
        samplesAt = -1;
        publish(State::ListFailed);
        return;
    }

    auto environment = QProcessEnvironment::systemEnvironment();
    for (const auto &key : environment.keys()) {
        const auto name = key.toUpper();
        if (name.startsWith("DOCKER_") || name == "HTTP_PROXY" || name == "HTTPS_PROXY" || name == "ALL_PROXY")
            environment.remove(key);
    }
    command.setProcessEnvironment(environment);
    command.setProgram(program);
    command.setWorkingDirectory(config->path());
    start(Phase::Inventory);
}

void DockerMonitor::cancel()
{
    const auto queued = deferred.isActive();
    deferred.stop();
    if (!busy()) {
        if (queued)
            emit refreshed(State::Cancelled);
        return;
    }
    interruption = State::Cancelled;
    command.kill();
}

void DockerMonitor::start(Phase next)
{
    phase = next;
    interruption.reset();
    output.clear();
    diagnostic.clear();
    auto args = QStringList{"--config", config->path(), "--host", pipe, "container"};
    if (next == Phase::Inventory) {
        args += QStringList{"ls", "--all", "--no-trunc", "--format",
            R"({"id":{{json .ID}},"name":{{json .Names}},"image":{{json .Image}},"state":{{json .State}},"status":{{json .Status}},"ports":{{json .Ports}},"composeProject":{{json (.Label "com.docker.compose.project")}},"composeService":{{json (.Label "com.docker.compose.service")}},"composeOneOff":{{json (.Label "com.docker.compose.oneoff")}}})"};
    } else {
        args += QStringList{"stats", "--no-stream", "--no-trunc", "--format",
            R"({"id":{{json .ID}},"cpu":{{json .CPUPerc}},"memory":{{json .MemUsage}}})"};
    }
    command.setArguments(args);
    timeout.start(deadlineMs);
    command.start();
    emit changed();
}

void DockerMonitor::drain()
{
    const auto data = command.readAllStandardOutput();
    const auto errors = command.readAllStandardError();
    if (diagnostic.size() < diagnosticLimit)
        diagnostic += errors.first(qMin<qsizetype>(errors.size(), diagnosticLimit - diagnostic.size()));
    if (output.size() + data.size() > outputLimit) {
        if (!interruption)
            interruption = phase == Phase::Inventory ? State::ListFailed : State::StatsFailed;
        command.kill();
    } else {
        output += data;
    }
}

void DockerMonitor::complete(bool ok)
{
    if (!busy())
        return;
    timeout.stop();
    drain();
    const auto completed = std::exchange(phase, Phase::Idle);
    const bool stats = completed == Phase::Statistics;
    if (interruption || !ok) {
        samplesAt = -1;
        if (!stats || interruption == State::Cancelled)
            inventoryFresh = false;
        publish(interruption.value_or(failure(stats, diagnostic)));
    } else if (!stats) {
        if (!readInventory()) {
            inventoryFresh = false;
            samplesAt = -1;
            publish(State::ListFailed);
        } else if (rows.isEmpty()) {
            samplesAt = -1;
            publish(State::Empty);
        } else if (std::none_of(rows.cbegin(), rows.cend(), [](const auto &row) { return row.canSample(); })) {
            samplesAt = -1;
            publish(State::Ready);
        } else {
            // The same QProcess can be reused after the finished signal has unwound.
            phase = Phase::Statistics;
            QTimer::singleShot(0, this, [this] {
                if (phase != Phase::Statistics)
                    return;
                if (interruption)
                    complete(false);
                else
                    start(Phase::Statistics);
            });
            emit changed();
        }
    } else {
        const auto outcome = readStats();
        samplesAt = outcome == State::StatsFailed ? -1 : clock.elapsed();
        if (samplesAt >= 0) {
            lastSample = QDateTime::currentDateTime();
            sampleExpiry.start(expiryMs);
        }
        publish(outcome);
    }
}

void DockerMonitor::publish(State state)
{
    emit refreshed(state);
    current = state;
    output.clear();
    diagnostic.clear();
    emit changed();
}

bool DockerMonitor::readInventory()
{
    QList<DockerContainer> result;
    QSet<QString> ids;
    QHash<QString, const DockerContainer *> previous;
    if (freshSamples())
        for (const auto &row : std::as_const(rows))
            if (row.canSample())
                previous.insert(row.id, &row);
    for (const auto &line : output.split('\n')) {
        if (line.trimmed().isEmpty())
            continue;
        const auto entry = QJsonDocument::fromJson(line).object();
        DockerContainer row{entry.value("id").toString(), entry.value("name").toString(), entry.value("image").toString(),
                            entry.value("state").toString().toLower(), entry.value("status").toString(), entry.value("ports").toString()};
        row.composeProject = entry.value("composeProject").toString();
        row.composeService = entry.value("composeService").toString();
        row.composeOneOff = entry.value("composeOneOff").toString().compare("true", Qt::CaseInsensitive) == 0;
        if (!validId(row.id) || row.name.isEmpty() || row.state.isEmpty() || ids.contains(row.id))
            return false;
        if (const auto old = previous.value(row.id); old && row.canSample()) {
            row.cpu = old->cpu;
            row.memory = old->memory;
            row.limit = old->limit;
            row.cpuPerCore = old->cpuPerCore;
        }
        ids.insert(row.id);
        result.append(std::move(row));
    }
    rows = std::move(result);
    inventoryAt = clock.elapsed();
    inventoryFresh = true;
    expiry.start(expiryMs);
    return true;
}

DockerMonitor::State DockerMonitor::readStats()
{
    QHash<QString, QJsonObject> result;
    for (const auto &line : output.split('\n')) {
        if (line.trimmed().isEmpty())
            continue;
        const auto entry = QJsonDocument::fromJson(line).object();
        const auto id = entry.value("id").toString();
        if (!validId(id) || result.contains(id))
            return State::StatsFailed;
        result.insert(id, entry);
    }
    bool anySample = false;
    bool partial = false;
    for (auto &row : rows) {
        if (!row.canSample())
            continue;
        const auto entry = result.value(row.id);
        row.cpu = percent(entry.value("cpu").toString());
        const auto pair = entry.value("memory").toString().split(u'/');
        row.memory = bytes(pair.value(0));
        row.limit = bytes(pair.value(1));
        row.cpuPerCore = pair.size() == 2;
        if (row.limit && !*row.limit)
            row.limit.reset();
        anySample |= row.cpu.has_value() || row.memory.has_value();
        partial |= !row.cpu || !row.memory;
    }
    return !anySample ? State::StatsFailed : partial ? State::Partial : State::Ready;
}

static ContainerBinding containerBinding(const Service &service)
{
    if (service.type != "Docker" || service.observe || !service.windowsService.isEmpty())
        return {};
    const auto &command = service.start;
    const auto program = QFileInfo(QDir::fromNativeSeparators(command.program)).fileName();
    if (program.compare("docker.exe", Qt::CaseInsensitive) != 0 && program.compare("docker", Qt::CaseInsensitive) != 0)
        return {};
    if (command.arguments.value(0) == "compose")
        return composeBinding(command);
    const int verbIndex = command.arguments.value(0) == "container" ? 1 : 0;
    const auto verb = command.arguments.value(verbIndex);
    QString selector;
    if (verb == "start") {
        auto arguments = command.arguments.mid(verbIndex + 1);
        arguments.removeAll("-a");
        arguments.removeAll("--attach");
        arguments.removeAll("-i");
        arguments.removeAll("--interactive");
        if (arguments.size() == 1)
            selector = arguments.first();
    } else if (verb == "run") {
        for (int i = verbIndex + 1; i < command.arguments.size(); ++i) {
            const auto &value = command.arguments.at(i);
            // Only recognize an explicit option before the image. Unknown
            // option arguments can make the boundary ambiguous.
            if (!value.startsWith(u'-') || value == "--")
                break;
            if (value == "--name" || value.startsWith("--name=")) {
                selector = value == "--name" ? command.arguments.value(i + 1) : value.mid(7);
                break;
            }
            static const QStringList valueOptions{"-p", "-e", "-v", "-l", "-w", "-u", "--env", "--publish",
                "--volume", "--label", "--workdir", "--user", "--network", "--restart", "--hostname", "--pull",
                "--entrypoint", "--env-file", "--mount", "--health-cmd", "--health-interval", "--health-timeout",
                "--health-retries", "--health-start-period", "--memory", "--cpus"};
            static const QStringList switchOptions{"-d", "-i", "-t", "-it", "-ti", "--detach", "--rm", "--init",
                "--interactive", "--tty", "--privileged"};
            if (valueOptions.contains(value))
                ++i;
            else if (!value.contains(u'=') && !switchOptions.contains(value))
                break;
        }
    }
    return {selector, {}, {}};
}

QList<const DockerContainer *> configuredContainers(const Service &service, const QList<DockerContainer> &rows)
{
    const auto binding = containerBinding(service);
    if (!binding.valid())
        return {};
    if (binding.name.isEmpty()) {
        QList<const DockerContainer *> matches;
        for (const auto &row : rows)
            if (!row.composeOneOff && row.composeProject == binding.project && row.composeService == binding.service)
                matches.append(&row);
        return matches;
    }
    for (const auto &row : rows)
        if (row.name == binding.name)
            return {&row};
    const DockerContainer *match = nullptr;
    for (const auto &row : rows) {
        if (validId(binding.name) && row.id.startsWith(binding.name)) {
            if (match)
                return {};
            match = &row;
        }
    }
    return match ? QList<const DockerContainer *>{match} : QList<const DockerContainer *>{};
}

bool hasContainerBinding(const Service &service) { return containerBinding(service).valid(); }

} // namespace lp
