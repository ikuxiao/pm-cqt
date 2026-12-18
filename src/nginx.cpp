#include "nginx.h"
#include "storage.h"
#include "win_probe.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLockFile>
#include <QNetworkInterface>
#include <QProcess>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSet>
#include <QThread>
#include <QUuid>
#include <algorithm>
#include <utility>
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <shellapi.h>
#include <tlhelp32.h>

namespace lp {
namespace {
constexpr auto managedFile = "localpulse-lan.conf";

struct Directive {
    QStringList words;
    QList<Directive> children;
    QString source;
    qsizetype closingBrace = -1;
};

QString configDirectory(const NginxProfile &p) { return QFileInfo(p.config).absolutePath(); }
QString prefix(const NginxProfile &p) { return QFileInfo(p.executable).absolutePath() + '/'; }
QString mappingPath(const NginxProfile &p) { return QDir(configDirectory(p)).filePath(managedFile); }

bool validProfile(const NginxProfile &p)
{
    return localPath(p.executable) && QFileInfo(p.executable).isFile() &&
        QFileInfo(p.executable).fileName().compare("nginx.exe", Qt::CaseInsensitive) == 0 &&
        localPath(p.config) && QFileInfo(p.config).isFile();
}

bool parse(const QString &content, const QString &source, QList<Directive> &result)
{
    // Keep offset in UTF-16 units, matching QString insertion into the original config.
    static const QRegularExpression token(R"NG(\G\s*(?:(\#[^\r\n]*)|([{};])|((?:"(?:\\.|[^"\\])*"|'(?:\\.|[^'\\])*'|\$\{[^}]*\}|\\.|[^\s{};"'#\\])+)))NG");
    QList<QList<Directive> *> blocks{&result};
    QStringList words;
    qsizetype offset = 0;
    while (offset < content.size()) {
        const auto match = token.match(content, offset);
        if (!match.hasMatch())
            return content.sliced(offset).trimmed().isEmpty() && blocks.size() == 1 && words.isEmpty();
        offset = match.capturedEnd();
        const auto delimiter = match.captured(2);
        if (!delimiter.isEmpty()) {
            if (delimiter == "}") {
                if (blocks.size() == 1 || !words.isEmpty())
                    return false;
                blocks.removeLast();
                blocks.last()->last().closingBrace = match.capturedStart(2);
            } else {
                if (words.isEmpty())
                    return false;
                blocks.last()->append({std::exchange(words, {}), {}, source});
                if (delimiter == "{") {
                    if (blocks.size() >= 64)
                        return false;
                    blocks.append(&blocks.last()->last().children);
                }
            }
        } else if (!match.captured(3).isEmpty()) {
            auto word = match.captured(3);
            if (word.size() >= 2 && (word.front() == '\'' || word.front() == '"') && word.back() == word.front())
                word = word.mid(1, word.size() - 2);
            words.append(word);
        }
    }
    return words.isEmpty() && blocks.size() == 1;
}

QString readDirectives(const QString &file, QList<Directive> &nodes, QByteArray *bytes = nullptr)
{
    QByteArray content;
    QString error;
    if (!readBytes(file, content, error, 4 * 1024 * 1024))
        return QStringLiteral("%1：%2").arg(file, error);
    const auto decoded = QString::fromUtf8(content);
    if (decoded.toUtf8() != content || !parse(decoded, file, nodes))
        return QStringLiteral("无法解析 Nginx 配置：%1").arg(file);
    if (bytes)
        *bytes = content;
    return {};
}

QString expandIncludes(QList<Directive> &nodes, const QString &root, QSet<QString> &stack, qsizetype &remaining)
{
    QList<Directive> expanded;
    for (auto &node : nodes) {
        if (--remaining < 0)
            return QStringLiteral("Nginx 配置条目过多。");
        if (node.words.first() != "include") {
            if (const auto error = expandIncludes(node.children, root, stack, remaining); !error.isEmpty())
                return error;
            expanded.append(std::move(node));
            continue;
        }
        if (node.words.size() != 2 || stack.size() >= 24)
            return QStringLiteral("无效或过深的 Nginx include：%1").arg(node.source);
        const auto path = QDir::cleanPath(QDir(root).absoluteFilePath(node.words[1]));
        const QFileInfo info(path);
        if (!localPath(path))
            return QStringLiteral("Nginx include 必须位于本机磁盘：%1").arg(path);
        const bool glob = info.fileName().contains(QRegularExpression("[?*\\[]"));
        const auto files = glob ? info.dir().entryList({info.fileName()}, QDir::Files, QDir::Name) : QStringList{info.fileName()};
        for (const auto &name : files) {
            const auto file = info.dir().absoluteFilePath(name);
            const auto key = QFileInfo(file).canonicalFilePath().toCaseFolded();
            if (stack.contains(key))
                return QStringLiteral("Nginx include 循环：%1").arg(file);
            QList<Directive> included;
            if (const auto error = readDirectives(file, included); !error.isEmpty())
                return error;
            stack.insert(key);
            const auto error = expandIncludes(included, root, stack, remaining);
            stack.remove(key);
            if (!error.isEmpty())
                return error;
            expanded.append(std::move(included));
        }
    }
    nodes = std::move(expanded);
    return {};
}

QString load(const NginxProfile &p, QList<Directive> &nodes)
{
    if (!validProfile(p))
        return QStringLiteral("请选择本机 nginx.exe 和主配置文件。");
    if (const auto error = readDirectives(p.config, nodes); !error.isEmpty())
        return error;
    QSet<QString> stack{QFileInfo(p.config).canonicalFilePath().toCaseFolded()};
    qsizetype remaining = 100000;
    return expandIncludes(nodes, configDirectory(p), stack, remaining);
}

QPair<QString, int> endpoint(const QString &listen)
{
    const auto split = listen.lastIndexOf(':');
    bool numeric = false;
    const auto port = listen.mid(split + 1).toInt(&numeric);
    if (numeric)
        return {split < 0 ? QString("*") : listen.left(split), port};
    return {listen, listen.startsWith("unix:") ? 0 : 80};
}

QString destination(const QList<Directive> &nodes, const QString &fallback = {})
{
    for (const auto &node : nodes) {
        const auto key = node.words.first();
        if (key.endsWith("_pass") || key == "root" || key == "alias" || key == "return")
            return node.words.mid(1).join(' ');
    }
    return fallback;
}

bool validMapping(const NginxMapping &m)
{
    QHostAddress address;
    return address.setAddress(m.address) && address.protocol() == QAbstractSocket::IPv4Protocol &&
        address.toString() == m.address && !address.isLoopback() && address.isGlobal() &&
        m.external > 0 && m.external <= 65535 && m.internal > 0 && m.internal <= 65535 && m.external != m.internal;
}

QByteArray renderMappings(const QList<NginxMapping> &mappings)
{
    QByteArray data("# LocalPulse LAN mappings\n");
    for (const auto &m : mappings) {
        data += QString("server {\n    listen %1:%2;\n    location / {\n        proxy_pass http://127.0.0.1:%3;\n"
                        "        proxy_set_header Host $http_host;\n        proxy_set_header X-Real-IP $remote_addr;\n"
                        "        proxy_set_header X-Forwarded-For $remote_addr;\n    }\n}\n")
                    .arg(m.address).arg(m.external).arg(m.internal).toUtf8();
    }
    return data;
}

std::optional<NginxMapping> asMapping(const Directive &server)
{
    static const QRegularExpression upstream(R"(^http://127\.0\.0\.1:(\d+)$)");
    if (server.words != QStringList{"server"} || server.children.size() != 2 ||
        server.children[0].words.value(0) != "listen" || server.children[1].words != QStringList{"location", "/"})
        return {};
    const auto [address, port] = endpoint(server.children[0].words.value(1));
    const auto match = upstream.match(destination(server.children[1].children));
    const NginxMapping mapping{address, port, match.captured(1).toInt()};
    return validMapping(mapping) ? std::optional{mapping} : std::nullopt;
}

QString pidPath(const NginxProfile &p)
{
    QList<Directive> nodes;
    if (!load(p, nodes).isEmpty())
        return {};
    for (const auto &node : nodes) {
        if (node.words.first() == "pid")
            return QDir::cleanPath(QDir(prefix(p)).absoluteFilePath(node.words.value(1)));
    }
    return QDir(prefix(p)).filePath("logs/nginx.pid");
}

quint32 readPid(const NginxProfile &p, const QString &path)
{
    QByteArray bytes;
    QString error;
    if (!readBytes(path, bytes, error, 64))
        return 0;
    const auto pid = bytes.trimmed().toUInt();
    const auto process = queryProcess(pid);
    if (!process || QFileInfo(process->executable).canonicalFilePath().compare(
            QFileInfo(p.executable).canonicalFilePath(), Qt::CaseInsensitive) != 0)
        return 0;
    return pid;
}

QSet<quint32> workers(quint32 parent)
{
    QSet<quint32> result;
    const auto snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snapshot == INVALID_HANDLE_VALUE)
        return result;
    const auto close = qScopeGuard([&] { CloseHandle(snapshot); });
    PROCESSENTRY32W entry{sizeof(entry)};
    for (BOOL ok = Process32FirstW(snapshot, &entry); ok; ok = Process32NextW(snapshot, &entry)) {
        if (entry.th32ParentProcessID == parent && QString::fromWCharArray(entry.szExeFile).compare("nginx.exe", Qt::CaseInsensitive) == 0)
            result.insert(entry.th32ProcessID);
    }
    return result;
}

void setup(QProcess &process, const NginxProfile &p, const QStringList &arguments)
{
    process.setProgram(QDir::toNativeSeparators(p.executable));
    process.setWorkingDirectory(prefix(p));
    process.setArguments(QStringList{"-p", prefix(p), "-c", p.config} + arguments);
    process.setProcessChannelMode(QProcess::MergedChannels);
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) {
        a->flags &= ~CREATE_NEW_CONSOLE;
        a->flags |= CREATE_NO_WINDOW;
    });
}

