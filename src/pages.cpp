#include "window.h"
#include "ui.h"

#include <QComboBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QRegularExpression>
#include <QScrollBar>
#include <QSet>
#include <QSignalBlocker>
#include <QSplitter>
#include <QStackedWidget>
#include <QTemporaryDir>
#include <QTextBlock>
#include <QTimer>
#include <QVBoxLayout>
#include <QUrl>
#include <QtConcurrentRun>
#include <algorithm>
#include <memory>
#include <utility>

using namespace lp;
using namespace ui;

namespace {
constexpr int idRole = Qt::UserRole;
const QString dash = QStringLiteral("—");

QVBoxLayout *pageLayout(QWidget *page)
{
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(15, 14, 15, 14);
    layout->setSpacing(11);
    return layout;
}

QHBoxLayout *heading(QVBoxLayout *parent, const QString &title)
{
    auto *row = new QHBoxLayout;
    row->addWidget(label(title, "title"));
    row->addStretch();
    parent->addLayout(row);
    return row;
}

template<class Work, class Done>
void background(QObject *owner, Work work, Done done)
{
    using Result = std::invoke_result_t<Work>;
    auto *watcher = new QFutureWatcher<Result>(owner);
    QObject::connect(watcher, &QFutureWatcher<Result>::finished, owner, [watcher, done] {
        done(watcher->result());
        watcher->deleteLater();
    });
    watcher->setFuture(QtConcurrent::run(std::move(work)));
}

QColor levelColor(const QString &level)
{
    if (level == "ERROR")
        return QColor("#ff8292");
    if (level == "WARN")
        return QColor("#ffc267");
    return QColor("#79adff");
}

void renderLogs(QPlainTextEdit *view, const QList<LogEntry> &logs, QList<LogEntry> &previous)
{
    if (logs == previous)
        return;
    previous = logs;
    auto *scroll = view->verticalScrollBar();
    const bool follow = scroll->value() == scroll->maximum();
    const auto offset = scroll->value();
    const auto selected = view->textCursor();
    view->setUpdatesEnabled(false);
    view->clear();
    QTextCursor cursor(view->document());
    cursor.beginEditBlock();
    for (const auto &entry : logs) {
        if (cursor.position())
            cursor.insertBlock();
        QTextCharFormat stamp, service, severity, message;
        stamp.setForeground(QColor("#879ab3"));
        service.setForeground(QColor("#68d8bb"));
        severity.setForeground(levelColor(entry.level));
        severity.setFontWeight(QFont::DemiBold);
        message.setForeground(QColor("#e2e9f4"));
        if (entry.level == "ERROR")
            message.setBackground(QColor("#361e29"));
        cursor.insertText(entry.time.toString("HH:mm:ss") + "  ", stamp);
        cursor.insertText("[" + entry.name + "]  ", service);
        cursor.insertText(entry.level.leftJustified(6) + "  ", severity);
        cursor.insertText(entry.text, message);
    }
    cursor.endEditBlock();
    if (!follow) {
        QTextCursor restored(view->document());
        const auto limit = view->document()->characterCount() - 1;
        restored.setPosition(std::min(selected.anchor(), limit));
        restored.setPosition(std::min(selected.position(), limit), QTextCursor::KeepAnchor);
        view->setTextCursor(restored);
    }
    scroll->setValue(follow ? scroll->maximum() : offset);
    view->setUpdatesEnabled(true);
}

void fitRows(QTableWidget *table)
{
    table->resizeRowsToContents();
    for (int row = 0; row < table->rowCount(); ++row)
        table->setRowHeight(row, std::max(42, table->rowHeight(row)));
}
}

