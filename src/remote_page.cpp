#include "window.h"
#include "ui.h"

#include <QComboBox>
#include <QHeaderView>
#include <QJsonArray>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSignalBlocker>
#include <QTableWidget>
#include <QTimer>
#include <QUuid>
#include <QVBoxLayout>
#include <utility>

namespace {
using namespace lp;
using namespace ui;

class RemotePage final : public QWidget {
public:
    RemotePage(RemoteListener &listener, RemoteClient &client, bool &configReady, OperationHistory &history)
        : listener(listener), client(client), configReady(configReady), history(history)
    {
        auto *layout = new QVBoxLayout(this);
        layout->addWidget(label(QStringLiteral("远程服务管理"), "title"));

        auto *server = new QHBoxLayout;
        listenerStatus = label({}, "muted");
        listenerStatus->setObjectName("remoteListenerStatus");
        listen = button(QStringLiteral("启动监听"));
        listen->setObjectName("remoteListen");
        server->addWidget(listenerStatus, 1);
        server->addWidget(listen);
        layout->addLayout(server);

        auto *controls = new QHBoxLayout;
        targets = new QComboBox;
        targets->setObjectName("remoteTargets");
        auto *reload = button(QStringLiteral("重读连接配置"));
        reload->setObjectName("remoteReloadTargets");
        auto *connectButton = button(QStringLiteral("连接"));
        connectButton->setObjectName("remoteConnect");
        auto *disconnectButton = button(QStringLiteral("断开"));
        disconnectButton->setObjectName("remoteDisconnect");
        controls->addWidget(targets, 1);
        controls->addWidget(reload);
        controls->addWidget(connectButton);
        controls->addWidget(disconnectButton);
        layout->addLayout(controls);

        connection = label(QStringLiteral("未连接"), "muted");
        connection->setObjectName("remoteConnectionStatus");
        layout->addWidget(connection);
        projects = new QComboBox;
        projects->setObjectName("remoteWorkspaces");
        layout->addWidget(projects);

        table = new QTableWidget(0, 6);
        table->setObjectName("remoteServices");
        table->setHorizontalHeaderLabels({QStringLiteral("服务"), QStringLiteral("ID"), QStringLiteral("类型"),
            QStringLiteral("端口"), QStringLiteral("PID"), QStringLiteral("状态")});
        table->setSelectionBehavior(QAbstractItemView::SelectRows);
        table->setSelectionMode(QAbstractItemView::SingleSelection);
        table->setEditTriggers(QAbstractItemView::NoEditTriggers);
        table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        table->verticalHeader()->hide();
        layout->addWidget(table, 2);

        auto *buttons = new QHBoxLayout;
        for (const auto &[id, title] : {std::pair{"start", QStringLiteral("启动")},
                 {"stop", QStringLiteral("停止")}, {"restart", QStringLiteral("重启")}}) {
            auto *control = button(title);
            control->setObjectName("remote-" + QString::fromLatin1(id));
            actionButtons.insert(id, control);
            buttons->addWidget(control);
            connect(control, &QPushButton::clicked, this, [this, id] { action(id); });
        }
        retry = button(QStringLiteral("重试同一任务"));
        retry->setObjectName("remoteRetry");
        buttons->addWidget(retry);
        buttons->addStretch();
        layout->addLayout(buttons);
        taskStatus = label({}, "muted");
        taskStatus->setObjectName("remoteTaskStatus");
        layout->addWidget(taskStatus);

        auto *logControls = new QHBoxLayout;
        logButton = button(QStringLiteral("读取所选服务日志"));
        logButton->setObjectName("remoteReadLogs");
        logStatus = label({}, "muted");
        logControls->addWidget(logButton);
        logControls->addWidget(logStatus, 1);
        layout->addLayout(logControls);
        logs = new QPlainTextEdit;
        logs->setObjectName("remoteLogs");
        logs->setReadOnly(true);
        logs->document()->setMaximumBlockCount(400);
        layout->addWidget(logs, 1);

        connect(&listener, &RemoteListener::changed, this, [this] { showListener(); });
        connect(listen, &QPushButton::clicked, this, [this] {
            if (!this->listener.address().isEmpty()) {
                const auto operation = this->history.start(QStringLiteral("停止远程监听"), QStringLiteral("本机"));
                this->listener.stop();
                this->history.finish(operation, true);
                return;
            }
            const auto operation = this->history.start(QStringLiteral("启动远程监听"), QStringLiteral("本机"));
            QString error;
            if (!this->configReady)
                error = QStringLiteral("请先修复并重新加载本机项目配置。");
            else if (this->listener.start(error)) {
                this->history.finish(operation, true);
                return;
            }
            this->history.finish(operation, false);
            listenerStatus->setText(error);
        });
        connect(reload, &QPushButton::clicked, this, [this] { loadTargets(true); });
        connect(connectButton, &QPushButton::clicked, this, [this] { connectTarget(); });
        connect(disconnectButton, &QPushButton::clicked, this, [this] {
            const auto operation = this->history.start(QStringLiteral("断开远程连接"), target);
            disconnectTarget();
            this->history.finish(operation, true);
        });
        connect(projects, &QComboBox::currentIndexChanged, this, [this] {
            clearServices();
            poll();
        });
        connect(table, &QTableWidget::currentCellChanged, this, [this] {
            if (projects->currentData().toString() + "/" + selectedService().value("id").toString() != logSelection)
                clearLogs();
            refreshActions();
        });
        connect(retry, &QPushButton::clicked, this, [this] { sendAction(); });
        connect(logButton, &QPushButton::clicked, this, [this] { readLogs(); });
        auto *timer = new QTimer(this);
        connect(timer, &QTimer::timeout, this, [this] { poll(); });
        timer->start(1200);
        showListener();
        loadTargets();
    }

private:
    void showListener()
    {
        const auto address = listener.address();
        listenerStatus->setText(address.isEmpty() ? QStringLiteral("本机监听已关闭")
            : QStringLiteral("本机监听中 · mTLS · %1").arg(address));
        listen->setText(address.isEmpty() ? QStringLiteral("启动监听") : QStringLiteral("停止监听"));
    }