QString invoke(const NginxProfile &p, const QStringList &args)
{
    QProcess process;
    setup(process, p, args);
    process.start();
    if (!process.waitForStarted(5000))
        return process.errorString();
    if (!process.waitForFinished(15000)) {
        process.kill();
        process.waitForFinished(3000);
        return QStringLiteral("Nginx 命令超时。");
    }
    if (process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0)
        return {};
    const auto output = QString::fromLocal8Bit(process.readAll()).trimmed();
    return output.isEmpty() ? QStringLiteral("Nginx 退出码 %1。").arg(process.exitCode()) : output;
}

template<class Condition> bool waitUntil(Condition condition)
{
    for (int attempt = 0; attempt < 100; ++attempt) {
        if (condition())
            return true;
        QThread::msleep(100);
    }
    return false;
}

QString quoted(QString value) { return '\'' + value.replace("'", "''") + '\''; }
}

std::optional<NginxProfile> discoverNginx()
{
    for (auto i = processNames(); const auto pid : i.keys()) {
        if (i.value(pid).compare("nginx.exe", Qt::CaseInsensitive) != 0)
            continue;
        const auto process = queryProcess(pid);
        if (process) {
            const NginxProfile p{QDir::fromNativeSeparators(process->executable),
                QFileInfo(process->executable).absolutePath() + "/conf/nginx.conf"};
            if (nginxPid(p) == pid)
                return p;
        }
    }
    return {};
}

