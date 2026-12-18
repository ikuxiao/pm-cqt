#include "workspace.h"
#include "runtime.h"

#include <QCryptographicHash>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QProcessEnvironment>
#include <QRegularExpression>
#include <QSet>
#include <QStandardPaths>
#include <QStringDecoder>
#include <QUuid>
#include <algorithm>

namespace lp {
namespace {
QString digest(const QByteArray &data)
{
    return QString::fromLatin1(QCryptographicHash::hash(data, QCryptographicHash::Sha256).toHex());
}

QString backups(const QString &root, const QString &path)
{
    return QDir(root).filePath("backups/" + digest(path.toCaseFolded().toUtf8()));
}

bool decodeConfig(const QString &path, const QByteArray &bytes, ConfigFile &config, QString &error)
{
    const QByteArray bom("\xef\xbb\xbf");
    auto content = bytes;
    const bool hasBom = content.startsWith(bom);
    if (hasBom)
        content.remove(0, bom.size());
    QStringDecoder decoder(QStringDecoder::Utf8, QStringConverter::Flag::ConvertInitialBom);
    QString text = decoder.decode(content);
    const bool crlf = text.contains(QStringLiteral("\r\n"));
    text.replace(QStringLiteral("\r\n"), QStringLiteral("\n"));
    if (decoder.hasError() || text.toUtf8() != QByteArray(content).replace("\r\n", "\n") ||
        text.contains(u'\0') || text.contains(u'\r') || text.contains(u'\u2028') || text.contains(u'\u2029') ||
        (crlf && content.count('\n') != content.count("\r\n"))) {
        error = QStringLiteral("配置文件需要使用 UTF-8 文本和统一的 LF 或 CRLF 换行。");
        return false;
    }
    config = {path, bytes, text, hasBom, crlf};
    return true;
}

struct Result {
    bool ok = false;
    QString output;
    QString error;
};

Result execute(const QString &program, const QStringList &arguments, const QString &directory, bool git = false)
{
    QProcess process;
    Service context;
    context.directory = directory;
    QString error;
    if (!prepareProcess(process, context, {program, arguments}, error))
        return {false, {}, error};
    if (git) {
        auto env = process.processEnvironment();
        for (const auto &key : env.keys()) {
            if (key.startsWith("GIT_", Qt::CaseInsensitive))
                env.remove(key);
        }
        env.insert("GIT_TERMINAL_PROMPT", "0");
        env.insert("GIT_ALLOW_PROTOCOL", "");
        env.insert("GIT_NO_LAZY_FETCH", "1");
        env.insert("GIT_OPTIONAL_LOCKS", "0");
        process.setProcessEnvironment(env);
    }
    process.start();
    if (!process.waitForStarted(2000))
        return {false, {}, process.errorString()};
    if (!process.waitForFinished(5000)) {
        process.kill();
        process.waitForFinished(1000);
        return {false, {}, QStringLiteral("命令超时。")};
    }
    const auto out = QString::fromUtf8(process.readAllStandardOutput()).trimmed();
    const auto err = QString::fromUtf8(process.readAllStandardError()).trimmed();
    const bool ok = process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0;
    return {ok, out.isEmpty() && ok ? err : out, ok ? QString() : (err.isEmpty() ? out : err)};
}

Result git(const QString &directory, const QStringList &arguments)
{
    return execute("git.exe", QStringList{"-c", "core.hooksPath=NUL", "-c", "core.fsmonitor=false",
                   "-c", "submodule.recurse=false", "-c", "protocol.allow=never"} + arguments, directory, true);
}

QString baselinePath(const QString &root, const QString &project)
{
    return QDir(root).filePath("environment-" + digest(project.toUtf8()) + ".json");
}
}

bool loadConfig(const QString &path, ConfigFile &config, QString &error)
{
    QByteArray bytes;
    if (!readBytes(path, bytes, error))
        return false;
    const auto canonical = QFileInfo(path).canonicalFilePath();
    if (canonical.isEmpty() || !localPath(canonical)) {
        error = QStringLiteral("无法解析本机配置文件路径。");
        return false;
    }
    return decodeConfig(canonical, bytes, config, error);
}

QList<ConfigurationIssue> validateConfiguration(const Store &store, QList<NginxRoute> &routes)
{
    QList<ConfigurationIssue> issues;
    for (const auto &service : store.services) {
        const auto file = store.projectConfigPath(service.project);
        const auto report = [&](const QString &field, const QString &error) {
            issues.append({file, service.project, service.id, field, error});
        };
        auto problem = validate(service);
        if (!problem.isEmpty()) {
            report({}, problem);
            continue;
        }
        for (const auto &[field, command] : QList<QPair<QString, Command>>{
                 {"start", service.start}, {"stop", service.stop}, {"build", service.build}, {"restart", service.restart}}) {
            QProcess process;
            if (field == "build" && service.type == "Java" && service.maven.value("enabled").toBool()) {
                MavenInvocation invocation;
                if (!prepareMavenInvocation(service, MavenBuild::Default, invocation, problem) ||
                    !prepareProcess(process, service, invocation.command, problem)) {
                    report("maven", problem);
                }
            } else if (command.present() && !prepareProcess(process, service, command, problem)) {
                report(field, problem);
            }
        }
        ConfigFile bound;
        if (!service.configFile.isEmpty() && !loadConfig(service.configFile, bound, problem))
            report("configFile", service.configFile + " · " + problem);
    }
    routes.clear();
    if (!store.nginxExecutable().isEmpty()) {
        const auto problem = inspectNginx({store.nginxExecutable(), store.nginxConfig()}, routes);
        if (!problem.isEmpty())
            issues.append({store.projectConfigPath(sharedServicesProject), sharedServicesProject, {}, "nginx", problem});
    }
    return issues;
}

QByteArray configBytes(const ConfigFile &config, QString text)
{
    if (config.crlf)
        text.replace(QStringLiteral("\n"), QStringLiteral("\r\n"));
    return (config.bom ? QByteArray("\xef\xbb\xbf") : QByteArray()) + text.toUtf8();
}

QStringList configDiff(const ConfigFile &before, const ConfigFile &after)
{
    const auto a = before.text.split(u'\n'), b = after.text.split(u'\n');
    qsizetype prefix = 0, suffix = 0;
    while (prefix < a.size() && prefix < b.size() && a[prefix] == b[prefix])
        ++prefix;
    while (suffix < a.size() - prefix && suffix < b.size() - prefix &&
           a[a.size() - 1 - suffix] == b[b.size() - 1 - suffix])
        ++suffix;
    const auto n = a.size() - prefix - suffix, m = b.size() - prefix - suffix;
    QStringList lines;
    if (!n && !m && before.bytes != after.bytes)
        lines.append(QStringLiteral("  文件编码标记或换行格式变更"));
    for (auto i = std::max<qsizetype>(0, prefix - 3); i < prefix; ++i)
        lines.append("  " + a[i]);
    if ((n + 1) * (m + 1) <= 500000) {
        QList<int> lengths((n + 1) * (m + 1), 0);
        const auto at = [&](qsizetype i, qsizetype j) -> int & { return lengths[i * (m + 1) + j]; };
        for (auto i = n; i-- > 0;) {
            for (auto j = m; j-- > 0;)
                at(i, j) = a[prefix + i] == b[prefix + j] ? 1 + at(i + 1, j + 1)
                          : std::max(at(i + 1, j), at(i, j + 1));
        }
        qsizetype i = 0, j = 0;
        while (i < n || j < m) {
            if (i < n && j < m && a[prefix + i] == b[prefix + j]) {
                lines.append("  " + a[prefix + i]);
                ++i;
                ++j;
            } else if (i < n && (j == m || at(i + 1, j) >= at(i, j + 1))) {
                lines.append("- " + a[prefix + i++]);
            } else {
                lines.append("+ " + b[prefix + j++]);
            }
        }
    } else {
        for (qsizetype i = 0; i < n; ++i)
            lines.append("- " + a[prefix + i]);
        for (qsizetype j = 0; j < m; ++j)
            lines.append("+ " + b[prefix + j]);
    }
    for (qsizetype i = 0; i < std::min<qsizetype>(3, suffix); ++i)
        lines.append("  " + a[a.size() - suffix + i]);
    return lines;
}

bool saveConfig(const QString &root, const ConfigFile &before, const QByteArray &bytes, QString &error)
{
    ConfigFile current, replacement;
    if (!loadConfig(before.path, current, error))
        return false;
    if (current.path != before.path || current.bytes != before.bytes) {
        error = QStringLiteral("文件已被其他程序修改，请重新读取并预览。");
        return false;
    }
    if (bytes.size() > 1024 * 1024) {
        error = QStringLiteral("配置文件超过 1 MiB。");
        return false;
    }
    if (!decodeConfig(before.path, bytes, replacement, error))
        return false;
    if (bytes == current.bytes)
        return true;
    const auto dir = backups(root, before.path);
    if (!localPath(dir) || !QDir().mkpath(dir)) {
        error = QStringLiteral("无法创建本机备份目录。");
        return false;
    }
    const auto backup = QDir(dir).filePath(QDateTime::currentDateTimeUtc().toString("yyyyMMddHHmmsszzz-") +
                                          QUuid::createUuid().toString(QUuid::WithoutBraces) + ".bak");
    if (!writeBytes(backup, current.bytes, error))
        return false;
    ConfigFile checked;
    const bool reread = loadConfig(before.path, checked, error);
    if (reread && (checked.path != before.path || checked.bytes != current.bytes))
        error = QStringLiteral("文件在备份期间发生变化，请重新读取。");
    if (!reread || checked.path != before.path || checked.bytes != current.bytes ||
        !writeBytes(before.path, bytes, error)) {
        QFile::remove(backup);
        return false;
    }
    return true;
}

bool lastBackup(const QString &root, const ConfigFile &before, ConfigFile &backup, QString &error)
{
    const QDir dir(backups(root, before.path));
    const auto names = dir.entryList({"*.bak"}, QDir::Files, QDir::Name | QDir::Reversed);
    if (names.isEmpty()) {
        error = QStringLiteral("该配置文件还没有备份。");
        return false;
    }
    QByteArray bytes;
    return readBytes(dir.filePath(names.first()), bytes, error) && decodeConfig(before.path, bytes, backup, error);
}

Environment scanEnvironment(const QList<Service> &services, bool scanTools)
{
    Environment result;
    if (scanTools) {
        const QMap<QString, QPair<QString, QString>> tools{
            {"JDK", {"java.exe", "-version"}}, {"Node.js", {"node.exe", "--version"}},
            {"Docker CLI", {"docker.exe", "--version"}}, {"Git", {"git.exe", "--version"}},
            {"Nginx", {"nginx.exe", "-v"}}
        };
        for (auto it = tools.cbegin(); it != tools.cend(); ++it) {
            const auto path = resolveProgram(it->first);
            QString value = QStringLiteral("PATH 中未找到");
            if (!path.isEmpty()) {
                const auto version = execute(path, {it->second}, QCoreApplication::applicationDirPath());
                value = path + "\n" + (version.ok ? version.output.section(u'\n', 0, 0)
                                                   : QStringLiteral("版本读取失败"));
            }
            result.values.insert(it.key(), value);
        }
        const auto maven = QStandardPaths::findExecutable("mvn.cmd");
        QString value = QStringLiteral("PATH 中未找到");
        if (!maven.isEmpty() && localPath(maven)) {
            const QDir lib(QFileInfo(maven).absoluteDir().filePath("../lib"));
            const auto jars = localPath(lib.absolutePath()) ? lib.entryList({"maven-core-*.jar"}, QDir::Files)
                                                           : QStringList();
            value = maven + "\n" + (jars.isEmpty() ? QStringLiteral("未找到 Maven 核心库") : jars.join(", "));
        }
        result.values.insert("Maven", value);
    }
    const auto tcp = tcpListeners();
    result.complete = tcp.complete;
    const auto names = processNames();
    for (const auto &s : services) {
        if (s.port) {
            QStringList listeners;
            for (const auto &listener : tcp.listeners) {
                if (listener.port == s.port) {
                    const auto name = names.value(listener.pid, QStringLiteral("PID %1").arg(listener.pid));
                    listeners.append(listener.address + " · " + name);
                }
            }
            listeners.removeDuplicates();
            listeners.sort();
            const auto key = QStringLiteral("TCP %1 · %2").arg(s.port).arg(s.name);
            result.values.insert(key, listeners.isEmpty() ? QStringLiteral("无监听") : listeners.join("\n"));
        }
        if (localPath(s.directory)) {
            for (const auto &file : {"pom.xml", "package.json", "package-lock.json", "pnpm-lock.yaml", "yarn.lock"}) {
                const auto path = QDir(s.directory).filePath(file);
                if (!QFileInfo::exists(path))
                    continue;
                QByteArray bytes;
                QString error;
                const auto key = s.name + " / " + QString::fromLatin1(file);
                const auto read = readBytes(path, bytes, error, 8 * 1024 * 1024);
                result.values.insert(key, read ? digest(bytes) : error);
            }
        }
    }
    return result;
}

QStringList differences(const QJsonObject &baseline, const QJsonObject &current)
{
    QStringList result;
    auto keys = baseline.keys() + current.keys();
    keys.removeDuplicates();
    keys.sort(Qt::CaseInsensitive);
    for (const auto &key : keys) {
        if (baseline.value(key) != current.value(key))
            result.append(key);
    }
    return result;
}

bool loadBaseline(const QString &root, const QString &project, QJsonObject &baseline, QString &error)
{
    const auto path = baselinePath(root, project);
    if (!QFileInfo::exists(path)) {
        baseline = {};
        return true;
    }
    QByteArray bytes;
    if (!readBytes(path, bytes, error))
        return false;
    const auto doc = QJsonDocument::fromJson(bytes);
    if (!doc.isObject()) {
        error = QStringLiteral("环境基线文件损坏。");
        return false;
    }
    baseline = doc.object();
    return true;
}

bool saveBaseline(const QString &root, const QString &project, const QJsonObject &baseline, QString &error)
{
    if (!localPath(root) || !QDir().mkpath(root)) {
        error = QStringLiteral("无法创建本机数据目录。");
        return false;
    }
    return writeBytes(baselinePath(root, project), QJsonDocument(baseline).toJson(), error);
}

GitState inspectGit(const QString &directory)
{
    GitState state;
    state.directory = directory;
    const auto top = git(directory, {"rev-parse", "--show-toplevel"});
    if (!top.ok || !localPath(top.output)) {
        state.error = top.error.isEmpty() ? QStringLiteral("请选择本机 Git 工作区。") : top.error;
        return state;
    }
    state.directory = top.output;
    const auto status = git(top.output, {"status", "--porcelain=v1", "--branch", "--untracked-files=normal"});
    const auto branches = git(top.output, {"for-each-ref", "--format=%(refname:lstrip=2)", "refs/heads/"});
    if (!status.ok || !branches.ok) {
        state.error = !status.ok ? status.error : branches.error;
        if (state.error.isEmpty())
            state.error = QStringLiteral("无法读取 Git 工作区状态。");
        return state;
    }
    const auto statusLines = status.output.split(u'\n', Qt::SkipEmptyParts);
    const auto header = statusLines.value(0).mid(3);
    state.dirty = statusLines.size() > 1;
    if (header.startsWith("No commits yet on "))
        state.branch = header.mid(18);
    else if (header.startsWith("HEAD ("))
        state.branch = QStringLiteral("分离 HEAD");
    else
        state.branch = header.section("...", 0, 0);
    state.upstream = header.section("...", 1);
    state.branches = branches.output.split(u'\n', Qt::SkipEmptyParts);
    const auto commit = git(top.output, {"log", "-1", "--format=%h %s"});
    if (commit.ok)
        state.commit = commit.output;
    return state;
}

bool switchGit(const QString &directory, const QString &branch, QString &error)
{
    const auto state = inspectGit(directory);
    if (!state.error.isEmpty()) {
        error = state.error;
        return false;
    }
    if (state.dirty) {
        error = QStringLiteral("工作区有未提交或未跟踪的文件，请先处理改动。");
        return false;
    }
    if (!state.branches.contains(branch)) {
        error = QStringLiteral("请选择已存在的本地分支。");
        return false;
    }
    const auto result = git(state.directory, {"switch", "--no-guess", "--no-recurse-submodules", "--", branch});
    error = result.ok ? QString() : result.error;
    return result.ok;
}
}