QWidget *MainWindow::dockerDesktopControls()
{
    auto *panel = new QWidget;
    auto *row = new QHBoxLayout(panel);
    row->setContentsMargins(0, 0, 0, 0);
    row->addWidget(label(QStringLiteral("Docker Desktop")));
    auto *state = label(dash);
    state->setObjectName("dockerDesktopStatus");
    row->addWidget(state, 1);
    auto *start = button(QStringLiteral("启动 Docker"));
    auto *stop = button(QStringLiteral("关闭 Docker"), "danger");
    start->setObjectName("startDockerDesktop");
    stop->setObjectName("stopDockerDesktop");
    start->setEnabled(false);
    stop->setEnabled(false);
    row->addWidget(start);
    row->addWidget(stop);
    auto *process = new QProcess(panel);
    auto *deadline = new QTimer(panel);
    deadline->setSingleShot(true);
    connect(deadline, &QTimer::timeout, process, [process] {
        process->setProperty("timedOut", true);
        process->kill();
    });
    const auto timing = std::make_shared<quint64>(0);
    auto *timer = new QTimer(panel);
    timer->setInterval(3500);
    const auto showState = [=](const QString &message, const QString &color, const QString &details = {}) {
        state->setText(message);
        state->setStyleSheet(QStringLiteral("color: %1;").arg(color));
        state->setToolTip(details);
    };
    const auto execute = [=, this](const QString &verb) {
        if (process->state() != QProcess::NotRunning)
            return;
        if (verb != "status")
            *timing = operationHistory.start(verb == "start" ? QStringLiteral("启动 Docker Desktop") :
                QStringLiteral("关闭 Docker Desktop"), QStringLiteral("本机"));
        Service desktop;
        desktop.type = "Docker";
        desktop.directory = QCoreApplication::applicationDirPath();
        auto program = resolveProgram("docker.exe");
        if (program.isEmpty()) {
            for (const auto &s : store.services) {
                if (s.type == "Docker" && QFileInfo(s.start.program).fileName().compare("docker.exe", Qt::CaseInsensitive) == 0) {
                    program = resolveProgram(s.start.program);
                    if (!program.isEmpty())
                        break;
                }
            }
        }
        const auto options = verb == "status" ? QStringList{"--format", "json"} : QStringList{"--timeout", "120"};
        QString error;
        if (!prepareProcess(*process, desktop, {program, QStringList{"desktop", verb} + options}, error)) {
            if (*timing)
                operationHistory.finish(std::exchange(*timing, 0), false);
            showState(QStringLiteral("Docker CLI 不可用"), "#ff777f", error);
            return;
        }
        dockerDesktopOperation = verb != "status";
        if (dockerDesktopOperation) {
            start->setEnabled(false);
            stop->setEnabled(false);
            showState(verb == "start" ? QStringLiteral("启动中") : QStringLiteral("关闭中"), "#6da8ff");
        }
        process->setProperty("timedOut", false);
        process->start();
        deadline->start(dockerDesktopOperation ? 125000 : 8000);
    };
    const auto finish = [=, this](bool ok) {
        deadline->stop();
        const auto output = process->readAllStandardOutput();
        const auto details = QString::fromUtf8(process->readAllStandardError()).simplified().left(500);
        if (std::exchange(dockerDesktopOperation, false)) {
            operationHistory.finish(std::exchange(*timing, 0), process->property("timedOut").toBool() ?
                OperationResult::Timeout : ok ? OperationResult::Success : OperationResult::Failed);
            if (!ok)
                error(QStringLiteral("Docker Desktop 操作失败。\n%1").arg(details));
            execute("status");
            runtime.sample();
            return;
        }
        const auto value = QJsonDocument::fromJson(output).object().value("Status").toString().toLower();
        start->setEnabled(ok && value == "stopped");
        stop->setEnabled(ok && value == "running");
        if (ok && value == "running")
            showState(QStringLiteral("运行中"), "#43d6a4");
        else if (ok && value == "stopped")
            showState(QStringLiteral("已停止"), "#a0aec3");
        else if (ok && (value == "starting" || value == "stopping"))
            showState(value == "starting" ? QStringLiteral("启动中") : QStringLiteral("关闭中"), "#6da8ff");
        else
            showState(QStringLiteral("状态不可用"), "#ff777f", details);
    };
    connect(process, qOverload<int, QProcess::ExitStatus>(&QProcess::finished), panel,
            [=](int code, QProcess::ExitStatus status) { finish(code == 0 && status == QProcess::NormalExit); });
    connect(process, &QProcess::errorOccurred, panel, [=](QProcess::ProcessError error) {
        if (error == QProcess::FailedToStart)
            finish(false);
    });
    connect(timer, &QTimer::timeout, panel, [=] {
        if (panel->isVisible())
            execute("status");
    });
    connect(start, &QPushButton::clicked, panel, [=] { execute("start"); });
    connect(stop, &QPushButton::clicked, panel, [=, this] {
        if (QMessageBox::question(this, "Docker Desktop", QStringLiteral("关闭本机 Docker Desktop 会停止容器和依赖容器的服务。确定关闭？"),
                                  QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel) == QMessageBox::Yes)
            execute("stop");
    });
    QTimer::singleShot(0, panel, [=] {
        if (panel->isVisible())
            execute("status");
    });
    timer->start();
    return panel;
}