    void loadTargets(bool manual = false)
    {
        const auto operation = manual ? history.start(QStringLiteral("重读远程连接配置"), QStringLiteral("本机")) : 0;
        const auto previous = targets->currentData().toString();
        const bool connected = client.connectedTarget();
        if (connected)
            disconnectTarget();
        pending = {};
        requestKey.clear();
        taskId.clear();
        taskStatus->clear();
        terminal = true;
        QString error;
        targets->clear();
        for (const auto &item : client.targets(error)) {
            const auto object = item.toObject();
            const QUrl url(object.value("url").toString());
            targets->addItem(object.value("name").toString(object.value("id").toString()) +
                QStringLiteral(" · ") + url.adjusted(QUrl::RemoveUserInfo).authority().left(200), object.value("id"));
        }
        const auto index = targets->findData(previous);
        if (index >= 0)
            targets->setCurrentIndex(index);
        if (!error.isEmpty())
            connection->setText(error);
        else if (!targets->count())
            connection->setText(QStringLiteral("暂无目标。请在当前数据目录登记 connections.json。"));
        history.finish(operation, error.isEmpty());
    }

    void disconnectTarget()
    {
        history.finish(std::exchange(connectionOperation, 0), OperationResult::Cancelled);
        history.finish(std::exchange(taskOperation, 0), OperationResult::Interrupted);
        client.disconnectTarget();
        busy = online = false;
        sending = checkingTask = false;
        workspaceList = {};
        projects->clear();
        clearServices();
        connection->setText(QStringLiteral("已断开"));
        refreshActions();
    }

    void clearServices()
    {
        table->setRowCount(0);
        services = {};
        revision = 0;
        clearLogs();
        refreshActions();
    }

    void clearLogs()
    {
        history.finish(std::exchange(logOperation, 0), OperationResult::Cancelled);
        cursor = 0;
        readingLogs = false;
        ++logGeneration;
        logSelection.clear();
        logStatus->clear();
        logs->clear();
    }

    void connectTarget()
    {
        const auto id = targets->currentData().toString();
        if (id != target) {
            pending = {};
            taskId.clear();
            requestKey.clear();
            taskStatus->clear();
            terminal = true;
            observedAt.clear();
        }
        disconnectTarget();
        connectionOperation = history.start(QStringLiteral("连接远程目标"), id);
        QString error;
        if (!client.selectTarget(id, error)) {
            connection->setText(error);
            history.finish(std::exchange(connectionOperation, 0), false);
            return;
        }
        target = id;
        connection->setText(QStringLiteral("正在验证远程目标…"));
        poll();
    }

    static QByteArray prefix(const QString &id)
    {
        return "/v1/workspaces/" + QUrl::toPercentEncoding(id);
    }

    void poll()
    {
        if (busy || !client.connectedTarget())
            return;
        busy = true;
        client.request("/v1/capabilities", [this](int code, const QJsonObject &caps) {
            if (code != 200 || caps.value("protocolVersion").toInt() != 1) {
                showFailure(caps, code, QStringLiteral("目标协议不兼容。"));
                busy = false;
                return;
            }
            product = caps.value("product").toString();
            listWorkspaces();
        });
    }

