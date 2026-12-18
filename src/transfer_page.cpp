#include "window.h"

#include <QDateTime>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QLabel>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QProgressDialog>
#include <QPushButton>
#include <QStackedWidget>
#include <QStandardPaths>
#include <QTableWidget>
#include <QVBoxLayout>
#include <QtConcurrent>
#include <atomic>
#include <memory>

using namespace lp;

namespace {
const auto backupNotice = QStringLiteral("备份可能含敏感命令和环境变量。请仅留在本机并妥善保管，切勿提交到 Git。");

struct TransferPlan {
    Store candidate;
    QString preview, error;
    bool ok = false;
};

struct TransferResult {
    QString backup, error;
    bool ok = false;
};
}

void MainWindow::selectConfigTransfer(bool restore)
{
    if (configTransferBusy || configTransferWriting || !canSave)
        return;
    const auto path = QFileDialog::getOpenFileName(this, restore ? QStringLiteral("选择配置备份") : QStringLiteral("选择导入配置"),
        restore && QDir(store.backupDirectory()).exists() ? store.backupDirectory() : QString{},
        QStringLiteral("JSON 配置 (*.json)"));
    if (!path.isEmpty())
        reviewConfigTransfer(path, restore);
}

void MainWindow::exportConfigBackup()
{
    if (configTransferBusy || configTransferWriting || !canSave)
        return;
    QMessageBox notice(QMessageBox::Information, QStringLiteral("备份配置"), backupNotice,
        QMessageBox::Save | QMessageBox::Cancel, this);
    notice.button(QMessageBox::Save)->setText(QStringLiteral("选择保存位置"));
    notice.button(QMessageBox::Cancel)->setText(QStringLiteral("取消"));
    notice.setDefaultButton(QMessageBox::Cancel);
    if (notice.exec() != QMessageBox::Save)
        return;
    const auto defaultPath = QDir(QStandardPaths::writableLocation(QStandardPaths::DocumentsLocation))
        .filePath(QStringLiteral("pm-config-backup-%1.json").arg(QDateTime::currentDateTime().toString("yyyyMMdd-HHmmss")));
    auto path = QFileDialog::getSaveFileName(this, QStringLiteral("保存配置备份"), defaultPath, QStringLiteral("JSON 备份 (*.json)"));
    if (path.isEmpty())
        return;
    if (QFileInfo(path).suffix().isEmpty())
        path += ".json";
    const auto operation = operationHistory.start(QStringLiteral("备份配置"), QStringLiteral("项目配置"));
    configTransferBusy = true;
    updateConfigActions();
    say(QStringLiteral("正在备份配置…"));
    auto *watcher = new QFutureWatcher<TransferResult>(this);
    connect(watcher, &QFutureWatcher<TransferResult>::finished, this, [this, watcher, operation] {
        const auto result = watcher->result();
        watcher->deleteLater();
        configTransferBusy = false;
        updateConfigActions();
        operationHistory.finish(operation, result.ok);
        if (result.ok)
            say(QStringLiteral("配置备份已保存 · %1").arg(QDir::toNativeSeparators(result.backup)));
        else
            error(result.error);
    });
    watcher->setFuture(QtConcurrent::run([snapshot = store, path] {
        TransferResult result{path, {}, false};
        result.ok = snapshot.writeBackup(path, result.error);
        return result;
    }));
}