QWidget *MainWindow::overviewPage()
{
    auto *page = new QWidget;
    auto *layout = pageLayout(page);
    auto *cards = new QHBoxLayout;
    cards->setSpacing(10);
    const QStringList titles{QStringLiteral("运行中服务"), QStringLiteral("项目 CPU 占用"),
                             QStringLiteral("项目内存工作集"), QStringLiteral("环境变动")};
    for (int i = 0; i < 4; ++i) {
        auto *card = new QFrame;
        card->setObjectName("card");
        auto *content = new QVBoxLayout(card);
        content->setContentsMargins(13, 10, 13, 10);
        content->setSpacing(4);
        content->addWidget(label(titles[i], "muted"));
        metrics[i] = label(dash, i == 3 ? "alerts" : "value");
        if (i == 1 || i == 2) {
            const auto details = i == 1
                ? QStringLiteral("按 PID 和容器 ID 去重，只汇总有效采样。Linux 容器 CPU% 按本机逻辑 CPU 数折算。")
                : QStringLiteral("按 PID 和容器 ID 去重，只汇总有效采样。进程使用工作集，容器使用 Docker 报告的用量。");
            card->setToolTip(details);
            metrics[i]->setAccessibleName(titles[i]);
            metrics[i]->setProperty("resourceMetric", i == 1 ? "cpu" : "memory");
        }
        content->addWidget(metrics[i]);
        cards->addWidget(card, 1);
    }
    layout->addLayout(cards);
    auto *head = heading(layout, QStringLiteral("服务清单与实时监控"));
    sharedNginx = button(QStringLiteral("Nginx 与局域网"));
    sharedNginx->setObjectName("sharedNginx");
    connect(sharedNginx, &QPushButton::clicked, this, [this] { navigate(Nginx); });
    head->addWidget(sharedNginx);
    auto *localDocker = button(QStringLiteral("本机 Docker"));
    localDocker->setObjectName("openDockerMonitor");
    connect(localDocker, &QPushButton::clicked, this, [this] { navigate(Docker); });
    head->addWidget(localDocker);
    auto *scan = button(QStringLiteral("扫描本机监听进程"));
    scan->setObjectName("scanListeners");
    connect(scan, &QPushButton::clicked, this, &MainWindow::scanListeners);
    head->addWidget(scan);
    sharedDocker = dockerDesktopControls();
    layout->addWidget(sharedDocker);
    buildSummary = label({}, "muted");
    buildSummary->setObjectName("projectBuildSummary");
    buildSummary->setStyleSheet("color: #98a8c1;");
    layout->addWidget(buildSummary);
    overview = table({QStringLiteral("服务名称"), QStringLiteral("类型"), QStringLiteral("分支"),
                      QStringLiteral("端口"), "PID", QStringLiteral("CPU / 内存"), QStringLiteral("状态"),
                      QStringLiteral("操作"), QStringLiteral("构建 / 最近成功"), QStringLiteral("最近启动"),
                      QStringLiteral("启动来源")});
    overview->setObjectName("overviewTable");
    overview->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    overview->horizontalHeader()->setStretchLastSection(false);
    overview->horizontalHeader()->setSectionResizeMode(7, QHeaderView::Fixed);
    overview->setColumnWidth(7, 237);
    overview->horizontalHeader()->moveSection(10, 7);
    overview->setColumnWidth(10, 170);
    connect(overview, &QTableWidget::currentCellChanged, this, [this](int row) {
        if (row >= 0 && overview->item(row, 0))
            select(overview->item(row, 0)->data(idRole).toString());
    });
    layout->addWidget(overview, 1);
    empty = label(QStringLiteral("此项目还没有服务。点击「新增服务」登记本机开发服务。"), "muted");
    layout->addWidget(empty);
    return page;
}

