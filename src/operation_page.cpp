#include "window.h"
#include "ui.h"

#include <QStackedWidget>
#include <QVBoxLayout>

using namespace lp;
using namespace ui;

QWidget *MainWindow::operationsPage()
{
    auto *page = new QWidget;
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(15, 14, 15, 14);
    layout->setSpacing(11);
    layout->addWidget(label(QStringLiteral("操作记录"), "title"));
    operationWarning = label({}, "muted");
    operationWarning->hide();
    layout->addWidget(operationWarning);
    operationTable = table({QStringLiteral("操作"), QStringLiteral("目标"), QStringLiteral("开始时间"),
        QStringLiteral("结束时间"), QStringLiteral("用时"), QStringLiteral("结果")});
    operationTable->setObjectName("operationHistoryTable");
    auto *header = operationTable->horizontalHeader();
    header->setSectionResizeMode(1, QHeaderView::Stretch);
    header->setStretchLastSection(false);
    layout->addWidget(operationTable, 1);
    layout->addWidget(label(QStringLiteral("本机保留最近 2000 条已结束的操作记录。"), "muted"));
    return page;
}

void MainWindow::renderOperations()
{
    const auto &active = operationHistory.active();
    const auto &completed = operationHistory.completed();
    operationTable->setRowCount(int(active.size() + completed.size()));
    int row = 0;
    for (const auto *entries : {&active, &completed}) {
        for (const auto &entry : *entries) {
            cell(operationTable, row, 0, entry.action);
            cell(operationTable, row, 1, entry.target);
            cell(operationTable, row, 2, entry.started.toLocalTime().toString("yyyy-MM-dd HH:mm:ss"));
            cell(operationTable, row, 3, entry.ended.isValid()
                ? entry.ended.toLocalTime().toString("yyyy-MM-dd HH:mm:ss") : QStringLiteral("—"));
            cell(operationTable, row, 4, operationDuration(entry.elapsed()));
            cell(operationTable, row, 5, operationResultText(entry.result));
            ++row;
        }
    }
    operationWarning->setText(operationHistory.error());
    operationWarning->setVisible(!operationHistory.error().isEmpty());
}

void MainWindow::tickOperations()
{
    const auto &active = operationHistory.active();
    const auto &completed = operationHistory.completed();
    if (pages->currentIndex() == Operations) {
        for (qsizetype row = 0; row < active.size(); ++row)
            cell(operationTable, int(row), 4, operationDuration(active.at(row).elapsed()));
    }
    const OperationRecord *current = !active.isEmpty() ? &active.constFirst() :
        !completed.isEmpty() ? &completed.constFirst() : nullptr;
    if (!current) {
        operationStatus->clear();
        return;
    }
    auto message = QStringLiteral("%1 · %2 · %3").arg(current->action, operationResultText(current->result),
                                                       operationDuration(current->elapsed()));
    if (active.size() > 1)
        message += QStringLiteral(" · %1 项进行中").arg(active.size());
    operationStatus->setText(message);
    operationStatus->setToolTip(current->target);
}