    void listWorkspaces()
    {
        client.request("/v1/workspaces", [this](int code, const QJsonObject &result) {
            if (code != 200) {
                showFailure(result, code);
                busy = false;
                return;
            }
            const auto previous = projects->currentData().toString();
            const auto list = result.value("workspaces").toArray();
            if (workspaceList != list) {
                const QSignalBlocker block(projects);
                workspaceList = list;
                projects->clear();
                for (const auto &item : list) {
                    const auto workspace = item.toObject();
                    projects->addItem(workspace.value("name").toString(), workspace.value("id"));
                }
                const auto index = projects->findData(previous);
                if (index >= 0)
                    projects->setCurrentIndex(index);
            }
            const auto id = projects->currentData().toString();
            if (id != previous)
                clearServices();
            if (id.isEmpty()) {
                busy = false;
                online = true;
                connection->setText(QStringLiteral("已连接 · %1 · 无授权工作区").arg(product));
                history.finish(std::exchange(connectionOperation, 0), true);
                refreshActions();
                return;
            }
            client.request(prefix(id) + "/status", [this, id](int code, const QJsonObject &status) {
                busy = false;
                if (id != projects->currentData().toString()) {
                    poll();
                    return;
                }
                if (code != 200) {
                    showFailure(status, code);
                    return;
                }
                online = true;
                history.finish(std::exchange(connectionOperation, 0), true);
                observedAt = status.value("observedAt").toString();
                connection->setText(QStringLiteral("已连接 · %1 · 观测 %2").arg(product, observedAt));
                revision = status.value("revision").toInteger();
                const auto rows = status.value("services").toArray();
                if (services != rows)
                    showServices(rows);
                refreshActions();
                if (!taskId.isEmpty() && !checkingTask && !terminal)
                    checkTask();
            });
        });
    }

    void showFailure(const QJsonObject &result, int code, const QString &fallback = QStringLiteral("远程请求失败。"))
    {
        history.finish(std::exchange(connectionOperation, 0), false);
        online = false;
        if (code == 403 || code == 409)
            clearServices();
        const auto last = observedAt.isEmpty() ? QString() : QStringLiteral(" · 最近观测 %1").arg(observedAt);
        connection->setText(result.value("message").toString(fallback) + last);
        refreshActions();
    }

    void showServices(const QJsonArray &rows)
    {
        const auto selected = selectedService().value("id").toString();
        services = rows;
        QSignalBlocker block(table);
        table->setRowCount(rows.size());
        int active = -1;
        for (int row = 0; row < rows.size(); ++row) {
            const auto service = rows.at(row).toObject();
            const auto id = service.value("id").toString();
            if (id == selected)
                active = row;
            const QStringList values{service.value("name").toString(), id, service.value("type").toString(),
                QString::number(service.value("port").toInt()), QString::number(service.value("pid").toInt()),
                service.value("state").toString()};
            for (int col = 0; col < values.size(); ++col)
                table->setItem(row, col, new QTableWidgetItem(values.at(col)));
        }
        if (active >= 0 || !rows.isEmpty())
            table->setCurrentCell(qMax(active, 0), 0);
    }

    QJsonObject selectedService() const
    {
        const auto row = table->currentRow();
        return row >= 0 && row < services.size() ? services.at(row).toObject() : QJsonObject{};
    }

    void refreshActions()
    {
        const auto allowed = selectedService().value("actions").toArray();
        const bool busyTask = !pending.isEmpty() && !terminal;
        for (auto i = actionButtons.cbegin(); i != actionButtons.cend(); ++i)
            i.value()->setEnabled(online && !busyTask && revision > 0 && allowed.contains(i.key()));
        logButton->setEnabled(online && !readingLogs && !selectedService().isEmpty());
        retry->setEnabled(online && busyTask && taskId.isEmpty() && !sending);
    }

    void action(const QString &name)
    {
        taskOperation = history.start(QStringLiteral("远程") + actionButtons.value(name)->text(),
            projects->currentText() + " / " + selectedService().value("name").toString());
        pending = {{"scope", "service"}, {"serviceId", selectedService().value("id")},
                   {"action", name}, {"revision", revision}};
        pendingWorkspace = projects->currentData().toString();
        requestKey = QUuid::createUuid().toString(QUuid::Id128).toLatin1();
        terminal = false;
        taskId.clear();
        sendAction();
    }