QWidget *MainWindow::logsPage()
{
    auto *page = new QWidget;
    auto *layout = pageLayout(page);
    auto *head = heading(layout, QStringLiteral("日志中心"));
    logScope = new QComboBox;
    logScope->setObjectName("logScope");
    logLevel = new QComboBox;
    logLevel->setObjectName("logLevel");
    logLevel->addItem(QStringLiteral("全部级别"), "");
    for (const auto &level : {"INFO", "WARN", "ERROR", "DEBUG", "TRACE"})
        logLevel->addItem(QString::fromLatin1(level), QString::fromLatin1(level));
    logSearch = new QLineEdit;
    logSearch->setObjectName("logSearch");
    logSearch->setPlaceholderText(QStringLiteral("筛选实时日志"));
    logSearch->setClearButtonEnabled(true);
    errorJump = button(QStringLiteral("定位 ERROR"), "danger");
    auto *clear = button(QStringLiteral("清空缓冲区"));
    for (auto *control : QList<QWidget *>{logScope, logLevel, logSearch, errorJump, clear})
        head->addWidget(control);
    auto *fileControls = new QHBoxLayout;
    auto *history = button(QStringLiteral("历史搜索与文件"));
    history->setObjectName("openLogHistory");
    auto *openArchive = button(QStringLiteral("打开当前日志文件"));
    openArchive->setObjectName("openCurrentArchive");
    fileControls->addWidget(history);
    fileControls->addWidget(openArchive);
    fileControls->addStretch();
    layout->addLayout(fileControls);
    connect(history, &QPushButton::clicked, this, &MainWindow::openLogHistory);
    const auto previews = std::make_shared<QTemporaryDir>();
    connect(openArchive, &QPushButton::clicked, this, [this, openArchive, previews] {
        const auto path = runtime.archive().currentFile();
        if (path.isEmpty()) {
            openLogHistory();
            return;
        }
        const LogFile source{path, {}, {}, QStringLiteral("pmc 日志"), {}, true};
        const auto operation = operationHistory.start(QStringLiteral("打开日志文件"), source.name);
        openArchive->setEnabled(false);
        auto *watch = new QFutureWatcher<QString>(this);
        connect(watch, &QFutureWatcher<QString>::finished, this, [this, watch, openArchive, operation] {
            const auto preview = watch->result();
            watch->deleteLater();
            openArchive->setEnabled(true);
            const bool opened = !preview.isEmpty() && localPathWithoutLinks(preview) &&
                QDesktopServices::openUrl(QUrl::fromLocalFile(preview));
            operationHistory.finish(operation, opened);
            if (!opened)
                error(QStringLiteral("无法打开当前日志文件。"));
        });
        watch->setFuture(QtConcurrent::run([source, previews] { return prepareLogFile(source, previews->path()); }));
    });
    logView = editor("logView");
    logView->setPlaceholderText(QStringLiteral("启动服务，或绑定一个追加写入的本机日志文件。"));
    layout->addWidget(logView, 1);
    connect(logScope, &QComboBox::currentIndexChanged, this, &MainWindow::applyLogs);
    connect(logLevel, &QComboBox::currentIndexChanged, this, &MainWindow::applyLogs);
    connect(logSearch, &QLineEdit::textChanged, this, &MainWindow::applyLogs);
    connect(clear, &QPushButton::clicked, &runtime, &Runtime::clearLogs);
    connect(errorJump, &QPushButton::clicked, this, [this] {
        const auto start = logView->textCursor().block();
        auto block = start.next();
        const auto first = logView->document()->firstBlock();
        static const QRegularExpression errorLine(QStringLiteral("^\\d{2}:\\d{2}:\\d{2}  \\[.*?\\]  ERROR "));
        for (int i = 0; i < logView->blockCount(); ++i) {
            if (!block.isValid())
                block = first;
            if (errorLine.match(block.text()).hasMatch()) {
                QTextCursor cursor(block);
                cursor.select(QTextCursor::LineUnderCursor);
                logView->setTextCursor(cursor);
                logView->centerCursor();
                break;
            }
            block = block.next();
        }
    });
    return page;
}

QWidget *MainWindow::logDrawer()
{
    auto *widget = new QWidget;
    auto *layout = new QVBoxLayout(widget);
    layout->setContentsMargins(9, 0, 9, 7);
    layout->setSpacing(3);
    auto *bar = new QWidget;
    bar->setObjectName("drawerBar");
    auto *controls = new QHBoxLayout(bar);
    controls->setContentsMargins(6, 4, 6, 4);
    auto *toggle = button(QStringLiteral("▾ 实时日志抽屉"), "compact");
    controls->addWidget(toggle);
    drawerScope = label({}, "muted");
    controls->addWidget(drawerScope, 1);
    auto *scope = button(QStringLiteral("切换 单服务 / 全部"), "compact");
    auto *full = button(QStringLiteral("打开日志中心"), "compact");
    controls->addWidget(scope);
    controls->addWidget(full);
    layout->addWidget(bar);
    drawerView = editor("drawerLog");
    drawerView->setFixedHeight(117);
    drawerView->setPlaceholderText(QStringLiteral("等待服务输出…"));
    layout->addWidget(drawerView);
    connect(toggle, &QPushButton::clicked, this, [this, toggle] {
        const bool show = drawerView->isHidden();
        drawerView->setVisible(show);
        toggle->setText(show ? QStringLiteral("▾ 实时日志抽屉") : QStringLiteral("▸ 实时日志抽屉"));
    });
    connect(scope, &QPushButton::clicked, this, [this] { drawerAll = !drawerAll; applyLogs(); });
    connect(full, &QPushButton::clicked, this, [this] { openLogs(drawerAll ? QString() : selected); });
    return widget;
}

void MainWindow::applyLogs()
{
    QSet<QString> ids;
    for (const auto &s : services())
        ids.insert(s.id);
    QList<LogEntry> projectLogs;
    for (const auto &entry : runtime.logs()) {
        if (ids.contains(entry.service))
            projectLogs.append(entry);
    }
    auto visible = filterLogs(projectLogs, logScope->currentData().toString(),
                              logLevel->currentData().toString(), logSearch->text());
    const auto errors = std::count_if(visible.cbegin(), visible.cend(), [](const auto &entry) { return entry.level == "ERROR"; });
    errorJump->setText(QStringLiteral("定位 ERROR (%1)").arg(errors));
    errorJump->setEnabled(errors > 0);
    renderLogs(logView, visible, lastLogView);
    auto recent = filterLogs(projectLogs, drawerAll ? QString() : selected, {}, {});
    if (recent.size() > 250)
        recent.remove(0, recent.size() - 250);
    drawerScope->setText(drawerAll || selected.isEmpty() ? QStringLiteral("项目全部") : selection().name);
    renderLogs(drawerView, recent, lastDrawerView);
}

