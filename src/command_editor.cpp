#include "window.h"
#include <QScopeGuard>

#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSet>
#include <QTabWidget>
#include <QTableWidget>
#include <QVBoxLayout>
#include <array>
#include <utility>

using namespace lp;

namespace {

void addValueRow(QTableWidget *table, const QStringList &values, bool protectedValue = false)
{
    const auto row = table->rowCount();
    table->insertRow(row);
    for (int col = 0; col < values.size(); ++col) {
        auto *input = new QLineEdit(values.at(col));
        if (protectedValue && col == 1)
            input->setEchoMode(QLineEdit::Password);
        table->setCellWidget(row, col, input);
    }
}

QString cellValue(const QTableWidget *table, int row, int column)
{
    return qobject_cast<QLineEdit *>(table->cellWidget(row, column))->text();
}

QWidget *valueTable(QTableWidget *table, bool environment)
{
    auto *panel = new QWidget;
    auto *layout = new QVBoxLayout(panel);
    layout->setContentsMargins(0, 0, 0, 0);
    table->setColumnCount(environment ? 2 : 1);
    table->setHorizontalHeaderLabels(environment ? QStringList{QStringLiteral("变量名"), QStringLiteral("变量值")} :
                                                    QStringList{QStringLiteral("按顺序逐项传递的参数")});
    table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    table->verticalHeader()->setVisible(false);
    table->verticalHeader()->setDefaultSectionSize(38);
    table->setSelectionMode(QAbstractItemView::SingleSelection);
    table->setSelectionBehavior(QAbstractItemView::SelectRows);
    table->setMinimumHeight(environment ? 105 : 155);
    layout->addWidget(table);
    auto *controls = new QHBoxLayout;
    auto *add = new QPushButton(environment ? QStringLiteral("添加变量") : QStringLiteral("添加参数"));
    auto *remove = new QPushButton(environment ? QStringLiteral("删除所选变量") : QStringLiteral("删除所选参数"));
    add->setObjectName(environment ? "addEnvironment" : "addArgument");
    remove->setObjectName(environment ? "removeEnvironment" : "removeArgument");
    QObject::connect(add, &QPushButton::clicked, panel, [=] {
        addValueRow(table, environment ? QStringList{QString{}, QString{}} : QStringList{QString{}}, environment);
        const auto row = table->rowCount() - 1;
        table->setCurrentCell(row, 0);
        table->cellWidget(row, 0)->setFocus();
    });
    QObject::connect(remove, &QPushButton::clicked, panel, [=] {
        if (table->currentRow() >= 0)
            table->removeRow(table->currentRow());
    });
    controls->addWidget(add);
    controls->addWidget(remove);
    controls->addStretch();
    layout->addLayout(controls);
    return panel;
}

QWidget *pathPicker(QLineEdit *input, QWidget *parent, bool directory)
{
    auto *box = new QWidget;
    auto *layout = new QHBoxLayout(box);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(input);
    auto *browse = new QPushButton(QStringLiteral("浏览…"));
    layout->addWidget(browse);
    QObject::connect(browse, &QPushButton::clicked, box, [=] {
        const auto current = input->text();
        const auto hint = localPath(current) ? current : QString{};
        const auto selected = directory ?
            QFileDialog::getExistingDirectory(parent, QStringLiteral("选择本机工作目录"), hint) :
            QFileDialog::getOpenFileName(parent, QStringLiteral("选择本机程序"), hint, QStringLiteral("Windows 程序 (*.exe)"));
        if (!selected.isEmpty() && localPath(selected))
            input->setText(QDir::fromNativeSeparators(selected));
    });
    return box;
}

class CommandTab : public QWidget {
public:
    explicit CommandTab(const QString &key)
    {
        auto *layout = new QFormLayout(this);
        program->setObjectName(key + "Program");
        arguments->setObjectName(key + "Arguments");
        environment->setObjectName(key + "Environment");
        program->setPlaceholderText(QStringLiteral("本机 .exe 路径或 PATH 程序名"));
        layout->addRow(QStringLiteral("程序"), pathPicker(program, this, false));
        layout->addRow(QStringLiteral("参数"), valueTable(arguments, false));
        layout->addRow(QStringLiteral("环境变量"), valueTable(environment, true));
    }

    void setCommand(const Command &command)
    {
        program->setText(command.program);
        arguments->setRowCount(0);
        for (const auto &argument : command.arguments)
            addValueRow(arguments, {argument});
        environment->setRowCount(0);
        auto names = command.environment.keys();
        names.sort(Qt::CaseInsensitive);
        for (const auto &name : names)
            addValueRow(environment, {name, command.environment.value(name)}, true);
        const auto sensitive = sensitiveCommandValues(command);
        for (int i = 0; i < arguments->rowCount(); ++i) {
            auto *input = qobject_cast<QLineEdit *>(arguments->cellWidget(i, 0));
            if (maskCommandValues(input->text(), sensitive) != input->text())
                input->setEchoMode(QLineEdit::Password);
        }
    }

