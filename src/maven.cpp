#include "maven.h"
#include "maven_lock.h"
#include "runtime.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QRegularExpression>
#include <QSet>
#include <QXmlStreamReader>
#include <archive.h>
#include <archive_entry.h>

namespace lp {
namespace {

bool isMaven(const QString &program)
{
    return QStringList{"mvn", "mvnd", "mvnw"}.contains(QFileInfo(program).completeBaseName().toLower());
}

bool isMavenDaemon(const QString &program)
{
    return QFileInfo(program).completeBaseName().compare("mvnd", Qt::CaseInsensitive) == 0;
}

QString pomArgument(const QStringList &arguments)
{
    for (qsizetype i = 0; i < arguments.size(); ++i) {
        const auto &arg = arguments.at(i);
        if (arg == "-f" || arg == "--file")
            return arguments.value(i + 1, QStringLiteral("."));
        if (arg.startsWith("--file="))
            return arg.sliced(7);
        if (arg.startsWith("-f="))
            return arg.sliced(3);
        if (arg.startsWith("-f") && arg.size() > 2 && !arg.startsWith("-fa") && arg != "-fn")
            return arg.sliced(2);
    }
    return {};
}

QList<qsizetype> mavenGoalPositions(const QStringList &arguments)
{
    static const QStringList optionsWithValues{"-f", "--file", "-s", "--settings", "-gs", "--global-settings",
        "-t", "--toolchains", "-gt", "--global-toolchains", "-pl", "--projects", "-P", "--activate-profiles",
        "-T", "--threads", "-rf", "--resume-from", "-l", "--log-file", "-b", "--builder", "-D", "--define"};
    QList<qsizetype> positions;
    for (qsizetype index = 0; index < arguments.size(); ++index) {
        if (optionsWithValues.contains(arguments.at(index)))
            ++index;
        else if (!arguments.at(index).startsWith(u'-'))
            positions.append(index);
    }
    return positions;
}

QString reactorRoot(const QString &pom, QString &error)
{
    const auto final = finalMavenPath(pom);
    if (final.isEmpty()) {
        error = QStringLiteral("找不到 Maven POM，请检查工作目录或 -f。");
        return {};
    }
    auto physical = QDir::fromNativeSeparators(final);
    if (physical.startsWith("//?/"))
        physical.remove(0, 4);
    if (!localPath(physical)) {
        error = QStringLiteral("Maven POM 必须位于本机磁盘。");
        return {};
    }
    QString root = QFileInfo(physical).absolutePath();
    QString target = normalizeMavenLockPath(final);
    QDir ancestor(root);
    while (ancestor.cdUp()) {
        const auto candidate = ancestor.filePath("pom.xml");
        if (!QFileInfo(candidate).isFile())
            continue;
        QByteArray source;
        if (!readBytes(candidate, source, error))
            return {};
        QXmlStreamReader xml(source);
        QStringList elements;
        bool containsTarget = false;
        while (!xml.atEnd()) {
            xml.readNext();
            if (xml.isDTD()) {
                error = QStringLiteral("无法安全解析聚合 POM，请显式设置 Maven 根目录。");
                return {};
            }
            if (xml.isStartElement()) {
                elements.append(xml.name().toString());
                if (elements.last() != "module" || elements.value(elements.size() - 2) != "modules")
                    continue;
                const auto module = xml.readElementText().trimmed();
                const auto direct = elements == QStringList{"project", "modules", "module"};
                elements.removeLast();
                if (module.contains("${")) {
                    error = QStringLiteral("聚合模块使用 Maven 属性，请显式设置 Maven 根目录。");
                    return {};
                }
                const auto modulePath = ancestor.absoluteFilePath(module);
                if (!localPath(modulePath))
                    continue;
                const auto modulePom = QFileInfo(modulePath).isDir() ? QDir(modulePath).filePath("pom.xml") : modulePath;
                if (normalizeMavenLockPath(finalMavenPath(modulePom)) == target) {
                    if (!direct) {
                        error = QStringLiteral("聚合模块由 Profile 决定，请显式设置 Maven 根目录。");
                        return {};
                    }
                    containsTarget = true;
                }
            } else if (xml.isEndElement()) {
                elements.removeLast();
            }
        }
        if (xml.hasError()) {
            error = QStringLiteral("无法解析聚合 POM，请显式设置 Maven 根目录。");
            return {};
        }
        if (containsTarget) {
            root = ancestor.absolutePath();
            target = normalizeMavenLockPath(finalMavenPath(candidate));
        }
    }
    return root;
}

QString findMavenTool(const QString &selection, const QString &root, const Command &original)
{
    if (selection == "wrapper")
        return resolveProgram(QDir(root).filePath("mvnw.cmd"));
    if (selection == "mvn" || selection == "mvnd") {
        if (QFileInfo(original.program).completeBaseName().compare(selection, Qt::CaseInsensitive) == 0) {
            const auto configured = resolveProgram(original.program);
            if (!configured.isEmpty())
                return configured;
        }
        const auto executable = resolveProgram(selection + ".exe");
        return executable.isEmpty() ? resolveProgram(selection + ".cmd") : executable;
    }
    return resolveProgram(selection);
}

bool launchMavenTool(MavenInvocation &invocation, const QString &tool, QString &error)
{
    auto &command = invocation.command;
    command.program = tool;
    if (QFileInfo(tool).suffix().compare("cmd", Qt::CaseInsensitive) != 0)
        return true;
    static const QRegularExpression unsafe(QStringLiteral("[\"%!?\\^&|<>\\r\\n\\x00]"));
    QStringList quoted;
    for (const auto &arg : QStringList{tool} + command.arguments) {
        if (unsafe.match(arg).hasMatch()) {
            error = QStringLiteral("Maven .cmd 参数包含命令解释器特殊字符，请保留原构建方式或使用原生 Maven 工具。");
            return false;
        }
        quoted.append(u'"' + arg + u'"');
    }
    // /s removes only the outer pair. Keep the following command body as one native argv segment.
    command.program = QDir(qEnvironmentVariable("SystemRoot")).filePath("System32/cmd.exe");
    invocation.nativeArguments = QStringLiteral("/d /v:off /s /c \"") + quoted.join(u' ') + u'"';
    return true;
}

}

QString mavenReactor(const Service &s, QString &error)
{
    const auto root = s.maven.value("root").toString();
    if (!root.isEmpty())
        return root;
    auto path = QDir(s.directory).absoluteFilePath(pomArgument(s.build.arguments));
    if (QFileInfo(path).isDir())
        path = QDir(path).filePath("pom.xml");
    if (!localPath(path)) {
        error = QStringLiteral("Maven POM 必须位于本机。");
        return {};
    }
    return reactorRoot(path, error);
}

bool prepareMavenInvocation(const Service &s, MavenBuild mode, MavenInvocation &invocation, QString &error)
{
    invocation = {};
    invocation.command = s.build;
    if (s.type != "Java")
        return true;
    const auto enabled = s.maven.value("enabled").toBool();
    const auto direct = isMaven(s.build.program);
    invocation.root = s.maven.value("root").toString();
    if (!localPath(s.directory)) {
        if (!enabled && invocation.root.isEmpty())
            return true;
        error = QStringLiteral("Maven 工作目录必须位于本机。");
        return false;
    }
    const auto alternate = direct ? pomArgument(s.build.arguments) : QString{};
    auto pom = QDir(s.directory).absoluteFilePath(alternate.isEmpty() ? QStringLiteral("pom.xml") : alternate);
    if (QFileInfo(pom).isDir())
        pom = QDir(pom).filePath("pom.xml");
    if (invocation.root.isEmpty() && !direct && !enabled && !QFileInfo(pom).isFile() && !s.repository.isEmpty() &&
        localPath(s.repository) && QFileInfo(QDir(s.repository).filePath("pom.xml")).isFile()) {
        pom = QDir(s.repository).filePath("pom.xml");
    }
    if (invocation.root.isEmpty() && (direct || enabled || QFileInfo(pom).isFile())) {
        if (!localPath(pom)) {
            error = QStringLiteral("Maven POM 必须位于本机。");
            return false;
        }
        invocation.root = reactorRoot(pom, error);
        if (invocation.root.isEmpty())
            return false;
    }
    if (!enabled) {
        if (isMavenDaemon(s.build.program))
            invocation.daemonLauncher = s.build.program;
        return true;
    }
    if (s.build.present() && !direct) {
        error = QStringLiteral("原构建命令由脚本或自定义程序封装。请先迁移到 Maven 参数，或关闭 Maven 优化以继续使用原命令。");
        return false;
    }

    auto selection = s.maven.value("executable").toString();
    if (selection.isEmpty() || selection == "auto") {
        if (!findMavenTool("wrapper", invocation.root, s.build).isEmpty())
            selection = "wrapper";
        else if (selection.isEmpty() && direct)
            selection = QFileInfo(s.build.program).isAbsolute() ? s.build.program : QFileInfo(s.build.program).completeBaseName().toLower();
        else
            selection = "mvnd";
    }
    auto tool = findMavenTool(selection, invocation.root, s.build);
    if (tool.isEmpty() && selection == "mvnd") {
        const auto fallback = s.maven.value("fallback").toString();
        tool = findMavenTool(fallback.isEmpty() ? QStringLiteral("mvn") : fallback, invocation.root, s.build);
        if (!tool.isEmpty())
            invocation.notice = QStringLiteral("找不到 mvnd，已在构建前选择配置的后备 Maven 工具。");
    }
    if (tool.isEmpty()) {
        error = QStringLiteral("找不到所选 Maven 工具。");
        return false;
    }
    auto &args = invocation.command.arguments;
    if (alternate.isEmpty() && !QFileInfo(pom).isFile())
        args << "-f" << QDir(invocation.root).filePath("pom.xml");
    // Keep project flags and their operands. Change only the declared package lifecycle.
    const auto goals = mavenGoalPositions(args);
    bool originalClean = false, plannedPackage = false;
    for (const auto index : goals) {
        const auto &goal = args.at(index);
        if (QStringList{"install", "deploy", "verify", "test", "compile"}.contains(goal)) {
            error = QStringLiteral("增量和完整构建需要专用 package 参数，请检查原 Maven 阶段。");
            return false;
        }
        originalClean |= goal == "clean";
    }
    for (auto goal = goals.crbegin(); goal != goals.crend(); ++goal)
        if (args.at(*goal) == "clean")
            args.removeAt(*goal);
    const auto full = mode == MavenBuild::Full ||
        (mode == MavenBuild::Default && s.maven.value("cleanByDefault").toBool(originalClean));
    const auto target = mode == MavenBuild::Default && s.maven.value("installLocally").toBool()
        ? QStringLiteral("install") : QStringLiteral("package");
    for (const auto index : mavenGoalPositions(args)) {
        if (args.at(index) != "package")
            continue;
        args[index] = target;
        if (full)
            args.insert(index, "clean");
        plannedPackage = true;
        break;
    }
    if (!plannedPackage) {
        if (full)
            args << "clean";
        args << target;
    }
    const auto repo = s.maven.value("repository").toString();
    if (!repo.isEmpty() && std::none_of(args.cbegin(), args.cend(), [](const QString &arg) {
            return arg.startsWith("-Dmaven.repo.local") || arg.startsWith("maven.repo.local=");
        }))
        args << "-Dmaven.repo.local=" + repo;
    const auto settings = s.maven.value("settings").toString();
    if (!settings.isEmpty() && std::none_of(args.cbegin(), args.cend(), [](const QString &arg) {
            return arg == "-s" || arg.startsWith("--settings") || (arg.startsWith("-s") && arg.size() > 2);
        }))
        args << "-s" << settings;
    const auto parallel = s.maven.value("parallelEnabled").toBool(mode == MavenBuild::Default);
    const auto threads = s.maven.value("threads").toInt();
    if (!parallel || threads > 0) {
        for (qsizetype i = args.size(); i-- > 0;) {
            const auto arg = args.at(i);
            if (arg == "-T" || arg == "--threads") {
                if (i + 1 < args.size())
                    args.removeAt(i + 1);
                args.removeAt(i);
            } else if (arg.startsWith("-T") || arg.startsWith("--threads=")) {
                args.removeAt(i);
            }
        }
        args << "-T" << QString::number(parallel ? threads : 1);
    } else if (std::none_of(args.cbegin(), args.cend(), [](const QString &arg) {
        return arg.startsWith("-T") || arg.startsWith("--threads");
    })) {
        args << "-T" << (mode == MavenBuild::Default ? "4" : "2");
    }
    invocation.native = true;
    if (isMavenDaemon(tool))
        invocation.daemonLauncher = tool;
    return launchMavenTool(invocation, tool, error);
}

bool isolateMavenDaemon(MavenInvocation &invocation, const QString &directory, QString &error)
{
    auto &args = invocation.command.arguments;
    const auto registryOption = [](QStringView property) {
        const auto equal = property.indexOf(u'=');
        const auto name = equal < 0 ? property : property.first(equal);
        return name == u"mvnd.daemonStorage" || name == u"mvnd.registry";
    };
    for (qsizetype i = args.size(); i-- > 0;) {
        const auto arg = args.at(i);
        if (arg == "-D" || arg == "--define") {
            if (i + 1 < args.size() && registryOption(args.at(i + 1))) {
                args.removeAt(i + 1);
                args.removeAt(i);
            }
        } else if ((arg.startsWith("-D") && registryOption(QStringView(arg).sliced(2))) ||
                   (arg.startsWith("--define=") && registryOption(QStringView(arg).sliced(9)))) {
            args.removeAt(i);
        }
    }
    args.prepend("-Dmvnd.daemonStorage=" + directory);
    return !invocation.native || launchMavenTool(invocation, invocation.daemonLauncher, error);
}

bool executableJar(const QString &path, QString &error)
{
    error = QStringLiteral("指定产物不是完整的可执行 JAR，或缺少 Main-Class。");
    if (!localPath(path) || !QFileInfo(path).isFile() || QFileInfo(path).suffix().compare("jar", Qt::CaseInsensitive) != 0)
        return false;
    std::unique_ptr<archive, decltype(&archive_read_free)> jar(archive_read_new(), archive_read_free);
    if (!jar || archive_read_support_format_zip(jar.get()) != ARCHIVE_OK ||
        archive_read_open_filename_w(jar.get(), QDir::toNativeSeparators(path).toStdWString().c_str(), 65536) != ARCHIVE_OK)
        return false;
    QByteArray manifest;
    QSet<QByteArray> classes;
    archive_entry *entry = nullptr;
    int status;
    char buffer[65536];
    while ((status = archive_read_next_header(jar.get(), &entry)) == ARCHIVE_OK) {
        const QByteArray name(archive_entry_pathname(entry));
        const bool isManifest = name == "META-INF/MANIFEST.MF";
        if (name.endsWith(".class"))
            classes.insert(name);
        qint64 length;
        while ((length = archive_read_data(jar.get(), buffer, sizeof(buffer))) > 0) {
            if (isManifest)
                manifest.append(buffer, length);
            if (manifest.size() > 1024 * 1024)
                return false;
        }
        if (length < 0)
            return false;
    }
    if (status != ARCHIVE_EOF)
        return false;
    manifest.replace("\r\n", "\n").replace("\n ", "");
    const auto mainSection = manifest.left(manifest.indexOf("\n\n"));
    for (const auto &line : mainSection.split('\n')) {
        if (line.left(12).toLower() != "main-class: ")
            continue;
        auto classPath = line.sliced(12).trimmed();
        classPath.replace('.', '/');
        if (classes.contains(classPath + ".class")) {
            error.clear();
            return true;
        }
    }
    return false;
}

QString mavenJarPath(const Service &s)
{
    const auto path = s.maven.value("jar").toString();
    return path.isEmpty() ? QString{} : QDir(s.directory).absoluteFilePath(path);
}

QString mavenJarModule(const Service &s)
{
    QDir module(QFileInfo(mavenJarPath(s)).absolutePath());
    if (module.dirName() != "target" || !module.cdUp())
        return {};
    QByteArray bytes;
    QString error;
    if (!readBytes(module.filePath("pom.xml"), bytes, error))
        return {};
    QXmlStreamReader xml(bytes);
    int depth = 0;
    while (!xml.atEnd()) {
        xml.readNext();
        if (xml.isDTD())
            return {};
        if (xml.isStartElement()) {
            ++depth;
            if (depth == 2 && xml.name() == u"artifactId") {
                const auto id = xml.readElementText().trimmed();
                static const QRegularExpression artifactId("^[A-Za-z0-9_.-]+$");
                return artifactId.match(id).hasMatch() ? id : QString{};
            }
        } else if (xml.isEndElement()) {
            --depth;
        }
    }
    return {};
}

bool jarLaunchCommand(const Service &s, const QString &stagedJar, Command &command, QString &error)
{
    command = s.start;
    const auto name = QFileInfo(command.program).completeBaseName().toLower();
    if (stagedJar.endsWith(".args") && (name == "java" || name == "javaw") &&
        localPathWithoutLinks(stagedJar) && QFileInfo(stagedJar).isFile()) {
        command.arguments = QStringList{u'@' + stagedJar};
        return true;
    }
    const auto jarIndex = command.arguments.indexOf("-jar");
    if ((name != "java" && name != "javaw") || jarIndex < 0 || jarIndex + 1 >= command.arguments.size()) {
        error = QStringLiteral("JAR 操作需要将启动命令配置为本机 java.exe 或 javaw.exe，并提供 -jar 参数。");
        return false;
    }
    command.arguments[jarIndex + 1] = stagedJar;
    if (s.maven.value("fastStartup").toBool() &&
        std::none_of(command.arguments.cbegin(), command.arguments.cbegin() + jarIndex, [](const QString &arg) {
            return arg.startsWith("-XX:TieredStopAtLevel=") || arg == "-XX:-TieredCompilation" || arg == "-Xint" || arg == "-Xcomp";
        })) {
        const auto env = QProcessEnvironment::systemEnvironment();
        bool configured = false;
        for (const auto *key : {"JDK_JAVA_OPTIONS", "_JAVA_OPTIONS", "JAVA_TOOL_OPTIONS"}) {
            const auto flags = command.environment.value(key, env.value(key));
            configured |= flags.contains("TieredStopAtLevel") || flags.contains("-TieredCompilation") ||
                          flags.contains("-Xint") || flags.contains("-Xcomp");
        }
        if (!configured)
            command.arguments.insert(jarIndex, "-XX:TieredStopAtLevel=1");
    }
    return true;
}

bool prepareMavenDevelopment(const Service &s, const QString &result, MavenInvocation &invocation, QString &error)
{
    const auto recipe = s.maven.value("developmentRecipe").toString();
    const auto helper = QDir(QCoreApplication::applicationDirPath()).filePath("Invoke-MavenDevelopment.ps1");
    const auto java = QFileInfo(s.start.program).completeBaseName().toLower();
    if (!s.port || s.restart.present() || (java != "java" && java != "javaw") ||
        !localPathWithoutLinks(recipe) || !QFileInfo(recipe).isFile() || !QFileInfo(helper).isFile()) {
        error = QStringLiteral("增量编译需要本机开发运行配置、Java 启动命令和就绪端口。可关闭增量编译继续使用原命令。");
        return false;
    }
    invocation.root = mavenReactor(s, error);
    if (invocation.root.isEmpty())
        return false;
    invocation.command.program = QDir(qEnvironmentVariable("SystemRoot")).filePath("System32/WindowsPowerShell/v1.0/powershell.exe");
    invocation.command.arguments = QStringList{"-NoProfile", "-NonInteractive", "-File", helper,
        "-Recipe", recipe, "-Source", invocation.root, "-Result", result,
        "-Java", resolveProgram(s.start.program)};
    const auto configuredThreads = s.maven.value("threads").toInt();
    const auto threads = s.maven.value("parallelEnabled").toBool(true) ? (configuredThreads > 0 ? configuredThreads : 4) : 1;
    if (threads <= 8)
        invocation.command.arguments += QStringList{"-Threads", QString::number(threads)};
    else {
        error = QStringLiteral("开发构建线程数须在 1 到 8 之间。");
        return false;
    }
    return true;
}

}
