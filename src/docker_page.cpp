#include "window.h"
#include "ui.h"

#include <QHBoxLayout>
#include <QStackedWidget>
#include <QVBoxLayout>
#include <algorithm>
#include <utility>

using namespace lp;
using namespace ui;

namespace {
const auto dash = QStringLiteral("—");

QString amount(const std::optional<quint64> &bytes)
{
    if (!bytes)
        return dash;
    if (*bytes < 1024)
        return QString::number(*bytes) + " B";
    if (*bytes < 1048576)
        return QString::number(double(*bytes) / 1024, 'f', 1) + " KiB";
    if (*bytes >= 1073741824)
        return QString::number(double(*bytes) / 1073741824, 'f', 1) + " GiB";
    return QString::number(double(*bytes) / 1048576, 'f', 1) + " MiB";
}

QString containerState(const QString &state)
{
    if (state == "running") return QStringLiteral("运行中");
    if (state == "paused") return QStringLiteral("已暂停");
    if (state == "exited") return QStringLiteral("已停止");
    if (state == "created") return QStringLiteral("已创建");
    if (state == "restarting") return QStringLiteral("正在重启");
    if (state == "removing") return QStringLiteral("正在移除");
    if (state == "dead") return QStringLiteral("异常退出");
    return state;
}

QString monitorStatus(DockerMonitor::State state, qsizetype count)
{
    using State = DockerMonitor::State;
    switch (state) {
    case State::Idle: return QStringLiteral("等待刷新");
    case State::Ready: return QStringLiteral("%1 个本机容器").arg(count);
    case State::Partial: return QStringLiteral("%1 个本机容器，部分采样不可用").arg(count);
    case State::Empty: return QStringLiteral("本机没有容器");
    case State::CliMissing: return QStringLiteral("找不到本机 Docker CLI");
    case State::Unavailable: return QStringLiteral("本机 Docker 引擎不可用");
    case State::Denied: return QStringLiteral("没有访问本机 Docker 引擎的权限");
    case State::ListFailed: return QStringLiteral("容器列表读取失败");
    case State::StatsFailed: return QStringLiteral("容器资源采样失败");
    case State::Timeout: return QStringLiteral("刷新超时");
    case State::Cancelled: return QStringLiteral("已取消刷新");
    }
    return {};
}
}

QWidget *MainWindow::dockerPage()
{
    auto *page = new QWidget;
    page->setObjectName("localDockerPage");
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(15, 14, 15, 14);
    layout->setSpacing(11);
    auto *head = new QHBoxLayout;
    head->addWidget(label(QStringLiteral("本机 Docker"), "title"));
    head->addStretch();
    dockerCancel = button(QStringLiteral("取消刷新"));
    dockerCancel->setObjectName("dockerCancel");
    dockerRefresh = button(QStringLiteral("刷新"), "primary");
    dockerRefresh->setObjectName("dockerRefresh");
    head->addWidget(dockerCancel);
    head->addWidget(dockerRefresh);
    layout->addLayout(head);

    auto *status = new QHBoxLayout;
    dockerStatus = label(QStringLiteral("等待刷新"));
    dockerStatus->setObjectName("dockerMonitorStatus");
    dockerSample = label(dash, "muted");
    dockerSample->setObjectName("dockerMonitorSample");
    status->addWidget(dockerStatus);
    status->addStretch();
    status->addWidget(dockerSample);
    layout->addLayout(status);
    dockerTable = table({QStringLiteral("容器名"), QStringLiteral("镜像"), QStringLiteral("状态 / 健康"),
                         "CPU%", QStringLiteral("内存用量 / 限额"), QStringLiteral("端口")});
    dockerTable->setObjectName("dockerMonitorTable");
    auto *header = dockerTable->horizontalHeader();
    header->setSectionResizeMode(QHeaderView::Interactive);
    dockerTable->setColumnWidth(0, 155);
    dockerTable->setColumnWidth(1, 190);
    dockerTable->setColumnWidth(2, 205);
    dockerTable->setColumnWidth(3, 75);
    dockerTable->setColumnWidth(4, 185);
    dockerTable->setColumnWidth(5, 170);
    header->setSectionResizeMode(5, QHeaderView::Stretch);
    layout->addWidget(dockerTable, 1);
    layout->addWidget(label(QStringLiteral("本机引擎 · 只读 · 自动刷新间隔 5 秒"), "muted"));

    connect(dockerRefresh, &QPushButton::clicked, this, [this] {
        if (dockerRefreshOperation || dockerMonitor.busy())
            return;
        dockerRefreshOperation = operationHistory.start(QStringLiteral("刷新 Docker 容器"), QStringLiteral("本机引擎"));
        dockerMonitor.refresh();
    });
    connect(&dockerMonitor, &DockerMonitor::refreshed, this, [this](DockerMonitor::State state) {
        if (!dockerRefreshOperation)
            return;
        using State = DockerMonitor::State;
        const auto result = state == State::Cancelled ? OperationResult::Cancelled :
            state == State::Timeout ? OperationResult::Timeout :
            state == State::Ready || state == State::Empty ? OperationResult::Success : OperationResult::Failed;
        operationHistory.finish(std::exchange(dockerRefreshOperation, 0), result);
    });
    connect(dockerCancel, &QPushButton::clicked, &dockerMonitor, &DockerMonitor::cancel);
    return page;
}

void MainWindow::setDockerMonitoring()
{
    const auto entries = store.activeServices();
    const bool configured = std::any_of(entries.cbegin(), entries.cend(), hasContainerBinding);
    dockerMonitor.setActive(configured || pages->currentIndex() == Docker);
}

void MainWindow::renderDocker()
{
    const auto &rows = dockerMonitor.containers();
    const bool fresh = dockerMonitor.freshSamples();
    auto status = monitorStatus(dockerMonitor.state(), rows.size());
    if (dockerMonitor.stale())
        status += QStringLiteral(" · 列表已过期");
    if (dockerMonitor.busy())
        status += QStringLiteral(" · 正在刷新");
    dockerStatus->setText(status);
    const auto sampledAt = dockerMonitor.sampledAt();
    const bool activeRows = std::any_of(rows.cbegin(), rows.cend(), [](const auto &row) { return row.canSample(); });
    dockerSample->setText(fresh && sampledAt.isValid()
        ? QStringLiteral("资源采样 %1").arg(sampledAt.toString("HH:mm:ss"))
        : sampledAt.isValid() && activeRows ? QStringLiteral("资源采样已失效") : QStringLiteral("资源采样 —"));
    dockerCancel->setEnabled(dockerMonitor.busy());
    dockerRefresh->setEnabled(!dockerMonitor.busy());
    dockerTable->setRowCount(int(rows.size()));
    for (int i = 0; i < rows.size(); ++i) {
        const auto &row = rows[i];
        cell(dockerTable, i, 0, row.name);
        cell(dockerTable, i, 1, row.image.isEmpty() ? dash : row.image);
        const auto state = containerState(row.state);
        cell(dockerTable, i, 2, row.status.isEmpty() ? state : state + QStringLiteral(" · ") + row.status);
        cell(dockerTable, i, 3, fresh && row.cpu ? QString::number(*row.cpu, 'f', 2) + "%" : dash);
        cell(dockerTable, i, 4, fresh && (row.memory || row.limit) ? amount(row.memory) + " / " + amount(row.limit) : dash);
        cell(dockerTable, i, 5, row.ports.isEmpty() ? dash : row.ports);
    }
}