void MainWindow::reviewConfigTransfer(const QString &path, bool restore)
{
    if (configTransferBusy || configTransferWriting || !canSave)
        return;
    const auto title = restore ? QStringLiteral("恢复备份") : QStringLiteral("导入配置");
    const auto operation = operationHistory.start(title, QStringLiteral("项目配置"));
    configTransferBusy = true;
    updateConfigActions();
    const auto cancelled = std::make_shared<std::atomic_bool>(false);
    auto *progress = new QProgressDialog(QStringLiteral("正在校验完整配置…"), QStringLiteral("取消"), 0, 0, this);
    progress->setWindowTitle(title);
    progress->setWindowModality(Qt::NonModal);
    connect(progress, &QProgressDialog::canceled, this, [cancelled] { cancelled->store(true); });
    progress->show();
    const auto previous = store;
    auto *watcher = new QFutureWatcher<TransferPlan>(this);
    connect(watcher, &QFutureWatcher<TransferPlan>::finished, this, [=, this] {
        const auto plan = watcher->result();
        watcher->deleteLater();
        progress->hide();
        progress->deleteLater();
        if (!plan.ok || cancelled->load()) {
            configTransferBusy = false;
            updateConfigActions();
            operationHistory.finish(operation, cancelled->load() ? OperationResult::Cancelled : OperationResult::Failed);
            if (!cancelled->load())
                error(plan.error);
            return;
        }

        const auto conflict = [this](const Store &candidate) {
            if (const auto blocked = runtime.reloadConflict(candidate.activeServices(), true); !blocked.isEmpty())
                return blocked;
            if ((store.nginxExecutable() != candidate.nginxExecutable() || store.nginxConfig() != candidate.nginxConfig()) &&
                !store.nginxExecutable().isEmpty() && nginxPid({store.nginxExecutable(), store.nginxConfig()}))
                return QStringLiteral("当前 Nginx 正在运行，需保留当前绑定才能应用配置。");
            return QString{};
        };
        auto *dialog = new QDialog(this);
        dialog->setObjectName("configTransferPreview");
        dialog->setAttribute(Qt::WA_DeleteOnClose);
        dialog->setWindowTitle(title + QStringLiteral("预览"));
        dialog->resize(760, 520);
        auto *layout = new QVBoxLayout(dialog);
        auto *notice = new QLabel(QStringLiteral("确认写入前会自动备份当前配置。") + backupNotice);
        notice->setWordWrap(true);
        layout->addWidget(notice);
        auto *summary = new QPlainTextEdit;
        summary->setObjectName("configTransferSummary");
        summary->setReadOnly(true);
        summary->setPlainText(plan.preview);
        layout->addWidget(summary, 1);
        auto *warning = new QLabel;
        warning->setObjectName("configTransferWarning");
        warning->setTextFormat(Qt::PlainText);
        warning->setWordWrap(true);
        warning->setStyleSheet("color: #ffb776;");
        layout->addWidget(warning);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Cancel);
        auto *confirm = buttons->addButton(restore ? QStringLiteral("确认恢复") : QStringLiteral("确认导入"),
                                          QDialogButtonBox::AcceptRole);
        confirm->setObjectName("confirmConfigTransfer");
        buttons->button(QDialogButtonBox::Cancel)->setText(QStringLiteral("取消"));
        buttons->button(QDialogButtonBox::Cancel)->setDefault(true);
        layout->addWidget(buttons);
        warning->setText(conflict(plan.candidate));
        confirm->setEnabled(warning->text().isEmpty());
        connect(buttons, &QDialogButtonBox::rejected, dialog, &QDialog::reject);
        connect(dialog, &QDialog::finished, this, [this, operation](int result) {
            configTransferBusy = false;
            updateConfigActions();
            if (result != QDialog::Accepted)
                operationHistory.finish(operation, OperationResult::Cancelled);
        });
        connect(confirm, &QPushButton::clicked, dialog, [=, this] {
            const auto check = [&]() -> QString {
                if (!canSave || !store.sameCatalog(previous))
                    return QStringLiteral("本机项目配置在预览后发生了变更，请关闭预览并重试。");
                if (runtime.reloadBusy() || dockerDesktopOperation || nginxOperation || gitBusy)
                    return QStringLiteral("请等待当前构建、启停或配置操作完成后重试。");
                return conflict(plan.candidate);
            };
            auto problem = check();
            if (problem.isEmpty()) {
                if (!allowDiscard())
                    return;
                problem = check();
            }
            if (!problem.isEmpty()) {
                warning->setText(problem);
                return;
            }
            configTransferWriting = true;
            canSave = false;
            configEditor->setReadOnly(true);
            runtime.suspendControls(true);
            updateStatus();
            dialog->accept();
            say(QStringLiteral("正在备份并写入配置…"));
            auto *commit = new QFutureWatcher<TransferResult>(this);
            connect(commit, &QFutureWatcher<TransferResult>::finished, this, [this, commit, operation, candidate = plan.candidate] {
                const auto result = commit->result();
                commit->deleteLater();
                configTransferWriting = false;
                runtime.suspendControls(false);
                canSave = !QFileInfo::exists(QDir(store.configDirectory()).filePath("pending.json"));
                configEditor->setReadOnly(false);
                if (result.ok) {
                    applyTransferredCatalog(candidate);
                    operationHistory.finish(operation, true);
                    if (result.backup.isEmpty())
                        say(QStringLiteral("当前配置与导入内容一致。"));
                    else
                        say(QStringLiteral("配置已更新 · 已在“恢复备份”入口保留变更前的备份。"));
                } else {
                    operationHistory.finish(operation, false);
                    updateConfigActions();
                    updateStatus();
                    error(result.error);
                }
            });
            commit->setFuture(QtConcurrent::run([previous, candidate = plan.candidate, restore] {
                TransferResult result;
                result.ok = previous.commitTransfer(candidate, restore, result.backup, result.error);
                return result;
            }));
        });
        dialog->show();
    });
    watcher->setFuture(QtConcurrent::run([previous, path, restore, cancelled] {
        TransferPlan plan{Store(previous.directory()), {}, {}, false};
        plan.ok = previous.planTransfer(path, restore, plan.candidate, plan.preview, plan.error,
                                      [cancelled] { return cancelled->load(); });
        return plan;
    }));
}

void MainWindow::applyTransferredCatalog(Store candidate)
{
    const bool nginxChanged = store.nginxExecutable() != candidate.nginxExecutable() ||
        store.nginxConfig() != candidate.nginxConfig();
    const auto previousServices = services();
    const auto previousProject = activeProject;
    store = std::move(candidate);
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
    if (nginxChanged)
        applyNginxConfiguration({}, 0, false);
    configReady = false;
    rebuild();
}