    Command command(QString &error) const
    {
        Command result;
        result.program = program->text().trimmed();
        for (int i = 0; i < arguments->rowCount(); ++i)
            result.arguments.append(cellValue(arguments, i, 0));
        QSet<QString> keys;
        for (int i = 0; i < environment->rowCount(); ++i) {
            const auto name = cellValue(environment, i, 0);
            if (keys.contains(name.toUpper())) {
                error = QStringLiteral("环境变量名称重复。");
                return {};
            }
            keys.insert(name.toUpper());
            result.environment.insert(name, cellValue(environment, i, 1));
        }
        if (!validCommandShape(result))
            error = QStringLiteral("请检查程序、参数及环境变量名称。没有程序时请移除参数和变量。");
        return result;
    }

private:
    QLineEdit *program = new QLineEdit;
    QTableWidget *arguments = new QTableWidget;
    QTableWidget *environment = new QTableWidget;
};

struct Operation {
    const char *key;
    QString label;
    Command Service::*field;
};

const std::array<Operation, 4> operations{{
    {"build", QStringLiteral("构建"), &Service::build},
    {"start", QStringLiteral("启动"), &Service::start},
    {"stop", QStringLiteral("停止"), &Service::stop},
    {"restart", QStringLiteral("重启"), &Service::restart}
}};

QString preparedCommand(const Service &entry, const Operation &operation, QProcess &process)
{
    auto command = entry.*operation.field;
    QString problem;
    if (operation.field == &Service::build && entry.canBuild()) {
        MavenInvocation invocation;
        if (!prepareMavenInvocation(entry, MavenBuild::Default, invocation, problem))
            return problem;
        command = invocation.command;
        prepareProcess(process, entry, command, problem);
        if (problem.isEmpty() && !invocation.nativeArguments.isEmpty()) {
            process.setArguments({});
            process.setNativeArguments(invocation.nativeArguments);
        }
    } else if (command.present()) {
        prepareProcess(process, entry, command, problem);
    }
    return problem;
}

} // namespace

