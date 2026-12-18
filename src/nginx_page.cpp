#include "window.h"
#include "nginx.h"

#include <QComboBox>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QFutureWatcher>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QStackedWidget>
#include <QTableWidget>
#include <QTimer>
#include <QtConcurrentRun>
#include <functional>
#include <memory>
#include <tuple>
#include <utility>

namespace {
struct Inspection {
    lp::NginxProfile profile;
    QList<lp::NginxRoute> routes;
    quint32 pid = 0;
    QString message;
    QString error;
    bool loaded = false;
};

struct MappingInput {
    lp::NginxMapping mapping;
    QString adapter;
};

std::optional<MappingInput> input(QWidget *parent, const std::optional<lp::NginxMapping> &previous, bool firewall)
{
    QDialog dialog(parent);
    dialog.setWindowTitle(firewall ? QStringLiteral("Windows 入站端口") : QStringLiteral("局域网端口映射"));
    auto *form = new QFormLayout(&dialog);
    auto *addresses = new QComboBox;
    for (const auto &[ip, adapter] : lp::lanInterfaces()) {
        addresses->addItem(ip + " · " + adapter, ip);
        addresses->setItemData(addresses->count() - 1, adapter, Qt::UserRole + 1);
    }
    if (previous) {
        const auto index = addresses->findData(previous->address);
        if (index >= 0)
            addresses->setCurrentIndex(index);
        else if (firewall) {
            addresses->addItem(previous->address, previous->address);
            addresses->setCurrentIndex(addresses->count() - 1);
        }
    }
    if (!addresses->count()) {
        QMessageBox::information(parent, "Nginx", QStringLiteral("没有可用的物理网卡 IPv4 地址。"));
        return {};
    }
    form->addRow(QStringLiteral("局域网地址"), addresses);
    auto *external = new QSpinBox;
    external->setRange(1, 65535);
    external->setValue(previous ? previous->external : 8080);
    form->addRow(QStringLiteral("对外 TCP 端口"), external);
    auto *internal = new QSpinBox;
    internal->setRange(1, 65535);
    internal->setValue(previous && previous->internal ? previous->internal : 8888);
    if (!firewall)
        form->addRow(QStringLiteral("对内端口（127.0.0.1）"), internal);
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    QObject::connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    QObject::connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    form->addRow(buttons);
    if (dialog.exec() != QDialog::Accepted)
        return {};
    return MappingInput{{addresses->currentData().toString(), external->value(), internal->value()},
                        addresses->currentData(Qt::UserRole + 1).toString()};
}
}