QString inspectNginx(const NginxProfile &p, QList<NginxRoute> &routes)
{
    QList<Directive> root;
    routes.clear();
    if (const auto error = load(p, root); !error.isEmpty())
        return error;
    for (const auto &block : root) {
        if (block.words.first() != "http" && block.words.first() != "stream")
            continue;
        for (const auto &server : block.children) {
            if (server.words.first() != "server")
                continue;
            bool listening = false;
            const auto add = [&](const QString &address, int port) {
                bool locations = false;
                for (const auto &node : server.children) {
                    if (node.words.first() != "location")
                        continue;
                    locations = true;
                    const auto managed = QFileInfo(server.source).absoluteFilePath().compare(mappingPath(p), Qt::CaseInsensitive) == 0;
                    routes.append({address, node.words.mid(1).join(' '),
                        destination(node.children, destination(server.children)), node.source, port,
                        managed ? asMapping(server) : std::nullopt});
                }
                if (!locations)
                    routes.append({address, {}, destination(server.children), server.source, port, {}});
            };
            for (const auto &node : server.children) {
                if (node.words.first() == "listen") {
                    const auto [address, port] = endpoint(node.words.value(1));
                    add(address, port);
                    listening = true;
                }
            }
            if (!listening && block.words.first() == "http")
                add("*", 80);
        }
    }
    return {};
}