void MainWindow::openLogs(const QString &id)
{
    logScope->setCurrentIndex(std::max(0, logScope->findData(id)));
    logLevel->setCurrentIndex(0);
    logSearch->clear();
    navigate(Logs);
}

void MainWindow::scanListeners()
{
    const auto operation = operationHistory.start(QStringLiteral("扫描 TCP 监听"), QStringLiteral("本机"));
    const auto snapshot = tcpListeners();
    const auto names = processNames();
    operationHistory.finish(operation, snapshot.complete);
    QDialog dialog(this);
    dialog.setWindowTitle(QStringLiteral("本机 TCP 监听进程"));
    dialog.resize(620, 420);
    auto *layout = pageLayout(&dialog);
    if (!snapshot.complete)
        layout->addWidget(label(QStringLiteral("部分 TCP 监听表读取失败。"), "muted"));
    auto *view = table({QStringLiteral("本机监听地址"), QStringLiteral("端口"), "PID", QStringLiteral("进程")});
    view->setRowCount(int(snapshot.listeners.size()));
    auto listeners = snapshot.listeners;
    std::stable_sort(listeners.begin(), listeners.end(), [](const Listener &a, const Listener &b) { return a.port < b.port; });
    for (int row = 0; row < listeners.size(); ++row) {
        const auto &listener = listeners[row];
        cell(view, row, 0, listener.address);
        cell(view, row, 1, QString::number(listener.port));
        cell(view, row, 2, QString::number(listener.pid));
        cell(view, row, 3, names.value(listener.pid, dash));
    }
    layout->addWidget(view, 1);
    auto *controls = new QHBoxLayout;
    controls->addStretch();
    auto *registerService = button(QStringLiteral("登记为观察服务"), "primary");
    registerService->setEnabled(false);
    auto *close = button(QStringLiteral("关闭"));
    controls->addWidget(close);
    controls->addWidget(registerService);
    layout->addLayout(controls);
    connect(view, &QTableWidget::currentCellChanged, &dialog, [=](int row) { registerService->setEnabled(row >= 0); });
    connect(close, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(registerService, &QPushButton::clicked, &dialog, &QDialog::accept);
    if (dialog.exec() == QDialog::Accepted && view->currentRow() >= 0) {
        const auto &listener = listeners[view->currentRow()];
        Service s;
        s.observe = true;
        s.name = names.value(listener.pid, QStringLiteral("TCP")) + "-" + QString::number(listener.port);
        s.type = "Native";
        s.port = listener.port;
        editService(s);
    }
}

QWidget *MainWindow::configPage()
{
    auto *page = new QWidget;
    auto *layout = pageLayout(page);
    auto *splitter = new QSplitter;
    auto *left = new QWidget, *right = new QWidget;
    auto *files = new QVBoxLayout(left);
    auto *document = new QVBoxLayout(right);
    files->setContentsMargins(0, 0, 3, 0);
    document->setContentsMargins(3, 0, 0, 0);
    files->addWidget(label(QStringLiteral("已绑定的配置文件"), "title"));
    bindings = new QListWidget;
    bindings->setObjectName("configBindings");
    files->addWidget(bindings, 1);
    configPath = label({}, "muted");
    configPath->setWordWrap(true);
    configPath->setTextInteractionFlags(Qt::TextSelectableByMouse);
    document->addWidget(configPath);
    configEditor = editor("configEditor", false);
    configEditor->setPlaceholderText(QStringLiteral("在服务配置中绑定本机 UTF-8 文件。"));
    document->addWidget(configEditor, 1);
    auto *actions = new QHBoxLayout;
    actions->addStretch();
    configReload = button(QStringLiteral("从磁盘重读"));
    configRestore = button(QStringLiteral("恢复上次备份"));
    configSave = button(QStringLiteral("预览差异并写入"), "primary");
    configSave->setObjectName("previewConfig");
    for (auto *control : {configReload, configRestore, configSave})
        actions->addWidget(control);
    document->addLayout(actions);
    splitter->addWidget(left);
    splitter->addWidget(right);
    splitter->setSizes({230, 880});
    splitter->setChildrenCollapsible(false);
    layout->addWidget(splitter, 1);
    connect(bindings, &QListWidget::currentRowChanged, this, [this](int) {
        if (allowDiscard()) {
            loadSelectedConfig();
            return;
        }
        const QSignalBlocker blocker(bindings);
        for (int row = 0; row < bindings->count(); ++row) {
            if (bindings->item(row)->data(idRole).toString() == boundId) {
                bindings->setCurrentRow(row);
                break;
            }
        }
    });
    connect(configReload, &QPushButton::clicked, this, [this] { if (allowDiscard()) loadSelectedConfig(); });
    connect(configSave, &QPushButton::clicked, this, [this] { previewConfig(false); });
    connect(configRestore, &QPushButton::clicked, this, [this] { if (allowDiscard()) previewConfig(true); });
    return page;
}

void MainWindow::loadSelectedConfig()
{
    boundId = bindings->currentItem() ? bindings->currentItem()->data(idRole).toString() : QString();
    boundPath = service(boundId).configFile;
    QString problem;
    configReady = !boundPath.isEmpty() && loadConfig(boundPath, openedConfig, problem);
    configPath->setText(boundPath.isEmpty() ? QStringLiteral("暂无绑定文件")
                                          : QDir::toNativeSeparators(boundPath) + (problem.isEmpty() ? QString() : "\n" + problem));
    configEditor->setPlainText(configReady ? openedConfig.text : QString());
    configEditor->setReadOnly(!configReady);
    configReload->setEnabled(!boundPath.isEmpty());
    configRestore->setEnabled(configReady && canSave);
    configSave->setEnabled(configReady && canSave);
}

bool MainWindow::allowDiscard()
{
    if (!configReady || !configEditor->document()->isModified())
        return true;
    return QMessageBox::question(this, "pmc", QStringLiteral("放弃当前配置文件中尚未写入的修改？"),
                                 QMessageBox::Yes | QMessageBox::No, QMessageBox::No) == QMessageBox::Yes;
}

void MainWindow::previewConfig(bool restore)
{
    if (!configReady || !canSave)
        return;
    ConfigFile candidate = openedConfig;
    QString problem;
    if (restore) {
        if (!lastBackup(store.directory(), openedConfig, candidate, problem)) {
            error(problem);
            return;
        }
    } else {
        candidate.text = configEditor->toPlainText();
        candidate.bytes = configBytes(candidate, candidate.text);
    }
    if (candidate.bytes == openedConfig.bytes) {
        say(QStringLiteral("文件内容没有变化。"));
        return;
    }
    QDialog dialog(this);
    dialog.setObjectName("diffDialog");
    dialog.setWindowTitle(restore ? QStringLiteral("确认恢复配置备份") : QStringLiteral("确认写入本机配置文件"));
    dialog.resize(765, 465);
    auto *layout = pageLayout(&dialog);
    auto *path = label(QDir::toNativeSeparators(openedConfig.path), "muted");
    path->setWordWrap(true);
    layout->addWidget(path);
    auto *diff = editor("diffPreview");
    QTextCursor cursor(diff->document());
    for (const auto &line : configDiff(openedConfig, candidate)) {
        if (cursor.position())
            cursor.insertBlock();
        QTextCharFormat format;
        if (line.startsWith("+ ")) {
            format.setForeground(QColor("#48d9af"));
            format.setBackground(QColor("#14322d"));
        } else if (line.startsWith("- ")) {
            format.setForeground(QColor("#ff8794"));
            format.setBackground(QColor("#3b212c"));
        }
        cursor.insertText(line, format);
    }
    layout->addWidget(diff, 1);
    auto *buttons = new QDialogButtonBox;
    buttons->addButton(QStringLiteral("取消"), QDialogButtonBox::RejectRole);
    auto *write = buttons->addButton(restore ? QStringLiteral("恢复并备份当前文件") : QStringLiteral("备份并写入"),
                                     QDialogButtonBox::AcceptRole);
    write->setObjectName("confirmConfigWrite");
    write->setProperty("role", "primary");
    write->setAutoDefault(false);
    const auto s = service(boundId);
    auto *restart = !restore && !s.observe && runtime.status(s).active && !runtime.status(s).busy && !runtime.batchActive()
        ? buttons->addButton(QStringLiteral("写入并重启服务"), QDialogButtonBox::AcceptRole) : nullptr;
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    bool restartRequested = false;
    if (restart)
        connect(restart, &QPushButton::clicked, &dialog, [&] { restartRequested = true; });
    if (dialog.exec() != QDialog::Accepted)
        return;
    const auto operation = operationHistory.start(restore ? QStringLiteral("恢复服务文件") : QStringLiteral("保存服务文件"),
                                                   s.project + " / " + s.name);
    const auto saved = saveConfig(store.directory(), openedConfig, candidate.bytes, problem);
    operationHistory.finish(operation, saved);
    if (!saved) {
        error(problem);
        return;
    }
    loadSelectedConfig();
    say(restore ? QStringLiteral("已恢复备份。") : QStringLiteral("已备份并写入配置文件。"));
    if (restartRequested && runtime.status(s).active)
        runtime.request(s, Action::Restart);
}

QWidget *MainWindow::environmentPage()
{
    auto *page = new QWidget;
    auto *layout = pageLayout(page);
    auto *head = heading(layout, QStringLiteral("本机环境与变动"));
    envScan = button(QStringLiteral("重新扫描"));
    envSave = button(QStringLiteral("保存为项目基线"), "primary");
    envSave->setObjectName("saveBaseline");
    head->addWidget(envScan);
    head->addWidget(envSave);
    envSummary = label({}, "muted");
    layout->addWidget(envSummary);
    environment = table({QStringLiteral("检测项"), QStringLiteral("当前值"), QStringLiteral("基线值"), QStringLiteral("状态")});
    environment->setObjectName("environmentTable");
    environment->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    environment->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    environment->horizontalHeader()->setStretchLastSection(false);
    connect(envScan, &QPushButton::clicked, this, [this] { scanEnvironment(true); });
    connect(envSave, &QPushButton::clicked, this, [this] {
        QString problem;
        if (!environmentReady || !currentEnvironment.complete || envBusy)
            return;
        const auto operation = operationHistory.start(QStringLiteral("保存环境基线"), activeProject);
        const auto saved = saveBaseline(store.directory(), activeProject, currentEnvironment.values, problem);
        operationHistory.finish(operation, saved);
        if (!saved)
            error(problem);
        else
            renderEnvironment();
    });
    layout->addWidget(environment, 1);
    return page;
}

void MainWindow::scanEnvironment(bool manual)
{
    if (envBusy)
        return;
    envBusy = true;
    envScan->setEnabled(false);
    envSave->setEnabled(false);
    envSummary->setText(QStringLiteral("正在读取本机工具版本和项目 TCP 端口…"));
    const auto name = activeProject;
    const auto operation = manual ? operationHistory.start(QStringLiteral("扫描本机环境"), name) : 0;
    const auto list = services();
    background(this, [list] { return lp::scanEnvironment(list); }, [this, name, list, operation](const lp::Environment &result) {
        if (operation)
            operationHistory.finish(operation, result.complete);
        envBusy = false;
        envScan->setEnabled(true);
        if (name != activeProject || list != services()) {
            renderEnvironment();
            if (pages->currentIndex() == Environment)
                scanEnvironment();
            return;
        }
        currentEnvironment = result;
        environmentReady = true;
        renderEnvironment();
    });
}

void MainWindow::renderEnvironment()
{
    envSave->setEnabled(environmentReady && !envBusy && currentEnvironment.complete);
    if (!environmentReady) {
        environment->setRowCount(0);
        envSummary->setText(envBusy ? QStringLiteral("正在扫描…") : QStringLiteral("等待本机扫描"));
        metrics[3]->setText(dash);
        return;
    }
    QJsonObject baseline;
    QString problem;
    const bool loaded = loadBaseline(store.directory(), activeProject, baseline, problem);
    const auto drift = baseline.isEmpty() ? QStringList() : differences(baseline, currentEnvironment.values);
    envSummary->setText(!loaded ? problem : !currentEnvironment.complete ? QStringLiteral("Windows TCP 监听表读取不完整。")
                        : baseline.isEmpty() ? QStringLiteral("尚未保存基线")
                        : QStringLiteral("发现 %1 项与基线不同").arg(drift.size()));
    metrics[3]->setText(baseline.isEmpty() || !currentEnvironment.complete ? dash : QString::number(drift.size()));
    auto keys = currentEnvironment.values.keys() + baseline.keys();
    keys.removeDuplicates();
    std::stable_sort(keys.begin(), keys.end(), [&drift](const QString &a, const QString &b) {
        return drift.contains(a) && !drift.contains(b);
    });
    environment->setRowCount(int(keys.size()));
    for (int row = 0; row < keys.size(); ++row) {
        const auto &key = keys[row];
        cell(environment, row, 0, key);
        cell(environment, row, 1, currentEnvironment.values.value(key).toString(dash));
        cell(environment, row, 2, baseline.value(key).toString(dash));
        cell(environment, row, 3, drift.contains(key) ? QStringLiteral("有变动") : baseline.isEmpty() ? dash : QStringLiteral("一致"));
        environment->item(row, 3)->setForeground(QColor(drift.contains(key) ? "#ffc267" : "#93a8c0"));
    }
    fitRows(environment);
}

QWidget *MainWindow::gitPage()
{
    auto *page = new QWidget;
    auto *layout = pageLayout(page);
    auto *head = heading(layout, QStringLiteral("项目仓库与本地分支"));
    gitRefresh = button(QStringLiteral("刷新工作区"));
    head->addWidget(gitRefresh);
    gitTable = table({QStringLiteral("服务 / 工作区"), QStringLiteral("当前分支"), QStringLiteral("工作区状态"),
                      QStringLiteral("本地上游信息"), QStringLiteral("最近提交"), QStringLiteral("切换到本地分支")});
    gitTable->setObjectName("gitTable");
    gitTable->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Stretch);
    gitTable->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
    gitTable->horizontalHeader()->setStretchLastSection(false);
    gitTable->horizontalHeader()->setSectionResizeMode(5, QHeaderView::Fixed);
    gitTable->setColumnWidth(5, 212);
    layout->addWidget(gitTable, 1);
    connect(gitRefresh, &QPushButton::clicked, this, [this] { refreshGit(true); });
    return page;
}