    void sendAction()
    {
        if (sending || pending.isEmpty() || !taskId.isEmpty())
            return;
        sending = true;
        taskStatus->setText(QStringLiteral("正在提交远程任务…"));
        refreshActions();
        client.request(prefix(pendingWorkspace) + "/actions", [this](int code, const QJsonObject &result) {
            sending = false;
            if (code == 202) {
                taskId = result.value("taskId").toString();
                showTask(result);
                if (!terminal)
                    checkTask();
            } else {
                terminal = code != 503;
                if (terminal)
                    history.finish(std::exchange(taskOperation, 0), false);
                taskStatus->setText(result.value("message").toString(QStringLiteral("任务提交失败。")));
            }
            refreshActions();
        }, pending, requestKey);
    }

    void checkTask()
    {
        if (taskId.isEmpty())
            return;
        checkingTask = true;
        client.request("/v1/tasks/" + QUrl::toPercentEncoding(taskId), [this](int code, const QJsonObject &result) {
            checkingTask = false;
            if (code == 200)
                showTask(result);
            else {
                terminal = code == 403 || code == 409;
                if (terminal)
                    history.finish(std::exchange(taskOperation, 0), OperationResult::Interrupted);
                taskStatus->setText(result.value("message").toString(QStringLiteral("无法读取任务状态。")));
            }
            refreshActions();
        });
    }

    void showTask(const QJsonObject &result)
    {
        const auto state = result.value("state").toString();
        terminal = state == "succeeded" || state == "failed" || state == "interrupted";
        if (terminal)
            history.finish(std::exchange(taskOperation, 0), state == "succeeded" ? OperationResult::Success :
                state == "interrupted" ? OperationResult::Interrupted : OperationResult::Failed);
        taskStatus->setText(QStringLiteral("任务 %1 · %2 %3")
            .arg(taskId, state, result.value("message").toString()).trimmed());
    }

    void readLogs()
    {
        if (readingLogs)
            return;
        const auto id = selectedService().value("id").toString();
        const auto workspace = projects->currentData().toString();
        const auto scope = workspace + "/" + id;
        if (logSelection != scope) {
            clearLogs();
            logSelection = scope;
        }
        readingLogs = true;
        logOperation = history.start(QStringLiteral("读取远程日志"), projects->currentText() + " / " +
                                     selectedService().value("name").toString());
        const auto generation = ++logGeneration;
        refreshActions();
        client.request(prefix(workspace) + "/logs?serviceId=" + QUrl::toPercentEncoding(id) +
                       "&after=" + QByteArray::number(cursor), [this, generation](int code, const QJsonObject &result) {
            if (generation != logGeneration)
                return;
            readingLogs = false;
            history.finish(std::exchange(logOperation, 0), code == 200);
            refreshActions();
            if (code != 200) {
                logStatus->setText(result.value("message").toString(QStringLiteral("日志暂不可用。")));
                return;
            }
            const auto lines = result.value("lines").toArray();
            for (const auto &item : lines) {
                const auto line = item.toObject();
                cursor = qMax(cursor, line.value("id").toInteger());
                logs->appendPlainText(QStringLiteral("%1 [%2] %3").arg(line.value("time").toString(),
                    line.value("stream").toString(), line.value("text").toString()));
            }
            logStatus->setText(lines.isEmpty() ? QStringLiteral("没有新日志") : QStringLiteral("已读取 %1 行").arg(lines.size()));
        });
    }

    RemoteListener &listener;
    RemoteClient &client;
    bool &configReady;
    OperationHistory &history;
    QComboBox *targets, *projects;
    QTableWidget *table;
    QLabel *listenerStatus, *connection, *taskStatus, *logStatus;
    QPushButton *listen, *retry, *logButton;
    QPlainTextEdit *logs;
    QHash<QString, QPushButton *> actionButtons;
    QJsonArray services, workspaceList;
    QJsonObject pending;
    QString product, target, observedAt, pendingWorkspace, taskId, logSelection;
    QByteArray requestKey;
    qint64 revision = 0, cursor = 0;
    quint64 logGeneration = 0;
    quint64 connectionOperation = 0, taskOperation = 0, logOperation = 0;
    bool readingLogs = false;
    bool busy = false, online = false, terminal = true, checkingTask = false, sending = false;
};
}

QWidget *MainWindow::remotePage()
{
    return new RemotePage(remoteListener, remoteClient, canSave, operationHistory);
}

bool MainWindow::startRemoteListener(QString &error)
{
    if (!canSave) {
        error = QStringLiteral("请先修复并重新加载本机项目配置。");
        return false;
    }
    return remoteListener.start(error);
}
