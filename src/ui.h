#pragma once

#include <QFontDatabase>
#include <QHeaderView>
#include <QLabel>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QTableWidget>

namespace ui {
inline QLabel *label(const QString &text, const char *role = nullptr)
{
    auto *result = new QLabel(text);
    result->setTextFormat(Qt::PlainText);
    if (role)
        result->setObjectName(QString::fromLatin1(role));
    return result;
}

inline QPushButton *button(const QString &text, const char *role = nullptr)
{
    auto *result = new QPushButton(text);
    result->setAutoDefault(false);
    if (role)
        result->setProperty("role", QString::fromLatin1(role));
    return result;
}

inline QTableWidget *table(const QStringList &headers)
{
    auto *result = new QTableWidget(0, int(headers.size()));
    result->setHorizontalHeaderLabels(headers);
    result->setSelectionBehavior(QAbstractItemView::SelectRows);
    result->setSelectionMode(QAbstractItemView::SingleSelection);
    result->setEditTriggers(QAbstractItemView::NoEditTriggers);
    result->setAlternatingRowColors(true);
    result->setShowGrid(false);
    result->verticalHeader()->hide();
    result->verticalHeader()->setDefaultSectionSize(42);
    result->horizontalHeader()->setDefaultAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    result->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    result->horizontalHeader()->setStretchLastSection(true);
    return result;
}

inline void cell(QTableWidget *table, int row, int column, const QString &text)
{
    auto *item = table->item(row, column);
    if (!item) {
        item = new QTableWidgetItem;
        table->setItem(row, column, item);
    }
    if (item->text() != text) {
        item->setText(text);
        item->setToolTip(text);
    }
}

inline QPlainTextEdit *editor(const char *name, bool readOnly = true)
{
    auto *result = new QPlainTextEdit;
    auto font = QFontDatabase::systemFont(QFontDatabase::FixedFont);
    font.setFamilies({"IBM Plex Mono", "Consolas", "Microsoft YaHei UI"});
    result->setFont(font);
    result->setObjectName(QString::fromLatin1(name));
    result->setReadOnly(readOnly);
    result->setLineWrapMode(QPlainTextEdit::NoWrap);
    return result;
}
}