quint32 nginxPid(const NginxProfile &p) { return readPid(p, pidPath(p)); }

QString runNginx(const NginxProfile &p, NginxAction action)
{
    const auto path = pidPath(p);
    if (path.isEmpty() || !localPath(path))
        return QStringLiteral("无法从本机 Nginx 配置解析 PID 文件。");
    if (action != NginxAction::Stop) {
        if (const auto error = invoke(p, {"-t"}); !error.isEmpty() || action == NginxAction::Check)
            return error;
    }
    const auto pid = readPid(p, path);
    if (action == NginxAction::Reload) {
        if (!pid)
            return QStringLiteral("没有找到此配置对应的运行中 Nginx。");
        const auto previous = workers(pid);
        if (const auto error = invoke(p, {"-s", "reload"}); !error.isEmpty())
            return error;
        if (!waitUntil([&] { return !(workers(pid) - previous).isEmpty(); }))
            return QStringLiteral("reload 未观察到新 Worker。请检查 Nginx error.log。");
        return {};
    }
    if (pid) {
        if (action == NginxAction::Start)
            return QStringLiteral("此 Nginx 已在运行。");
        if (const auto error = invoke(p, {"-s", "quit"}); !error.isEmpty())
            return error;
        if (!waitUntil([&] { return !readPid(p, path) && !queryProcess(pid); }))
            return QStringLiteral("Nginx 尚未退出，请检查活动连接和 error.log。");
    }
    if (action == NginxAction::Stop)
        return {};
    QProcess process;
    setup(process, p, {});
    if (!process.startDetached())
        return process.errorString();
    return waitUntil([&] { const auto started = readPid(p, path); return started && !workers(started).isEmpty(); }) ? QString{} :
        QStringLiteral("未检测到 Nginx 主进程。请检查 error.log 和端口占用。");
}

