#include "window.h"
#include "ui.h"

#include <QComboBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDir>
#include <QFileInfo>
#include <QFutureWatcher>
#include <QHBoxLayout>
#include <QLineEdit>
#include <QTemporaryDir>
#include <QUrl>
#include <QVBoxLayout>
#include <QtConcurrentRun>
#include <memory>
#include <utility>

using namespace lp;
using namespace ui;

namespace {
class LogHistoryDialog final : public QDialog {
public:
    LogHistoryDialog(QWidget *parent, OperationHistory &operations, QString root, QList<Service> services,
                     const QStringList &projects, const QString &service, const QString &initialKeyword, const QString &archiveError)
        : QDialog(parent), operations(operations), root(std::move(root)), services(std::move(services))
    {
        setObjectName("logHistoryDialog");
        setWindowTitle(QStringLiteral("历史日志"));
        resize(940, 600);
        auto *layout = new QVBoxLayout(this);
        auto *controls = new QHBoxLayout;
        scope = new QComboBox;
        scope->setObjectName("historyScope");
        scope->addItem(QStringLiteral("全部项目"), QVariantList{QString{}, QString{}});
        for (const auto &project : projects)
            scope->addItem(QStringLiteral("项目 · %1").arg(project), QVariantList{project, QString{}});
        for (const auto &entry : std::as_const(this->services))
            scope->addItem(QStringLiteral("%1 / %2").arg(entry.project, entry.name), QVariantList{entry.project, entry.id});
        for (int i = 1; !service.isEmpty() && i < scope->count(); ++i) {
            if (scope->itemData(i).toList().value(1).toString() == service) {
                scope->setCurrentIndex(i);
                break;
            }
        }
        keyword = new QLineEdit(initialKeyword);
        keyword->setObjectName("historyKeyword");
        keyword->setPlaceholderText(QStringLiteral("搜索历史日志关键词"));
        find = button(QStringLiteral("搜索"), "primary");
        find->setObjectName("searchHistory");
        controls->addWidget(scope);
        controls->addWidget(keyword, 1);
        controls->addWidget(find);
        layout->addLayout(controls);
        rows = table({QStringLiteral("目标"), QStringLiteral("所在行"), QStringLiteral("内容"), QStringLiteral("文件")});
        rows->setObjectName("historyMatches");
        rows->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Stretch);
        rows->horizontalHeader()->setStretchLastSection(false);
        layout->addWidget(rows, 1);

        auto *pagination = new QHBoxLayout;
        summary = label({}, "muted");
        summary->setObjectName("historySummary");
        pagination->addWidget(summary, 1);
        previous = button(QStringLiteral("上一页"));
        next = button(QStringLiteral("下一页"));
        openMatch = button(QStringLiteral("打开命中来源"));
        openMatch->setObjectName("openHistoryMatch");
        pagination->addWidget(previous);
        pagination->addWidget(next);
        pagination->addWidget(openMatch);
        layout->addLayout(pagination);
        auto *fileControls = new QHBoxLayout;
        files = new QComboBox;
        files->setObjectName("historyFiles");
        files->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
        openFile = button(QStringLiteral("打开完整文件"));
        openFile->setObjectName("openHistoryFile");
        fileControls->addWidget(files, 1);
        fileControls->addWidget(openFile);
        layout->addLayout(fileControls);
        if (!archiveError.isEmpty())
            layout->addWidget(label(archiveError, "muted"));

        connect(find, &QPushButton::clicked, this, [this] { search(0, true); });
        connect(keyword, &QLineEdit::returnPressed, find, &QPushButton::click);
        connect(keyword, &QLineEdit::textChanged, this, [this] { updateButtons(); });
        connect(scope, &QComboBox::currentIndexChanged, this, [this] { updateButtons(); });
        connect(previous, &QPushButton::clicked, this, [this] { search(offset - logPageSize, true); });
        connect(next, &QPushButton::clicked, this, [this] { search(offset + logPageSize, true); });
        connect(rows, &QTableWidget::currentCellChanged, this, [this] { updateButtons(); });
        connect(files, &QComboBox::currentIndexChanged, this, [this] { updateButtons(); });
        connect(openMatch, &QPushButton::clicked, this, [this] { openResult(); });
        connect(rows, &QTableWidget::cellDoubleClicked, this, [this] { openResult(); });
        connect(openFile, &QPushButton::clicked, this, [this] { openSource(files->currentIndex()); });
        connect(this, &QDialog::finished, this, [this] {
            if (cancelled)
                cancelled->store(true);
            this->operations.finish(std::exchange(searchOperation, 0), OperationResult::Cancelled);
            this->operations.finish(std::exchange(openOperation, 0), OperationResult::Cancelled);
        });
        search(0, !initialKeyword.trimmed().isEmpty());
    }

private:
    void updateButtons()
    {
        find->setEnabled(!searching);
        scope->setEnabled(!searching);
        keyword->setEnabled(!searching);
        previous->setEnabled(!searching && offset > 0 && queryMatchesInput());
        next->setEnabled(!searching && offset + logPageSize < results.total && queryMatchesInput());
        openFile->setEnabled(!searching && !opening && files->currentIndex() >= 0);
        openMatch->setEnabled(!searching && !opening && rows->currentRow() >= 0);
    }