void MainWindow::refreshGit(bool manual)
{
    if (gitBusy)
        return;
    const auto list = services();
    const auto name = activeProject;
    if (std::none_of(list.cbegin(), list.cend(), [](const Service &s) { return !s.repository.isEmpty(); })) {
        gitTable->setRowCount(0);
        say(QStringLiteral("请在服务配置中绑定 Git 工作区。"));
        return;
    }
    const auto operation = manual ? operationHistory.start(QStringLiteral("刷新 Git 工作区"), name) : 0;
    gitBusy = true;
    gitRefresh->setEnabled(false);
    gitTable->setEnabled(false);
    background(this, [list] {
        QHash<QString, GitState> states;
        for (const auto &s : list) {
            if (!s.repository.isEmpty() && !states.contains(s.repository))
                states.insert(s.repository, inspectGit(s.repository));
        }
        return states;
    }, [this, name, list, operation](const QHash<QString, GitState> &states) {
        if (operation)
            operationHistory.finish(operation, std::all_of(states.cbegin(), states.cend(),
                [](const GitState &state) { return state.error.isEmpty(); }));
        gitBusy = false;
        gitRefresh->setEnabled(true);
        gitTable->setEnabled(true);
        if (name != activeProject || list != services()) {
            if (pages->currentIndex() == Git)
                refreshGit();
            return;
        }
        gitStates = states;
        gitTable->setRowCount(0);
        for (const auto &s : list) {
            if (s.repository.isEmpty())
                continue;
            const auto state = states.value(s.repository);
            const auto row = gitTable->rowCount();
            gitTable->insertRow(row);
            cell(gitTable, row, 0, s.name);
            gitTable->item(row, 0)->setToolTip(QDir::toNativeSeparators(state.directory));
            cell(gitTable, row, 1, state.branch.isEmpty() ? dash : state.branch);
            cell(gitTable, row, 2, !state.error.isEmpty() ? QStringLiteral("读取失败") : state.dirty ? QStringLiteral("有改动") : QStringLiteral("干净"));
            gitTable->item(row, 2)->setToolTip(state.error);
            cell(gitTable, row, 3, state.upstream.isEmpty() ? dash : state.upstream);
            cell(gitTable, row, 4, state.commit.isEmpty() ? dash : state.commit);
            auto *controls = new QWidget;
            auto *rowLayout = new QHBoxLayout(controls);
            rowLayout->setContentsMargins(3, 2, 4, 2);
            auto *choices = new QComboBox;
            choices->setObjectName("gitBranch");
            choices->addItems(state.branches);
            choices->setCurrentText(state.branch);
            auto *change = button(QStringLiteral("切换"), "compact");
            change->setObjectName("switchBranch");
            rowLayout->addWidget(choices, 1);
            rowLayout->addWidget(change);
            const auto refresh = [change, choices, state] {
                change->setEnabled(state.error.isEmpty() && !state.dirty &&
                                   !choices->currentText().isEmpty() && choices->currentText() != state.branch);
            };
            connect(choices, &QComboBox::currentTextChanged, change, refresh);
            connect(change, &QPushButton::clicked, this, [this, choices, state] { changeBranch(state, choices->currentText()); });
            refresh();
            gitTable->setCellWidget(row, 5, controls);
        }
        updateStatus();
    });
}

void MainWindow::changeBranch(const GitState &state, const QString &branch)
{
    if (gitBusy || state.branch == branch || !allowDiscard())
        return;
    if (QMessageBox::question(this, "pmc",
            QStringLiteral("将 %1 切换到本地分支 %2？").arg(QDir::toNativeSeparators(state.directory), branch),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No) != QMessageBox::Yes)
        return;
    const auto operation = operationHistory.start(QStringLiteral("切换本地 Git 分支"), activeProject);
    gitBusy = true;
    gitRefresh->setEnabled(false);
    gitTable->setEnabled(false);
    background(this, [state, branch] {
        QString problem;
        const auto ok = switchGit(state.directory, branch, problem);
        return QPair(ok, problem);
    }, [this, operation](const auto &result) {
        gitBusy = false;
        operationHistory.finish(operation, result.first);
        if (!result.first)
            error(result.second.isEmpty() ? QStringLiteral("Git 分支切换失败。") : result.second);
        else {
            if (!configEditor->document()->isModified())
                loadSelectedConfig();
            say(QStringLiteral("已切换本地分支。"));
        }
        refreshGit();
    });
}