QString saveNginxMapping(const NginxProfile &p, const QString &backupDirectory,
                         const std::optional<NginxMapping> &before, const std::optional<NginxMapping> &after)
{
    if (!validProfile(p) || (!before && !after))
        return QStringLiteral("请选择本机 Nginx 配置和映射。");
    if (after) {
        const auto interfaces = lanInterfaces();
        if (!validMapping(*after) || std::none_of(interfaces.cbegin(), interfaces.cend(), [&](const auto &entry) { return entry.first == after->address; }))
            return QStringLiteral("请选择本机局域网地址，并填写两个不同的有效端口。");
    }
    QLockFile lock(p.config + ".localpulse.lock");
    if (!lock.tryLock())
        return QStringLiteral("此 Nginx 配置正在修改。");
    QList<Directive> main;
    QByteArray original;
    if (const auto error = readDirectives(p.config, main, &original); !error.isEmpty())
        return error;
    auto http = std::find_if(main.cbegin(), main.cend(), [](const auto &node) { return node.words == QStringList{"http"} && node.closingBrace >= 0; });
    if (http == main.cend())
        return QStringLiteral("主文件中没有可插入映射的直接 http 块。");
    const bool included = std::any_of(http->children.cbegin(), http->children.cend(), [](const auto &node) {
        return node.words == QStringList{"include", managedFile};
    });
    QList<NginxRoute> routes;
    if (const auto error = inspectNginx(p, routes); !error.isEmpty())
        return error;
    const auto path = mappingPath(p);
    const bool existed = QFileInfo::exists(path);
    QList<NginxMapping> mappings;
    QByteArray oldMappings;
    if (existed) {
        QList<Directive> nodes;
        if (const auto error = readDirectives(path, nodes, &oldMappings); !error.isEmpty())
            return error;
        for (const auto &node : nodes) {
            const auto m = asMapping(node);
            if (!m)
                return QStringLiteral("映射文件包含手动修改，无法覆盖。");
            mappings.append(*m);
        }
        if (oldMappings != renderMappings(mappings) || !included)
            return QStringLiteral("映射文件已存在或包含手动修改，无法覆盖。");
    }
    if (before && !mappings.removeOne(*before))
        return QStringLiteral("原映射已变更，请刷新后再试。");
    if (after) {
        for (const auto &route : routes) {
            if (before && route.mapping == before)
                continue;
            if (route.port == after->external && (route.address == after->address || route.address == "*" ||
                route.address == "0.0.0.0" || route.address == "[::]"))
                return QStringLiteral("对外地址与已有 Nginx 监听冲突。");
        }
        for (const auto &listener : tcpListeners().listeners) {
            if (listener.port == after->external && (!before || before->external != after->external || before->address != after->address) &&
                (listener.address == after->address || listener.address == "0.0.0.0" || listener.address == "::"))
                return QStringLiteral("对外端口已被本机进程占用。");
        }
        mappings.append(*after);
    }
    const auto backup = QDir(backupDirectory).filePath(QUuid::createUuid().toString(QUuid::WithoutBraces));
    QString error;
    if (!localPath(backup) || !QDir().mkpath(backup) || !writeBytes(QDir(backup).filePath("nginx.conf"), original, error) ||
        (existed && !writeBytes(QDir(backup).filePath(managedFile), oldMappings, error)))
        return QStringLiteral("无法备份 Nginx 配置：%1").arg(error);
    QByteArray current;
    if (!readBytes(p.config, current, error, 4 * 1024 * 1024) || current != original || QFileInfo::exists(path) != existed ||
        (existed && (!readBytes(path, current, error, 4 * 1024 * 1024) || current != oldMappings)))
        return QStringLiteral("配置在编辑期间已改变，请重新读取。");
    const auto pid = nginxPid(p);
    QByteArray next = original;
    if (!included) {
        auto decoded = QString::fromUtf8(original);
        const QString eol = original.contains("\r\n") ? "\r\n" : "\n";
        decoded.insert(http->closingBrace, eol + "    include " + managedFile + ';' + eol);
        next = decoded.toUtf8();
    }
    const auto nextMappings = renderMappings(mappings);
    if (!writeBytes(path, nextMappings, error))
        return error;
    bool wroteMain = false;
    bool triedReload = false;
    if (included || (wroteMain = writeBytes(p.config, next, error))) {
        error = runNginx(p, NginxAction::Check);
        if (error.isEmpty() && pid) {
            triedReload = true;
            error = runNginx(p, NginxAction::Reload);
        }
        if (error.isEmpty())
            return {};
    }
    QString restoreError;
    const auto unchanged = [&](const QString &file, const QByteArray &expected) {
        return readBytes(file, current, restoreError, 4 * 1024 * 1024) && current == expected;
    };
    const bool restoreMain = !wroteMain || (unchanged(p.config, next) && writeBytes(p.config, original, restoreError));
    const bool restoreMappings = unchanged(path, nextMappings) &&
        (existed ? writeBytes(path, oldMappings, restoreError) : QFile::remove(path));
    if (!restoreMain || !restoreMappings)
        return QStringLiteral("%1\n自动恢复失败。备份：%2\n%3").arg(error, backup, restoreError);
    if (triedReload && nginxPid(p) && !(restoreError = runNginx(p, NginxAction::Reload)).isEmpty())
        return QStringLiteral("%1\n已恢复磁盘配置，恢复后的重载未确认：%2\n备份：%3").arg(error, restoreError, backup);
    return QStringLiteral("%1\n已恢复修改前的配置。备份：%2").arg(error, backup);
}