    bool queryMatchesInput() const
    {
        return keyword->text().trimmed() == lastKeyword && scope->currentIndex() == lastScope;
    }

    void search(qsizetype start, bool manual)
    {
        if (searching)
            return;
        lastKeyword = keyword->text().trimmed();
        lastScope = scope->currentIndex();
        const auto ids = scope->currentData().toList();
        const HistoryQuery query{lastKeyword, ids.value(0).toString(), ids.value(1).toString(), qMax<qsizetype>(0, start)};
        if (manual && query.keyword.isEmpty()) {
            summary->setText(QStringLiteral("请输入要搜索的关键词。"));
            return;
        }
        searching = true;
        offset = query.offset;
        updateButtons();
        summary->setText(manual ? QStringLiteral("正在搜索本机日志文件…") : QStringLiteral("正在读取本机日志列表…"));
        if (manual)
            searchOperation = operations.start(QStringLiteral("搜索历史日志"), scope->currentText(), query.project, query.service);
        cancelled = std::make_shared<std::atomic_bool>(false);
        auto *watch = new QFutureWatcher<HistoryResults>(this);
        connect(watch, &QFutureWatcher<HistoryResults>::finished, this, [this, watch, manual] {
            results = watch->result();
            watch->deleteLater();
            searching = false;
            operations.finish(std::exchange(searchOperation, 0), results.unreadable == 0);
            files->clear();
            for (const auto &source : results.files) {
                const auto label = QStringLiteral("%1 · %2").arg(source.name, QFileInfo(source.path).fileName());
                files->addItem(label);
                files->setItemData(files->count() - 1, QDir::toNativeSeparators(source.path), Qt::ToolTipRole);
            }
            rows->setRowCount(0);
            rows->setRowCount(int(results.matches.size()));
            for (qsizetype i = 0; i < results.matches.size(); ++i) {
                const auto &match = results.matches.at(i);
                const auto &file = results.files.at(match.source);
                cell(rows, int(i), 0, match.target);
                cell(rows, int(i), 1, QString::number(match.line));
                cell(rows, int(i), 2, match.text);
                cell(rows, int(i), 3, QFileInfo(file.path).fileName());
            }
            auto text = manual ? QStringLiteral("%1 条匹配").arg(results.total) :
                QStringLiteral("%1 个日志文件").arg(results.files.size());
            if (manual && results.total > 0)
                text += QStringLiteral(" · 显示 %1–%2").arg(offset + 1).arg(offset + results.matches.size());
            if (results.unreadable)
                text += QStringLiteral(" · %1 个文件无法读取").arg(results.unreadable);
            summary->setText(text);
            updateButtons();
        });
        watch->setFuture(QtConcurrent::run([root = root, services = services, query, stop = cancelled] {
            return searchLogHistory(root, services, query, stop.get());
        }));
    }

    void openResult()
    {
        const auto row = rows->currentRow();
        if (row >= 0 && row < results.matches.size())
            openSource(results.matches.at(row).source);
    }

    void openSource(qsizetype index)
    {
        if (opening || index < 0 || index >= results.files.size())
            return;
        opening = true;
        updateButtons();
        const auto source = results.files.at(index);
        openOperation = operations.start(QStringLiteral("打开日志文件"), source.name, source.project, source.service);
        auto *watch = new QFutureWatcher<QString>(this);
        connect(watch, &QFutureWatcher<QString>::finished, this, [this, watch] {
            const auto path = watch->result();
            watch->deleteLater();
            opening = false;
            const bool opened = !path.isEmpty() && localPathWithoutLinks(path) && QDesktopServices::openUrl(QUrl::fromLocalFile(path));
            operations.finish(std::exchange(openOperation, 0), opened);
            if (!opened)
                summary->setText(QStringLiteral("无法打开所选日志文件。"));
            updateButtons();
        });
        watch->setFuture(QtConcurrent::run([source, scratch = scratch] { return prepareLogFile(source, scratch->path()); }));
    }

    OperationHistory &operations;
    QString root, lastKeyword;
    QList<Service> services;
    QComboBox *scope, *files;
    QLineEdit *keyword;
    QTableWidget *rows;
    QLabel *summary;
    QPushButton *find, *previous, *next, *openFile, *openMatch;
    HistoryResults results;
    qsizetype offset = 0;
    int lastScope = 0;
    quint64 searchOperation = 0, openOperation = 0;
    bool searching = false, opening = false;
    std::shared_ptr<std::atomic_bool> cancelled;
    const std::shared_ptr<QTemporaryDir> scratch = std::make_shared<QTemporaryDir>();
};
}

void MainWindow::openLogHistory()
{
    if (auto *existing = findChild<QDialog *>("logHistoryDialog")) {
        existing->raise();
        existing->activateWindow();
        return;
    }
    auto *dialog = new LogHistoryDialog(this, operationHistory, store.directory(), store.services,
        store.projects, logScope->currentData().toString(), logSearch->text(), runtime.archive().error());
    dialog->setAttribute(Qt::WA_DeleteOnClose);
    dialog->show();
}
