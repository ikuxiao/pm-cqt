#include "window.h"
#include "ui.h"

#include <QApplication>
#include <QCheckBox>
#include <QCloseEvent>
#include <QComboBox>
#include <QDesktopServices>
#include <QCryptographicHash>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QInputDialog>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPainter>
#include <QRegularExpression>
#include <QSet>
#include <QSettings>
#include <QShortcut>
#include <QStyleOptionButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStatusBar>
#include <QSystemTrayIcon>
#include <QTabBar>
#include <QTimer>
#include <QTreeWidget>
#include <array>
#include <QUuid>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>
#include <functional>
#include <limits>

using namespace lp;
using namespace ui;

namespace {
constexpr int idRole = Qt::UserRole;
const QString dash = QStringLiteral("—");
const QString offlineMaven = QStringLiteral("PMC_LOCAL_MAVEN");
const QString offlineMavenThreads = QStringLiteral("PMC_LOCAL_MAVEN_THREADS");

bool isOfflineLauncher(const QString &path)
{
    return QFileInfo(QDir::fromNativeSeparators(path)).fileName().compare(
        QStringLiteral("Invoke-OfflineMaven.ps1"), Qt::CaseInsensitive) == 0;
}

QString offlineLauncherPath()
{
    return QDir(QCoreApplication::applicationDirPath()).filePath("Invoke-OfflineMaven.ps1");
}

int wrapperMavenArgument(const Command &command)
{
    const auto shell = QFileInfo(QDir::fromNativeSeparators(command.program)).completeBaseName().toLower();
    if (shell != "powershell" && shell != "pwsh")
        return -1;
    static const QRegularExpression fileOption("^-File$", QRegularExpression::CaseInsensitiveOption);
    const int fileFlag = command.arguments.indexOf(fileOption);
    if (fileFlag < 0 || fileFlag + 1 >= command.arguments.size())
        return -1;
    const auto script = command.arguments.at(fileFlag + 1);
    if (!script.endsWith(".ps1", Qt::CaseInsensitive) || !localPathWithoutLinks(script))
        return -1;
    int argument = -1;
    for (int index = fileFlag + 2; index < command.arguments.size(); ++index) {
        if (command.arguments.at(index).compare("-Maven", Qt::CaseInsensitive) != 0)
            continue;
        if (argument >= 0 || index + 1 >= command.arguments.size())
            return -1;
        argument = ++index;
    }
    if (argument < 0)
        return -1;
    const auto maven = command.arguments.at(argument);
    if (QFileInfo(QDir::fromNativeSeparators(maven)).fileName().compare("mvn.cmd", Qt::CaseInsensitive) != 0 ||
        !localPathWithoutLinks(maven) || !QFileInfo(maven).isFile() ||
        !localPathWithoutLinks(offlineLauncherPath()) || !QFileInfo(offlineLauncherPath()).isFile())
        return -1;
    QByteArray source;
    QString problem;
    if (!readBytes(script, source, problem, 256 * 1024))
        return -1;
    const auto code = QString::fromUtf8(source);
    static const QRegularExpression mavenCall(
        R"((?im)^\h*&\h+\$Maven\h+@arguments\h*(?:#[^\r\n]*)?\r?$)");
    static const QRegularExpression offlineArgs(
        R"((?im)^\h*\$arguments\h*=\h*@\(\s*['"](?:-o|--offline)['"]\s*,)");
    return mavenCall.match(code).hasMatch() && offlineArgs.match(code).hasMatch() ? argument : -1;
}

struct DirectMavenScript {
    int argument = -1;
    QString script;
    QByteArray digest;
    bool installs = false;
};

DirectMavenScript directMavenScript(const Command &command)
{
    const auto shell = QFileInfo(QDir::fromNativeSeparators(command.program)).completeBaseName().toLower();
    if (shell != "powershell" && shell != "pwsh")
        return {};
    static const QRegularExpression fileOption("^-File$", QRegularExpression::CaseInsensitiveOption);
    const int option = command.arguments.indexOf(fileOption);
    if (option < 0 || option + 2 != command.arguments.size())
        return {};
    const auto script = command.arguments.at(option + 1);
    QByteArray bytes;
    QString error;
    if (!script.endsWith(".ps1", Qt::CaseInsensitive) || !localPathWithoutLinks(script) ||
        !readBytes(script, bytes, error, 256 * 1024))
        return {};
    const auto source = QString::fromUtf8(bytes);
    const auto digest = QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex();
    static const QRegularExpression call(
        R"((?im)^\h*&\h+'([a-z]:[/\\][^'\r\n]*[/\\]mvn\.cmd)'\h+([^\r\n#]+?)\h*\r?$)");
    static const QRegularExpression offline(R"((?:^|\h)(?:-o|--offline)(?=\h|$))");
    static const QRegularExpression threads(R"((?:^|\h)(?:-T|--threads)(?=$|[=\h0-9]))");
    if (source.contains("MAVEN_ARGS", Qt::CaseInsensitive))
        return {};
    auto calls = call.globalMatch(source);
    if (!calls.hasNext())
        return {};
    const auto match = calls.next();
    const auto arguments = match.captured(2);
    const auto maven = match.captured(1);
    if (calls.hasNext() || !offline.match(arguments).hasMatch() || threads.match(arguments).hasMatch() ||
        !localPathWithoutLinks(maven) || !readBytes(maven, bytes, error, 256 * 1024) ||
        !bytes.contains("%MAVEN_ARGS% %MAVEN_CMD_LINE_ARGS%"))
        return {};
    // Avoid competing inherited thread options. The existing command remains available unchanged.
    auto mavenArgs = qEnvironmentVariable("MAVEN_ARGS");
    for (auto it = command.environment.cbegin(); it != command.environment.cend(); ++it) {
        if (it.key().compare("MAVEN_ARGS", Qt::CaseInsensitive) == 0)
            mavenArgs = it.value();
    }
    if (threads.match(mavenArgs).hasMatch())
        return {};
    static const QRegularExpression package(R"((?:^|\h)package$)");
    static const QRegularExpression context(R"((?im)(?:\$(?:PSScriptRoot|PSCommandPath|MyInvocation)\b|^\h*param\h*\())");
    return {option + 1, script, digest, package.match(arguments).hasMatch() && !context.match(source).hasMatch()};
}

bool usesNativeMaven(const Service &service)
{
    return service.maven.value("enabled").toBool() ||
        (service.developmentEnabled() && !service.maven.value("installLocally").toBool());
}

bool supportsMavenInstall(const Service &service)
{
    return service.maven.value("enabled").toBool() || wrapperMavenArgument(service.build) >= 0 ||
        directMavenScript(service.build).installs ||
        (!service.build.environment.value(offlineMaven).isEmpty() &&
         std::any_of(service.build.arguments.cbegin(), service.build.arguments.cend(), isOfflineLauncher));
}

bool supportsBuildThreads(const Service &service)
{
    if (service.type != "Java" || !service.canBuild())
        return false;
    return usesNativeMaven(service) || wrapperMavenArgument(service.build) >= 0 || directMavenScript(service.build).argument >= 0 ||
        (!service.build.environment.value(offlineMaven).isEmpty() &&
         std::any_of(service.build.arguments.cbegin(), service.build.arguments.cend(), isOfflineLauncher));
}

std::optional<int> configuredBuildThreads(const Service &service)
{
    if (usesNativeMaven(service)) {
        if (!service.maven.value("parallelEnabled").toBool(true))
            return 1;
        const auto configured = service.maven.value("threads").toInt();
        if (configured)
            return configured >= 1 && configured <= 8 ? configured : 0;
        for (qsizetype i = 0; i < service.build.arguments.size(); ++i) {
            const auto arg = service.build.arguments.at(i);
            if (arg == "-T" || arg == "--threads" || arg.startsWith("-T") || arg.startsWith("--threads="))
                return 0;
        }
    } else if (service.build.environment.contains(offlineMavenThreads)) {
        const auto configured = service.build.environment.value(offlineMavenThreads).toInt();
        return configured >= 1 && configured <= 8 ? configured : 0;
    }
    return std::nullopt;
}

QString threadPreferenceKey(const QString &scope, const QString &name)
{
    return scope + '/' + QString::fromLatin1(name.toUtf8().toHex());
}

std::optional<int> chooseBuildThreads(QWidget *parent, QSettings &preferences, const QString &key,
                                      int initial, const QString &scope)
{
    QStringList choices{QStringLiteral("沿用各服务配置，未配置时用 4 线程")};
    for (int threads = 1; threads <= 8; ++threads)
        choices.append(QString::number(threads));
    bool accepted = false;
    const auto previous = std::clamp(preferences.value(key, initial).toInt(), 0, 8);
    const auto value = QInputDialog::getItem(parent, QStringLiteral("Maven 构建线程数"),
        scope, choices, previous, false, &accepted);
    if (!accepted)
        return std::nullopt;
    return choices.indexOf(value);
}

void applyBuildThreads(Service &service, int threads)
{
    const auto count = threads ? threads : configuredBuildThreads(service).value_or(4);
    if (usesNativeMaven(service)) {
        if (count) {
            service.maven.insert("parallelEnabled", count > 1);
            service.maven.insert("threads", count);
        }
    } else {
        const auto argument = wrapperMavenArgument(service.build);
        const auto goal = service.maven.value("installLocally").toBool();
        const auto direct = argument < 0 ? directMavenScript(service.build) : DirectMavenScript{};
        if (argument >= 0) {
            service.build.environment.insert(offlineMaven, service.build.arguments.at(argument));
            service.build.arguments[argument] = QDir::toNativeSeparators(offlineLauncherPath());
        }
        if (direct.argument >= 0 && count) {
            auto mavenArgs = qEnvironmentVariable("MAVEN_ARGS");
            for (auto it = service.build.environment.begin(); it != service.build.environment.end(); ++it) {
                if (it.key().compare("MAVEN_ARGS", Qt::CaseInsensitive) == 0) {
                    mavenArgs = it.value();
                    service.build.environment.erase(it);
                    break;
                }
            }
            service.build.environment.insert("MAVEN_ARGS", mavenArgs + QStringLiteral(" -T %1").arg(count));
        }
        if (count)
            service.build.environment.insert(offlineMavenThreads, QString::number(count));
        if (goal && direct.installs) {
            const auto adapter = QDir(QCoreApplication::applicationDirPath()).filePath("Invoke-OfflineMavenInstall.ps1");
            if (localPathWithoutLinks(adapter) && QFileInfo(adapter).isFile()) {
                service.build.environment.insert("PMC_MAVEN_WRAPPER", direct.script);
                service.build.environment.insert("PMC_MAVEN_WRAPPER_SHA256", QString::fromLatin1(direct.digest));
                service.build.arguments[direct.argument] = QDir::toNativeSeparators(adapter);
                service.build.environment.insert("PMC_LOCAL_MAVEN_GOAL", "install");
            }
        } else if (goal && (argument >= 0 || (!service.build.environment.value(offlineMaven).isEmpty() &&
                   std::any_of(service.build.arguments.cbegin(), service.build.arguments.cend(), isOfflineLauncher)))) {
            service.build.environment.insert("PMC_LOCAL_MAVEN_GOAL", "install");
        }
    }
}

const std::array healthLabels{
    QStringLiteral("绿色 · 运行中"), QStringLiteral("黄色 · 启动或停止中"),
    QStringLiteral("红色 · 异常"), QStringLiteral("灰色 · 已停止或未确认")};
const std::array<QColor, healthLabels.size()> healthColors{
    QColor("#43d6a4"), QColor("#f0bd50"), QColor("#ff777f"), QColor("#8793a7")};
using HealthCounts = std::array<int, healthLabels.size()>;

QString healthTooltip(const ServiceStatus &status)
{
    QStringList details{status.state};
    for (const auto &detail : {status.healthDetail, status.error, status.source}) {
        if (!detail.isEmpty())
            details.append(detail);
    }
    return details.join('\n');
}

void paintHealthDot(QPainter &painter, const QRectF &area, size_t status)
{
    painter.setPen(Qt::NoPen);
    painter.setBrush(healthColors[status]);
    painter.drawEllipse(area);
}

const QIcon &healthIcon(ServiceHealth health)
{
    static const auto icons = [] {
        std::array<QIcon, healthLabels.size()> result;
        for (size_t i = 0; i < result.size(); ++i) {
            QPixmap dot(24, 24);
            dot.setDevicePixelRatio(2);
            dot.fill(Qt::transparent);
            QPainter painter(&dot);
            painter.setRenderHint(QPainter::Antialiasing);
            paintHealthDot(painter, QRectF(1.5, 1.5, 9, 9), i);
            painter.end();
            for (const auto mode : {QIcon::Normal, QIcon::Active, QIcon::Selected, QIcon::Disabled})
                result[i].addPixmap(dot, mode);
        }
        return result;
    }();
    return icons[size_t(health)];
}

class ProjectStatusCounts final : public QWidget {
public:
    ProjectStatusCounts(int serviceCount, QWidget *parent) : QWidget(parent), total(serviceCount)
    {
        setAttribute(Qt::WA_TransparentForMouseEvents);
        setStyleSheet("background: transparent;");
        const auto &metrics = fontMetrics();
        const auto visible = std::min(total, int(healthLabels.size()));
        int digitWidth = 0;
        for (const auto digit : QStringLiteral("0123456789"))
            digitWidth = std::max(digitWidth, metrics.horizontalAdvance(digit));
        // Reserve space for any state mix so auto-refresh cannot move tabs or scroll buttons.
        const auto width = visible ? visible * (dotSize + dotGap + digitWidth * int(QString::number(total).size())) +
                                         (visible - 1) * badgeGap : metrics.horizontalAdvance('0');
        setFixedSize(width + 12, metrics.height());
    }

    void setCounts(const HealthCounts &next)
    {
        if (counts != next) {
            counts = next;
            update();
        }
    }

    const int total;

protected:
    void paintEvent(QPaintEvent *) override
    {
        QPainter painter(this);
        painter.setRenderHint(QPainter::Antialiasing);
        const auto metrics = painter.fontMetrics();
        const int baseline = (height() - metrics.height()) / 2 + metrics.ascent();
        if (!total) {
            painter.setPen(palette().color(QPalette::WindowText));
            painter.drawText(0, baseline, QStringLiteral("0"));
            return;
        }
        int x = 0;
        for (size_t i = 0; i < counts.size(); ++i) {
            if (!counts[i])
                continue;
            paintHealthDot(painter, QRectF(x, (height() - dotSize) / 2.0, dotSize, dotSize), i);
            x += dotSize + dotGap;
            const auto number = QString::number(counts[i]);
            painter.setPen(palette().color(QPalette::WindowText));
            painter.drawText(x, baseline, number);
            x += metrics.horizontalAdvance(number) + badgeGap;
        }
    }

private:
    static constexpr int dotSize = 7, dotGap = 4, badgeGap = 7;
    HealthCounts counts{};
};

class ProjectTabs final : public QTabBar {
protected:
    QSize minimumTabSizeHint(int index) const override
    {
        return fontMetrics().horizontalAdvance(tabText(index)) <= 64
            ? tabSizeHint(index) : QTabBar::minimumTabSizeHint(index);
    }

    QSize tabSizeHint(int index) const override
    {
        auto size = QTabBar::tabSizeHint(index);
        const auto titleWidth = fontMetrics().horizontalAdvance(tabText(index));
        size.rwidth() -= std::max(0, titleWidth - 136);
        return size;
    }
};

QString buildStateText(BuildState state)
{
    switch (state) {
    case BuildState::Unconfigured: return QStringLiteral("未配置");
    case BuildState::Ready: return QStringLiteral("待构建");
    case BuildState::Building: return QStringLiteral("构建中");
    case BuildState::Succeeded: return QStringLiteral("成功");
    case BuildState::Failed: return QStringLiteral("失败");
    }
    return {};
}

const QString theme = QStringLiteral(R"(
    QWidget { background: #0f1218; color: #eaf0fa; }
    QDialog, QMessageBox { background: #161b26; }
    QWidget#top, QWidget#side, QWidget#drawerBar { background: #151923; }
    QWidget#top { border-bottom: 1px solid #282f3f; }
    QWidget#side { border-right: 1px solid #282f3f; }
    QFrame#card { background: #222838; border: 1px solid #2a3245; border-radius: 10px; }
    QLabel, QCheckBox { background: transparent; }
    QLabel#brand { font-size: 20px; font-weight: 750; }
    QLabel#title { font-size: 16px; font-weight: 700; }
    QLabel#muted { color: #98a8c1; }
    QLabel#value { font-size: 24px; font-weight: 700; }
    QLabel#alerts { color: #ffbf47; font-size: 24px; font-weight: 700; }
    QListWidget, QTreeWidget, QTableWidget, QPlainTextEdit {
        border: 1px solid #2a3245; border-radius: 8px; alternate-background-color: #1d2331;
        selection-background-color: #223650; selection-color: #f2f6fc;
    }
    QListWidget#navigation, QTreeWidget { background: #151923; border: none; outline: none; }
    QListWidget::item { padding: 9px; border-radius: 6px; }
    QListWidget#navigation::item { color: #a2b4cc; padding: 10px; }
    QListWidget#navigation::item:selected { background: #202e47; color: #6da8ff; font-weight: 700; }
    QTreeWidget::item { padding: 5px 1px; }
    QTreeWidget::item:selected { background: #202e47; }
    QTableWidget { background: #222838; outline: none; }
    QTableWidget::item { padding: 6px 8px; }
    QHeaderView::section { background: #171c27; border: none; padding: 9px; color: #9eb0c9; font-weight: 650; }
    QPlainTextEdit { background: #0d1117; padding: 7px; }
    QLineEdit, QComboBox, QSpinBox {
         background: #111620; border: 1px solid #303a4e; border-radius: 6px; padding: 6px 8px;
         selection-background-color: #245da7;
    }
    QLineEdit:focus, QComboBox:focus, QSpinBox:focus, QPlainTextEdit:focus { border-color: #548ffe; }
    QComboBox QAbstractItemView { background: #1c2331; border: 1px solid #303a4e; selection-background-color: #284572; }
    QPushButton { background: #242c3c; border: 1px solid #2e394e; border-radius: 7px; padding: 6px 10px; }
    QPushButton:hover { background: #2c3850; border-color: #4b6b9c; }
    QPushButton:focus { border-color: #70a7ff; }
    QPushButton:disabled { color: #75849b; background: #1a202c; border-color: #252d3d; }
    QPushButton[role="primary"]:enabled { background: #2e72dc; border-color: #397fef; font-weight: 650; }
    QPushButton[role="primary"]:hover { background: #3882ef; }
    QPushButton[role="positive"]:enabled { color: #47d8a8; }
    QPushButton[role="danger"]:enabled { color: #ff8190; }
    QPushButton[role="compact"] { padding: 4px 7px; }
    QTabBar::tab { background: #242c3c; border: 1px solid #2e394e; border-radius: 7px; padding: 6px 13px; margin-right: 5px; }
    QTabBar::tab:selected { background: #24487a; border-color: #518eef; color: #f2f6ff; font-weight: 650; }
    QTabBar::tab:hover:!selected { background: #2c3850; }
    QStatusBar { background: #151923; color: #98a8c1; }
    QMenu { background: #1c2331; border: 1px solid #303a4e; }
    QMenu::item:selected { background: #24416c; }
)");

QIcon pulseIcon()
{
    QPixmap pixmap(48, 48);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QColor("#213852"));
    painter.drawRoundedRect(QRectF(2, 2, 44, 44), 12, 12);
    painter.setPen(QPen(QColor("#38d6a2"), 4, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.drawPolyline(QPolygonF{{9, 25}, {17, 25}, {22, 15}, {27, 33}, {32, 23}, {39, 23}});
    return QIcon(pixmap);
}

QStringList argLines(QPlainTextEdit *editor)
{
    const auto text = editor->toPlainText();
    return text.isEmpty() ? QStringList() : text.split(u'\n');
}
}

MainWindow::MainWindow(const QString &dataDirectory, bool loopbackOnly)
    : store(dataDirectory), operationHistory(dataDirectory), runtime(this),
      remoteListener(store, runtime, loopbackOnly), remoteClient(dataDirectory, loopbackOnly)
{
    isolatedManager = loopbackOnly;
    runtime.setHistoryPath(QDir(dataDirectory).filePath("service-history.json"));
    runtime.setOperationHistory(operationHistory);
    const auto version = QCoreApplication::applicationVersion();
    const auto product = version.isEmpty() ? QStringLiteral("pmc") : QStringLiteral("pmc v%1").arg(version);
    setWindowTitle(product);
    setWindowIcon(pulseIcon());
    setStyleSheet(theme);
    auto font = QApplication::font();
    font.setFamily(QFontDatabase::hasFamily("Inter") ? "Inter" : "Segoe UI");
    font.setPointSize(10);
    setFont(font);
    resize(1360, 850);
    setMinimumSize(1030, 665);

    QString loadError;
    canSave = store.load(loadError);
    activeProject = store.projects.value(0);
    auto *root = new QWidget;
    auto *layout = new QVBoxLayout(root);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->setSpacing(0);
    setCentralWidget(root);
    auto *top = new QWidget;
    top->setObjectName("top");
    auto *tools = new QHBoxLayout(top);
    tools->setContentsMargins(15, 10, 15, 10);
    auto *mark = label("");
    mark->setPixmap(windowIcon().pixmap(27));
    tools->addWidget(mark);
    tools->addWidget(label(product, "brand"));
    tools->addSpacing(8);
    mysql = new QComboBox;
    mysql->setObjectName("mysqlMode");
    mysql->setAccessibleName(QStringLiteral("MySQL 数据源"));
    mysql->setToolTip(QStringLiteral("停止项目后端后可切换数据库。两套数据库独立保存。"));
    mysql->addItem(QStringLiteral("本机 MySQL"), "local");
    mysql->addItem(QStringLiteral("Docker MySQL"), "docker");
    connect(mysql, &QComboBox::currentIndexChanged, this, [this](int index) {
        switchMysql(mysql->itemData(index).toString());
    });
    tools->addWidget(mysql);
    auto *search = button(QStringLiteral("搜索命令或服务   Ctrl+K"));
    search->setObjectName("paletteButton");
    connect(search, &QPushButton::clicked, this, &MainWindow::palette);
    tools->addWidget(search);
    tools->addStretch();
    const QList<QPair<QString, Action>> actions{
        {QStringLiteral("全部启动"), Action::Start}, {QStringLiteral("全部停止"), Action::Stop},
        {QStringLiteral("全部重启"), Action::Restart}, {QStringLiteral("构建项目"), Action::Build}
    };
    for (const auto &[name, action] : actions) {
        auto *control = button(name, action == Action::Start ? "positive" : action == Action::Stop ? "danger" : nullptr);
        connect(control, &QPushButton::clicked, this, [this, action] { batch(action); });
        tools->addWidget(control);
        if (action == Action::Build) {
            projectBuildButton = control;
            control->setObjectName("buildProject");
            control->setToolTip(QStringLiteral("串行执行当前项目已配置的构建命令"));
        } else {
            batchButtons.append(control);
        }
    }
    auto *add = button(QStringLiteral("＋ 新增服务"), "primary");
    add->setObjectName("addService");
    tools->addWidget(add);
    connect(add, &QPushButton::clicked, this, [this] { editService(); });
    layout->addWidget(top);

    auto *projectBar = new QWidget;
    auto *projectTools = new QHBoxLayout(projectBar);
    projectTools->setContentsMargins(15, 6, 15, 6);
    project = new ProjectTabs;
    project->setObjectName("projects");
    project->setAccessibleName(QStringLiteral("切换项目"));
    project->setExpanding(false);
    project->setUsesScrollButtons(true);
    project->setElideMode(Qt::ElideRight);
    projectTools->addWidget(project, 1);
    auto *newProject = button(QStringLiteral("＋ 新建项目"));
    auto *deleteProject = button(QStringLiteral("删除项目"), "danger");
    deleteProject->setObjectName("deleteProject");
    auto *trash = button(QStringLiteral("草稿箱"));
    trash->setObjectName("trashButton");
    auto *configFolder = button(QStringLiteral("配置目录"));
    configFolder->setToolTip(QStringLiteral("打开当前数据目录下的配置文件目录。"));
    auto *reload = button(QStringLiteral("重新加载配置"));
    reload->setObjectName("reloadConfiguration");
    reload->setToolTip(QStringLiteral("从磁盘重新读取项目与公共服务配置，保留运行中的服务。"));
    projectTools->addWidget(configFolder);
    projectTools->addWidget(reload);
    configTransfer = button(QStringLiteral("导入 / 备份 / 恢复"), "primary");
    configTransfer->setObjectName("configTransfer");
    auto *fileMenu = new QMenu(configTransfer);
    fileMenu->addAction(QStringLiteral("导入配置…"), this, [this] { selectConfigTransfer(false); })->setObjectName("importCatalog");
    fileMenu->addAction(QStringLiteral("备份配置…"), this, &MainWindow::exportConfigBackup)->setObjectName("backupCatalog");
    fileMenu->addAction(QStringLiteral("恢复备份…"), this, [this] { selectConfigTransfer(true); })->setObjectName("restoreCatalog");
    fileMenu->addSeparator();
    fileMenu->addAction(QStringLiteral("检查更新…"), this, &MainWindow::checkForUpdates)
        ->setObjectName("checkForUpdates");
    fileMenu->addAction(QStringLiteral("关于 pmc"), this, [this, product] {
        QMessageBox::about(this, QStringLiteral("关于 pmc"), product);
    });
    configTransfer->setMenu(fileMenu);
    projectTools->addWidget(configTransfer);
    projectTools->addWidget(newProject);
    newProject->setObjectName("newProject");
    projectTools->addWidget(deleteProject);
    projectTools->addWidget(trash);
    connect(newProject, &QPushButton::clicked, this, &MainWindow::addProject);
    connect(deleteProject, &QPushButton::clicked, this, &MainWindow::removeProject);
    connect(trash, &QPushButton::clicked, this, &MainWindow::openTrash);
    connect(reload, &QPushButton::clicked, this, &MainWindow::reloadConfiguration);
    connect(configFolder, &QPushButton::clicked, this, [this] {
        const auto directory = store.configDirectory();
        if (!QDir().mkpath(directory) || !QDesktopServices::openUrl(QUrl::fromLocalFile(directory)))
            error(QStringLiteral("无法打开配置目录。"));
    });
    layout->addWidget(projectBar);

    auto *body = new QHBoxLayout;
    body->setSpacing(0);
    auto *side = new QWidget;
    side->setObjectName("side");
    side->setFixedWidth(216);
    auto *sideLayout = new QVBoxLayout(side);
    sideLayout->setContentsMargins(9, 12, 9, 10);
    navigation = new QListWidget;
    navigation->setObjectName("navigation");
    navigation->addItems({QStringLiteral("服务总览与监控"), QStringLiteral("实时日志中心"),
                          QStringLiteral("配置文件直改"), QStringLiteral("本机环境与变动"),
                          QStringLiteral("Git 分支管理"), QStringLiteral("Nginx 与局域网"),
                          QStringLiteral("远程服务管理"), QStringLiteral("本机 Docker"), QStringLiteral("操作记录")});
    navigation->setFixedHeight(336);
    navigation->setVerticalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    sideLayout->addWidget(navigation);
    auto *separator = new QFrame;
    separator->setFixedHeight(1);
    separator->setStyleSheet("background: #282f3f;");
    sideLayout->addWidget(separator);
    sideLayout->addSpacing(5);
    sideLayout->addWidget(label(QStringLiteral("当前项目服务树"), "muted"));
    tree = new QTreeWidget;
    tree->setObjectName("serviceTree");
    tree->setHeaderHidden(true);
    tree->setIndentation(12);
    tree->setIconSize(QSize(12, 12));
    sideLayout->addWidget(tree, 1);
    body->addWidget(side);

    auto *workspace = new QVBoxLayout;
    workspace->setSpacing(0);
    pages = new QStackedWidget;
    pages->setObjectName("pages");
    pages->addWidget(overviewPage());
    pages->addWidget(logsPage());
    pages->addWidget(configPage());
    pages->addWidget(environmentPage());
    pages->addWidget(gitPage());
    pages->addWidget(nginxPage());
    pages->addWidget(remotePage());
    pages->addWidget(dockerPage());
    pages->addWidget(operationsPage());
    drawer = logDrawer();
    workspace->addWidget(pages, 1);
    workspace->addWidget(drawer);
    body->addLayout(workspace, 1);
    layout->addLayout(body, 1);
    statusBar()->setSizeGripEnabled(false);
    operationStatus = label({});
    operationStatus->setObjectName("operationStatus");
    statusBar()->addPermanentWidget(operationStatus);
    connect(&operationHistory, &OperationHistory::changed, this, [this] {
        if (pages->currentIndex() == Operations)
            renderOperations();
        tickOperations();
    });
    auto *elapsed = new QTimer(this);
    elapsed->setInterval(200);
    connect(elapsed, &QTimer::timeout, this, &MainWindow::tickOperations);
    elapsed->start();
    tickOperations();

    connect(navigation, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row >= 0)
            navigate(Page(row));
    });
    connect(tree, &QTreeWidget::currentItemChanged, this, [this](auto *item) {
        if (item && !item->data(0, idRole).toString().isEmpty())
            select(item->data(0, idRole).toString());
    });
    connect(project, &QTabBar::currentChanged, this, [this](int index) {
        const auto name = project->tabText(index);
        if (name == activeProject || name.isEmpty())
            return;
        if (!allowDiscard()) {
            const QSignalBlocker block(project);
            project->setCurrentIndex(store.projects.indexOf(activeProject));
            return;
        }
        showProject(name);
        if (pages->currentIndex() == Environment)
            scanEnvironment();
        if (pages->currentIndex() == Git)
            refreshGit();
    });
    connect(&runtime, &Runtime::changed, this, &MainWindow::updateStatus);
    connect(&dockerMonitor, &DockerMonitor::changed, this, [this] {
        if (pages->currentIndex() == Docker)
            renderDocker();
        updateStatus();
    });
    auto *logRefresh = new QTimer(this);
    logRefresh->setSingleShot(true);
    logRefresh->setInterval(80);
    connect(&runtime, &Runtime::logsChanged, this, [logRefresh] {
        if (!logRefresh->isActive())
            logRefresh->start();
    });
    connect(logRefresh, &QTimer::timeout, this, &MainWindow::applyLogs);
    connect(&runtime, &Runtime::batchFinished, this, [this](bool success) {
        if (!projectBuild.isEmpty()) {
            int succeeded = 0, failed = 0, unconfigured = 0;
            for (const auto &entry : std::as_const(projectBuild)) {
                if (!entry.canBuild())
                    ++unconfigured;
                else if (runtime.status(entry).buildState == BuildState::Succeeded)
                    ++succeeded;
                else
                    ++failed;
            }
            const auto summary = QStringLiteral("项目构建完成 · 成功 %1 · 失败 %2 · 未配置 %3")
                .arg(succeeded).arg(failed).arg(unconfigured);
            projectBuildSummaries.insert(projectBuild.constFirst().project, summary);
            projectBuild.clear();
            say(summary);
            return;
        }
        say(success ? QStringLiteral("批量操作完成。") : QStringLiteral("部分操作失败，详见实时日志。"));
    });
    auto *timer = new QTimer(this);
    timer->setInterval(1000);
    connect(timer, &QTimer::timeout, &runtime, &Runtime::sample);
    timer->start();
    auto *shortcut = new QShortcut(QKeySequence(Qt::CTRL | Qt::Key_K), this);
    connect(shortcut, &QShortcut::activated, this, &MainWindow::palette);
    if (QSystemTrayIcon::isSystemTrayAvailable() && qEnvironmentVariableIsEmpty("LOCALPULSE_NO_TRAY")) {
        tray = new QSystemTrayIcon(windowIcon(), this);
        tray->setToolTip("pmc");
        auto *menu = new QMenu(this);
        const auto showWindow = [this] { showNormal(); raise(); activateWindow(); };
        menu->addAction(QStringLiteral("打开 pmc"), this, showWindow);
        menu->addAction(QStringLiteral("重启管理端"), this, [this] { exitApp(true); });
        menu->addAction(QStringLiteral("退出管理端"), this, [this] { exitApp(); });
        tray->setContextMenu(menu);
        connect(tray, &QSystemTrayIcon::activated, this, [showWindow](auto reason) {
            if (reason == QSystemTrayIcon::Trigger || reason == QSystemTrayIcon::DoubleClick)
                showWindow();
        });
        tray->show();
    }
    navigation->setCurrentRow(Overview);
    rebuild();
    runtime.sample();
    if (!canSave)
        QTimer::singleShot(0, this, [this, loadError] { error(loadError); });
    else
        say(tray ? QStringLiteral("关闭窗口可收起到托盘") : QStringLiteral("本机开发服务"));
}

QList<Service> MainWindow::services() const
{
    QList<Service> result;
    for (const auto &s : store.activeServices()) {
        if (s.project == activeProject)
            result.append(s);
    }
    std::stable_sort(result.begin(), result.end(), [](const Service &a, const Service &b) { return a.layer < b.layer; });
    return result;
}

Service MainWindow::service(const QString &id) const
{
    const auto entries = store.activeServices();
    const auto found = std::find_if(entries.cbegin(), entries.cend(),
                                   [&](const Service &s) { return s.id == id; });
    return found == entries.cend() ? Service{} : *found;
}

Service MainWindow::selection() const { return service(selected); }

void MainWindow::rebuild()
{
    const QSignalBlocker projectBlock(project), mysqlBlock(mysql), treeBlock(tree), tableBlock(overview), logBlock(logScope), bindingBlock(bindings);
    const auto list = services();
    const auto scope = logScope->currentData().toString();
    const auto binding = bindings->currentItem() ? bindings->currentItem()->data(idRole).toString() : QString();
    const auto current = store.projects.indexOf(activeProject);
    QStringList tabNames;
    for (int i = 0; i < project->count(); ++i)
        tabNames.append(project->tabText(i));
    if (tabNames != store.projects) {
        while (project->count())
            project->removeTab(project->count() - 1);
        for (const auto &name : store.projects)
            project->addTab(name);
    }
    project->setCurrentIndex(current);
    updateConfigActions();
    const auto hasMysqlMode = std::any_of(store.services.cbegin(), store.services.cend(), [&](const Service &s) {
        return s.project == activeProject && s.mysqlRole == "docker";
    });
    mysql->setVisible(hasMysqlMode);
    sharedNginx->setVisible(activeProject == sharedServicesProject);
    sharedDocker->setVisible(activeProject == sharedServicesProject);
    mysql->setCurrentIndex(mysql->findData(store.mysqlMode(activeProject)));
    tree->clear();
    overview->setRowCount(0);
    overview->setRowCount(int(list.size()));
    logScope->clear();
    logScope->addItem(QStringLiteral("项目全部聚合"), QString());
    bindings->clear();
    runtime.setServices(store.activeServices());
    if (!std::any_of(list.cbegin(), list.cend(), [this](const auto &s) { return s.id == selected; }))
        selected = list.isEmpty() ? QString() : list.constFirst().id;
    QTreeWidgetItem *groups[3]{};
    for (int row = 0; row < list.size(); ++row) {
        const auto &s = list[row];
        if (!groups[s.layer]) {
            groups[s.layer] = new QTreeWidgetItem(tree, {layerName(s.layer)});
            groups[s.layer]->setFlags(groups[s.layer]->flags() & ~Qt::ItemIsSelectable);
            groups[s.layer]->setForeground(0, QColor("#9aaec9"));
        }
        auto *node = new QTreeWidgetItem(groups[s.layer], {s.name});
        node->setData(0, idRole, s.id);
        if (s.id == selected)
            tree->setCurrentItem(node);
        logScope->addItem(s.name, s.id);
        if (!s.configFile.isEmpty()) {
            auto *item = new QListWidgetItem(s.name + " / " + QFileInfo(s.configFile).fileName(), bindings);
            item->setData(idRole, s.id);
            item->setToolTip(QDir::toNativeSeparators(s.configFile));
            if (s.id == binding)
                bindings->setCurrentItem(item);
        }
        cell(overview, row, 0, s.name);
        overview->item(row, 0)->setData(idRole, s.id);
        cell(overview, row, 1, s.type + (s.observe ? QStringLiteral(" · 观察") : QString()));
        auto *controls = new QWidget;
        controls->setStyleSheet("background: transparent;");
        auto *buttons = new QHBoxLayout(controls);
        buttons->setContentsMargins(4, 2, 4, 2);
        buttons->setSpacing(4);
        if (!s.observe) {
            for (const auto &[name, action] : QList<QPair<QString, Action>>{
                     {QStringLiteral("启动"), Action::Start}, {QStringLiteral("停止"), Action::Stop},
                     {QStringLiteral("重启"), Action::Restart}, {QStringLiteral("构建"), Action::Build}}) {
                if (action == Action::Build && !s.canBuild())
                    continue;
                auto *control = button(name, "compact");
                control->setProperty("action", int(action));
                connect(control, &QPushButton::clicked, this, [this, s, action] {
                    select(s.id);
                    auto service = s;
                    if (action == Action::Build && supportsBuildThreads(service)) {
                        QSettings preferences(QDir(store.directory()).filePath("maven-build.ini"), QSettings::IniFormat);
                        const auto key = threadPreferenceKey("service", s.id);
                        const auto threads = chooseBuildThreads(this, preferences, key, configuredBuildThreads(service).value_or(4),
                            QStringLiteral("应用到 %1 的本次构建，并记住该服务的选择。").arg(s.name));
                        if (!threads || configTransferWriting || runtime.batchActive() || runtime.status(service).busy)
                            return;
                        preferences.setValue(key, *threads);
                        preferences.sync();
                        if (preferences.status() != QSettings::NoError)
                            error(QStringLiteral("无法保存 Maven 构建线程偏好。"));
                        applyBuildThreads(service, *threads);
                    }
                    runtime.request(service, action);
                });
                buttons->addWidget(control);
            }
        }
        if (s.port && s.windowsService.isEmpty() && s.type != "Docker" && s.mysqlRole != "local") {
            auto *endProcess = button(QStringLiteral("结束进程"), "danger");
            endProcess->setObjectName("endExternalProcess");
            endProcess->setToolTip(QStringLiteral("强制结束当前端口的外部监听进程"));
            endProcess->hide();
            connect(endProcess, &QPushButton::clicked, this, [this, s] {
                const auto target = runtime.externalProcess(s);
                if (!target)
                    return;
                select(s.id);
                QMessageBox confirmation(QMessageBox::Warning, QStringLiteral("结束外部进程"),
                    QStringLiteral("强制结束“%1”的监听进程？\n\n进程：%2\nPID：%3\nTCP 端口：%4\n\n该进程提供的其他服务也会停止。")
                        .arg(s.name, target->name).arg(target->pid).arg(s.port),
                    QMessageBox::Yes | QMessageBox::Cancel, this);
                confirmation.setTextFormat(Qt::PlainText);
                confirmation.button(QMessageBox::Yes)->setText(QStringLiteral("结束进程"));
                confirmation.setDefaultButton(QMessageBox::Cancel);
                if (confirmation.exec() != QMessageBox::Yes)
                    return;
                const auto operation = operationHistory.start(QStringLiteral("结束外部进程"), s.project + " / " + s.name);
                const auto problem = runtime.endExternalProcess(s, *target);
                operationHistory.finish(operation, problem.isEmpty());
                if (problem.isEmpty())
                    say(QStringLiteral("已结束 %1，PID %2").arg(target->name).arg(target->pid));
                else
                    error(problem);
            });
            buttons->addWidget(endProcess);
        }
        auto *more = button(QStringLiteral("更多"), "compact");
        more->setObjectName("serviceMore");
        auto *menu = new QMenu(more);
        menu->addAction(QStringLiteral("聚焦日志"), this, [this, s] { openLogs(s.id); });
        if (!s.configFile.isEmpty()) {
            menu->addAction(QStringLiteral("打开配置"), this, [this, s] {
                if (!allowDiscard())
                    return;
                for (int row = 0; row < bindings->count(); ++row) {
                    if (bindings->item(row)->data(idRole).toString() == s.id) {
                        bindings->setCurrentRow(row);
                        break;
                    }
                }
                navigate(Config);
            });
        }
        auto *edit = menu->addAction(QStringLiteral("编辑服务"), this, [this, s] { editService(s); });
        auto *commands = menu->addAction(QStringLiteral("编辑命令…"), this, [this, s] { editCommands(s.id); });
        commands->setObjectName("editCommands");
        auto *cancel = menu->addAction(QStringLiteral("取消当前操作"), this, [this, s] { runtime.cancelOperation(s); });
        cancel->setObjectName("cancelServiceOperation");
        if (s.canBuild() && s.type == "Java" && s.maven.value("enabled").toBool()) {
            auto *maven = menu->addMenu(QStringLiteral("Maven"));
            maven->addAction(QStringLiteral("增量构建"), this, [this, s] { runtime.requestMavenBuild(s, MavenBuild::Incremental); });
            maven->addAction(QStringLiteral("完整构建"), this, [this, s] { runtime.requestMavenBuild(s, MavenBuild::Full); });
            maven->addAction(QStringLiteral("取消构建"), this, [this, s] { runtime.cancelMavenBuild(s); });
            if (s.port && !s.maven.value("jar").toString().isEmpty()) {
                maven->addSeparator();
                maven->addAction(QStringLiteral("启动已有 JAR"), this, [this, s] { runtime.requestMavenJar(s, false); });
                maven->addAction(QStringLiteral("停止服务"), this, [this, s] { runtime.request(s, Action::Stop); });
                maven->addAction(QStringLiteral("快速重启已有 JAR"), this, [this, s] { runtime.requestMavenJar(s, true); });
                maven->addAction(QStringLiteral("增量构建并启动"), this, [this, s] { runtime.requestMavenJar(s, true, MavenBuild::Incremental); });
                maven->addAction(QStringLiteral("完整构建并启动"), this, [this, s] { runtime.requestMavenJar(s, true, MavenBuild::Full); });
            }
        }
        auto *remove = menu->addAction(QStringLiteral("删除服务"), this, [this, s] { removeService(s); });
        connect(menu, &QMenu::aboutToShow, this, [this, s, edit, commands, cancel, remove] {
            const auto state = runtime.status(s);
            const bool allowed = !runtime.batchActive() && !state.busy && canSave;
            edit->setEnabled(allowed && !state.active);
            commands->setEnabled(allowed && !s.observe && s.windowsService.isEmpty());
            cancel->setVisible(!configTransferWriting && runtime.canCancelOperation(s));
            remove->setEnabled(allowed && (!state.active || !s.windowsService.isEmpty()));
        });
        more->setMenu(menu);
        more->ensurePolished();
        QStyleOptionButton menuStyle;
        menuStyle.initFrom(more);
        menuStyle.features = QStyleOptionButton::HasMenu;
        const auto indicator = more->style()->pixelMetric(QStyle::PM_MenuButtonIndicator, &menuStyle, more);
        const auto textWidth = more->fontMetrics().horizontalAdvance(more->text());
        more->setMinimumWidth(std::max(more->sizeHint().width(), textWidth + indicator + 22));
        buttons->addWidget(more);
        buttons->addStretch();
        overview->setCellWidget(row, 7, controls);
        if (s.id == selected)
            overview->selectRow(row);
    }
    tree->expandAll();
    logScope->setCurrentIndex(std::max(0, logScope->findData(scope)));
    if (!bindings->currentItem() && bindings->count())
        bindings->setCurrentRow(0);
    const auto newBinding = bindings->currentItem() ? bindings->currentItem()->data(idRole).toString() : QString();
    if (!configReady || boundId != newBinding || boundPath != service(newBinding).configFile)
        loadSelectedConfig();
    empty->setVisible(list.isEmpty());
    setDockerMonitoring();
    updateStatus();
    applyLogs();
    renderEnvironment();
}

void MainWindow::select(const QString &id)
{
    selected = id;
    const QSignalBlocker blockTree(tree), blockOverview(overview);
    QTreeWidgetItemIterator it(tree);
    for (; *it; ++it) {
        if ((*it)->data(0, idRole).toString() == id) {
            tree->setCurrentItem(*it);
            break;
        }
    }
    for (int row = 0; row < overview->rowCount(); ++row) {
        if (overview->item(row, 0)->data(idRole).toString() == id) {
            overview->selectRow(row);
            break;
        }
    }
    applyLogs();
}

void MainWindow::updateStatus()
{
    const auto list = services();
    QHash<QString, ServiceStatus> states;
    QHash<QString, HealthCounts> projectCounts;
    for (const auto &entry : store.activeServices()) {
        const auto state = runtime.status(entry);
        states.insert(entry.id, state);
        ++projectCounts[entry.project][size_t(state.health)];
    }
    for (int i = 0; i < project->count(); ++i) {
        const auto name = project->tabText(i);
        const auto counts = projectCounts.value(name);
        const auto total = counts[0] + counts[1] + counts[2] + counts[3];
        auto *badge = static_cast<ProjectStatusCounts *>(project->tabButton(i, QTabBar::RightSide));
        if (!badge || badge->total != total) {
            auto *previous = badge;
            badge = new ProjectStatusCounts(total, project);
            project->setTabButton(i, QTabBar::RightSide, badge);
            if (previous)
                previous->deleteLater();
        }
        badge->setCounts(counts);
        QStringList details{name};
        if (!total)
            details.append(QStringLiteral("无服务（0）"));
        for (size_t j = 0; j < counts.size(); ++j)
            details.append(QStringLiteral("%1 %2").arg(healthLabels[j]).arg(counts[j]));
        const auto tooltip = details.join('\n');
        if (project->tabToolTip(i) != tooltip) {
            project->setTabToolTip(i, tooltip);
            project->setAccessibleTabName(i, details.join(QStringLiteral("，")));
        }
    }
    int running = 0;
    double cpu = 0;
    quint64 bytes = 0;
    QSet<QString> counted;
    const bool dockerSamples = dockerMonitor.freshSamples();
    const bool dockerInventory = !dockerMonitor.stale();
    int sampledCpu = 0, sampledMemory = 0;
    const auto addResource = [&](const QString &key, std::optional<double> usage, std::optional<quint64> memory) {
        if ((!usage && !memory) || counted.contains(key))
            return;
        counted.insert(key);
        if (usage) {
            cpu += *usage;
            ++sampledCpu;
        }
        if (memory) {
            bytes += *memory;
            ++sampledMemory;
        }
    };
    bool building = false;
    for (int row = 0; row < list.size() && row < overview->rowCount(); ++row) {
        const auto &s = list[row];
        const auto &state = states[s.id];
        building = building || state.buildState == BuildState::Building;
        running += state.health == ServiceHealth::Ready;
        auto rowCpu = state.cpu;
        auto rowMemory = state.memory;
        QString containerState;
        if (s.type == "Docker") {
            rowCpu.reset();
            rowMemory.reset();
            if (dockerInventory) {
                const auto containers = configuredContainers(s, dockerMonitor.containers());
                qsizetype runningContainers = 0, pausedContainers = 0;
                for (const auto *container : containers) {
                    runningContainers += container->state == "running";
                    pausedContainers += container->state == "paused";
                    if (!dockerSamples || !container->canSample())
                        continue;
                    auto usage = container->cpu;
                    if (usage && container->cpuPerCore)
                        *usage /= qMax(1u, processorCount());
                    if (usage)
                        rowCpu = rowCpu.value_or(0) + *usage;
                    if (container->memory)
                        rowMemory = rowMemory.value_or(0) + *container->memory;
                    addResource("docker:" + container->id, usage, container->memory);
                }
                if (!state.active && !state.busy && !state.failed && !state.portBlocked && !containers.isEmpty()) {
                    if (runningContainers)
                        containerState = QStringLiteral("容器运行中");
                    else if (pausedContainers)
                        containerState = QStringLiteral("容器已暂停");
                }
            }
        } else if (state.pid) {
            addResource(QStringLiteral("pid:%1").arg(state.pid), rowCpu, rowMemory);
        }
        QStringList pids;
        for (const auto pid : state.listeners)
            pids.append(QString::number(pid));
        const auto port = s.port ? QStringLiteral("%1 %2").arg(s.port).arg(pids.isEmpty() ? QStringLiteral("○") : QStringLiteral("●")) : dash;
        const auto branch = gitStates.value(s.repository).branch;
        cell(overview, row, 2, branch.isEmpty() ? dash : branch);
        cell(overview, row, 3, port);
        overview->item(row, 3)->setToolTip(pids.isEmpty() ? QStringLiteral("无监听") : QStringLiteral("监听者 PID %1").arg(pids.join(", ")));
        cell(overview, row, 4, state.pid ? QString::number(state.pid) : dash);
        cell(overview, row, 5, (rowCpu ? QString::number(*rowCpu, 'f', 1) + "%" : dash) +
             " / " + (rowMemory ? QString::number(double(*rowMemory) / 1048576, 'f', 1) + " MiB" : dash));
        cell(overview, row, 6, containerState.isEmpty() ? state.state : containerState);
        cell(overview, row, 10, state.source.isEmpty() ? dash : state.source);
        overview->item(row, 10)->setToolTip(state.source);
        const auto built = state.builtAt.toLocalTime();
        const auto buildText = buildStateText(state.buildState);
        cell(overview, row, 8, built.isValid() ? buildText + '\n' + built.toString("MM-dd HH:mm:ss") : buildText);
        overview->item(row, 8)->setForeground(QColor(state.buildState == BuildState::Failed ? "#ff777f" :
            state.buildState == BuildState::Building ? "#6da8ff" :
            state.buildState == BuildState::Succeeded ? "#43d6a4" : "#a0aec3"));
        QStringList buildDetails{buildText};
        if (!state.buildError.isEmpty())
            buildDetails.append(state.buildError);
        if (!state.mavenDetails.isEmpty())
            buildDetails.append(state.mavenDetails);
        if (built.isValid())
            buildDetails.append(QStringLiteral("最近成功 %1").arg(built.toString("yyyy-MM-dd HH:mm:ss t")));
        overview->item(row, 8)->setToolTip(buildDetails.join('\n'));
        const auto started = state.startedAt.toLocalTime();
        cell(overview, row, 9, started.isValid() ? started.toString("MM-dd HH:mm:ss") : dash);
        overview->item(row, 9)->setToolTip(started.toString("yyyy-MM-dd HH:mm:ss t"));
        overview->item(row, 6)->setForeground(healthColors[size_t(state.health)]);
        overview->item(row, 6)->setToolTip(containerState.isEmpty() ? healthTooltip(state) :
            QStringLiteral("本机 Docker 引擎报告：%1。\npmc 服务归属：%2").arg(containerState, state.state));
        if (auto *controls = overview->cellWidget(row, 7)) {
            auto *endProcess = controls->findChild<QPushButton *>("endExternalProcess");
            const bool canEnd = endProcess && runtime.externalProcess(s).has_value();
            if (endProcess) {
                endProcess->setVisible(canEnd);
                endProcess->setEnabled(!configTransferWriting);
            }
            for (auto *control : controls->findChildren<QPushButton *>()) {
                if (!control->property("action").isValid())
                    continue;
                const auto action = Action(control->property("action").toInt());
                control->setVisible(!canEnd || action == Action::Build);
                control->setEnabled(!configTransferWriting && !runtime.batchActive() && !state.busy &&
                    (action != Action::Start || (!state.active && !state.external && !state.portBlocked)) &&
                    (action != Action::Stop || state.active) &&
                    (action != Action::Restart || (!state.external && !state.portBlocked &&
                                                  (!s.restart.present() || state.active))));
            }
        }
    }
    int actionsWidth = overview->horizontalHeader()->sectionSizeHint(7);
    for (int row = 0; row < overview->rowCount(); ++row) {
        auto *controls = overview->cellWidget(row, 7);
        if (!controls)
            continue;
        const auto *layout = controls->layout();
        const auto margins = layout->contentsMargins();
        int rowWidth = margins.left() + margins.right() + 1;
        int visibleButtons = 0;
        for (auto *control : controls->findChildren<QPushButton *>()) {
            if (control->isHidden())
                continue;
            control->ensurePolished();
            const auto textWidth = control->fontMetrics().horizontalAdvance(control->text());
            rowWidth += std::max({control->sizeHint().width(), control->minimumWidth(), textWidth + 22});
            ++visibleButtons;
        }
        rowWidth += std::max(0, visibleButtons - 1) * layout->spacing();
        actionsWidth = std::max(actionsWidth, rowWidth);
    }
    if (overview->columnWidth(7) != actionsWidth)
        overview->setColumnWidth(7, actionsWidth);
    QTreeWidgetItemIterator it(tree);
    for (; *it; ++it) {
        const auto state = states.constFind((*it)->data(0, idRole).toString());
        if (state == states.cend())
            continue;
        const auto &icon = healthIcon(state->health);
        if ((*it)->icon(0).cacheKey() != icon.cacheKey())
            (*it)->setIcon(0, icon);
        const auto tooltip = healthTooltip(*state);
        if ((*it)->toolTip(0) != tooltip)
            (*it)->setToolTip(0, tooltip);
    }
    metrics[0]->setText(QStringLiteral("%1 / %2").arg(running).arg(list.size()));
    metrics[1]->setText(sampledCpu ? QString::number(cpu, 'f', 1) + "%" : dash);
    metrics[2]->setText(sampledMemory ? QString::number(double(bytes) / 1048576, 'f', 1) + " MiB" : dash);
    const bool hasManaged = std::any_of(list.cbegin(), list.cend(), [](const auto &s) { return !s.observe; });
    mysql->setEnabled(canSave && !runtime.batchActive());
    for (auto *control : batchButtons)
        control->setEnabled(!configTransferWriting && hasManaged && !runtime.batchActive());
    projectBuildButton->setEnabled(!configTransferWriting && !list.isEmpty() && !building && !runtime.batchActive());
    const auto summary = !projectBuild.isEmpty() && projectBuild.constFirst().project == activeProject
        ? QStringLiteral("正在构建当前项目…") : projectBuildSummaries.value(activeProject);
    buildSummary->setText(summary);
    buildSummary->setVisible(!summary.isEmpty());
}

void MainWindow::navigate(Page page)
{
    const QSignalBlocker blocker(navigation);
    navigation->setCurrentRow(page);
    pages->setCurrentIndex(page);
    drawer->setVisible(page != Logs && page != Docker && page != Operations);
    if (page == Operations)
        renderOperations();
    setDockerMonitoring();
    if (page == Docker)
        renderDocker();
    if (page == Git && gitTable->rowCount() == 0)
        refreshGit();
    if (page == Environment && !environmentReady)
        scanEnvironment();
}

void MainWindow::updateConfigActions()
{
    const bool projectSelected = store.projects.contains(activeProject);
    findChild<QPushButton *>("addService")->setEnabled(projectSelected && canSave);
    findChild<QPushButton *>("deleteProject")->setEnabled(projectSelected && canSave);
    findChild<QPushButton *>("newProject")->setEnabled(canSave);
    findChild<QPushButton *>("trashButton")->setEnabled(canSave);
    configRestore->setEnabled(configReady && canSave);
    configSave->setEnabled(configReady && canSave);
    mysql->setEnabled(canSave && !runtime.batchActive());
    configTransfer->setEnabled(!configTransferBusy && !configTransferWriting && canSave);
    findChild<QPushButton *>("reloadConfiguration")->setEnabled(!configTransferWriting);
}

void MainWindow::reloadConfiguration()
{
    const auto busy = [this] { return configTransferWriting || runtime.reloadBusy() || dockerDesktopOperation || nginxOperation || gitBusy; };
    const auto waitMessage = QStringLiteral("请等待正在进行的构建、启停或配置相关操作完成，再重新加载配置。");
    if (busy()) {
        say(waitMessage);
        return;
    }
    const auto operation = operationHistory.start(QStringLiteral("重新加载配置"), QStringLiteral("项目配置"));
    if (!allowDiscard()) {
        operationHistory.finish(operation, OperationResult::Cancelled);
        return;
    }
    if (busy()) {
        operationHistory.finish(operation, false);
        say(waitMessage);
        return;
    }
    const auto reject = [this, operation](const QString &problem) {
        canSave = false;
        updateConfigActions();
        operationHistory.finish(operation, false);
        QMessageBox message(QMessageBox::Warning, QStringLiteral("重新加载配置失败"),
            problem + QStringLiteral("\n\n当前配置继续使用。修复磁盘文件并重新加载成功后，应用内配置才能保存。"),
            QMessageBox::Ok, this);
        message.setTextFormat(Qt::PlainText);
        message.exec();
    };
    Store candidate(store.directory());
    QString problem;
    if (!candidate.load(problem, false)) {
        reject(problem);
        return;
    }
    QList<NginxRoute> routes;
    const auto issues = validateConfiguration(candidate, routes);
    if (!issues.isEmpty()) {
        QStringList messages;
        for (const auto &issue : issues.mid(0, 5)) {
            QStringList fields{QDir::toNativeSeparators(issue.file)};
            if (!issue.service.isEmpty())
                fields.append(issue.service);
            if (!issue.field.isEmpty())
                fields.append(issue.field);
            messages.append(fields.join(" · ") + '\n' + issue.error);
        }
        if (issues.size() > 5)
            messages.append(QStringLiteral("另有 %1 项，请使用 --check-config 查看全部问题。").arg(issues.size() - 5));
        reject(messages.join("\n\n"));
        return;
    }
    if (const auto conflict = runtime.reloadConflict(candidate.activeServices()); !conflict.isEmpty()) {
        reject(conflict);
        return;
    }
    const NginxProfile previousNginx{store.nginxExecutable(), store.nginxConfig()};
    const NginxProfile nextNginx{candidate.nginxExecutable(), candidate.nginxConfig()};
    const auto nextNginxPid = nextNginx.executable.isEmpty() ? 0 : nginxPid(nextNginx);
    if ((previousNginx.executable != nextNginx.executable || previousNginx.config != nextNginx.config) &&
        !previousNginx.executable.isEmpty()) {
        const auto previousPid = nginxPid(previousNginx);
        if (previousPid && previousPid != nextNginxPid) {
            reject(QStringLiteral("公共服务配置更换了运行中 Nginx 的绑定。请保留当前绑定后重试。"));
            return;
        }
    }

    const auto previousServices = services();
    const auto previousProject = activeProject;
    store = std::move(candidate);
    canSave = true;
    if (!store.projects.contains(activeProject)) {
        activeProject = store.projects.value(0);
        selected.clear();
    }
    if (previousProject != activeProject || previousServices != services()) {
        environmentReady = false;
        gitStates.clear();
        gitTable->setRowCount(0);
    }
    projectBuildSummaries.removeIf([this](const auto &entry) { return !store.projects.contains(entry.key()); });
    applyNginxConfiguration(routes, nextNginxPid, true);
    configReady = false;
    rebuild();
    runtime.sample();
    if (pages->currentIndex() == Environment && !environmentReady)
        scanEnvironment();
    if (pages->currentIndex() == Git && gitTable->rowCount() == 0)
        refreshGit();
    operationHistory.finish(operation, true);
    say(QStringLiteral("配置已重新加载 · %1 个项目 · %2 项服务").arg(store.projects.size()).arg(store.services.size()));
}

bool MainWindow::persist(const QStringList &projects, const QList<Service> &entries,
                         const QString &action, const QString &target)
{
    const auto operation = operationHistory.start(action, target);
    QString problem;
    if (!canSave) {
        operationHistory.finish(operation, false);
        error(QStringLiteral("请先修复项目配置并重新加载配置。"));
        return false;
    }
    const auto saved = store.save(projects, entries, problem);
    operationHistory.finish(operation, saved);
    if (!saved) {
        error(problem);
        return false;
    }
    return true;
}

void MainWindow::addProject()
{
    if (!allowDiscard())
        return;
    bool ok = false;
    const auto name = QInputDialog::getText(this, QStringLiteral("新建项目"), QStringLiteral("项目名称"),
                                          QLineEdit::Normal, {}, &ok).trimmed();
    if (!ok || name.isEmpty())
        return;
    if (store.projects.contains(name)) {
        error(QStringLiteral("项目名称已存在。"));
        return;
    }
    if (persist(store.projects + QStringList{name}, store.services, QStringLiteral("新增项目"), name)) {
        showProject(name);
        navigate(Overview);
    }
}

void MainWindow::showProject(const QString &name)
{
    activeProject = name;
    selected.clear();
    environmentReady = false;
    gitStates.clear();
    gitTable->setRowCount(0);
    rebuild();
}

bool MainWindow::confirmArchive(const QString &name)
{
    return QMessageBox::question(this, QStringLiteral("删除确认"), QStringLiteral("删除“%1”？").arg(name),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes &&
        QMessageBox::question(this, QStringLiteral("再次确认"), QStringLiteral("将“%1”移入草稿箱？配置可恢复。\n本机项目文件会保留。").arg(name),
                              QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
}

void MainWindow::removeProject()
{
    if (!canSave || activeProject.isEmpty() || !allowDiscard())
        return;
    const auto name = activeProject;
    const auto busy = [&] {
        return runtime.batchActive() || std::any_of(store.services.cbegin(), store.services.cend(), [&](const Service &s) {
            const auto state = runtime.status(s);
            return s.project == name && (state.busy || (state.active && s.windowsService.isEmpty()));
        });
    };
    if (busy()) {
        say(QStringLiteral("请先结束此项目的托管操作或停止托管应用服务。"));
        return;
    }
    if (!confirmArchive(name) || busy())
        return;
    const auto operation = operationHistory.start(QStringLiteral("归档项目"), name);
    QString problem;
    const auto archived = store.archiveProject(name, problem);
    operationHistory.finish(operation, archived);
    if (!archived) {
        error(problem);
        return;
    }
    showProject(store.projects.value(0));
    navigate(Overview);
    say(QStringLiteral("%1 已移入草稿箱。").arg(name));
}

void MainWindow::openTrash()
{
    if (!canSave || !allowDiscard())
        return;
    QDialog dialog(this);
    dialog.setObjectName("trashDialog");
    dialog.setWindowTitle(QStringLiteral("草稿箱"));
    dialog.resize(520, 340);
    auto *layout = new QVBoxLayout(&dialog);
    auto *items = new QListWidget;
    items->setObjectName("trashEntries");
    layout->addWidget(items, 1);
    for (const auto &entry : store.trash()) {
        const auto title = entry.wholeProject ? QStringLiteral("项目 · %1（%2 个服务）").arg(entry.project).arg(entry.services.size())
            : QStringLiteral("服务 · %1 / %2").arg(entry.project, entry.services.constFirst().name);
        auto *item = new QListWidgetItem(title, items);
        item->setData(idRole, entry.id);
    }
    if (!items->count())
        layout->addWidget(label(QStringLiteral("草稿箱为空"), "muted"));
    auto *actions = new QDialogButtonBox(QDialogButtonBox::Close);
    auto *restore = actions->addButton(QStringLiteral("恢复所选"), QDialogButtonBox::ActionRole);
    restore->setObjectName("restoreTrash");
    restore->setEnabled(false);
    layout->addWidget(actions);
    connect(items, &QListWidget::currentItemChanged, &dialog, [restore](QListWidgetItem *item) { restore->setEnabled(item != nullptr); });
    connect(actions, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    QString restored;
    connect(restore, &QPushButton::clicked, &dialog, [&] {
        if (const auto *item = items->currentItem()) {
            const auto operation = operationHistory.start(QStringLiteral("恢复草稿"), item->text());
            QString problem;
            const auto recovered = store.restore(item->data(idRole).toString(), restored, problem);
            operationHistory.finish(operation, recovered);
            if (recovered)
                dialog.accept();
            else
                QMessageBox::warning(&dialog, QStringLiteral("恢复失败"), problem);
        }
    });
    if (dialog.exec() == QDialog::Accepted) {
        showProject(restored);
        navigate(Overview);
        say(QStringLiteral("已恢复到项目 %1。").arg(restored));
    }
}

void MainWindow::editService(Service entry)
{
    if (activeProject.isEmpty() || runtime.batchActive() || !allowDiscard())
        return;
    QDialog dialog(this);
    dialog.setObjectName("serviceDialog");
    dialog.setWindowTitle(entry.id.isEmpty() ? QStringLiteral("新增服务配置") : QStringLiteral("编辑服务配置"));
    dialog.setMinimumWidth(680);
    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    auto field = [&](const QString &title, const QString &value, const char *objectName) {
        auto *input = new QLineEdit(value);
        input->setObjectName(QString::fromLatin1(objectName));
        form->addRow(title, input);
        return input;
    };
    layout->addLayout(form);
    auto *name = field(QStringLiteral("服务名称"), entry.name, "serviceName");
    auto *type = new QComboBox;
    type->addItems({"Java", "Node", "Python", "Docker", "Native"});
    type->setCurrentText(entry.type);
    auto *layer = new QComboBox;
    for (int i = 0; i < 3; ++i)
        layer->addItem(layerName(i));
    layer->setCurrentIndex(entry.layer);
    auto *mode = new QHBoxLayout;
    auto *observe = new QCheckBox(QStringLiteral("按端口观察外部进程"));
    observe->setChecked(entry.observe);
    mode->addWidget(type);
    mode->addWidget(layer);
    mode->addWidget(observe);
    form->addRow(QStringLiteral("类型与分层"), mode);
    auto *port = new QSpinBox;
    port->setObjectName("servicePort");
    port->setRange(0, 65535);
    port->setSpecialValueText(QStringLiteral("无"));
    port->setValue(entry.port);
    form->addRow(QStringLiteral("TCP 端口"), port);
    auto *directory = field(QStringLiteral("本机工作目录"), entry.directory, "serviceDirectory");
    QList<QWidget *> managed{directory};
    const auto command = [&](const QString &title, const Command &value, const char *objectName) {
        auto *program = field(title, value.program, objectName);
        program->setPlaceholderText(QStringLiteral("本机 .exe 路径或 PATH 程序名"));
        auto *args = editor("commandArguments", false);
        args->setObjectName(QString::fromLatin1(objectName) + "Args");
        args->setPlainText(value.arguments.join(u'\n'));
        args->setPlaceholderText(QStringLiteral("每行一个参数，空格原样传递"));
        args->setFixedHeight(49);
        args->setTabChangesFocus(true);
        form->addRow(QStringLiteral("参数"), args);
        managed.append({program, args});
        return QPair(program, args);
    };
    const auto start = command(QStringLiteral("启动程序"), entry.start, "startProgram");
    const auto stop = command(QStringLiteral("停止程序（可选）"), entry.stop, "stopProgram");
    const auto build = command(QStringLiteral("构建程序（可选）"), entry.build, "buildProgram");
    const auto updateManaged = [&] {
        for (auto *widget : managed)
            widget->setEnabled(!observe->isChecked());
    };
    connect(observe, &QCheckBox::toggled, &dialog, updateManaged);
    updateManaged();
    auto *config = field(QStringLiteral("绑定配置文件（可选）"), entry.configFile, "configFile");
    auto *log = field(QStringLiteral("追加日志文件（可选）"), entry.logFile, "logFile");
    auto *repo = field(QStringLiteral("Git 工作区（可选）"), entry.repository, "repository");
    auto *maven = new QPushButton(QStringLiteral("Maven 选项…"));
    maven->setObjectName("mavenOptions");
    form->addRow(QStringLiteral("Java 构建"), maven);
    const auto updateMaven = [&] { maven->setEnabled(type->currentText() == "Java" && !observe->isChecked()); };
    connect(type, &QComboBox::currentTextChanged, &dialog, updateMaven);
    connect(observe, &QCheckBox::toggled, &dialog, updateMaven);
    updateMaven();
    connect(maven, &QPushButton::clicked, &dialog, [&] {
        QDialog options(&dialog);
        options.setWindowTitle(QStringLiteral("Maven 选项"));
        options.setMinimumWidth(600);
        QFormLayout fields(&options);
        const auto value = [&](const QString &label, const QString &key) {
            auto *line = new QLineEdit(entry.maven.value(key).toString());
            line->setObjectName(key);
            fields.addRow(label, line);
            return line;
        };
        const auto flag = [&](const QString &label, const QString &key) {
            auto *check = new QCheckBox(label);
            check->setObjectName(key);
            check->setChecked(entry.maven.value(key).toBool());
            fields.addRow(check);
            return check;
        };
        auto *enabled = flag(QStringLiteral("启用项目 Maven 构建"), "enabled");
        auto *install = flag(QStringLiteral("安装到本地 Maven 仓库"), "installLocally");
        auto *goalPreview = new QLabel;
        goalPreview->setWordWrap(true);
        fields.addRow(QStringLiteral("普通构建目标"), goalPreview);
        auto candidate = entry;
        candidate.build.program = build.first->text().trimmed();
        candidate.build.arguments = build.second->toPlainText().split(u'\n', Qt::SkipEmptyParts);
        candidate.maven.remove("enabled");
        const bool compatibleScript = supportsMavenInstall(candidate);
        const auto updateGoal = [=] {
            const bool supported = compatibleScript || enabled->isChecked();
            install->setEnabled(supported || install->isChecked());
            goalPreview->setText(!supported ? QStringLiteral("沿用原命令。脚本未声明可切换的离线 Maven 调用。")
                : install->isChecked() ? QStringLiteral("显式构建使用 install，启动与重启沿用原设置。")
                : QStringLiteral("沿用 package 或当前增量开发构建设置。"));
        };
        connect(install, &QCheckBox::toggled, &options, updateGoal);
        connect(enabled, &QCheckBox::toggled, &options, updateGoal);
        updateGoal();
        auto *root = value(QStringLiteral("Reactor 根目录"), "root");
        auto *tool = value(QStringLiteral("工具"), "executable");
        tool->setPlaceholderText(QStringLiteral("auto / wrapper / mvn / mvnd / 本机工具路径"));
        auto *fallback = value(QStringLiteral("mvnd 缺失时使用"), "fallback");
        fallback->setPlaceholderText("mvn");
        auto *repository = value(QStringLiteral("Maven 本地仓库"), "repository");
        auto *settings = value(QStringLiteral("settings.xml"), "settings");
        auto *jar = value(QStringLiteral("JAR 路径"), "jar");
        auto *developmentRecipe = value(QStringLiteral("开发运行配置 JSON"), "developmentRecipe");
        auto *development = flag(QStringLiteral("启用增量编译和类路径启动"), "developmentEnabled");
        const auto updateDevelopment = [=] {
            development->setEnabled(!developmentRecipe->text().trimmed().isEmpty() || development->isChecked());
        };
        connect(developmentRecipe, &QLineEdit::textChanged, &options, updateDevelopment);
        connect(development, &QCheckBox::toggled, &options, updateDevelopment);
        updateDevelopment();
        auto *clean = flag(QStringLiteral("默认完整构建"), "cleanByDefault");
        auto *parallel = flag(QStringLiteral("启用并行构建"), "parallelEnabled");
        parallel->setChecked(entry.maven.value("parallelEnabled").toBool(true));
        auto *threads = new QSpinBox;
        threads->setRange(0, std::numeric_limits<int>::max());
        threads->setSpecialValueText(QStringLiteral("沿用参数，未指定时为 4"));
        threads->setValue(entry.maven.value("threads").toInt());
        fields.addRow(QStringLiteral("线程数"), threads);
        auto *duration = flag(QStringLiteral("记录构建耗时"), "recordDuration");
        auto *fastStartup = flag(QStringLiteral("已有 JAR 本地 JVM 快速启动"), "fastStartup");
        auto *actions = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        fields.addRow(actions);
        connect(actions, &QDialogButtonBox::accepted, &options, &QDialog::accept);
        connect(actions, &QDialogButtonBox::rejected, &options, &QDialog::reject);
        if (options.exec() != QDialog::Accepted)
            return;
        for (auto *line : {root, tool, fallback, repository, settings, jar, developmentRecipe}) {
            if (line->text().trimmed().isEmpty())
                entry.maven.remove(line->objectName());
            else
                entry.maven.insert(line->objectName(), line->text().trimmed());
        }
        for (auto *check : {enabled, clean, parallel, duration, fastStartup})
            entry.maven.insert(check->objectName(), check->isChecked());
        if (install->isChecked())
            entry.maven.insert("installLocally", true);
        else
            entry.maven.remove("installLocally");
        if (development->isChecked())
            entry.maven.insert("developmentEnabled", true);
        else
            entry.maven.remove("developmentEnabled");
        if (threads->value())
            entry.maven.insert("threads", threads->value());
        else
            entry.maven.remove("threads");
    });
    auto *buttons = new QDialogButtonBox;
    auto *save = buttons->addButton(QStringLiteral("保存服务"), QDialogButtonBox::AcceptRole);
    save->setProperty("role", "primary");
    save->setObjectName("saveService");
    buttons->addButton(QStringLiteral("取消"), QDialogButtonBox::RejectRole);
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        entry.name = name->text().trimmed();
        entry.project = activeProject;
        entry.type = type->currentText();
        entry.layer = layer->currentIndex();
        entry.port = port->value();
        entry.observe = observe->isChecked();
        entry.directory = directory->text().trimmed();
        entry.start = {start.first->text().trimmed(), argLines(start.second), entry.start.environment};
        entry.stop = {stop.first->text().trimmed(), argLines(stop.second), entry.stop.environment};
        entry.build = {build.first->text().trimmed(), argLines(build.second), entry.build.environment};
        entry.configFile = config->text().trimmed();
        entry.logFile = log->text().trimmed();
        entry.repository = repo->text().trimmed();
        const auto invalid = validate(entry);
        if (!invalid.isEmpty()) {
            QMessageBox::warning(&dialog, "pmc", invalid);
            return;
        }
        auto list = store.services;
        for (const auto &s : list) {
            if (s.project == entry.project && s.id != entry.id && s.name.compare(entry.name, Qt::CaseInsensitive) == 0) {
                QMessageBox::warning(&dialog, "pmc", QStringLiteral("项目中已有同名服务。"));
                return;
            }
        }
        if (entry.id.isEmpty()) {
            entry.id = QUuid::createUuid().toString(QUuid::WithoutBraces);
            list.append(entry);
        } else {
            const auto found = std::find_if(list.begin(), list.end(), [&](const Service &s) { return s.id == entry.id; });
            if (found == list.end())
                list.append(entry);
            else
                *found = entry;
        }
        if (persist(store.projects, list, QStringLiteral("保存服务配置"), entry.project + " / " + entry.name))
            dialog.accept();
    });
    if (dialog.exec() == QDialog::Accepted) {
        selected = entry.id;
        environmentReady = false;
        gitStates.clear();
        gitTable->setRowCount(0);
        rebuild();
        runtime.sample();
        navigate(Overview);
    }
}

void MainWindow::removeService(const Service &entry)
{
    if (!canSave || !allowDiscard() || !confirmArchive(entry.name))
        return;
    const auto state = runtime.status(entry);
    if (runtime.batchActive() || state.busy || (state.active && entry.windowsService.isEmpty()))
        return;
    const auto operation = operationHistory.start(QStringLiteral("归档服务"), entry.project + " / " + entry.name);
    QString problem;
    const auto archived = store.archiveService(entry.id, problem);
    operationHistory.finish(operation, archived);
    if (!archived) {
        error(problem);
        return;
    }
    showProject(activeProject);
    say(QStringLiteral("%1 已移入草稿箱。").arg(entry.name));
}

void MainWindow::batch(Action action)
{
    auto list = services();
    if (runtime.batchActive() || list.isEmpty())
        return;
    if (action == Action::Restart &&
        QMessageBox::question(this, "pmc", QStringLiteral("确定重启当前项目的托管服务？")) != QMessageBox::Yes)
        return;
    if (action == Action::Build) {
        if (!projectBuildButton->isEnabled())
            return;
        QList<int> compatible;
        int initial = 4;
        for (int index = 0; index < list.size(); ++index) {
            if (supportsBuildThreads(list.at(index))) {
                compatible.append(index);
                if (configuredBuildThreads(list.at(index)).has_value())
                    initial = 0;
            }
        }
        if (!compatible.isEmpty()) {
            const auto projectName = activeProject;
            QSettings preferences(QDir(store.directory()).filePath("maven-build.ini"), QSettings::IniFormat);
            const auto key = threadPreferenceKey("project", projectName);
            const auto threads = chooseBuildThreads(this, preferences, key, initial,
                QStringLiteral("应用到 %1 的 %2 项可设线程的 Maven 服务，并记住此项目的选择。")
                    .arg(projectName).arg(compatible.size()));
            if (!threads || activeProject != projectName || !projectBuildButton->isEnabled())
                return;
            preferences.setValue(key, *threads);
            preferences.sync();
            if (preferences.status() != QSettings::NoError)
                error(QStringLiteral("无法保存 Maven 构建线程偏好。"));
            for (const auto index : compatible)
                applyBuildThreads(list[index], *threads);
        }
        projectBuild = list;
    }
    runtime.batch(list, action, activeProject);
}

void MainWindow::switchMysql(const QString &mode)
{
    const auto previous = store.mysqlMode(activeProject);
    if (mode.isEmpty() || mode == previous)
        return;
    const auto undo = [&] {
        const QSignalBlocker block(mysql);
        mysql->setCurrentIndex(mysql->findData(previous));
    };
    runtime.sample();
    const auto list = services();
    const bool inUse = std::any_of(list.cbegin(), list.cend(), [this](const Service &s) {
        const auto state = runtime.status(s);
        return (s.mysqlRole == "client" || s.mysqlRole == "docker") &&
               (state.active || state.busy || !state.listeners.isEmpty());
    });
    if (runtime.batchActive() || inUse) {
        undo();
        say(QStringLiteral("请先停止项目后端和当前 Docker MySQL，再切换数据源。"));
        return;
    }
    if (!allowDiscard()) {
        undo();
        return;
    }
    const auto operation = operationHistory.start(QStringLiteral("切换 MySQL 数据源"), activeProject);
    QString problem;
    if (!canSave || !store.selectMysql(activeProject, mode, problem)) {
        operationHistory.finish(operation, false);
        undo();
        error(problem.isEmpty() ? QStringLiteral("项目配置不可写。") : problem);
        return;
    }
    rebuild();
    runtime.sample();
    operationHistory.finish(operation, true);
    say(QStringLiteral("已选用 %1。下次启动后端时生效。").arg(mysql->currentText()));
}

void MainWindow::palette()
{
    QDialog dialog(this);
    dialog.setObjectName("palette");
    dialog.setWindowTitle(QStringLiteral("快速命令面板 · Ctrl+K"));
    dialog.resize(510, 390);
    auto *layout = new QVBoxLayout(&dialog);
    auto *input = new QLineEdit;
    input->setObjectName("paletteSearch");
    input->setPlaceholderText(QStringLiteral("输入服务名或命令，例如：日志、扫描、分支"));
    layout->addWidget(input);
    auto *list = new QListWidget;
    list->setObjectName("paletteResults");
    layout->addWidget(list);
    QList<QPair<QString, std::function<void()>>> commands{
        {QStringLiteral("＋ 新增服务"), [this] { editService(); }},
        {QStringLiteral("▶ 全部启动当前项目服务"), [this] { batch(Action::Start); }},
        {QStringLiteral("■ 全部停止当前项目服务"), [this] { batch(Action::Stop); }},
        {QStringLiteral("打开实时日志中心"), [this] { openLogs({}); }},
        {QStringLiteral("扫描本机环境"), [this] { scanEnvironment(true); navigate(Environment); }},
        {QStringLiteral("查看操作记录"), [this] { navigate(Operations); }},
        {QStringLiteral("打开 Git 分支管理"), [this] { navigate(Git); }},
        {QStringLiteral("打开服务总览"), [this] { navigate(Overview); }},
        {QStringLiteral("重新加载配置"), [this] { reloadConfiguration(); }},
        {QStringLiteral("重启管理端"), [this] { exitApp(true); }},
    };
    for (const auto &s : services())
        commands.append({QStringLiteral("定位服务  ·  ") + s.name, [this, s] { navigate(Overview); select(s.id); }});
    const auto filter = [&] {
        list->clear();
        for (int i = 0; i < commands.size(); ++i) {
            if (commands[i].first.contains(input->text(), Qt::CaseInsensitive)) {
                auto *item = new QListWidgetItem(commands[i].first, list);
                item->setData(idRole, i);
            }
        }
        list->setCurrentRow(0);
    };
    int chosen = -1;
    const auto activate = [&] {
        if (auto *item = list->currentItem()) {
            chosen = item->data(idRole).toInt();
            dialog.accept();
        }
    };
    connect(input, &QLineEdit::textChanged, &dialog, filter);
    connect(input, &QLineEdit::returnPressed, &dialog, activate);
    connect(list, &QListWidget::itemActivated, &dialog, activate);
    auto *down = new QShortcut(QKeySequence(Qt::Key_Down), input);
    down->setContext(Qt::WidgetShortcut);
    connect(down, &QShortcut::activated, &dialog, [list] {
        list->setCurrentRow(std::min(list->currentRow() + 1, list->count() - 1));
    });
    auto *up = new QShortcut(QKeySequence(Qt::Key_Up), input);
    up->setContext(Qt::WidgetShortcut);
    connect(up, &QShortcut::activated, &dialog, [list] { list->setCurrentRow(std::max(0, list->currentRow() - 1)); });
    filter();
    input->setFocus();
    if (dialog.exec() == QDialog::Accepted && chosen >= 0)
        commands[chosen].second();
}

void MainWindow::closeEvent(QCloseEvent *event)
{
    event->ignore();
    if (tray && tray->isVisible()) {
        hide();
        return;
    }
    exitApp();
}

void MainWindow::exitApp(bool restart)
{
    showNormal();
    if (!allowDiscard())
        return;
    if (runtime.hasOperations() || dockerDesktopOperation || configTransferWriting) {
        say(QStringLiteral("请等待当前操作完成后再退出管理端。"));
        return;
    }
    restartManager = restart;
    QApplication::quit();
}

void MainWindow::say(const QString &message) { statusBar()->showMessage(message, 7000); }
void MainWindow::error(const QString &message) { QMessageBox::warning(this, "pmc", message); }