QList<QPair<QString, QString>> lanInterfaces()
{
    QList<QPair<QString, QString>> interfaces;
    for (const auto &adapter : QNetworkInterface::allInterfaces()) {
        MIB_IF_ROW2 row{};
        row.InterfaceIndex = adapter.index();
        if (GetIfEntry2(&row) != NO_ERROR || !row.InterfaceAndOperStatusFlags.HardwareInterface ||
            !adapter.flags().testFlag(QNetworkInterface::IsRunning))
            continue;
        for (const auto &entry : adapter.addressEntries()) {
            const auto ip = entry.ip();
            if (ip.protocol() == QAbstractSocket::IPv4Protocol && ip.isGlobal() && !ip.isLoopback())
                interfaces.append({ip.toString(), adapter.humanReadableName()});
        }
    }
    return interfaces;
}

QString updateNginxFirewall(const NginxProfile &p, const QString &address, const QString &adapter, int port, bool allow)
{
    if (!validProfile(p) || port < 1 || port > 65535 || address.isEmpty() || (allow && adapter.isEmpty()) ||
        (allow && !lanInterfaces().contains({address, adapter})))
        return QStringLiteral("请先选择本机局域网映射和网卡。");
    const auto key = p.executable.toCaseFolded() + '|' + p.config.toCaseFolded() + '|' + address + '|' + QString::number(port);
    const auto name = QString("LocalPulse-Nginx-") + QString::fromLatin1(QCryptographicHash::hash(key.toUtf8(), QCryptographicHash::Sha256).toHex().first(24));
    auto script = QString("$ErrorActionPreference='Stop'; $name=%1; $rule=Get-NetFirewallRule -Name $name -ErrorAction SilentlyContinue; ").arg(quoted(name));
    if (allow) {
        script += QString("$scope=@{Direction='Inbound';Action='Allow';Enabled='True';Profile='Private';Protocol='TCP';"
            "LocalPort=%2;LocalAddress=%3;RemoteAddress='LocalSubnet';InterfaceAlias=%4;Program=%5;EdgeTraversalPolicy='Block'}; "
            "if ($rule) { Set-NetFirewallRule -Name $name @scope | Out-Null } "
            "else { New-NetFirewallRule -Name $name -DisplayName %1 @scope | Out-Null }")
            .arg(quoted(QString("LocalPulse Nginx %1:%2").arg(address).arg(port)), QString::number(port), quoted(address),
                 quoted(adapter), quoted(QDir::toNativeSeparators(p.executable)));
    } else {
        script += "if ($rule) { Remove-NetFirewallRule -Name $name }";
    }
    const auto encoded = QByteArray(reinterpret_cast<const char *>(script.utf16()), script.size() * 2).toBase64();
    const auto executable = windowsPowerShell().toStdWString();
    const auto arguments = (QString("-NoProfile -NonInteractive -EncodedCommand ") + QString::fromLatin1(encoded)).toStdWString();
    SHELLEXECUTEINFOW info{sizeof(info)};
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.lpVerb = L"runas";
    info.lpFile = executable.c_str();
    info.lpParameters = arguments.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || !info.hProcess)
        return QStringLiteral("未能取得防火墙管理权限（Windows 错误 %1）。").arg(GetLastError());
    const auto close = qScopeGuard([&] { CloseHandle(info.hProcess); });
    if (WaitForSingleObject(info.hProcess, 60000) != WAIT_OBJECT_0)
        return QStringLiteral("防火墙命令仍未返回。请检查 Windows 防火墙规则。");
    DWORD code = 1;
    if (!GetExitCodeProcess(info.hProcess, &code) || code)
        return QStringLiteral("防火墙规则操作失败（退出码 %1）。").arg(code);
    return {};
}
}