QWidget *MainWindow::nginxPage()
{
    auto *page = new QWidget;
    page->setObjectName("nginxPage");
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(16, 14, 16, 12);
    const QString backupDirectory = QDir(store.directory()).filePath("nginx-backups");
    auto *exe = new QLineEdit(store.nginxExecutable());
    auto *config = new QLineEdit(store.nginxConfig());
    exe->setObjectName("nginxExecutable");
    config->setObjectName("nginxConfig");
    auto *form = new QFormLayout;
    layout->addLayout(form);
    const auto fileRow = [&](const QString &name, QLineEdit *field, const QString &filter) {
        auto *row = new QHBoxLayout;
        row->addWidget(field, 1);
        auto *browse = new QPushButton(QStringLiteral("选择"));
        row->addWidget(browse);
        connect(browse, &QPushButton::clicked, page, [page, field, filter] {
            const auto chosen = QFileDialog::getOpenFileName(page, QStringLiteral("选择本机 Nginx 文件"), field->text(), filter);
            if (!chosen.isEmpty())
                field->setText(chosen);
        });
        form->addRow(name, row);
    };
    fileRow("nginx.exe", exe, "Nginx (nginx.exe)");
    fileRow(QStringLiteral("主配置"), config, QStringLiteral("Nginx 配置 (*.conf);;所有文件 (*)"));
    auto *commands = new QHBoxLayout;
    layout->addLayout(commands);
    auto *status = new QLabel;
    status->setObjectName("nginxStatus");
    status->setTextFormat(Qt::PlainText);
    status->setWordWrap(true);
    layout->addWidget(status);
    auto *view = new QTableWidget(0, 6);
    view->setObjectName("nginxRoutes");
    view->setHorizontalHeaderLabels({QStringLiteral("监听地址"), QStringLiteral("对外端口"), QStringLiteral("路由"),
                                     QStringLiteral("本机目标或目录"), QStringLiteral("配置来源"), QStringLiteral("类型")});
    view->setSelectionBehavior(QAbstractItemView::SelectRows);
    view->setSelectionMode(QAbstractItemView::SingleSelection);
    view->setEditTriggers(QAbstractItemView::NoEditTriggers);
    view->verticalHeader()->hide();
    view->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    view->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
    view->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Stretch);
    layout->addWidget(view, 1);
    auto *operations = new QHBoxLayout;
    layout->addLayout(operations);
    auto *hint = new QLabel(QStringLiteral("防火墙规则仅对专用网络的本地子网生效。启停防火墙由 Windows 管理。"));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    const auto reflected = std::make_shared<Inspection>();
    const auto revision = std::make_shared<quint64>(0);
    const auto initialized = std::make_shared<bool>(false);
    auto *watch = new QFutureWatcher<Inspection>(page);
    auto *pidWatch = new QFutureWatcher<std::pair<quint64, quint32>>(page);
    const auto renderStatus = [=] {
        QString summary = reflected->pid ? QStringLiteral("运行中 · 主进程 %1").arg(reflected->pid) : QStringLiteral("已停止");
        if (!reflected->error.isEmpty())
            summary = reflected->error;
        else if (!reflected->message.isEmpty())
            summary += " · " + reflected->message;
        status->setStyleSheet(reflected->error.isEmpty() ? (reflected->pid ? "color: #43d6a4;" : "") : "color: #ff777f;");
        status->setText(summary);
    };
    const auto renderRoutes = [=] {
        view->setRowCount(int(reflected->routes.size()));
        for (int row = 0; row < reflected->routes.size(); ++row) {
            const auto &r = reflected->routes[row];
            const QStringList columns{r.address, r.port ? QString::number(r.port) : QString{}, r.location, r.target,
                QFileInfo(r.source).fileName(), r.mapping ? QStringLiteral("端口映射") : QStringLiteral("已有配置")};
            for (int column = 0; column < columns.size(); ++column) {
                auto *cell = new QTableWidgetItem(columns[column]);
                cell->setToolTip(column == 4 ? QDir::toNativeSeparators(r.source) : columns[column]);
                view->setItem(row, column, cell);
            }
        }
    };
    applyNginxConfiguration = [=, this](const QList<lp::NginxRoute> &routes, quint32 pid, bool inspected) {
        ++*revision;
        *initialized = true;
        const lp::NginxProfile profile{store.nginxExecutable(), store.nginxConfig()};
        *reflected = {profile, routes, pid, {}, {}, inspected && !profile.executable.isEmpty()};
        exe->setText(profile.executable);
        config->setText(profile.config);
        renderRoutes();
        renderStatus();
        if (!reflected->loaded)
            status->setText(QStringLiteral("检测已运行的 Nginx，或选择本机配置后读取规则。"));
    };
    using Operation = std::function<QString(const lp::NginxProfile &)>;
    const auto timing = std::make_shared<quint64>(0);
    const auto launch = [=, this](Operation operation = {}, const QString &message = {}, bool discover = false,
                                  const QString &action = {}) {
        if (nginxOperation || configTransferWriting)
            return;
        nginxOperation = true;
        *timing = action.isEmpty() ? 0 : operationHistory.start(action, QStringLiteral("本机 Nginx"));
        ++*revision;
        const lp::NginxProfile profile{QDir::fromNativeSeparators(exe->text().trimmed()), QDir::fromNativeSeparators(config->text().trimmed())};
        page->setEnabled(false);
        status->setStyleSheet("color: #6da8ff;");
        status->setText(QStringLiteral("正在处理 Nginx…"));
        watch->setFuture(QtConcurrent::run([=] {
            Inspection result;
            result.profile = discover ? lp::discoverNginx().value_or(profile) : profile;
            if (result.profile.executable.isEmpty() || result.profile.config.isEmpty()) {
                result.error = QStringLiteral("请选择 nginx.exe 和主配置，或检测正在运行的 Nginx。");
                return result;
            }
            if (operation)
                result.error = operation(result.profile);
            const auto problem = lp::inspectNginx(result.profile, result.routes);
            result.loaded = problem.isEmpty();
            if (!result.loaded && result.error.isEmpty())
                result.error = problem;
            if (result.loaded)
                result.pid = lp::nginxPid(result.profile);
            result.message = message;
            return result;
        }));
    };
    connect(watch, &QFutureWatcher<Inspection>::finished, page, [=, this] {
        *reflected = watch->result();
        nginxOperation = false;
        page->setEnabled(true);
        if (reflected->loaded) {
            exe->setText(reflected->profile.executable);
            config->setText(reflected->profile.config);
            const auto projectCount = store.projects.size();
            QString problem;
            if (!canSave || !store.saveNginx(exe->text(), config->text(), problem)) {
                if (reflected->error.isEmpty())
                    reflected->error = problem.isEmpty() ? QStringLiteral("项目配置暂时不可写。") : problem;
            } else if (projectCount != store.projects.size()) {
                rebuild();
            }
        }
        renderStatus();
        renderRoutes();
        if (*timing)
            operationHistory.finish(std::exchange(*timing, 0), reflected->error.isEmpty());
    });
    const auto addButton = [this, page](QHBoxLayout *row, const QString &name, const std::function<void()> &action) {
        auto *button = new QPushButton(name);
        row->addWidget(button);
        connect(button, &QPushButton::clicked, page, action);
        return button;
    };
    addButton(commands, QStringLiteral("检测运行实例"), [=] { launch({}, {}, true, QStringLiteral("检测 Nginx")); });
    addButton(commands, QStringLiteral("读取现有规则"), [=] { launch({}, {}, false, QStringLiteral("读取 Nginx 规则")); });
    for (const auto &[name, action, success] : QList<std::tuple<QString, lp::NginxAction, QString>>{
             {QStringLiteral("检查配置"), lp::NginxAction::Check, QStringLiteral("nginx -t 通过")},
             {QStringLiteral("启动"), lp::NginxAction::Start, QStringLiteral("已启动")},
             {QStringLiteral("停止"), lp::NginxAction::Stop, QStringLiteral("已停止")},
             {QStringLiteral("重载"), lp::NginxAction::Reload, QStringLiteral("重载完成，已检测到新 Worker")},
             {QStringLiteral("重启"), lp::NginxAction::Restart, QStringLiteral("已重启")}}) {
        addButton(commands, name, [=] {
            const auto confirmation = action == lp::NginxAction::Stop ? QStringLiteral("停止所选 Nginx 实例？该实例的站点将停止服务。") :
                action == lp::NginxAction::Restart ? QStringLiteral("重启所选 Nginx 实例？该实例的站点会短暂中断。") : QString{};
            if (!confirmation.isEmpty() && QMessageBox::question(page, "Nginx", confirmation) != QMessageBox::Yes)
                return;
            launch([action](const auto &profile) { return lp::runNginx(profile, action); }, success, false,
                   name + QStringLiteral(" Nginx"));
        });
    }
    commands->addStretch();
    const auto selectedRoute = [=]() -> std::optional<lp::NginxRoute> {
        const auto row = view->currentRow();
        return row >= 0 && row < reflected->routes.size() ? std::optional{reflected->routes.at(row)} : std::nullopt;
    };
    const auto currentProfile = [=] {
        return reflected->loaded && reflected->profile.executable == exe->text().trimmed() && reflected->profile.config == config->text().trimmed();
    };
    const auto modify = [=](bool edit, bool remove) {
        if (!currentProfile()) {
            QMessageBox::information(page, "Nginx", QStringLiteral("请先读取当前所选配置的现有规则。"));
            return;
        }
        const auto route = selectedRoute();
        const auto before = route && edit ? route->mapping : std::nullopt;
        if (edit && !before) {
            QMessageBox::information(page, "Nginx", QStringLiteral("请选择由 pmc 新增的端口映射。"));
            return;
        }
        std::optional<lp::NginxMapping> after;
        if (remove) {
            if (QMessageBox::question(page, "Nginx", QStringLiteral("移除这一条 Nginx 映射？")) != QMessageBox::Yes)
                return;
        } else {
            const auto choice = input(page, before, false);
            if (!choice)
                return;
            after = choice->mapping;
        }
        launch([=](const auto &p) { return lp::saveNginxMapping(p, backupDirectory, before, after); },
               reflected->pid ? QStringLiteral("已保存并重载") : QStringLiteral("已保存，配置检查通过"), false,
               remove ? QStringLiteral("移除 Nginx 映射") : QStringLiteral("保存 Nginx 映射"));
    };
    addButton(operations, QStringLiteral("新增映射"), [=] { modify(false, false); });
    addButton(operations, QStringLiteral("编辑映射"), [=] { modify(true, false); });
    addButton(operations, QStringLiteral("移除映射"), [=] { modify(true, true); });
    addButton(operations, QStringLiteral("查看来源"), [=] {
        const auto route = selectedRoute();
        if (!route)
            return;
        QByteArray content;
        QString error;
        if (!lp::readBytes(route->source, content, error, 4 * 1024 * 1024)) {
            QMessageBox::warning(page, "Nginx", error);
            return;
        }
        QDialog dialog(page);
        dialog.setWindowTitle(QDir::toNativeSeparators(route->source));
        dialog.resize(850, 560);
        auto *layout = new QVBoxLayout(&dialog);
        auto *editor = new QPlainTextEdit(QString::fromUtf8(content));
        editor->setReadOnly(true);
        layout->addWidget(editor);
        dialog.exec();
    });
    operations->addStretch();
    for (const auto allow : {true, false}) {
        addButton(operations, allow ? QStringLiteral("添加入站规则") : QStringLiteral("移除入站规则"), [=] {
            if (!currentProfile())
                return;
            const auto route = selectedRoute();
            const auto previous = route ? std::optional{lp::NginxMapping{route->address, route->port, 0}} : std::nullopt;
            const auto choice = input(page, previous, true);
            if (choice)
                launch([=](const auto &p) {
                    return lp::updateNginxFirewall(p, choice->mapping.address, choice->adapter, choice->mapping.external, allow);
                }, allow ? QStringLiteral("入站规则已配置") : QStringLiteral("已移除 pmc 入站规则"), false,
                   allow ? QStringLiteral("添加 Nginx 入站规则") : QStringLiteral("移除 Nginx 入站规则"));
        });
    }
    status->setText(QStringLiteral("检测已运行的 Nginx，或选择本机配置后读取规则。"));
    connect(pages, &QStackedWidget::currentChanged, page, [=](int row) {
        if (row == Nginx && !*initialized) {
            *initialized = true;
            launch({}, {}, exe->text().isEmpty());
        }
    });
    auto *monitor = new QTimer(page);
    monitor->setInterval(2500);
    connect(monitor, &QTimer::timeout, page, [=] {
        if (!page->isVisible() || watch->isRunning() || pidWatch->isRunning() || !currentProfile())
            return;
        const auto profile = reflected->profile;
        pidWatch->setFuture(QtConcurrent::run([profile, generation = *revision] {
            return std::pair{generation, lp::nginxPid(profile)};
        }));
    });
    connect(pidWatch, &QFutureWatcher<std::pair<quint64, quint32>>::finished, page, [=] {
        const auto [generation, pid] = pidWatch->result();
        if (generation == *revision && !watch->isRunning() && currentProfile() && reflected->pid != pid) {
            reflected->pid = pid;
            reflected->message.clear();
            renderStatus();
        }
    });
    monitor->start();
    return page;
}