void MainWindow::editCommands(const QString &id)
{
    const auto original = service(id);
    if (!canSave || runtime.reloadBusy() || configTransferBusy || original.id.isEmpty() || original.observe ||
        !original.windowsService.isEmpty())
        return;

    QDialog dialog(this);
    dialog.setObjectName("commandEditor");
    dialog.setWindowTitle(QStringLiteral("编辑命令 · %1").arg(original.name));
    dialog.resize(755, 670);
    auto *layout = new QVBoxLayout(&dialog);
    auto *form = new QFormLayout;
    auto *directory = new QLineEdit(original.directory);
    directory->setObjectName("commandDirectory");
    form->addRow(QStringLiteral("本机工作目录"), pathPicker(directory, &dialog, true));
    layout->addLayout(form);

    auto *tabs = new QTabWidget;
    tabs->setObjectName("commandTabs");
    std::array<CommandTab *, operations.size()> editors{};
    for (size_t i = 0; i < operations.size(); ++i) {
        editors[i] = new CommandTab(operations[i].key);
        editors[i]->setCommand(original.*operations[i].field);
        tabs->addTab(editors[i], operations[i].label);
    }
    tabs->setCurrentIndex(1);
    if (original.type == "Docker")
        tabs->setTabEnabled(3, false);
    layout->addWidget(tabs);

    auto *hint = new QLabel(original.type == "Docker" ?
        QStringLiteral("Docker 使用本机引擎，重启沿用停止后启动。") :
        QStringLiteral("重启留空时先停止再启动。独立重启须由原托管进程恢复服务。"));
    hint->setWordWrap(true);
    layout->addWidget(hint);
    if (original.maven.value("enabled").toBool())
        layout->addWidget(new QLabel(QStringLiteral("Java 构建继续使用已有 Maven 选项。JAR 操作可在 Maven 菜单中执行。")));

    auto *preview = new QPlainTextEdit;
    preview->setObjectName("commandPreview");
    preview->setReadOnly(true);
    preview->setMaximumHeight(104);
    preview->setPlaceholderText(QStringLiteral("预览当前命令及其工作目录。变量值和识别到的敏感参数会隐藏。"));
    layout->addWidget(preview);
    auto *status = new QLabel;
    status->setObjectName("commandStatus");
    status->setWordWrap(true);
    layout->addWidget(status);

    auto *buttons = new QDialogButtonBox;
    auto *previewButton = buttons->addButton(QStringLiteral("预览"), QDialogButtonBox::ActionRole);
    previewButton->setObjectName("previewCommand");
    auto *reset = buttons->addButton(QStringLiteral("恢复默认"), QDialogButtonBox::ResetRole);
    reset->setObjectName("resetCommands");
    reset->setToolTip(QStringLiteral("恢复打开时的目录和命令草稿"));
    auto *save = buttons->addButton(QStringLiteral("保存"), QDialogButtonBox::AcceptRole);
    save->setObjectName("saveCommands");
    save->setProperty("role", "primary");
    auto *cancel = buttons->addButton(QStringLiteral("取消"), QDialogButtonBox::RejectRole);
    cancel->setObjectName("cancelCommands");
    layout->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    connect(tabs, &QTabWidget::currentChanged, preview, &QPlainTextEdit::clear);
    connect(reset, &QPushButton::clicked, &dialog, [&] {
        directory->setText(original.directory);
        for (size_t i = 0; i < operations.size(); ++i)
            editors[i]->setCommand(original.*operations[i].field);
        preview->clear();
        status->setText(QStringLiteral("已恢复打开时的命令。"));
    });

    const auto previewCurrent = [&] {
        const auto i = size_t(tabs->currentIndex());
        const auto &operation = operations[i];
        auto entry = original;
        entry.directory = directory->text().trimmed();
        QString problem;
        entry.*operation.field = editors[i]->command(problem);
        QProcess process;
        if (problem.isEmpty())
            problem = preparedCommand(entry, operation, process);
        if (!problem.isEmpty()) {
            preview->clear();
            status->setText(operation.label + QStringLiteral(" · ") + problem);
            return;
        }
        status->clear();
        if (process.program().isEmpty()) {
            preview->setPlainText(QStringList{QStringLiteral("无构建命令。"), QStringLiteral("无启动命令。"),
                QStringLiteral("停止托管进程。"), QStringLiteral("依次停止、启动托管进程。")}.at(qsizetype(i)));
            return;
        }
        const auto &command = entry.*operation.field;
        auto secrets = sensitiveCommandValues({command.program, process.arguments(), command.environment});
        QStringList args{quoteWindowsArgument(process.program())};
        for (const auto &arg : process.arguments())
            args.append(quoteWindowsArgument(maskCommandValues(arg, secrets)));
        if (!process.nativeArguments().isEmpty())
            args.append(QStringLiteral("［Maven Wrapper 参数已隐藏］"));
        auto names = command.environment.keys();
        names.sort(Qt::CaseInsensitive);
        for (auto &name : names)
            name += QStringLiteral("=••••");
        preview->setPlainText(QStringLiteral("%1\n目录  %2%3").arg(args.join(u' '),
            QDir::toNativeSeparators(process.workingDirectory()),
            names.isEmpty() ? QString{} : QStringLiteral("\n环境  ") + names.join(QStringLiteral("  "))));
    };
    connect(previewButton, &QPushButton::clicked, &dialog, previewCurrent);

    QString backup;
    connect(buttons, &QDialogButtonBox::accepted, &dialog, [&] {
        const auto operation = operationHistory.start(QStringLiteral("保存服务命令"), original.project + " / " + original.name);
        bool saved = false;
        const auto finish = qScopeGuard([&] { operationHistory.finish(operation, saved); });
        if (!canSave || configTransferBusy || runtime.reloadBusy()) {
            status->setText(QStringLiteral("有服务操作或配置写入正在执行，请稍后重试。"));
            return;
        }
        auto entry = original;
        entry.directory = directory->text().trimmed();
        for (size_t i = 0; i < operations.size(); ++i) {
            const auto &operation = operations[i];
            QString problem;
            entry.*operation.field = editors[i]->command(problem);
            if (!problem.isEmpty()) {
                status->setText(operation.label + QStringLiteral(" · ") + problem);
                tabs->setCurrentIndex(int(i));
                return;
            }
        }
        auto problem = validate(entry);
        for (size_t i = 0; i < operations.size() && problem.isEmpty(); ++i) {
            const auto &operation = operations[i];
            if (entry.*operation.field != original.*operation.field || entry.directory != original.directory) {
                QProcess process;
                problem = preparedCommand(entry, operation, process);
                if (!problem.isEmpty()) {
                    problem.prepend(operation.label + QStringLiteral(" · "));
                    tabs->setCurrentIndex(int(i));
                }
            }
        }
        auto candidate = store.services;
        const auto previous = std::find(candidate.begin(), candidate.end(), original);
        if (previous == candidate.end())
            problem = QStringLiteral("服务已改变。请重新打开编辑命令。");
        if (problem.isEmpty()) {
            *previous = entry;
            problem = runtime.reloadConflict(candidate, true);
        }
        if (problem.isEmpty() && store.saveCommands(original, entry, backup, problem)) {
            runtime.setServices(store.activeServices());
            saved = true;
            dialog.accept();
        } else {
            status->setText(problem);
        }
    });

    if (dialog.exec() == QDialog::Accepted && !backup.isEmpty()) {
        rebuild();
        runtime.sample();
        say(QStringLiteral("命令已保存并重新加载，下次操作生效。自动备份：%1").arg(QDir::toNativeSeparators(backup)));
    }
}
