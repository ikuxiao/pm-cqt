#include "window.h"
#include "update_download.h"
#include "update_fixture.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileDialog>
#include <QInputDialog>
#include <QFileInfo>
#include <QLabel>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLineEdit>
#include <QListWidget>
#include <QMenu>
#include <QMessageBox>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QScopeGuard>
#include <QSpinBox>
#include <QStackedWidget>
#include <QStatusBar>
#include <QSystemTrayIcon>
#include <QTabBar>
#include <QTabWidget>
#include <QTableWidget>
#include <QTcpServer>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolButton>
#include <QTreeWidget>
#include <QUrl>
#include <QtTest>

#include <algorithm>

using namespace lp;

namespace {
template<class T>
T *find(QObject *widget, const char *name)
{
    return widget ? widget->findChild<T *>(QString::fromLatin1(name)) : nullptr;
}

bool screenshot(QWidget &window, const QString &name)
{
    const auto output = qEnvironmentVariable("LOCALPULSE_SCREENSHOTS");
    if (output.isEmpty())
        return true;
    return localPath(output) && QDir().mkpath(output) &&
           window.grab().save(QDir(output).filePath(name + ".png"));
}

bool gitCommand(const QString &dir, const QStringList &arguments)
{
    QProcess p;
    Service s;
    s.directory = dir;
    QString error;
    if (!prepareProcess(p, s, {"git.exe", QStringList{"-c", "core.hooksPath=NUL"} + arguments}, error))
        return false;
    p.start();
    return p.waitForFinished(5000) && p.exitCode() == 0 && p.exitStatus() == QProcess::NormalExit;
}
}

class UiTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { QCoreApplication::setApplicationVersion(PMC_TEST_VERSION); }
    void updateDialog_data();
    void updateDialog();
    void workflows();
    void projectBuildControls();
    void chooseMavenThreadsForBuild_data();
    void chooseMavenThreadsForBuild();
    void reloadConfiguration();
    void reloadJunctionCommands();
    void reloadReadsLegacyWithoutMigration();
    void projectTabOverflow();
    void projectStatusIndicators();
    void projectTrashDialog();
    void mysqlSwitch();
    void endExternalListener();
    void dockerDesktopControls();
    void localDockerMonitoring();
    void trayLifecycle();
    void configurationTransfer();
    void mavenOptions();
    void commandEditor();
    void operationHistoryAndLogs();
    void captureLogUrl(const QUrl &url) { openedLog = url; }
private:
    QUrl openedLog;
};

void UiTests::updateDialog_data()
{
    QTest::addColumn<QString>("releaseVersion");
    QTest::addColumn<bool>("installed");
    QTest::addColumn<bool>("directUpdate");
    QTest::addColumn<QString>("statusText");
    const auto current = QVersionNumber::fromString(QCoreApplication::applicationVersion());
    const auto next = QVersionNumber(current.majorVersion(), current.minorVersion(), current.microVersion() + 1).toString();
    QTest::newRow("newer-installed") << next << true << true << QStringLiteral("点击直接更新");
    QTest::newRow("newer-portable") << next << false << false << QStringLiteral("便携版");
    QTest::newRow("same") << current.toString() << true << false << QStringLiteral("正式版相同");
    QTest::newRow("older") << QString("0.0.1") << true << false << QStringLiteral("不会降级");
}

void UiTests::updateDialog()
{
    QFETCH(QString, releaseVersion);
    QFETCH(bool, installed);
    QFETCH(bool, directUpdate);
    QFETCH(QString, statusText);
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir data;
    QVERIFY(data.isValid());
    MainWindow window(data.path(), true);
    window.show();

    const auto name = "pmc-Setup-" + releaseVersion + "-x64.exe";
    const auto url = "https://github.com/ikuxiao/pm-cqt/releases/download/v" + releaseVersion + '/' + name;
    const auto digest = QCryptographicHash::hash("correct", QCryptographicHash::Sha256).toHex();
    const auto asset = QJsonObject{{"name", name}, {"state", "uploaded"}, {"browser_download_url", url},
                                   {"size", 7}, {"digest", "sha256:" + QString::fromLatin1(digest)}};
    const auto release = QJsonObject{{"tag_name", "v" + releaseVersion}, {"draft", false}, {"prerelease", false},
                                      {"assets", QJsonArray{asset}}, {"body", QStringLiteral("示例正式版说明")}};
    const auto payload = QJsonDocument(release).toJson();
    pmc_test::FixtureNetwork network;
    network.payload = payload;
    lp::UpdateDownload download(network);

    bool captured = false;
    int step = 0;
    QTimer visit;
    visit.setInterval(25);
    connect(&visit, &QTimer::timeout, &window, [&] {
        auto *dialog = find<QDialog>(&window, "pmcUpdateDialog");
        auto *status = find<QLabel>(dialog, "updateStatus");
        auto *retry = find<QPushButton>(dialog, "retryUpdate");
        auto *direct = find<QPushButton>(dialog, "directUpdate");
        if (!status || !retry || !direct || !retry->isEnabled())
            return;
        if (step == 1) {
            if (!status->text().contains(QStringLiteral("校验")))
                return;
            step = 2;
            network.payload = payload;
            retry->click();
            return;
        }
        if (!status->text().contains(statusText) || !direct->isVisible() || direct->isEnabled() != directUpdate)
            return;
        if (directUpdate && step == 0) {
            step = 1;
            network.payload = "corrupt";
            direct->click();
            return;
        }
        captured = screenshot(*dialog, "update-" + QString::fromLatin1(QTest::currentDataTag()));
        dialog->reject();
    });
    QTimer::singleShot(5000, &window, [&] {
        if (auto *dialog = find<QDialog>(&window, "pmcUpdateDialog"))
            dialog->reject();
    });
    visit.start();
    window.showUpdateDialog(download, installed);
    QVERIFY(captured);
    QCOMPARE(step, directUpdate ? 2 : 0);
    QCOMPARE(network.requested, lp::updateReleaseEndpoint());
}

void UiTests::operationHistoryAndLogs()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto fixture = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    const auto gate = temp.filePath("release-bulk");
    const auto abortGate = temp.filePath("release-cancel");
    const auto secret = "fixture-only-secret";
    const auto anchor = QStringLiteral("中文历史锚点");
    const auto appended = QStringLiteral("中文追加锚点");
    Service a;
    a.id = "logs-a";
    a.name = QStringLiteral("合成构建 A");
    a.project = "log-project";
    a.type = "Native";
    a.directory = temp.path();
    a.start = {fixture, {"serve", "0"}};
    a.build = {fixture, {"bulk-logs", gate}, {{"SYNTHETIC_TOKEN", secret}}};
    auto b = a;
    b.id = "logs-b";
    b.name = QStringLiteral("合成构建 B");
    b.build = {fixture, {"record", temp.filePath("b-build"), "finished", "7", abortGate}};
    const QString otherProject = "other-log-project";
    QString error;
    Store disk(temp.path());
    QVERIFY2(disk.save({a.project, otherProject}, {a, b}, error), qPrintable(error));
    QDesktopServices::setUrlHandler("file", this, "captureLogUrl");
    const auto reset = qScopeGuard([] { QDesktopServices::unsetUrlHandler("file"); });

    const auto previousLog = QStringLiteral("中文轮转锚点");
    {
        LogArchive archive;
        archive.setRoot(temp.path());
        archive.append(QDateTime::currentDateTime().addDays(-1), a.project, a.id, a.name, "INFO", "stdout", previousLog);
        archive.append(QDateTime::currentDateTime().addDays(-1), otherProject, {}, otherProject, "INFO", "pmc", anchor);
        QVERIFY(archive.error().isEmpty());
    }
    const auto legacy = serviceLogDirectory(temp.path(), a.id);
    QVERIFY(QDir().mkpath(legacy));
    QVERIFY(writeBytes(QDir(legacy).filePath("stdout.log"), QStringLiteral("中文旧版锚点\n").toUtf8(), error));
    {
        MainWindow window(temp.path(), true);
        window.show();
        auto *overview = find<QTableWidget>(&window, "overviewTable");
        auto *nav = find<QListWidget>(&window, "navigation");
        auto *runtime = window.findChild<Runtime *>();
        QVERIFY(overview && nav && runtime);
        const auto controls = [overview](int row) {
            return overview->cellWidget(row, 7);
        };
        const auto build = [&](int row) -> QPushButton * {
            for (auto *candidate : controls(row)->findChildren<QPushButton *>())
                if (candidate->property("action").isValid() && candidate->property("action").toInt() == int(Action::Build))
                    return candidate;
            return nullptr;
        };
        QVERIFY(build(0) && build(1));
        build(0)->click();
        build(1)->click();
        QCOMPARE(runtime->status(a).buildState, BuildState::Building);
        QCOMPARE(runtime->status(b).buildState, BuildState::Building);
        nav->setCurrentRow(nav->count() - 1);
        auto *records = find<QTableWidget>(&window, "operationHistoryTable");
        QVERIFY(records && records->isVisible());
        QCOMPARE(records->rowCount(), 2);
        QCOMPARE(records->item(0, 5)->text(), QStringLiteral("进行中"));
        const auto initialElapsed = records->item(0, 4)->text();
        QTRY_VERIFY(records->item(0, 4)->text() != initialElapsed);
        QVERIFY(screenshot(window, "operation-history-running"));

        auto *cancel = find<QAction>(controls(1), "cancelServiceOperation");
        QVERIFY(cancel);
        auto *menu = qobject_cast<QMenu *>(cancel->parent());
        QVERIFY(menu);
        menu->popup(controls(1)->mapToGlobal(QPoint(0, controls(1)->height())));
        QVERIFY(cancel->isEnabled());
        cancel->trigger();
        menu->hide();
        QTRY_COMPARE(runtime->status(b).buildState, BuildState::Failed);
        QCOMPARE(records->item(1, 5)->text(), QStringLiteral("已取消"));
        QTRY_COMPARE(runtime->logs().size(), 4000);
        QVERIFY(filterLogs(runtime->logs(), a.id, {}, anchor).isEmpty());
        QVERIFY(filterLogs(runtime->logs(), a.id, {}, secret).isEmpty());

        nav->setCurrentRow(1);
        auto *openCurrent = find<QPushButton>(&window, "openCurrentArchive");
        QVERIFY(openCurrent);
        openedLog.clear();
        openCurrent->click();
        QTRY_VERIFY(openedLog.isLocalFile());
        QVERIFY(openedLog.toLocalFile() != runtime->archive().currentFile());
        QFile current(openedLog.toLocalFile());
        QVERIFY(current.open(QIODevice::ReadOnly));
        const auto snapshot = current.readAll();
        QVERIFY(snapshot.contains(anchor.toUtf8()));
        QVERIFY(!snapshot.contains("synthetic-unconfigured-value"));
        QVERIFY(!snapshot.contains(secret));
        auto *historyButton = find<QPushButton>(&window, "openLogHistory");
        QVERIFY(historyButton);
        historyButton->click();
        auto *dialog = find<QDialog>(&window, "logHistoryDialog");
        auto *keyword = find<QLineEdit>(dialog, "historyKeyword");
        auto *search = find<QPushButton>(dialog, "searchHistory");
        auto *matches = find<QTableWidget>(dialog, "historyMatches");
        QVERIFY(dialog && keyword && search && matches);
        QTRY_VERIFY(search->isEnabled());
        keyword->setText(QStringLiteral("中文"));
        search->click();
        QVERIFY(writeBytes(gate, "go", error));
        QTRY_VERIFY(search->isEnabled());
        QVERIFY(matches->rowCount() >= 3);
        QTRY_COMPARE(runtime->status(a).buildState, BuildState::Succeeded);
        const auto all = searchLogHistory(temp.path(), {a, b}, {QStringLiteral("中文"), a.project, a.id});
        QCOMPARE(all.total, 4);
        QVERIFY(std::any_of(all.matches.cbegin(), all.matches.cend(), [&](const HistoryMatch &m) { return m.text == appended; }));
        QCOMPARE(searchLogHistory(temp.path(), {a, b}, {secret, {}, {}}).total, 0);
        dialog->close();

        QVERIFY(writeBytes(abortGate, "go", error));
        nav->setCurrentRow(0);
        find<QPushButton>(&window, "buildProject")->click();
        QTRY_COMPARE(runtime->status(b).buildState, BuildState::Failed);
        QTRY_VERIFY(!runtime->batchActive());
        find<QPushButton>(&window, "reloadConfiguration")->click();
        nav->setCurrentRow(nav->count() - 1);
        QVERIFY(screenshot(window, "operation-history-completed"));
    }
    QByteArray persisted;
    QVERIFY(readBytes(temp.filePath("operation-history.json"), persisted, error));
    QVERIFY(!persisted.contains(secret));
    QVERIFY(!persisted.contains(gate.toUtf8()));
    const auto recorded = QJsonDocument::fromJson(persisted).object().value("records").toArray();
    QVERIFY(std::any_of(recorded.cbegin(), recorded.cend(), [&](const auto &row) {
        const auto record = row.toObject();
        return record.value("action") == QStringLiteral("项目构建") && record.value("result") == QStringLiteral("failed") &&
            record.value("durationMs").toInteger() >= 0;
    }));

    MainWindow reopened(temp.path(), true);
    reopened.show();
    auto *nav = find<QListWidget>(&reopened, "navigation");
    nav->setCurrentRow(nav->count() - 1);
    auto *records = find<QTableWidget>(&reopened, "operationHistoryTable");
    QCOMPARE(records->rowCount(), recorded.size());
    const auto finalElapsed = records->item(0, 4)->text();
    QTest::qWait(250);
    QCOMPARE(records->item(0, 4)->text(), finalElapsed);
    nav->setCurrentRow(1);
    find<QPushButton>(&reopened, "openLogHistory")->click();
    auto *dialog = find<QDialog>(&reopened, "logHistoryDialog");
    auto *search = find<QPushButton>(dialog, "searchHistory");
    auto *keyword = find<QLineEdit>(dialog, "historyKeyword");
    auto *matches = find<QTableWidget>(dialog, "historyMatches");
    auto *open = find<QPushButton>(dialog, "openHistoryMatch");
    auto *scope = find<QComboBox>(dialog, "historyScope");
    QVERIFY(search && keyword && matches && open && scope);
    QTRY_VERIFY(search->isEnabled());
    keyword->setText(anchor);
    search->click();
    QTRY_COMPARE(matches->rowCount(), 3);
    const auto otherScope = scope->findText(QStringLiteral("项目 · %1").arg(otherProject));
    QVERIFY(otherScope > 0);
    scope->setCurrentIndex(otherScope);
    search->click();
    QTRY_COMPARE(matches->rowCount(), 1);
    QCOMPARE(matches->item(0, 0)->text(), otherProject + " / " + otherProject);
    const auto aScope = scope->findText(QStringLiteral("%1 / %2").arg(a.project, a.name));
    QVERIFY(aScope > 0);
    scope->setCurrentIndex(aScope);
    search->click();
    QTRY_COMPARE(matches->rowCount(), 2);
    matches->setCurrentCell(0, 0);
    openedLog.clear();
    open->click();
    QTRY_VERIFY(openedLog.isLocalFile());
    QFile file(openedLog.toLocalFile());
    QVERIFY(file.open(QIODevice::ReadOnly));
    const auto bytes = file.readAll();
    QVERIFY(bytes.contains(anchor.toUtf8()) && bytes.contains("synthetic line 4099"));
    QVERIFY(!bytes.contains(secret));
    QVERIFY(!bytes.contains("synthetic-unconfigured-value"));
    QVERIFY(screenshot(*dialog, "historical-log-search"));
}

void UiTests::reloadJunctionCommands()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto target = temp.filePath("Python environment");
    const auto junction = temp.filePath("Python alias");
    QVERIFY(QDir().mkpath(target + "/Scripts"));
    QProcess mklink;
    mklink.setProgram(qEnvironmentVariable("SystemRoot") + "/System32/cmd.exe");
    mklink.setNativeArguments(QStringLiteral("/d /c mklink /J \"%1\" \"%2\"")
        .arg(QDir::toNativeSeparators(junction), QDir::toNativeSeparators(target)));
    mklink.start();
    QVERIFY(mklink.waitForFinished(5000));
    QCOMPARE(mklink.exitCode(), 0);
    const auto unlink = qScopeGuard([&] { QDir().rmdir(junction); });
    const auto fixture = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    const auto directProgram = target + "/Scripts/python.exe";
    const auto linkedProgram = QDir::toNativeSeparators(junction + "/Scripts/python.exe");
    QVERIFY(QFile::copy(fixture, directProgram));

    const auto marker = temp.filePath("launched.txt");
    const QStringList projects{"fixture-one", "fixture-two"};
    QList<Service> entries;
    for (const auto &project : projects) {
        Service entry;
        entry.project = project;
        entry.id = project + "-engine";
        entry.name = entry.id;
        entry.type = "Python";
        entry.directory = temp.path();
        entry.start = {directProgram,
            {"record", marker, QStringLiteral("中文 空格 \"引号\""), "", QStringLiteral("trailing\\")},
            {{"SYNTHETIC_FLAG", "original"}, {"SYNTHETIC_UTF8", QStringLiteral("合成值")}}};
        entries.append(entry);
    }
    Store disk(temp.path());
    QString error;
    QVERIFY2(disk.save(projects, entries, error), qPrintable(error));
    MainWindow window(temp.path(), true);
    window.show();
    auto *reload = find<QPushButton>(&window, "reloadConfiguration");
    auto *tabs = find<QTabBar>(&window, "projects");
    auto *overview = find<QTableWidget>(&window, "overviewTable");
    auto *newProject = find<QPushButton>(&window, "newProject");
    QVERIFY(reload && tabs && overview && newProject);
    const auto reloadAndDismissWarning = [&] {
        QString warning;
        QTimer locateWarning;
        connect(&locateWarning, &QTimer::timeout, &window, [&] {
            if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
                warning = box->text();
                box->accept();
            }
        });
        locateWarning.start(0);
        reload->click();
        return warning;
    };
    const auto save = [&] { return disk.save(projects, entries, error); };
    for (auto &entry : entries) {
        entry.start.program = linkedProgram;
        entry.name += " updated";
    }
    QVERIFY2(save(), qPrintable(error));
    const auto firstReload = reloadAndDismissWarning();
    QVERIFY2(firstReload.isEmpty(), qPrintable(firstReload));
    QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("配置已重新加载")));
    QVERIFY(screenshot(window, "linked-python-config-reloaded"));

    // A broken command still blocks reload and editing until the disk copy is fixed.
    entries[1].start.environment.insert("synthetic_flag", "duplicate");
    QVERIFY2(save(), qPrintable(error));
    QVERIFY(reloadAndDismissWarning().contains("fixture-two-engine · start"));
    QVERIFY(!newProject->isEnabled());
    entries[1].start.environment.remove("synthetic_flag");
    QVERIFY2(save(), qPrintable(error));
    QVERIFY(reloadAndDismissWarning().isEmpty());
    QVERIFY(newProject->isEnabled());

    for (qsizetype i = 0; i < entries.size(); ++i) {
        tabs->setCurrentIndex(int(i));
        QVERIFY(overview->item(0, 0));
        QCOMPARE(overview->item(0, 0)->text(), entries[i].name);
        auto *action = find<QAction>(overview->cellWidget(0, 7), "editCommands");
        QVERIFY(action && action->isEnabled());
        QTimer::singleShot(0, &window, [&] {
            auto *dialog = find<QDialog>(&window, "commandEditor");
            QVERIFY(dialog);
            const auto close = qScopeGuard([&] { if (dialog->isVisible()) dialog->reject(); });
            auto *program = find<QLineEdit>(dialog, "startProgram");
            auto *variables = find<QTableWidget>(dialog, "startEnvironment");
            auto *status = find<QLabel>(dialog, "commandStatus");
            auto *saveCommand = find<QPushButton>(dialog, "saveCommands");
            QVERIFY(program && variables && status && saveCommand);
            QCOMPARE(program->text(), linkedProgram);
            auto *name = qobject_cast<QLineEdit *>(variables->cellWidget(0, 0));
            auto *value = qobject_cast<QLineEdit *>(variables->cellWidget(0, 1));
            QVERIFY(name && value);
            QCOMPARE(name->text(), QString("SYNTHETIC_FLAG"));
            name->setText("BAD-NAME");
            saveCommand->click();
            QVERIFY(dialog->isVisible() && !status->text().isEmpty());
            name->setText("SYNTHETIC_FLAG");
            value->setText("updated");
            saveCommand->click();
            QVERIFY(!dialog->isVisible());
        });
        action->trigger();
        entries[i].start.environment.insert("SYNTHETIC_FLAG", "updated");
        QCOMPARE(QFileInfo::exists(marker), false);
    }
    Store reopened(temp.path());
    QVERIFY2(reopened.load(error, false), qPrintable(error));
    QCOMPARE(reopened.services, entries);
    QVERIFY(reloadAndDismissWarning().isEmpty());
}

void UiTests::commandEditor()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Service entry;
    entry.id = "synthetic-command";
    entry.name = QStringLiteral("合成命令服务");
    entry.project = QStringLiteral("命令编辑验收");
    entry.type = "Native";
    entry.directory = temp.path();
    const auto program = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    const auto marker = temp.filePath("command-should-not-run");
    const auto gate = temp.filePath("command-gate");
    const auto alternateDirectory = temp.filePath(QStringLiteral("工作 目录"));
    QVERIFY(QDir().mkdir(alternateDirectory));
    entry.start = {program, {"record", marker, "initial"}};
    Store store(temp.path());
    QString error;
    QVERIFY2(store.save({entry.project}, {entry}, error), qPrintable(error));
    const auto file = store.projectConfigPath(entry.project);
    QByteArray before;
    QVERIFY(readBytes(file, before, error));
    MainWindow window(temp.path(), true);
    window.show();
    const auto action = [&] {
        auto *table = find<QTableWidget>(&window, "overviewTable");
        return table && table->cellWidget(0, 7) ? find<QAction>(table->cellWidget(0, 7), "editCommands") : nullptr;
    };
    QVERIFY(action());
    for (const bool save : {false, true}) {
        QTimer::singleShot(75, &window, [&] {
            auto *dialog = find<QDialog>(&window, "commandEditor");
            if (!dialog)
                return;
            const auto close = qScopeGuard([&] { if (dialog->isVisible()) dialog->reject(); });
            auto *tabs = find<QTabWidget>(dialog, "commandTabs");
            QVERIFY(tabs);
            auto *directory = find<QLineEdit>(dialog, "commandDirectory");
            QVERIFY(directory);
            tabs->setCurrentIndex(3);
            auto *tab = tabs->currentWidget();
            auto *programEdit = find<QLineEdit>(tab, "restartProgram");
            auto *arguments = find<QTableWidget>(tab, "restartArguments");
            auto *environment = find<QTableWidget>(tab, "restartEnvironment");
            auto *preview = find<QPlainTextEdit>(dialog, "commandPreview");
            auto *status = find<QLabel>(dialog, "commandStatus");
            auto *ok = find<QPushButton>(dialog, "saveCommands");
            QVERIFY(programEdit && arguments && environment && preview && status && ok);
            programEdit->setText(QStringLiteral("../not-local.exe"));
            ok->click();
            QVERIFY(dialog->isVisible());
            QVERIFY(!status->text().isEmpty());
            find<QPushButton>(dialog, "resetCommands")->click();
            QVERIFY(programEdit->text().isEmpty());
            programEdit->setText(program);
            auto *add = find<QPushButton>(tab, "addArgument");
            auto *remove = find<QPushButton>(tab, "removeArgument");
            QVERIFY(add && remove);
            add->click();
            remove->click();
            QCOMPARE(arguments->rowCount(), 0);
            const QStringList values{"record", marker, QStringLiteral("中文 空格 \"引号\"")};
            for (const auto &value : values) {
                add->click();
                qobject_cast<QLineEdit *>(arguments->cellWidget(arguments->rowCount() - 1, 0))->setText(value);
            }
            find<QPushButton>(tab, "addEnvironment")->click();
            qobject_cast<QLineEdit *>(environment->cellWidget(0, 0))->setText("DEMO_TOKEN");
            auto *secret = qobject_cast<QLineEdit *>(environment->cellWidget(0, 1));
            secret->setText("synthetic-value");
            QCOMPARE(secret->echoMode(), QLineEdit::Password);
            find<QPushButton>(dialog, "previewCommand")->click();
            QVERIFY(preview->toPlainText().contains(QStringLiteral("中文 空格")));
            QVERIFY(preview->toPlainText().contains("DEMO_TOKEN"));
            QVERIFY(!preview->toPlainText().contains("synthetic-value"));
            QVERIFY(!QFile::exists(marker));
            if (save) {
                directory->setText(alternateDirectory);
                find<QPushButton>(dialog, "previewCommand")->click();
                QVERIFY(preview->toPlainText().contains(QDir::toNativeSeparators(alternateDirectory)));
                if (qEnvironmentVariableIsSet("LOCALPULSE_SCREENSHOTS")) {
                    auto *variable = qobject_cast<QLineEdit *>(environment->cellWidget(0, 0));
                    const auto setArguments = [&](const QStringList &contents) {
                        for (qsizetype row = 0; row < contents.size(); ++row)
                            qobject_cast<QLineEdit *>(arguments->cellWidget(int(row), 0))->setText(contents.at(row));
                    };
                    directory->setText(QDir::rootPath());
                    programEdit->setText("cmd.exe");
                    setArguments({"/d", "/c", "echo demo"});
                    variable->setText("DEMO_MODE");
                    find<QPushButton>(dialog, "previewCommand")->click();
                    const bool captured = screenshot(*dialog, "pmc-command-editor");
                    directory->setText(alternateDirectory);
                    programEdit->setText(program);
                    setArguments(values);
                    variable->setText("DEMO_TOKEN");
                    QVERIFY(captured);
                }
                for (const auto &[index, key] : {std::pair{0, "build"}, {1, "start"}, {2, "stop"}}) {
                    tabs->setCurrentIndex(index);
                    auto *editor = tabs->currentWidget();
                    auto *programField = find<QLineEdit>(editor, QByteArray(key) + "Program");
                    auto *table = find<QTableWidget>(editor, QByteArray(key) + "Arguments");
                    QVERIFY(programField && table);
                    programField->setText(program);
                    table->setRowCount(0);
                    const QStringList edited{"record", marker, QString::fromLatin1(key), "0", gate};
                    for (const auto &value : edited) {
                        find<QPushButton>(editor, "addArgument")->click();
                        qobject_cast<QLineEdit *>(table->cellWidget(table->rowCount() - 1, 0))->setText(value);
                    }
                    find<QPushButton>(dialog, "previewCommand")->click();
                    QVERIFY(preview->toPlainText().contains(gate));
                }
                ok->click();
            } else {
                // An external writer can save while the draft is open. Cancel preserves its bytes.
                QVERIFY(writeBytes(file, before + "\n", error));
                ok->click();
                QVERIFY(dialog->isVisible());
                QVERIFY(status->text().contains(QStringLiteral("磁盘配置")));
                find<QPushButton>(dialog, "cancelCommands")->click();
            }
        });
        action()->trigger();
        Store disk(temp.path());
        QVERIFY2(disk.load(error), qPrintable(error));
        if (!save) {
            QByteArray actual;
            QVERIFY(readBytes(file, actual, error));
            QCOMPARE(actual, before + "\n");
            QVERIFY(!disk.services.first().restart.present());
            const auto reload = window.findChild<QPushButton *>("reloadConfiguration");
            QVERIFY(reload);
            reload->click();
        } else {
            QVERIFY(disk.services.first().restart.present());
            QCOMPARE(disk.services.first().directory, alternateDirectory);
            QCOMPARE(disk.services.first().build.arguments.value(2), QStringLiteral("build"));
            QCOMPARE(disk.services.first().start.arguments.value(2), QStringLiteral("start"));
            QCOMPARE(disk.services.first().stop.arguments.value(2), QStringLiteral("stop"));
            QCOMPARE(disk.services.first().restart.arguments.last(), QStringLiteral("中文 空格 \"引号\""));
            QCOMPARE(disk.services.first().restart.environment.value("DEMO_TOKEN"), QStringLiteral("synthetic-value"));
            QCOMPARE(QDir(disk.backupDirectory()).entryList({"before-commands-*.json"}, QDir::Files).size(), 1);
        }
        QVERIFY(!QFile::exists(marker));
    }
    auto *table = find<QTableWidget>(&window, "overviewTable");
    QVERIFY(table && table->cellWidget(0, 7));
    auto *controls = table->cellWidget(0, 7);
    auto *cancel = find<QAction>(controls, "cancelServiceOperation");
    QVERIFY(cancel);
    auto *menu = qobject_cast<QMenu *>(cancel->parent());
    QVERIFY(menu);
    const auto buttons = controls->findChildren<QPushButton *>();
    const auto build = std::find_if(buttons.cbegin(), buttons.cend(), [](const QPushButton *button) {
        return button->property("action").isValid() && button->property("action").toInt() == int(Action::Build);
    });
    QVERIFY(build != buttons.cend());
    (*build)->click();
    menu->popup(controls->mapToGlobal(QPoint(0, controls->height())));
    QVERIFY(cancel->isVisible());
    QVERIFY(!action()->isEnabled());
    if (qEnvironmentVariableIsSet("LOCALPULSE_SCREENSHOTS"))
        QTest::qWait(180);
    QVERIFY(screenshot(*menu, "pmc-command-cancel"));
    cancel->trigger();
    menu->hide();
    QTRY_VERIFY((*build)->isEnabled());
    QVERIFY(!QFile::exists(marker));
}

void UiTests::mavenOptions()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Service service;
    service.id = "maven-fixture";
    service.name = "Synthetic Java App";
    service.project = "Synthetic Maven";
    service.port = 39181;
    service.directory = temp.path();
    service.start = {"java.exe", {"-jar", "target/fixture.jar"}};
    service.maven = {{"enabled", true}, {"root", temp.path()}, {"jar", "target/fixture.jar"}};
    Store store(temp.path());
    QString problem;
    QVERIFY2(store.save({service.project}, {service}, problem), qPrintable(problem));
    MainWindow window(temp.path(), true);
    window.resize(1450, 860);
    window.show();
    QVERIFY(!service.developmentEnabled());
    QVERIFY(!service.maven.value("installLocally").toBool());
    for (const bool enable : {true, false}) {
        auto *table = find<QTableWidget>(&window, "overviewTable");
        QVERIFY(table && table->cellWidget(0, 7));
        const auto menus = table->cellWidget(0, 7)->findChildren<QMenu *>();
        QVERIFY(!menus.isEmpty());
        QAction *edit = nullptr;
        for (auto *action : menus.first()->actions()) {
            if (action->text() == QStringLiteral("编辑服务"))
                edit = action;
        }
        QVERIFY(edit);
        bool opened = false, optionsSaved = false, captured = false;
        QTimer timer;
        timer.setInterval(50);
        connect(&timer, &QTimer::timeout, &window, [&] {
            auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
            if (!dialog)
                return;
            if (dialog->objectName() == "serviceDialog") {
                if (!opened) {
                    opened = true;
                    if (auto *options = find<QPushButton>(dialog, "mavenOptions"))
                        QTimer::singleShot(0, options, &QPushButton::click);
                } else if (optionsSaved) {
                    if (auto *save = find<QPushButton>(dialog, "saveService"))
                        QTimer::singleShot(0, save, &QPushButton::click);
                }
            } else if (dialog->windowTitle() == QStringLiteral("Maven 选项")) {
                auto *recipe = find<QLineEdit>(dialog, "developmentRecipe");
                auto *toggle = find<QCheckBox>(dialog, "developmentEnabled");
                auto *install = find<QCheckBox>(dialog, "installLocally");
                auto *actions = dialog->findChild<QDialogButtonBox *>();
                if (!recipe || !toggle || !install || !actions || toggle->isChecked() == enable)
                    return;
                QCOMPARE(install->isChecked(), !enable);
                recipe->setText(temp.filePath("synthetic-recipe.json"));
                toggle->setChecked(enable);
                install->setChecked(enable);
                captured = true;
                if (enable && qEnvironmentVariableIsSet("LOCALPULSE_SCREENSHOTS")) {
                    auto *root = find<QLineEdit>(dialog, "root");
                    QVERIFY(root);
                    root->setText("C:/dev/example-reactor");
                    recipe->setText("C:/dev/config/example-maven.json");
                    QApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
                    captured = screenshot(*dialog, "maven-options");
                    root->setText(temp.path());
                    recipe->setText(temp.filePath("synthetic-recipe.json"));
                }
                optionsSaved = true;
                QTimer::singleShot(0, actions->button(QDialogButtonBox::Ok), &QPushButton::click);
            }
        });
        QTimer watchdog;
        connect(&watchdog, &QTimer::timeout, &window, [] {
            if (auto *modal = qobject_cast<QDialog *>(QApplication::activeModalWidget()))
                modal->reject();
        });
        watchdog.start(3000);
        timer.start();
        edit->trigger();
        QVERIFY(captured);
        Store reloaded(temp.path());
        QVERIFY2(reloaded.load(problem), qPrintable(problem));
        QCOMPARE(reloaded.services.first().developmentEnabled(), enable);
        QCOMPARE(reloaded.services.first().maven.value("installLocally").toBool(), enable);
        QCOMPARE(reloaded.services.first().start, service.start);
    }
}

void UiTests::configurationTransfer()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    const auto nativeDialogs = QApplication::testAttribute(Qt::AA_DontUseNativeDialogs);
    QApplication::setAttribute(Qt::AA_DontUseNativeDialogs);
    const auto restoreDialogs = qScopeGuard([&] { QApplication::setAttribute(Qt::AA_DontUseNativeDialogs, nativeDialogs); });
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto data = temp.filePath("data");
    const auto fixture = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    quint16 port;
    {
        QTcpServer check;
        QVERIFY(check.listen(QHostAddress::LocalHost, 0));
        port = check.serverPort();
    }
    Service live;
    live.id = "dedicated-fixture";
    live.project = "Live fixture";
    live.name = "Dedicated fixture";
    live.type = "Native";
    live.port = port;
    live.directory = temp.path();
    live.start = {fixture, {"serve", QString::number(port)}};
    Store seed(data);
    QString problem;
    QVERIFY2(seed.save({live.project}, {live}, problem), qPrintable(problem));
    MainWindow window(data, true);
    window.resize(1450, 860);
    window.show();
    auto *transfer = find<QPushButton>(&window, "configTransfer");
    auto *overview = find<QTableWidget>(&window, "overviewTable");
    auto *tabs = find<QTabBar>(&window, "projects");
    QVERIFY(transfer && transfer->isVisible() && overview && tabs && transfer->menu());
    auto *menu = transfer->menu();
    QString unexpectedMessage;
    QTimer messageWatch;
    messageWatch.setInterval(25);
    connect(&messageWatch, &QTimer::timeout, &window, [&] {
        auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (box && !box->button(QMessageBox::Save)) {
            unexpectedMessage = box->text();
            box->reject();
        }
    });
    messageWatch.start();
    const auto operation = [&](Action action) -> QPushButton * {
        if (auto *controls = overview->cellWidget(0, 7))
            for (auto *button : controls->findChildren<QPushButton *>())
                if (button->property("action").isValid() && button->property("action").toInt() == int(action))
                    return button;
        return nullptr;
    };
    QVERIFY(operation(Action::Start));
    QTest::mouseClick(operation(Action::Start), Qt::LeftButton);
    quint32 fixturePid = 0;
    const auto cleanup = qScopeGuard([&] {
        if (auto *stop = operation(Action::Stop)) {
            stop->click();
            if (fixturePid && !QTest::qWaitFor([&] { return !queryProcess(fixturePid).has_value(); }, 4500))
                qWarning() << "Dedicated fixture still present after cleanup" << fixturePid;
        }
    });
    QTRY_VERIFY(overview->item(0, 4)->text().toUInt() > 0);
    const auto pid = overview->item(0, 4)->text();
    fixturePid = pid.toUInt();
    const auto isListening = [&] {
        const auto listeners = tcpListeners().listeners;
        return std::any_of(listeners.cbegin(), listeners.cend(), [&](const Listener &listener) {
            return listener.pid == fixturePid && listener.port == port;
        });
    };
    QTRY_VERIFY(isListening());
    QTRY_VERIFY(overview->item(0, 6)->text() == QStringLiteral("运行中"));
    auto *log = find<QPlainTextEdit>(&window, "drawerLog");
    QVERIFY(log);
    QTRY_VERIFY(log->toPlainText().contains("fixture listening"));
    qInfo() << "Managed fixture" << fixturePid << "listening on loopback TCP" << port << "with captured stdout";
    const auto chooseFile = [&](const char *name, const QString &path, bool save = false) {
        auto *action = find<QAction>(menu, name);
        if (!action)
            return false;
        bool chosen = false;
        QTimer timer;
        timer.setInterval(25);
        connect(&timer, &QTimer::timeout, &window, [&] {
            if (auto *message = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()); message && save) {
                message->button(QMessageBox::Save)->click();
            } else if (auto *picker = qobject_cast<QFileDialog *>(QApplication::activeModalWidget())) {
                timer.stop();
                const QFileInfo file(path);
                picker->setDirectory(file.absolutePath());
                auto *nameEdit = find<QLineEdit>(picker, "fileNameEdit");
                if (!nameEdit)
                    return;
                nameEdit->setText(file.fileName());
                connect(picker, &QFileDialog::fileSelected, picker, [&](const QString &selected) {
                    chosen = QDir::cleanPath(selected) == QDir::cleanPath(path);
                });
                QMetaObject::invokeMethod(picker, "accept", Qt::QueuedConnection);
            }
        });
        QTimer guard;
        guard.setSingleShot(true);
        connect(&guard, &QTimer::timeout, &window, [] {
            if (auto *modal = qobject_cast<QDialog *>(QApplication::activeModalWidget()))
                modal->reject();
        });
        guard.start(10000);
        timer.start();
        action->trigger();
        return chosen;
    };
    menu->popup(transfer->mapToGlobal(transfer->rect().bottomLeft()));
    QTRY_VERIFY(menu->isVisible());
    QVERIFY(screenshot(*menu, "config-transfer-menu"));
    QVERIFY(screenshot(window, "config-transfer-main"));
    menu->hide();
    const auto samples = QDir(QStringLiteral(PMC_CONFIG_TRANSFER_SAMPLES));
    QVERIFY(QFileInfo::exists(samples.filePath("demo.config.json")));
    auto preview = [&] { return find<QDialog>(&window, "configTransferPreview"); };
    auto confirm = [&] { return find<QPushButton>(preview(), "confirmConfigTransfer"); };
    const auto confirmTransfer = [&] {
        auto *dialog = preview();
        confirm()->click();
        if (dialog->isVisible()) {
            const auto *warning = find<QLabel>(dialog, "configTransferWarning");
            QFAIL(warning ? qPrintable(warning->text()) : "Transfer dialog remained open");
        }
    };
    QVERIFY(chooseFile("importCatalog", samples.filePath("demo.config.json")));
    QTRY_VERIFY(preview() || !unexpectedMessage.isEmpty() || transfer->isEnabled());
    QVERIFY2(preview() && confirm(), qPrintable(unexpectedMessage));
    QVERIFY(screenshot(*preview(), "config-transfer-preview"));
    confirmTransfer();
    QTRY_COMPARE_WITH_TIMEOUT(tabs->count(), 2, 20000);
    QTRY_COMPARE(overview->item(0, 4)->text(), pid);
    QVERIFY(chooseFile("importCatalog", samples.filePath("shared.config.json")));
    QTRY_VERIFY(preview() && confirm());
    confirmTransfer();
    QTRY_COMPARE_WITH_TIMEOUT(tabs->count(), 3, 20000);
    QVERIFY(chooseFile("importCatalog", QStringLiteral(PMC_OBSERVE_SAMPLE)));
    QTRY_VERIFY(preview() && confirm());
    confirmTransfer();
    QTRY_COMPARE_WITH_TIMEOUT(tabs->count(), 4, 20000);
    const auto backups = QDir(seed.backupDirectory()).entryList({"before-*.json"}, QDir::Files, QDir::Name);
    QCOMPARE(backups.size(), 3);
    const auto earliest = QDir(seed.backupDirectory()).filePath(backups.constFirst());

    Store merged(data);
    QVERIFY2(merged.load(problem, false), qPrintable(problem));
    QByteArray demoOriginal;
    QVERIFY(readBytes(merged.projectConfigPath("Demo Services"), demoOriginal, problem));
    auto demoChanged = QJsonDocument::fromJson(demoOriginal).object();
    auto demoEntry = demoChanged.value("services").toArray()[0].toObject();
    demoEntry.insert("name", "Updated Synthetic Demo API");
    demoChanged.insert("services", QJsonArray{demoEntry});
    const auto demoReplacement = temp.filePath("update-demo.json");
    QVERIFY(writeBytes(demoReplacement, QJsonDocument(demoChanged).toJson(), problem));
    QVERIFY(chooseFile("importCatalog", demoReplacement));
    QTRY_VERIFY(preview() && confirm() && confirm()->isEnabled());
    QVERIFY(screenshot(*preview(), "config-transfer-overwrite-cancel"));
    preview()->reject();
    QTRY_VERIFY(!preview());
    QByteArray unchanged;
    QVERIFY(readBytes(merged.projectConfigPath("Demo Services"), unchanged, problem));
    QCOMPARE(unchanged, demoOriginal);

    QByteArray original;
    QVERIFY(readBytes(seed.projectConfigPath(live.project), original, problem));
    auto changed = QJsonDocument::fromJson(original).object();
    auto entry = changed.value("services").toArray()[0].toObject();
    entry.insert("port", 0);
    changed.insert("services", QJsonArray{entry});
    const auto replacement = temp.filePath("override.json");
    QVERIFY(writeBytes(replacement, QJsonDocument(changed).toJson(), problem));
    QVERIFY(chooseFile("importCatalog", replacement));
    QTRY_VERIFY(preview() && confirm());
    QVERIFY(!confirm()->isEnabled());
    QVERIFY(screenshot(*preview(), "config-transfer-running-conflict"));
    preview()->reject();
    QTRY_VERIFY(!preview());
    QCOMPARE(overview->item(0, 4)->text(), pid);
    QByteArray afterwards;
    QVERIFY(readBytes(seed.projectConfigPath(live.project), afterwards, problem));
    QCOMPARE(afterwards, original);

    QVERIFY(chooseFile("restoreCatalog", earliest));
    QTRY_VERIFY(preview() && confirm());
    QVERIFY(screenshot(*preview(), "config-transfer-restore"));
    QVERIFY(confirm()->isEnabled());
    preview()->reject();
    QTRY_VERIFY(!preview());
    QCOMPARE(tabs->count(), 4);
    QVERIFY(chooseFile("restoreCatalog", earliest));
    QTRY_VERIFY(preview() && confirm());
    confirmTransfer();
    QTRY_COMPARE_WITH_TIMEOUT(tabs->count(), 1, 20000);
    QTRY_COMPARE(overview->item(0, 4)->text(), pid);
    QVERIFY(isListening());
    QVERIFY(log->toPlainText().contains("fixture listening"));
    const auto saved = temp.filePath("manual-backup.json");
    QVERIFY(chooseFile("backupCatalog", saved, true));
    QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(saved), 20000);
    QVERIFY(readBytes(saved, afterwards, problem));
    QCOMPARE(QJsonDocument::fromJson(afterwards).object().value("format").toString(), QString("pm-config-backup"));
    QVERIFY(operation(Action::Stop));
    operation(Action::Stop)->click();
    QTRY_VERIFY_WITH_TIMEOUT(!queryProcess(fixturePid), 6000);
    fixturePid = 0;

    const auto foreignBackup = qEnvironmentVariable("PMC_TRANSFER_INPUT");
    const auto roundTripBackup = qEnvironmentVariable("PMC_TRANSFER_OUTPUT");
    QCOMPARE(foreignBackup.isEmpty(), roundTripBackup.isEmpty());
    if (!foreignBackup.isEmpty()) {
        QByteArray sourceBytes;
        QVERIFY(readBytes(foreignBackup, sourceBytes, problem));
        const auto source = QJsonDocument::fromJson(sourceBytes).object();
        const auto projects = source.value("projects").toArray().size();
        const auto shared = source.value("shared").toObject().value("services").toArray().size();
        QVERIFY(chooseFile("restoreCatalog", foreignBackup));
        QTRY_VERIFY(preview() && confirm() && confirm()->isEnabled());
        QVERIFY(screenshot(*preview(), "config-transfer-pmg-restore"));
        QTest::mouseClick(confirm(), Qt::LeftButton);
        QTRY_VERIFY_WITH_TIMEOUT(!preview() && transfer->isEnabled(), 20000);
        QTRY_COMPARE_WITH_TIMEOUT(tabs->count(), projects + (shared > 0 ? 1 : 0), 20000);
        for (const auto &entry : source.value("projects").toArray()) {
            const auto name = entry.toObject().value("config").toObject().value("project").toString();
            bool shown = false;
            for (int i = 0; i < tabs->count(); ++i)
                shown |= tabs->tabText(i) == name;
            QVERIFY(shown);
        }
        const auto uiExport = temp.filePath("pmg-roundtrip-export.json");
        QVERIFY(chooseFile("backupCatalog", uiExport, true));
        QTRY_VERIFY_WITH_TIMEOUT(QFileInfo::exists(uiExport), 20000);
        QVERIFY(readBytes(uiExport, afterwards, problem));
        const auto bundle = QJsonDocument::fromJson(afterwards).object();
        QCOMPARE(bundle.value("format").toString(), QString("pm-config-backup"));
        QCOMPARE(bundle.value("projects").toArray().size(), projects);
        QCOMPARE(bundle.value("shared").toObject().value("services").toArray().size(), shared);
        QVERIFY2(writeBytes(roundTripBackup, afterwards, problem), qPrintable(problem));
        qInfo() << "Restored supplied pmg backup and exported a PMC backup through the Qt UI";
    }
}

void UiTests::chooseMavenThreadsForBuild_data()
{
    QTest::addColumn<bool>("literal");
    QTest::newRow("parameter-wrapper") << false;
    QTest::newRow("literal-wrapper") << true;
}

void UiTests::chooseMavenThreadsForBuild()
{
    QFETCH(bool, literal);
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto fixture = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    const auto output = temp.filePath("threads.txt");
    Service service;
    service.id = "thread-fixture";
    service.name = "Thread fixture";
    service.project = "Example";
    service.type = "Java";
    service.layer = 1;
    service.directory = temp.path();
    service.start = {fixture, {"echo"}};
    const auto script = temp.filePath("build wrapper.ps1");
    const auto maven = temp.filePath("mvn.cmd");
    QString writeError;
    const auto parameterWrapper = R"(
param([string] $Maven, [string] $Marker)
$arguments = @('-o', '-B', '-T', '2', '-Dprofile=example', $Marker, 'package')
& $Maven @arguments
$result = $LASTEXITCODE
Start-Sleep -Milliseconds 400
exit $result
)";
    const auto literalWrapper = QByteArray("& '") + QDir::toNativeSeparators(maven).toUtf8() +
        "' -o -B -Dprofile=example -Dlabel=fixture package\r\n"
        "$result = $LASTEXITCODE\r\nStart-Sleep -Milliseconds 400\r\nexit $result\r\n";
    QVERIFY2(writeBytes(script, literal ? literalWrapper : QByteArray(parameterWrapper), writeError), qPrintable(writeError));
    QVERIFY2(writeBytes(maven, literal
                       ? "@echo off\r\nset MAVEN_CMD_LINE_ARGS=%*\r\n>> \"%PMC_TEST_THREADS_OUTPUT%\" echo %MAVEN_ARGS% %MAVEN_CMD_LINE_ARGS%\r\nexit /b 0\r\n"
                       : "@echo off\r\n>> \"%PMC_TEST_THREADS_OUTPUT%\" echo %*\r\nexit /b 0\r\n",
                       writeError), qPrintable(writeError));
    service.build = {"powershell.exe",
                     {"-NoProfile", "-ExecutionPolicy", "Bypass", "-File", script},
                     {{"PMC_TEST_THREADS_OUTPUT", QDir::toNativeSeparators(output)}}};
    if (!literal)
        service.build.arguments += {"-Maven", maven, "-Marker", "-Dlabel=fixture"};
    Store store(temp.path());
    QString error;
    QVERIFY2(store.save({service.project}, {service}, error), qPrintable(error));
    const auto path = store.projectConfigPath(service.project);
    QByteArray original;
    QVERIFY(readBytes(path, original, error));
    auto window = std::make_unique<MainWindow>(temp.path());
    window->resize(1362, 882);
    window->show();
    auto *overview = find<QTableWidget>(window.get(), "overviewTable");
    auto *projectBuild = find<QPushButton>(window.get(), "buildProject");
    QVERIFY(overview && projectBuild && overview->cellWidget(0, 7));
    const auto buttons = overview->cellWidget(0, 7)->findChildren<QPushButton *>();
    const auto build = std::find_if(buttons.cbegin(), buttons.cend(), [](const QPushButton *button) {
        return button->property("action").isValid() && button->property("action").toInt() == int(Action::Build);
    });
    QVERIFY(build != buttons.cend());
    const auto screenshotDirectory = qEnvironmentVariable("PMC_TEST_SCREENSHOT_DIR");
    const auto verifyMore = [&] {
        auto *controls = overview->cellWidget(0, 7);
        auto *more = controls->findChild<QPushButton *>("serviceMore");
        QVERIFY(more);
        QCOMPARE(more->text(), QStringLiteral("更多"));
        QVERIFY(more->width() >= more->minimumWidth());
        QVERIFY2(more->x() >= 0 && more->geometry().right() < controls->width(),
                 qPrintable(QStringLiteral("cell width %1, button x %2, width %3").arg(controls->width()).arg(more->x()).arg(more->width())));
    };
    QCoreApplication::processEvents();
    verifyMore();
    if (!screenshotDirectory.isEmpty())
        QVERIFY(window->grab().save(QDir(screenshotDirectory).filePath("overview-selected.png")));
    const auto choose = [&](QPushButton *button, const QString &expected, const QString &value) {
        QString initial;
        bool captured = true;
        QTimer::singleShot(0, window.get(), [&] {
            if (auto *dialog = qobject_cast<QInputDialog *>(QApplication::activeModalWidget())) {
                initial = dialog->textValue();
                if (expected == "4" && value == "4")
                    captured = screenshot(*dialog, "maven-threads");
                if (value.isEmpty()) {
                    dialog->setTextValue("7");
                    dialog->reject();
                } else {
                    dialog->setTextValue(value);
                    dialog->accept();
                }
            }
        });
        button->click();
        QCoreApplication::processEvents();
        return captured && initial == expected;
    };
    QVERIFY(choose(*build, "4", {}));
    QVERIFY(!QFileInfo::exists(output));
    QVERIFY(choose(*build, "4", "4"));
    verifyMore();
    if (!screenshotDirectory.isEmpty())
        QVERIFY(window->grab().save(QDir(screenshotDirectory).filePath("overview-building.png")));
    const auto recorded = [&] {
        QByteArray data;
        readBytes(output, data, error);
        return data;
    };
    const auto matchesBuilds = [&](std::initializer_list<int> counts, int firstInstall = -1) {
        auto data = recorded();
        data.replace("\r", "");
        data.replace("\"", "");
        QByteArray expected;
        int index = 0;
        for (const auto count : counts) {
            expected += "-T " + QByteArray::number(count) + " -o -B -Dprofile=example -Dlabel=fixture ";
            expected += firstInstall >= 0 && index++ >= firstInstall ? "install\n" : "package\n";
        }
        auto actual = data.split('\n');
        for (auto &line : actual)
            line = line.trimmed();
        return actual.join('\n') == expected;
    };
    QTRY_VERIFY(QFileInfo::exists(output));
    QTRY_VERIFY(matchesBuilds({4}));
    QTRY_VERIFY(projectBuild->isEnabled());
    QVERIFY(choose(projectBuild, "4", "1"));
    QTRY_VERIFY(matchesBuilds({4, 1}));
    QTRY_VERIFY((*build)->isEnabled());
    QVERIFY(choose(*build, "4", "8"));
    QTRY_VERIFY(matchesBuilds({4, 1, 8}));
    QTRY_VERIFY((*build)->isEnabled());
    window.reset();
    window = std::make_unique<MainWindow>(temp.path());
    window->show();
    overview = find<QTableWidget>(window.get(), "overviewTable");
    projectBuild = find<QPushButton>(window.get(), "buildProject");
    QVERIFY(overview && projectBuild);
    auto *reopenedBuild = overview->cellWidget(0, 7)->findChild<QPushButton *>();
    for (auto *control : overview->cellWidget(0, 7)->findChildren<QPushButton *>()) {
        if (control->property("action").isValid() && control->property("action").toInt() == int(Action::Build))
            reopenedBuild = control;
    }
    QVERIFY(choose(projectBuild, "1", {}));
    QVERIFY(choose(reopenedBuild, "8", {}));
    QVERIFY(choose(reopenedBuild, "8", "8"));
    QTRY_VERIFY(matchesBuilds({4, 1, 8, 8}));
    QTRY_VERIFY(reopenedBuild->isEnabled());
    QByteArray persisted;
    QVERIFY(readBytes(path, persisted, error));
    QCOMPARE(persisted, original);
    window.reset();
    service.maven.insert("installLocally", true);
    QVERIFY2(store.save({service.project}, {service}, error), qPrintable(error));
    window = std::make_unique<MainWindow>(temp.path());
    window->show();
    projectBuild = find<QPushButton>(window.get(), "buildProject");
    QVERIFY(projectBuild);
    QVERIFY(choose(projectBuild, "1", "3"));
    QTRY_VERIFY(matchesBuilds({4, 1, 8, 8, 3}, 4));
    QTRY_VERIFY(projectBuild->isEnabled());
    QByteArray wrapperAfterBuild;
    QVERIFY(readBytes(script, wrapperAfterBuild, error));
    QCOMPARE(wrapperAfterBuild, literal ? literalWrapper : QByteArray(parameterWrapper));
}

void UiTests::projectBuildControls()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QApplication::setStyle("Fusion");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto fixture = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    auto port = quint16(0);
    {
        QTcpServer socket;
        QVERIFY(socket.listen(QHostAddress::LocalHost, 0));
        port = socket.serverPort();
    }
    QProcess listener;
    listener.start(fixture, {"serve", QString::number(port)});
    QVERIFY(listener.waitForStarted());
    const auto cleanup = qScopeGuard([&] { listener.kill(); listener.waitForFinished(3000); });
    const auto builds = temp.filePath("build-order.txt");
    const auto lifecycle = temp.filePath("unexpected-lifecycle.txt");
    const auto service = [&](const QString &name, const QString &project, int layer) {
        Service s;
        s.id = name;
        s.name = name;
        s.project = project;
        s.directory = temp.path();
        s.layer = layer;
        s.start = {fixture, {"record", lifecycle, "start-" + name}};
        s.stop = {fixture, {"record", lifecycle, "stop-" + name}};
        s.build = {fixture, {"record", builds, name + '\n'}};
        return s;
    };
    auto frontend = service("Frontend", "Demo", 2);
    auto middleware = service("Middleware", "Demo", 0);
    auto backend = service("Backend", "Demo", 1);
    backend.port = port;
    backend.build.arguments.append("23");
    auto noBuild = service("No build", "Demo", 1);
    noBuild.build = {};
    const auto outside = service("Other front end", "Other", 2);
    auto noBuildProject = service("Unconfigured", "No builds", 2);
    noBuildProject.build = {};
    Store store(temp.path());
    QString error;
    QVERIFY2(store.save({"Demo", "Other", "No builds"},
                        {frontend, backend, noBuild, middleware, outside, noBuildProject}, error), qPrintable(error));
    MainWindow window(temp.path());
    window.resize(1560, 900);
    window.show();
    auto *overview = find<QTableWidget>(&window, "overviewTable");
    auto *tabs = find<QTabBar>(&window, "projects");
    auto *projectBuild = find<QPushButton>(&window, "buildProject");
    auto *summary = find<QLabel>(&window, "projectBuildSummary");
    auto *drawer = find<QPlainTextEdit>(&window, "drawerLog");
    QVERIFY(overview && tabs && projectBuild && summary && drawer);
    QCOMPARE(overview->rowCount(), 4);
    const auto rowNamed = [overview](const QString &name) {
        for (int row = 0; row < overview->rowCount(); ++row) {
            if (overview->item(row, 0)->text() == name)
                return row;
        }
        return -1;
    };
    const auto buildControl = [overview](int row) {
        for (auto *button : overview->cellWidget(row, 7)->findChildren<QPushButton *>()) {
            if (button->property("action").isValid() && button->property("action").toInt() == int(Action::Build))
                return button;
        }
        return static_cast<QPushButton *>(nullptr);
    };
    const auto backRow = rowNamed(backend.name), frontRow = rowNamed(frontend.name);
    const auto midRow = rowNamed(middleware.name), noBuildRow = rowNamed(noBuild.name);
    QVERIFY(backRow >= 0 && frontRow >= 0 && midRow >= 0 && noBuildRow >= 0);
    QTRY_COMPARE(overview->item(backRow, 4)->text().toLongLong(), listener.processId());
    QCOMPARE(overview->item(backRow, 6)->text(), QStringLiteral("外部监听"));
    const auto startedAt = overview->item(backRow, 9)->text();
    QCOMPARE(overview->item(frontRow, 6)->text(), QStringLiteral("已停止"));
    QCOMPARE(overview->item(noBuildRow, 8)->text(), QStringLiteral("未配置"));
    QVERIFY(!buildControl(noBuildRow));
    QVERIFY(buildControl(frontRow));
    QTest::mouseClick(buildControl(frontRow), Qt::LeftButton);
    QTRY_VERIFY(overview->item(frontRow, 8)->text().startsWith(QStringLiteral("成功\n")));
    QCOMPARE(overview->item(frontRow, 6)->text(), QStringLiteral("已停止"));
    QCOMPARE(overview->item(midRow, 8)->text(), QStringLiteral("待构建"));
    QTRY_VERIFY(drawer->toPlainText().contains(QStringLiteral("构建退出码 0")));
    QByteArray ledger;
    QVERIFY(readBytes(builds, ledger, error));
    QCOMPARE(ledger, QByteArray("Frontend\n"));
    QVERIFY(screenshot(window, "build-service"));

    QTest::mouseClick(projectBuild, Qt::LeftButton);
    QVERIFY(summary->text().contains(QStringLiteral("正在构建")));
    QVERIFY(!projectBuild->isEnabled());
    tabs->setCurrentIndex(1);
    QCOMPARE(tabs->tabText(1), QString("Other"));
    QVERIFY(!summary->isVisible());
    QTRY_VERIFY(projectBuild->isEnabled());
    QCOMPARE(overview->item(0, 8)->text(), QStringLiteral("待构建"));
    tabs->setCurrentIndex(0);
    QCOMPARE(summary->text(), QStringLiteral("项目构建完成 · 成功 2 · 失败 1 · 未配置 1"));
    QVERIFY(readBytes(builds, ledger, error));
    QCOMPARE(ledger, QByteArray("Frontend\nMiddleware\nBackend\nFrontend\n"));
    QCOMPARE(overview->item(backRow, 8)->text(), QStringLiteral("失败"));
    QVERIFY(overview->item(backRow, 8)->toolTip().contains(QStringLiteral("构建退出码 23")));
    QCOMPARE(overview->item(backRow, 6)->text(), QStringLiteral("外部监听"));
    QCOMPARE(overview->item(backRow, 4)->text().toLongLong(), listener.processId());
    QCOMPARE(overview->item(backRow, 9)->text(), startedAt);
    QCOMPARE(overview->item(frontRow, 6)->text(), QStringLiteral("已停止"));
    QVERIFY(!QFile::exists(lifecycle));
    overview->setCurrentCell(backRow, 0);
    QTRY_VERIFY(drawer->toPlainText().contains(QStringLiteral("构建退出码 23")));
    QVERIFY(!drawer->toPlainText().contains(QStringLiteral("构建退出码 0")));
    QVERIFY(screenshot(window, "build-project"));

    const auto successTime = overview->item(frontRow, 8)->text();
    MainWindow reopened(temp.path());
    const auto *reopenedOverview = find<QTableWidget>(&reopened, "overviewTable");
    QVERIFY(reopenedOverview);
    QCOMPARE(reopenedOverview->item(frontRow, 8)->text(), successTime);

    tabs->setCurrentIndex(2);
    QTest::mouseClick(projectBuild, Qt::LeftButton);
    QCOMPARE(summary->text(), QStringLiteral("项目构建完成 · 成功 0 · 失败 0 · 未配置 1"));
    QVERIFY(readBytes(builds, ledger, error));
    QCOMPARE(ledger, QByteArray("Frontend\nMiddleware\nBackend\nFrontend\n"));
}

void UiTests::reloadConfiguration()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QApplication::setStyle("Fusion");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto fixture = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    const auto builds = temp.filePath("builds.txt");
    const auto lifecycle = temp.filePath("lifecycle.txt");
    const auto startGate = temp.filePath("allow-listen");
    const auto buildGate = temp.filePath("allow-build");
    const auto stopGate = temp.filePath("allow-stop");
    const auto serviceConfig = temp.filePath("synthetic.conf");
    const auto nginxExe = temp.filePath("nginx.exe");
    const auto nginxMain = temp.filePath("nginx.conf");
    const auto nginxInclude = temp.filePath("routes.conf");
    QString error;
    const auto put = [&](const QString &path, const QByteArray &bytes) {
        return writeBytes(path, bytes, error);
    };
    const auto contents = [](const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray{};
    };
    QVERIFY(QFile::copy(fixture, nginxExe));
    QVERIFY(put(serviceConfig, "synthetic=old\n"));
    QVERIFY(put(nginxMain, "events {} http { include routes.conf; }\n"));
    QVERIFY(put(nginxInclude, "server { listen 127.0.0.1:18012; }\n"));
    quint16 port;
    {
        QTcpServer reserve;
        QVERIFY(reserve.listen(QHostAddress::LocalHost, 0));
        port = reserve.serverPort();
    }
    const auto makeService = [&](const QString &name, const QString &project, int layer) {
        Service s;
        s.id = s.name = name;
        s.project = project;
        s.type = "Native";
        s.directory = temp.path();
        s.layer = layer;
        s.start = {fixture, {"record", lifecycle, "unexpected-start\n"}};
        s.stop = {fixture, {"record", lifecycle, "unexpected-stop\n"}};
        return s;
    };
    auto running = makeService("Backend", "Demo", 1);
    running.port = port;
    running.configFile = serviceConfig;
    running.start = {fixture, {"serve-gated", QString::number(port), startGate}};
    running.stop = {fixture, {"record", lifecycle, "stop-only\n", "0", stopGate}};
    running.build = {fixture, {"record", builds, "backend-old\n", "0", buildGate}};
    auto frontend = makeService("Frontend", "Demo", 2);
    auto unconfigured = makeService("Unconfigured", "Demo", 2);
    auto outside = makeService("Outside", "Other", 2);
    outside.build = {fixture, {"record", builds, "outside\n"}};
    auto shared = makeService("Public old", sharedServicesProject, 0);
    shared.build = {fixture, {"record", builds, "shared\n"}};
    const QStringList projects{"Other", "Demo", sharedServicesProject};
    Store disk(temp.path());
    QVERIFY2(disk.save(projects, {outside, running, frontend, unconfigured, shared}, error), qPrintable(error));
    QVERIFY2(disk.saveNginx(nginxExe, nginxMain, error), qPrintable(error));
    const auto projectPath = disk.projectConfigPath("Demo");
    const auto sharedPath = disk.projectConfigPath(sharedServicesProject);
    MainWindow window(temp.path());
    window.resize(1560, 900);
    window.show();
    auto *overview = find<QTableWidget>(&window, "overviewTable");
    auto *tabs = find<QTabBar>(&window, "projects");
    auto *reload = find<QPushButton>(&window, "reloadConfiguration");
    auto *buildProject = find<QPushButton>(&window, "buildProject");
    auto *summary = find<QLabel>(&window, "projectBuildSummary");
    auto *drawer = find<QPlainTextEdit>(&window, "drawerLog");
    auto *navigation = find<QListWidget>(&window, "navigation");
    auto *editor = find<QPlainTextEdit>(&window, "configEditor");
    auto *preview = find<QPushButton>(&window, "previewConfig");
    auto *newProject = find<QPushButton>(&window, "newProject");
    auto *runtime = window.findChild<Runtime *>();
    QVERIFY(overview && tabs && reload && buildProject && summary && drawer && navigation && editor &&
            preview && newProject && runtime);
    QVERIFY(reload->isVisible() && reload->isEnabled());
    const auto managerPid = QCoreApplication::applicationPid();
    const auto windowId = window.winId();
    tabs->setCurrentIndex(1);
    QCOMPARE(tabs->tabText(tabs->currentIndex()), QString("Demo"));
    const auto control = [overview](int row, Action action) {
        for (auto *button : overview->cellWidget(row, 7)->findChildren<QPushButton *>()) {
            if (button->property("action").isValid() && button->property("action").toInt() == int(action))
                return button;
        }
        return static_cast<QPushButton *>(nullptr);
    };
    const auto clickReload = [reload] { QTest::mouseClick(reload, Qt::LeftButton); };
    const auto dialogReload = [&](QMessageBox::StandardButton button) {
        QString message;
        QTimer answer;
        answer.setSingleShot(true);
        connect(&answer, &QTimer::timeout, &window, [&] {
            auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (!box)
                return;
            message = box->text();
            if (auto *choice = box->button(button))
                choice->click();
            else
                box->reject();
        });
        answer.start(0);
        clickReload();
        return message;
    };
    const auto cleanup = qScopeGuard([&] {
        const auto pid = runtime->status(running).pid;
        if (const auto info = queryProcess(pid); info && pid &&
            QFileInfo(info->executable).canonicalFilePath().compare(QFileInfo(fixture).canonicalFilePath(), Qt::CaseInsensitive) == 0) {
            if (const auto process = ManagedProcess::attach({pid, info->creation, info->executable}))
                process->terminate();
        }
    });
    QVERIFY(control(0, Action::Start) && !control(1, Action::Build));
    QTest::mouseClick(control(0, Action::Start), Qt::LeftButton);
    const auto pid = runtime->status(running).pid;
    QVERIFY(pid > 0);
    const auto child = queryProcess(pid);
    QVERIFY(child && child->creation);
    QVERIFY(runtime->reloadBusy());
    clickReload();
    QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("等待")));
    QCOMPARE(runtime->status(running).pid, pid);
    QVERIFY(put(startGate, "go"));
    QTRY_COMPARE(overview->item(0, 6)->text(), QStringLiteral("运行中"));
    const auto startTime = overview->item(0, 9)->toolTip();
    QVERIFY(!startTime.isEmpty());
    QTRY_VERIFY(drawer->toPlainText().contains("fixture listening"));
    QTest::mouseClick(control(0, Action::Build), Qt::LeftButton);
    QCOMPARE(runtime->status(running).buildState, BuildState::Building);

    running.name = "Backend renamed";
    running.build = {fixture, {"record", builds, "backend-new\n"}};
    frontend.build = {fixture, {"record", builds, "frontend-new\n"}};
    shared.name = "Public renamed";
    const QList<Service> updated{outside, running, frontend, unconfigured, shared};
    const QStringList reordered{sharedServicesProject, "Other", "Demo"};
    QVERIFY2(disk.save(reordered, updated, error), qPrintable(error));
    QVERIFY(put(serviceConfig, "synthetic=new\n"));
    QVERIFY(put(nginxInclude, "server { listen 127.0.0.1:18013; }\n"));
    const auto projectBytes = contents(projectPath);
    const auto sharedBytes = contents(sharedPath);
    clickReload();
    QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("等待")));
    QCOMPARE(overview->item(0, 0)->text(), QString("Backend"));
    QVERIFY(!control(1, Action::Build));
    QCOMPARE(runtime->status(running).pid, pid);
    QVERIFY(put(buildGate, "go"));
    QTRY_COMPARE(runtime->status(running).buildState, BuildState::Succeeded);
    const auto firstBuild = runtime->status(running).builtAt;
    QVERIFY(firstBuild.isValid());
    QCOMPARE(contents(builds), QByteArray("backend-old\n"));
    const auto oldLogs = runtime->logs();

    navigation->setCurrentRow(2);
    editor->setPlainText("synthetic unsaved");
    editor->document()->setModified(true);
    QVERIFY(dialogReload(QMessageBox::No).contains(QStringLiteral("尚未写入")));
    QCOMPARE(editor->toPlainText(), QString("synthetic unsaved"));
    QCOMPARE(tabs->currentIndex(), 1);
    QVERIFY(dialogReload(QMessageBox::Yes).contains(QStringLiteral("尚未写入")));
    QCOMPARE(editor->toPlainText(), QString("synthetic=new\n"));
    QCOMPARE(tabs->currentIndex(), 2);
    QCOMPARE(tabs->tabText(tabs->currentIndex()), QString("Demo"));
    QCOMPARE(contents(projectPath), projectBytes);
    QCOMPARE(contents(sharedPath), sharedBytes);
    navigation->setCurrentRow(0);
    QCOMPARE(overview->item(0, 0)->text(), running.name);
    QCOMPARE(overview->item(0, 4)->text().toUInt(), pid);
    QCOMPARE(overview->item(0, 6)->text(), QStringLiteral("运行中"));
    QCOMPARE(overview->item(0, 9)->toolTip(), startTime);
    QCOMPARE(runtime->status(running).builtAt, firstBuild);
    QVERIFY(std::equal(oldLogs.cbegin(), oldLogs.cend(), runtime->logs().cbegin(), runtime->logs().cend()));
    QVERIFY(control(1, Action::Build) && !control(2, Action::Build));
    QCOMPARE(window.winId(), windowId);
    QCOMPARE(QCoreApplication::applicationPid(), managerPid);
    QVERIFY(screenshot(window, "config-reload-active"));

    tabs->setCurrentIndex(0);
    QCOMPARE(overview->item(0, 0)->text(), shared.name);
    navigation->setCurrentRow(5);
    const auto *routes = find<QTableWidget>(&window, "nginxRoutes");
    const auto *nginxConfig = find<QLineEdit>(&window, "nginxConfig");
    QVERIFY(routes && nginxConfig);
    QCOMPARE(nginxConfig->text(), nginxMain);
    QCOMPARE(routes->rowCount(), 1);
    QCOMPARE(routes->item(0, 1)->text(), QString("18013"));
    QCOMPARE(contents(sharedPath), sharedBytes);
    navigation->setCurrentRow(0);
    tabs->setCurrentIndex(2);

    QVERIFY(put(projectPath, "{ broken"));
    QVERIFY(dialogReload(QMessageBox::Ok).contains("projects/demo/config.json"));
    QCOMPARE(contents(projectPath), QByteArray("{ broken"));
    QCOMPARE(overview->item(0, 0)->text(), running.name);
    QVERIFY(!newProject->isEnabled() && !preview->isEnabled());
    QVERIFY(control(1, Action::Build)->isEnabled());
    QVERIFY(put(projectPath, projectBytes));
    QVERIFY(put(nginxInclude, "server {"));
    QVERIFY(dialogReload(QMessageBox::Ok).contains("routes.conf"));
    QCOMPARE(contents(nginxInclude), QByteArray("server {"));
    QCOMPARE(routes->item(0, 1)->text(), QString("18013"));
    QVERIFY(put(nginxInclude, "server { listen 127.0.0.1:18013; }\n"));

    auto replaced = updated;
    replaced[1].build.program = temp.filePath("missing.exe");
    QVERIFY(disk.save(reordered, replaced, error));
    QVERIFY(dialogReload(QMessageBox::Ok).contains("Backend · build"));
    QCOMPARE(runtime->status(running).builtAt, firstBuild);
    replaced[1] = running;
    replaced[1].start.arguments[1] = "1";
    QVERIFY(disk.save(reordered, replaced, error));
    QVERIFY(dialogReload(QMessageBox::Ok).contains(QStringLiteral("更改运行配置")));
    replaced[1] = running;
    replaced[1].id = "Different ID";
    QVERIFY(disk.save(reordered, replaced, error));
    QVERIFY(dialogReload(QMessageBox::Ok).contains(QStringLiteral("移除此服务或更换服务 ID")));
    replaced.removeAt(1);
    QVERIFY(disk.save(reordered, replaced, error));
    QVERIFY(dialogReload(QMessageBox::Ok).contains(QStringLiteral("移除此服务或更换服务 ID")));
    QCOMPARE(overview->item(0, 4)->text().toUInt(), pid);
    QVERIFY(!QFile::exists(lifecycle));
    QVERIFY(disk.save(reordered, updated, error));
    clickReload();
    QVERIFY(newProject->isEnabled() && preview->isEnabled());
    QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("配置已重新加载")));

    QTest::mouseClick(control(1, Action::Build), Qt::LeftButton);
    QTRY_COMPARE(runtime->status(frontend).buildState, BuildState::Succeeded);
    QCOMPARE(contents(builds), QByteArray("backend-old\nfrontend-new\n"));
    QCOMPARE(runtime->status(running).builtAt, firstBuild);
    QTest::mouseClick(buildProject, Qt::LeftButton);
    QTRY_COMPARE(summary->text(), QStringLiteral("项目构建完成 · 成功 2 · 失败 0 · 未配置 1"));
    QCOMPARE(contents(builds), QByteArray("backend-old\nfrontend-new\nbackend-new\nfrontend-new\n"));
    QCOMPARE(runtime->status(shared).buildState, BuildState::Ready);
    QCOMPARE(runtime->status(outside).buildState, BuildState::Ready);
    QVERIFY(runtime->status(running).builtAt >= firstBuild);
    QCOMPARE(runtime->status(running).startedAt.toLocalTime().toString("yyyy-MM-dd HH:mm:ss t"), startTime);
    QCOMPARE(runtime->status(running).pid, pid);
    QVERIFY(!QFile::exists(lifecycle));
    const auto stillRunning = queryProcess(pid);
    QVERIFY(stillRunning);
    QCOMPARE(stillRunning->creation, child->creation);
    QCOMPARE(window.winId(), windowId);
    QCOMPARE(QCoreApplication::applicationPid(), managerPid);
    qInfo().noquote() << "Synthetic manager PID" << managerPid << "and service PID" << pid
                      << "matched through reload, rejection and builds.";

    auto moved = updated;
    for (auto &service : moved) {
        if (service.project == "Demo")
            service.project = "Renamed demo";
    }
    const QStringList renamed{sharedServicesProject, "Other", "Renamed demo"};
    QVERIFY2(disk.save(renamed, moved, error), qPrintable(error));
    clickReload();
    QCOMPARE(tabs->tabText(tabs->currentIndex()), sharedServicesProject);
    tabs->setCurrentIndex(2);
    QCOMPARE(tabs->tabText(tabs->currentIndex()), QString("Renamed demo"));
    QCOMPARE(overview->item(0, 4)->text().toUInt(), pid);
    QCOMPARE(overview->item(0, 6)->text(), QStringLiteral("运行中"));
    QVERIFY(!QFile::exists(lifecycle));

    QTest::mouseClick(control(0, Action::Stop), Qt::LeftButton);
    QVERIFY(runtime->hasOperations());
    clickReload();
    QVERIFY(window.statusBar()->currentMessage().contains(QStringLiteral("等待")));
    QVERIFY(put(stopGate, "go"));
    QTRY_VERIFY(!runtime->hasOperations() && !runtime->status(running).pid);
    QCOMPARE(contents(lifecycle), QByteArray("stop-only\n"));
    moved.removeAt(1);
    QVERIFY(disk.save(renamed, moved, error));
    clickReload();
    QCOMPARE(overview->rowCount(), 2);
    QVERIFY(!queryProcess(pid));

    QProcess external;
    external.start(fixture, {"serve", QString::number(port)});
    QVERIFY(external.waitForStarted());
    const auto stopExternal = qScopeGuard([&] { external.kill(); external.waitForFinished(3000); });
    auto observer = makeService("Observed", "Renamed demo", 0);
    observer.observe = true;
    observer.port = port;
    observer.start = {};
    observer.stop = {};
    moved.append(observer);
    QVERIFY(disk.save(renamed, moved, error));
    clickReload();
    QTRY_COMPARE(overview->item(0, 6)->text(), QStringLiteral("外部监听"));
    QCOMPARE(overview->item(0, 4)->text().toLongLong(), external.processId());
    auto ambiguous = observer;
    ambiguous.id = "Duplicate listener";
    ambiguous.project = "Other";
    QVERIFY(disk.save(renamed, moved + QList{ambiguous}, error));
    QVERIFY(dialogReload(QMessageBox::Ok).contains(QStringLiteral("现有监听归属可能丢失")));
    QCOMPARE(overview->item(0, 6)->text(), QStringLiteral("外部监听"));
    QCOMPARE(overview->item(0, 4)->text().toLongLong(), external.processId());
    QVERIFY(disk.save(renamed, moved, error));
    clickReload();
    QVERIFY(newProject->isEnabled());
}

void UiTests::reloadReadsLegacyWithoutMigration()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    MainWindow window(temp.path());
    window.show();
    auto *reload = find<QPushButton>(&window, "reloadConfiguration");
    auto *tabs = find<QTabBar>(&window, "projects");
    QVERIFY(reload && tabs);
    const auto legacy = temp.filePath("projects.json");
    const auto pending = temp.filePath("config/pending.json");
    QString error;
    const QByteArray legacyBytes = R"({"version":1,"projects":["Legacy demo"],"services":[]})";
    QVERIFY(writeBytes(legacy, legacyBytes, error));
    QTest::mouseClick(reload, Qt::LeftButton);
    QCOMPARE(tabs->tabText(tabs->currentIndex()), QString("Legacy demo"));
    QVERIFY(!QFileInfo::exists(temp.filePath("config")));
    QVERIFY(QDir().mkpath(temp.filePath("config")));
    const QByteArray journal = R"({"version":1,"changes":{"state.json":{"previous":"","value":{"version":1,"projects":[]}}}})";
    QVERIFY(writeBytes(pending, journal, error));
    QString message;
    QTimer::singleShot(0, &window, [&] {
        if (auto *box = qobject_cast<QMessageBox *>(QApplication::activeModalWidget())) {
            message = box->text();
            box->accept();
        }
    });
    QTest::mouseClick(reload, Qt::LeftButton);
    QVERIFY(message.contains("pending.json"));
    QCOMPARE(tabs->tabText(tabs->currentIndex()), QString("Legacy demo"));
    QByteArray actual;
    QVERIFY(readBytes(pending, actual, error));
    QCOMPARE(actual, journal);
    QVERIFY(!QFileInfo::exists(temp.filePath("config/state.json")));
    QVERIFY(readBytes(legacy, actual, error));
    QCOMPARE(actual, legacyBytes);
}

void UiTests::dockerDesktopControls()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto fixture = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    QVERIFY(QFile::copy(fixture, temp.filePath("docker.exe")));
    const auto previousPath = qgetenv("PATH");
    const auto reset = qScopeGuard([&] {
        qputenv("PATH", previousPath);
        qunsetenv("LOCALPULSE_TEST_DOCKER_STATE");
    });
    qputenv("PATH", QDir::toNativeSeparators(temp.path()).toLocal8Bit() + ";" + previousPath);
    QCOMPARE(QDir::fromNativeSeparators(resolveProgram("docker.exe")), QDir::fromNativeSeparators(temp.filePath("docker.exe")));
    const auto statePath = temp.filePath("docker-state");
    qputenv("LOCALPULSE_TEST_DOCKER_STATE", statePath.toLocal8Bit());
    QString error;
    QVERIFY(writeBytes(statePath, "stopped", error));
    Store store(temp.path());
    QVERIFY(store.save({sharedServicesProject}, {}, error));
    MainWindow window(temp.path());
    window.show();
    auto *state = find<QLabel>(&window, "dockerDesktopStatus");
    auto *start = find<QPushButton>(&window, "startDockerDesktop");
    auto *stop = find<QPushButton>(&window, "stopDockerDesktop");
    QVERIFY(state && start && stop);
    QTRY_VERIFY(start->isEnabled());
    QCOMPARE(state->text(), QStringLiteral("已停止"));
    QTest::mouseClick(start, Qt::LeftButton);
    QTRY_VERIFY(stop->isEnabled());
    QCOMPARE(state->text(), QStringLiteral("运行中"));
    auto response = QMessageBox::Cancel;
    QTimer confirm;
    connect(&confirm, &QTimer::timeout, &window, [&] {
        if (auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget()))
            dialog->button(response)->click();
    });
    confirm.start(30);
    QTest::mouseClick(stop, Qt::LeftButton);
    QCOMPARE(state->text(), QStringLiteral("运行中"));
    response = QMessageBox::Yes;
    QTest::mouseClick(stop, Qt::LeftButton);
    QTRY_VERIFY(start->isEnabled());
    QCOMPARE(state->text(), QStringLiteral("已停止"));
}

void UiTests::localDockerMonitoring()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto fixture = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    const auto docker = temp.filePath("docker.exe");
    const auto proxy = temp.filePath("com.docker.backend.exe");
    const auto scenario = temp.filePath("scenario");
    const auto audit = temp.filePath("audit");
    QVERIFY(QFile::copy(fixture, docker));
    QVERIFY(QFile::copy(fixture, proxy));
    QTcpServer listeners[2], remote, reservation;
    for (auto &listener : listeners)
        QVERIFY(listener.listen(QHostAddress::LocalHost, 0));
    QVERIFY(remote.listen(QHostAddress::LocalHost, 0));
    QVERIFY(reservation.listen(QHostAddress::LocalHost, 0));
    const auto proxyPort = reservation.serverPort();
    reservation.close();
    QProcess backend;
    backend.start(proxy, {"serve", QString::number(proxyPort)});
    QVERIFY(backend.waitForStarted());
    QVERIFY(backend.waitForReadyRead());
    const auto stopBackend = qScopeGuard([&] {
        backend.kill();
        backend.waitForFinished();
    });
    const auto decoy = temp.filePath("remote-context");
    QVERIFY(QDir().mkpath(decoy));
    const auto config = QDir(decoy).filePath("config.json");
    const QByteArray decoyConfig = R"({"currentContext":"synthetic-remote","auths":{"invalid.example":{"auth":"synthetic-token"}}})";
    QString error;
    QVERIFY(writeBytes(config, decoyConfig, error));
    const QHash<QByteArray, QByteArray> environment{
        {"PATH", QDir::toNativeSeparators(temp.path()).toLocal8Bit() + ";" + qgetenv("PATH")},
        {"DOCKER_HOST", "tcp://127.0.0.1:" + QByteArray::number(remote.serverPort())},
        {"DOCKER_CONTEXT", "synthetic-remote"}, {"DOCKER_CONFIG", decoy.toLocal8Bit()},
        {"DOCKER_TLS_VERIFY", "1"}, {"DOCKER_CERT_PATH", decoy.toLocal8Bit()},
        {"PMC_TEST_DOCKER_SCENARIO", scenario.toLocal8Bit()}, {"PMC_TEST_DOCKER_AUDIT", audit.toLocal8Bit()},
        {"LOCALPULSE_TEST_DOCKER_STATE", temp.filePath("desktop-state").toLocal8Bit()}
    };
    QHash<QByteArray, QByteArray> original;
    for (auto it = environment.cbegin(); it != environment.cend(); ++it) {
        original.insert(it.key(), qgetenv(it.key().constData()));
        qputenv(it.key().constData(), it.value());
    }
    const auto reset = qScopeGuard([&] {
        for (auto it = original.cbegin(); it != original.cend(); ++it) {
            if (it.value().isNull())
                qunsetenv(it.key().constData());
            else
                qputenv(it.key().constData(), it.value());
        }
    });
    QVERIFY(writeBytes(QString::fromLocal8Bit(environment["LOCALPULSE_TEST_DOCKER_STATE"]), "running", error));
    QVERIFY(writeBytes(scenario, "mixed", error));
    const auto observed = [](const QString &id, const QString &name, int port) {
        Service service;
        service.id = id;
        service.name = name;
        service.project = sharedServicesProject;
        service.type = "Native";
        service.layer = 0;
        service.port = port;
        service.observe = true;
        return service;
    };
    const auto dockerService = [&](const QString &id, const QString &name, const QStringList &arguments) {
        auto service = observed(id, name, 0);
        service.type = "Docker";
        service.directory = temp.path();
        service.observe = false;
        service.start = {docker, arguments};
        service.stop = {docker, {"stop", "cache-local"}};
        return service;
    };
    const auto nativeA = observed("local-http", QStringLiteral("回环 HTTP"), listeners[0].serverPort());
    const auto nativeB = observed("local-admin", QStringLiteral("回环管理端"), listeners[1].serverPort());
    const auto externalProxy = observed("local-proxy", QStringLiteral("Docker 代理端口"), proxyPort);
    const auto direct = dockerService("cache", QStringLiteral("缓存容器"), {"run", "--rm", "--name=cache-local", "redis:demo"});
    const auto directAlias = dockerService("cache-alias", QStringLiteral("同容器别名"), {"container", "start", "aaaaaaaaaaaa"});
    const auto compose = dockerService("compose-cache", QStringLiteral("Compose 缓存副本"),
        {"compose", "--project-name", "demo", "--file", "compose.yml", "up", "--pull", "never", "cache"});
    const QString secondary = QStringLiteral("隔离项目");
    Store store(temp.path());
    QVERIFY2(store.save({sharedServicesProject, secondary}, {nativeA, nativeB, externalProxy, direct, directAlias, compose}, error),
             qPrintable(error));
    MainWindow window(temp.path(), true);
    window.show();
    QVERIFY(QTest::qWaitForWindowExposed(&window));
    auto *overview = find<QTableWidget>(&window, "overviewTable");
    auto *dockerTable = find<QTableWidget>(&window, "dockerMonitorTable");
    auto *status = find<QLabel>(&window, "dockerMonitorStatus");
    auto *refresh = find<QPushButton>(&window, "dockerRefresh");
    auto *cancel = find<QPushButton>(&window, "dockerCancel");
    auto *open = find<QPushButton>(&window, "openDockerMonitor");
    auto *navigation = find<QListWidget>(&window, "navigation");
    auto *tabs = find<QTabBar>(&window, "projects");
    const auto metric = [&](const char *name) -> QLabel * {
        for (auto *label : window.findChildren<QLabel *>())
            if (label->property("resourceMetric").toString() == name)
                return label;
        return nullptr;
    };
    auto *memory = metric("memory");
    auto *cpu = metric("cpu");
    QVERIFY(overview && dockerTable && status && refresh && cancel && open && navigation && tabs && memory && cpu);
    const auto item = [](QTableWidget *table, const QString &name, int column) -> QString {
        for (int i = 0; i < table->rowCount(); ++i)
            if (table->item(i, 0) && table->item(i, 0)->text() == name && table->item(i, column))
                return table->item(i, column)->text();
        return {};
    };
    const auto usage = [&](const Service &service) { return item(overview, service.name, 5); };
    const auto mib = [](const QString &formatted) { return formatted.section(u' ', 0, 0).toDouble(); };
    QTRY_VERIFY(usage(direct).endsWith("64.0 MiB"));
    QTRY_VERIFY(usage(nativeA).contains('%'));
    QCOMPARE(usage(directAlias), usage(direct));
    QCOMPARE(usage(nativeB), usage(nativeA));
    QCOMPARE(usage(externalProxy), QStringLiteral("— / —"));
    QVERIFY(usage(compose).endsWith("68.0 MiB"));
    QVERIFY(qAbs(mib(memory->text()) - (mib(usage(nativeA).section(" / ", 1)) + 68.0)) < 0.11);
    const auto numericCpu = [](const QString &text) { return text.section('%', 0, 0).toDouble(); };
    QVERIFY(qAbs(numericCpu(cpu->text()) - numericCpu(usage(nativeA)) - numericCpu(usage(direct))) < 0.11);
    QVERIFY(screenshot(window, "pmc-public-service-resources"));
    open->click();
    QTRY_COMPARE(dockerTable->rowCount(), 4);
    QCOMPARE(item(dockerTable, "cache-local", 3), "25.00%");
    QCOMPARE(item(dockerTable, "cache-local", 4), "64.0 MiB / 1.0 GiB");
    QVERIFY(item(dockerTable, "cache-local", 2).contains("healthy"));
    QVERIFY(item(dockerTable, "cache-local", 5).contains("6380"));
    QVERIFY(item(dockerTable, "worker-local", 2).contains(QStringLiteral("已暂停")));
    QCOMPARE(item(dockerTable, "worker-local", 3), "0.00%");
    QCOMPARE(item(dockerTable, "worker-local", 4), QStringLiteral("4.0 MiB / —"));
    QCOMPARE(item(dockerTable, "retired-local", 3), QStringLiteral("—"));
    QVERIFY(item(dockerTable, "job-oneoff", 2).contains("unhealthy"));
    QTest::qWait(100);
    QVERIFY(screenshot(window, "pmc-local-docker"));

    QVERIFY(writeBytes(scenario, "stopped", error));
    refresh->click();
    QTRY_VERIFY(item(dockerTable, "cache-local", 2).contains(QStringLiteral("已停止")));
    QCOMPARE(item(dockerTable, "cache-local", 3), QStringLiteral("—"));
    QCOMPARE(usage(direct), QStringLiteral("— / —"));
    tabs->setCurrentIndex(tabs->currentIndex() == 0 ? 1 : 0);
    QCOMPARE(tabs->tabText(tabs->currentIndex()), secondary);
    QVERIFY(writeBytes(scenario, "removed", error));
    // Wait for the normal polling cycle while another project is selected.
    QTRY_COMPARE_WITH_TIMEOUT(dockerTable->rowCount(), 3, 6500);
    QCOMPARE(item(dockerTable, "cache-local", 0), QString());
    tabs->setCurrentIndex(tabs->currentIndex() == 0 ? 1 : 0);
    QCOMPARE(tabs->tabText(tabs->currentIndex()), sharedServicesProject);
    QCOMPARE(usage(direct), QStringLiteral("— / —"));
    QVERIFY(usage(compose).endsWith("4.0 MiB"));
    listeners[0].close();
    listeners[1].close();
    QTRY_COMPARE(usage(nativeA), QStringLiteral("— / —"));
    QCOMPARE(memory->text(), "4.0 MiB");

    const auto changeScenario = [&](const QByteArray &mode) {
        return writeBytes(scenario, mode, error);
    };
    QVERIFY(changeScenario("partial"));
    refresh->click();
    QTRY_VERIFY(status->text().contains(QStringLiteral("部分采样不可用")));
    QCOMPARE(item(dockerTable, "cache-local", 3), QStringLiteral("—"));
    QCOMPARE(item(dockerTable, "worker-local", 3), "0.00%");
    QVERIFY(changeScenario("stats-failed"));
    refresh->click();
    QTRY_VERIFY(status->text().contains(QStringLiteral("采样失败")));
    QCOMPARE(usage(compose), QStringLiteral("— / —"));
    QVERIFY(changeScenario("list-failed"));
    refresh->click();
    QTRY_VERIFY(status->text().contains(QStringLiteral("列表读取失败")));
    QVERIFY(status->text().contains(QStringLiteral("过期")));
    QVERIFY(changeScenario("denied"));
    refresh->click();
    QTRY_VERIFY(status->text().contains(QStringLiteral("权限")));
    QVERIFY(changeScenario("unavailable"));
    refresh->click();
    QTRY_VERIFY(status->text().contains(QStringLiteral("引擎不可用")));
    QVERIFY(changeScenario("empty"));
    refresh->click();
    QTRY_VERIFY(status->text().contains(QStringLiteral("没有容器")));
    QCOMPARE(dockerTable->rowCount(), 0);

    QVERIFY(changeScenario("hang"));
    refresh->click();
    QTRY_VERIFY_WITH_TIMEOUT(cancel->isEnabled(), 7000);
    QVERIFY(navigation->count() >= 8);
    navigation->setCurrentRow(0);
    QVERIFY(overview->isVisible());
    open->click();
    QVERIFY(cancel->isEnabled());
    cancel->click();
    QTRY_VERIFY(!cancel->isEnabled());
    QVERIFY(status->text().contains(QStringLiteral("已取消")));
    QVERIFY(changeScenario("stats-hang"));
    refresh->click();
    QTRY_COMPARE(dockerTable->rowCount(), 4);
    QTRY_VERIFY_WITH_TIMEOUT(status->text().contains(QStringLiteral("刷新超时")), 9000);
    QCOMPARE(item(dockerTable, "cache-local", 3), QStringLiteral("—"));
    QByteArray operationBytes;
    QVERIFY(readBytes(temp.filePath("operation-history.json"), operationBytes, error));
    const auto operationRows = QJsonDocument::fromJson(operationBytes).object().value("records").toArray();
    QVERIFY(std::any_of(operationRows.cbegin(), operationRows.cend(), [](const auto &row) {
        const auto record = row.toObject();
        return record.value("action") == QStringLiteral("刷新 Docker 容器") &&
            record.value("result") == QStringLiteral("timeout") && record.value("durationMs").toInteger() > 0;
    }));
    QVERIFY(changeScenario("mixed"));
    refresh->click();
    QTRY_COMPARE(item(dockerTable, "cache-local", 3), "25.00%");

    QByteArray decoyAfter, calls;
    QVERIFY(readBytes(config, decoyAfter, error));
    QCOMPARE(decoyAfter, decoyConfig);
    QVERIFY(!remote.hasPendingConnections());
    QVERIFY(readBytes(audit, calls, error));
    QVERIFY(calls.startsWith("ls\nstats\n"));
    for (const auto &call : calls.trimmed().split('\n'))
        QVERIFY(call == "ls" || call == "stats");

    const auto savedProgramFiles = qgetenv("ProgramFiles");
    const auto resetProgramFiles = qScopeGuard([&] { qputenv("ProgramFiles", savedProgramFiles); });
    qputenv("ProgramFiles", decoy.toLocal8Bit());
    qputenv("PATH", decoy.toLocal8Bit());
    refresh->click();
    QTRY_VERIFY(status->text().contains(QStringLiteral("找不到本机 Docker CLI")));
    QCOMPARE(item(dockerTable, "cache-local", 3), QStringLiteral("—"));
}

void UiTests::projectTabOverflow()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Store store(temp.path());
    QStringList names;
    for (int i = 1; i <= 40; ++i)
        names.append(QString("Project %1").arg(i));
    QString error;
    QVERIFY2(store.save(names, {}, error), qPrintable(error));
    MainWindow window(temp.path());
    window.show();
    auto *tabs = find<QTabBar>(&window, "projects");
    QVERIFY(tabs);
    auto *right = find<QToolButton>(tabs, "ScrollRightButton");
    QTRY_VERIFY(right && right->isVisible() && right->isEnabled());
    const auto first = tabs->tabRect(0).left();
    QTest::mouseClick(right, Qt::LeftButton);
    QVERIFY(tabs->tabRect(0).left() < first);
    const auto second = tabs->tabRect(1).center();
    QCOMPARE(tabs->tabAt(second), 1);
    QTest::mouseClick(tabs, Qt::LeftButton, Qt::NoModifier, second);
    QCOMPARE(tabs->currentIndex(), 1);
}

void UiTests::projectStatusIndicators()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto fixture = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    const auto startGate = temp.filePath("start");
    const auto backgroundGate = temp.filePath("background");
    const auto stopGate = temp.filePath("stop");
    const auto healthFile = temp.filePath("health");
    const auto backend = QStringLiteral("后台项目 · A long project name that must fit beside its service counts");
    const auto empty = QStringLiteral("空项目");
    QTcpServer external;
    QVERIFY(external.listen(QHostAddress::LocalHost, 0));
    QTcpServer ports[4];
    for (auto &port : ports)
        QVERIFY(port.listen(QHostAddress::LocalHost, 0));
    const auto managed = [&](const QString &id, const QString &name, const QString &project, int port,
                             const QString &gate = {}) {
        Service service;
        service.id = id;
        service.name = name;
        service.project = project;
        service.type = "Native";
        service.directory = temp.path();
        service.port = port;
        service.start = {fixture, gate.isEmpty() ? QStringList{"serve", QString::number(port)}
                                                : QStringList{"serve-gated", QString::number(port), gate}};
        return service;
    };
    auto api = managed("api", QStringLiteral("API 服务"), "Demo B", ports[0].serverPort());
    api.stop = {fixture, {"record", temp.filePath("stopped"), "stop", "0", stopGate}};
    auto worker = managed("worker", QStringLiteral("工作进程"), "Demo B", ports[1].serverPort());
    worker.type = "Docker";
    worker.requiresPort = external.serverPort();
    worker.start.arguments.append({"--name", healthFile, "--health-cmd", "fixture"});
    worker.stop = {fixture, {"record", temp.filePath("worker-stopped"), "stop"}};
    const auto pending = managed("starting", QStringLiteral("启动中的服务"), "Demo B", ports[2].serverPort(), startGate);
    auto fault = managed("fault", QStringLiteral("故障服务"), "Demo B", 0);
    fault.start = {fixture, {"record", temp.filePath("error"), "error", "23"}};
    const auto stopped = managed("stopped", QStringLiteral("已停止的服务"), "Demo B", 0);
    const auto duplicate = managed("duplicate", QStringLiteral("同端口的服务"), backend, api.port);
    const auto background = managed("background", QStringLiteral("后台启动的服务"), backend, ports[3].serverPort(), backgroundGate);
    auto shared = managed("shared", QStringLiteral("外部观察服务"), sharedServicesProject, external.serverPort());
    shared.observe = true;
    shared.start = {};
    for (auto &port : ports)
        port.close();
    Store store(temp.path());
    QString error;
    QVERIFY(writeBytes(healthFile, "healthy", error));
    QVERIFY2(store.save({"Demo B", sharedServicesProject, backend, empty},
                         {api, worker, pending, fault, stopped, duplicate, background, shared}, error), qPrintable(error));
    MainWindow window(temp.path());
    window.resize(1480, 850);
    window.show();
    auto *runtime = window.findChild<Runtime *>();
    auto *tabs = find<QTabBar>(&window, "projects");
    auto *tree = find<QTreeWidget>(&window, "serviceTree");
    auto *table = find<QTableWidget>(&window, "overviewTable");
    QVERIFY(runtime && tabs && tree && table);
    const auto cleanup = qScopeGuard([&] {
        for (const auto &path : {stopGate, startGate, backgroundGate})
            writeBytes(path, "open", error);
        const QList<Service> managedServices{api, worker, pending, fault, background};
        QElapsedTimer timer;
        timer.start();
        do {
            for (const auto &service : managedServices) {
                const auto status = runtime->status(service);
                if (status.active && !status.busy)
                    runtime->request(service, Action::Stop);
            }
            if (!runtime->hasWork())
                return;
            QTest::qWait(50);
        } while (timer.elapsed() < 5000);
    });
    const auto counts = [&](int index, int ready, int transitioning, int failed, int inactive) {
        const auto tooltip = tabs->tabToolTip(index);
        return tooltip.endsWith(QStringLiteral("绿色 · 运行中 %1\n黄色 · 启动或停止中 %2\n红色 · 异常 %3\n灰色 · 已停止或未确认 %4")
                                .arg(ready).arg(transitioning).arg(failed).arg(inactive));
    };
    const auto action = [&](const Service &service, Action requested) -> QPushButton * {
        for (int row = 0; row < table->rowCount(); ++row) {
            if (table->item(row, 0)->text() != service.name)
                continue;
            for (auto *button : table->cellWidget(row, 7)->findChildren<QPushButton *>()) {
                if (button->property("action").isValid() && button->property("action").toInt() == int(requested))
                    return button;
            }
        }
        return nullptr;
    };
    const auto containsColor = [](const QImage &image, const QRect &area, const QColor &color) {
        for (int y = area.top(); y <= area.bottom(); ++y) {
            for (int x = area.left(); x <= area.right(); ++x) {
                if (image.valid(x, y) && image.pixelColor(x, y) == color)
                    return true;
            }
        }
        return false;
    };
    const auto scaled = [](const QImage &image, const QRect &rect) {
        const auto dpr = image.devicePixelRatio();
        return QRectF(rect.x() * dpr, rect.y() * dpr, rect.width() * dpr, rect.height() * dpr).toAlignedRect();
    };
    const auto node = [&](const Service &service) {
        return tree->findItems(service.name, Qt::MatchExactly | Qt::MatchRecursive).value(0);
    };
    const auto green = QColor("#43d6a4"), yellow = QColor("#f0bd50"), red = QColor("#ff777f"), gray = QColor("#8793a7");
    QCOMPARE(tabs->tabText(1), sharedServicesProject);
    QCOMPARE(table->rowCount(), 5);
    QVERIFY(counts(3, 0, 0, 0, 0));
    QVERIFY(tabs->tabToolTip(3).contains(QStringLiteral("无服务（0）")));
    for (const auto &service : {api, worker, pending, fault}) {
        auto *start = action(service, Action::Start);
        QVERIFY(start && start->isEnabled());
        QTest::mouseClick(start, Qt::LeftButton);
    }
    QTRY_VERIFY(counts(0, 2, 1, 1, 1));
    QVERIFY(counts(1, 0, 0, 0, 1));
    QVERIFY(counts(2, 0, 0, 1, 1));
    QVERIFY(node(api) && node(worker) && node(pending) && node(fault) && node(stopped));
    tree->setCurrentItem(node(api));
    tree->setFocus();
    const auto checkTree = [&] {
        const auto picture = tree->viewport()->grab().toImage();
        return containsColor(picture, scaled(picture, tree->visualItemRect(node(api))), green) &&
               containsColor(picture, scaled(picture, tree->visualItemRect(node(worker))), green) &&
               containsColor(picture, scaled(picture, tree->visualItemRect(node(pending))), yellow) &&
               containsColor(picture, scaled(picture, tree->visualItemRect(node(fault))), red) &&
               containsColor(picture, scaled(picture, tree->visualItemRect(node(stopped))), gray) &&
               containsColor(picture, scaled(picture, tree->visualItemRect(node(api))), QColor("#202e47"));
    };
    QVERIFY(checkTree());
    auto *mainBadge = tabs->tabButton(0, QTabBar::RightSide);
    QVERIFY(mainBadge);
    const auto mixedBadge = mainBadge->grab().toImage();
    for (const auto &color : {green, yellow, red, gray})
        QVERIFY(containsColor(mixedBadge, mixedBadge.rect(), color));
    const auto trailingWidth = qRound(18 * mixedBadge.devicePixelRatio());
    QVERIFY(!containsColor(mixedBadge, QRect(mixedBadge.width() - trailingWidth, 0, trailingWidth,
                                             mixedBadge.height()), gray));
    QVERIFY(tabs->tabRect(2).width() <= 267);
    QVERIFY(screenshot(window, "service-status-mixed"));

    window.resize(window.minimumSize());
    tabs->setFocus();
    QTest::qWait(1100);
    QCOMPARE(tree->currentItem(), node(api));
    QVERIFY(checkTree());
    QVERIFY(tabs->rect().contains(mainBadge->geometry()));
    QVERIFY(screenshot(window, "service-status-narrow-unfocused"));

    tabs->setCurrentIndex(1);
    QCOMPARE(table->rowCount(), 1);
    QVERIFY(node(shared)->toolTip(0).contains(QStringLiteral("就绪状态未确认")));
    tabs->setCurrentIndex(2);
    QCOMPARE(table->rowCount(), 2);
    QVERIFY(node(duplicate)->toolTip(0).contains(QStringLiteral("端口被占用")));
    QTest::mouseClick(action(background, Action::Start), Qt::LeftButton);
    QTRY_VERIFY(counts(2, 0, 1, 1, 0));
    tabs->setCurrentIndex(0);
    tree->setCurrentItem(node(worker));
    tree->setFocus();
    const auto tabGeometry = tabs->tabRect(0);
    const auto before = tree->currentItem();
    auto *focus = window.focusWidget();
    QCOMPARE(focus, tree);
    QVERIFY(writeBytes(backgroundGate, "go", error));
    QTRY_VERIFY(counts(2, 1, 0, 1, 0));
    QCOMPARE(tabs->currentIndex(), 0);
    QCOMPARE(tabs->tabRect(0), tabGeometry);
    QCOMPARE(tree->currentItem(), before);
    QCOMPARE(window.focusWidget(), focus);
    window.resize(1480, 850);
    QTRY_VERIFY(tabs->rect().contains(tabs->tabButton(2, QTabBar::RightSide)->geometry()));
    QVERIFY(screenshot(window, "service-status-background-update"));

    QTest::mouseClick(action(api, Action::Stop), Qt::LeftButton);
    QTRY_VERIFY(counts(0, 1, 2, 1, 1));
    QVERIFY(writeBytes(stopGate, "go", error));
    QTRY_VERIFY(counts(0, 1, 1, 1, 2));
    QTRY_VERIFY(counts(2, 1, 0, 0, 1));
    QVERIFY(writeBytes(startGate, "go", error));
    QTRY_VERIFY(counts(0, 2, 0, 1, 2));

    QVERIFY(writeBytes(healthFile, "unhealthy", error));
    QTRY_VERIFY_WITH_TIMEOUT(counts(0, 1, 0, 2, 2), 8000);
    QVERIFY(runtime->status(worker).active);
    QVERIFY(runtime->status(worker).listeners.contains(runtime->status(worker).pid));
    QVERIFY(writeBytes(healthFile, "healthy", error));
    QTRY_VERIFY_WITH_TIMEOUT(counts(0, 2, 0, 1, 2), 8000);
}

void UiTests::projectTrashDialog()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    Store store(temp.path());
    QString error;
    QVERIFY(store.save({"Demo A", "Demo B"}, {}, error));
    MainWindow window(temp.path());
    window.show();
    auto *tabs = find<QTabBar>(&window, "projects");
    auto *remove = find<QPushButton>(&window, "deleteProject");
    QVERIFY(tabs && remove);
    tabs->setCurrentIndex(1);
    int confirmations = 0;
    bool confirmFinal = false;
    QTimer timer;
    connect(&timer, &QTimer::timeout, &window, [&] {
        auto *message = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
        if (!message)
            return;
        const bool first = message->windowTitle() == QStringLiteral("删除确认");
        ++confirmations;
        message->button(first || confirmFinal ? QMessageBox::Yes : QMessageBox::No)->click();
    });
    timer.start(80);
    remove->click();
    QCOMPARE(confirmations, 2);
    QCOMPARE(tabs->count(), 2);
    confirmFinal = true;
    remove->click();
    timer.stop();
    QCOMPARE(confirmations, 4);
    QCOMPARE(tabs->count(), 1);
    bool available = false;
    bool captured = false;
    QTimer::singleShot(0, &window, [&] {
        if (auto *dialog = find<QDialog>(&window, "trashDialog")) {
            auto *list = find<QListWidget>(dialog, "trashEntries");
            available = list && list->count() == 1 && list->item(0)->text().contains("Demo B");
            if (available) {
                list->setCurrentRow(0);
                captured = screenshot(*dialog, "09-project-trash");
                find<QPushButton>(dialog, "restoreTrash")->click();
            } else {
                dialog->reject();
            }
        }
    });
    find<QPushButton>(&window, "trashButton")->click();
    QVERIFY(available);
    QVERIFY(captured);
    QCOMPARE(tabs->count(), 2);
    QCOMPARE(tabs->tabText(tabs->currentIndex()), QString("Demo B"));
    QVERIFY(store.load(error));
    QVERIFY(store.trash().isEmpty());
}

void UiTests::mysqlSwitch()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QTcpServer external;
    QVERIFY(external.listen(QHostAddress::LocalHost, 0));
    Service local, docker, client;
    local.id = "local";
    local.project = sharedServicesProject;
    local.name = "Local database";
    local.type = "Native";
    local.layer = 0;
    local.port = 3306;
    local.observe = true;
    local.mysqlRole = "local";
    docker = local;
    docker.id = "docker";
    docker.project = "Demo B";
    docker.name = "Docker database";
    docker.type = "Docker";
    docker.port = 13306;
    docker.observe = false;
    docker.mysqlRole = "docker";
    docker.directory = temp.path();
    docker.start = {"docker.exe", {"run"}};
    docker.stop = {"docker.exe", {"stop"}};
    client.id = "client";
    client.project = "Demo B";
    client.name = "Java backend";
    client.port = external.serverPort();
    client.mysqlRole = "client";
    QString error;
    Store store(temp.path());
    QVERIFY(store.save({"Demo B", "Demo A", sharedServicesProject}, {local, docker, client}, error));
    MainWindow window(temp.path());
    window.show();
    auto *mode = find<QComboBox>(&window, "mysqlMode");
    auto *overview = find<QTableWidget>(&window, "overviewTable");
    QVERIFY(mode && overview);
    QCOMPARE(overview->rowCount(), 1);
    QCOMPARE(overview->item(0, 0)->text(), client.name);
    mode->setCurrentIndex(1);
    QCOMPARE(mode->currentData().toString(), QString("local"));
    external.close();
    mode->setCurrentIndex(1);
    QCOMPARE(mode->currentData().toString(), QString("docker"));
    QCOMPARE(overview->rowCount(), 2);
    QCOMPARE(overview->item(0, 0)->text(), docker.name);
    Store reopened(temp.path());
    const auto clientMysqlPort = [&reopened, &client] {
        const auto services = reopened.activeServices();
        const auto match = std::find_if(services.cbegin(), services.cend(),
                                        [&client](const Service &service) { return service.id == client.id; });
        return match == services.cend() ? -1 : match->mysqlPort;
    };
    QVERIFY(reopened.load(error));
    QCOMPARE(reopened.mysqlMode("Demo B"), QString("docker"));
    QCOMPARE(clientMysqlPort(), 13306);
    mode->setCurrentIndex(0);
    QVERIFY(reopened.load(error));
    QCOMPARE(clientMysqlPort(), 3306);
    auto *projects = find<QTabBar>(&window, "projects");
    QVERIFY(projects);
    QCOMPARE(projects->tabText(1), QString("Demo A"));
    projects->setCurrentIndex(1);
    QVERIFY(mode->isHidden());
    auto *nginx = find<QPushButton>(&window, "sharedNginx");
    QVERIFY(nginx && nginx->isHidden());
    projects->setCurrentIndex(2);
    QCOMPARE(overview->rowCount(), 1);
    QCOMPARE(overview->item(0, 0)->text(), local.name);
    QVERIFY(nginx->isVisible());
    find<QLineEdit>(&window, "nginxExecutable")->setText(temp.filePath("nginx.exe"));
    nginx->click();
    QVERIFY(find<QWidget>(&window, "nginxPage")->isVisible());
}

void UiTests::endExternalListener()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    QTcpServer socket;
    QVERIFY(socket.listen(QHostAddress::LocalHost, 0));
    Service service;
    service.id = "external";
    service.project = "Demo";
    service.name = "External development server";
    service.port = socket.serverPort();
    service.observe = true;
    socket.close();

    const auto fixture = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    QProcess process;
    process.start(fixture, {"serve", QString::number(service.port)});
    QVERIFY(process.waitForStarted());
    QVERIFY(process.waitForReadyRead());
    const auto pid = QString::number(process.processId());
    QString error;
    Store store(temp.path());
    QVERIFY2(store.save({service.project}, {service}, error), qPrintable(error));
    MainWindow window(temp.path());
    window.show();
    auto *control = find<QPushButton>(&window, "endExternalProcess");
    QVERIFY(control && control->isVisible());
    QVERIFY(screenshot(window, "external-process"));

    QString displayedTarget;
    const auto choose = [&](QMessageBox::StandardButton response) {
        QTimer::singleShot(0, &window, [&, response] {
            auto *dialog = qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            if (dialog) {
                displayedTarget = dialog->text();
                dialog->button(response)->click();
            }
        });
        QTest::mouseClick(control, Qt::LeftButton);
    };
    choose(QMessageBox::Cancel);
    QVERIFY(displayedTarget.contains("localpulse_fixture.exe"));
    QVERIFY(displayedTarget.contains(pid));
    QVERIFY(displayedTarget.contains(QString::number(service.port)));
    QCOMPARE(process.state(), QProcess::Running);
    choose(QMessageBox::Yes);
    QTRY_COMPARE(process.state(), QProcess::NotRunning);
    QTRY_VERIFY(control->isHidden());
}

void UiTests::workflows()
{
    qputenv("LOCALPULSE_NO_TRAY", "1");
    QApplication::setStyle("Fusion");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    const auto config = temp.filePath("service.env");
    const auto repo = temp.filePath("repo");
    QString error;
    QVERIFY(writeBytes(config, "PROFILE=dev\n", error));
    QVERIFY(QDir().mkpath(repo));
    QVERIFY(gitCommand(repo, {"init", "--initial-branch=main"}));
    QVERIFY(gitCommand(repo, {"-c", "user.name=Fixture", "-c", "user.email=fixture@example.invalid",
                             "commit", "--quiet", "--allow-empty", "-m", "synthetic"}));
    QVERIFY(gitCommand(repo, {"branch", "fixture-alternate"}));
    quint16 port = 0;
    {
        QTcpServer socket;
        QVERIFY(socket.listen(QHostAddress::LocalHost, 0));
        port = socket.serverPort();
    }
    const auto fixture = QDir(QCoreApplication::applicationDirPath()).filePath("localpulse_fixture.exe");
    MainWindow window(temp.path());
    window.show();
    QApplication::processEvents();

    bool added = false;
    QTimer::singleShot(0, &window, [&] {
        auto *dialog = find<QDialog>(&window, "serviceDialog");
        if (!dialog)
            return;
        find<QLineEdit>(dialog, "serviceName")->setText("fixture-service");
        find<QSpinBox>(dialog, "servicePort")->setValue(port);
        find<QLineEdit>(dialog, "serviceDirectory")->setText(temp.path());
        find<QLineEdit>(dialog, "startProgram")->setText(fixture);
        find<QPlainTextEdit>(dialog, "startProgramArgs")->setPlainText("serve\n" + QString::number(port));
        find<QLineEdit>(dialog, "buildProgram")->setText(fixture);
        find<QPlainTextEdit>(dialog, "buildProgramArgs")->setPlainText("record\n" + temp.filePath("fixture-build.txt") + "\nsuccess");
        find<QLineEdit>(dialog, "configFile")->setText(config);
        find<QLineEdit>(dialog, "repository")->setText(repo);
        added = screenshot(*dialog, "06-add-service");
        find<QPushButton>(dialog, "saveService")->click();
        if (dialog->isVisible())
            dialog->reject();
    });
    find<QPushButton>(&window, "addService")->click();
    QVERIFY(added);
    auto *overview = find<QTableWidget>(&window, "overviewTable");
    QCOMPARE(overview->rowCount(), 1);
    Store reloaded(temp.path());
    QVERIFY2(reloaded.load(error), qPrintable(error));
    QCOMPARE(reloaded.services.size(), 1);
    QCOMPARE(reloaded.services.first().port, int(port));
    auto *controls = overview->cellWidget(0, 7);
    const auto control = [controls](Action action) {
        for (auto *candidate : controls->findChildren<QPushButton *>()) {
            if (candidate->property("action").isValid() && candidate->property("action").toInt() == int(action))
                return candidate;
        }
        return static_cast<QPushButton *>(nullptr);
    };
    QVERIFY(control(Action::Start));
    control(Action::Start)->click();
    QTRY_VERIFY_WITH_TIMEOUT(overview->item(0, 4)->text().toUInt() > 0, 7000);
    QTRY_VERIFY(overview->item(0, 5)->text().contains("MiB") && overview->item(0, 5)->text().contains("%"));
    QTRY_VERIFY(overview->item(0, 9)->text().contains(':'));
    QVERIFY(control(Action::Build));
    control(Action::Build)->click();
    QTRY_VERIFY(overview->item(0, 8)->text().contains(':'));
    QTRY_VERIFY(find<QPlainTextEdit>(&window, "drawerLog")->toPlainText().contains("synthetic failure marker"));
    QVERIFY(screenshot(window, "01-overview"));

    auto *nav = find<QListWidget>(&window, "navigation");
    nav->setCurrentRow(1);
    find<QLineEdit>(&window, "logSearch")->setText("synthetic failure");
    find<QComboBox>(&window, "logLevel")->setCurrentIndex(3);
    const auto logs = find<QPlainTextEdit>(&window, "logView")->toPlainText();
    QVERIFY(logs.contains("synthetic failure"));
    QVERIFY(!logs.contains("synthetic warning"));
    QVERIFY(screenshot(window, "02-logs"));

    nav->setCurrentRow(2);
    auto *configEditor = find<QPlainTextEdit>(&window, "configEditor");
    QCOMPARE(configEditor->toPlainText(), QString("PROFILE=dev\n"));
    configEditor->setPlainText("PROFILE=test\n");
    configEditor->document()->setModified(true);
    QVERIFY(screenshot(window, "03-config"));
    bool previewed = false;
    QTimer::singleShot(0, &window, [&] {
        if (auto *dialog = find<QDialog>(&window, "diffDialog")) {
            const auto diff = find<QPlainTextEdit>(dialog, "diffPreview")->toPlainText();
            previewed = diff.contains("- PROFILE=dev") && diff.contains("+ PROFILE=test") &&
                        screenshot(*dialog, "07-config-diff");
            find<QPushButton>(dialog, "confirmConfigWrite")->click();
        }
    });
    find<QPushButton>(&window, "previewConfig")->click();
    QVERIFY(previewed);
    QByteArray saved;
    QVERIFY(readBytes(config, saved, error));
    QCOMPARE(saved, QByteArray("PROFILE=test\n"));

    nav->setCurrentRow(3);
    auto *environment = find<QTableWidget>(&window, "environmentTable");
    QTRY_VERIFY_WITH_TIMEOUT(environment->rowCount() >= 7, 15000);
    auto *baseline = find<QPushButton>(&window, "saveBaseline");
    QTRY_VERIFY(baseline->isEnabled());
    baseline->click();
    QJsonObject snapshot;
    QVERIFY(loadBaseline(temp.path(), reloaded.services.first().project, snapshot, error));
    QVERIFY(!snapshot.isEmpty());
    QVERIFY(screenshot(window, "04-environment"));

    nav->setCurrentRow(4);
    auto *git = find<QTableWidget>(&window, "gitTable");
    QTRY_COMPARE_WITH_TIMEOUT(git->rowCount(), 1, 10000);
    QCOMPARE(git->item(0, 1)->text(), QString("main"));
    QVERIFY(screenshot(window, "05-git"));
    find<QComboBox>(git, "gitBranch")->setCurrentText("fixture-alternate");
    QTimer::singleShot(0, &window, [&] {
        if (auto *confirmation = window.findChild<QMessageBox *>())
            confirmation->button(QMessageBox::Yes)->click();
    });
    find<QPushButton>(git, "switchBranch")->click();
    QTRY_VERIFY_WITH_TIMEOUT(git->item(0, 1) && git->item(0, 1)->text() == "fixture-alternate", 10000);

    bool usedShortcut = false;
    QTimer::singleShot(500, &window, [&] {
        if (auto *dialog = find<QDialog>(&window, "palette")) {
            auto *search = find<QLineEdit>(dialog, "paletteSearch");
            search->setText("fixture-service");
            usedShortcut = find<QListWidget>(dialog, "paletteResults")->count() == 1 &&
                           screenshot(*dialog, "08-command-palette");
            QTest::keyClick(search, Qt::Key_Return);
            if (dialog->isVisible())
                dialog->reject();
        }
    });
    window.activateWindow();
    QApplication::processEvents();
    QTest::keyClick(&window, Qt::Key_K, Qt::ControlModifier);
    QTRY_VERIFY_WITH_TIMEOUT(usedShortcut, 3000);
    QCOMPARE(nav->currentRow(), 0);
    QVERIFY(control(Action::Stop)->isEnabled());
    control(Action::Stop)->click();
    QTRY_VERIFY(!control(Action::Stop)->isEnabled());
    QTRY_COMPARE(overview->item(0, 4)->text(), QStringLiteral("—"));
}

void UiTests::trayLifecycle()
{
    if (!QSystemTrayIcon::isSystemTrayAvailable())
        QSKIP("Windows does not expose a notification area in this session.");
    qunsetenv("LOCALPULSE_NO_TRAY");
    QTemporaryDir temp;
    QVERIFY(temp.isValid());
    MainWindow window(temp.path());
    window.show();
    QTRY_VERIFY(window.isVisible());
    auto *tray = window.findChild<QSystemTrayIcon *>();
    QVERIFY(tray);
    QVERIFY(tray->isVisible());
    window.close();
    QTRY_VERIFY(!window.isVisible());
    QVERIFY(tray->contextMenu());
    QCOMPARE(tray->contextMenu()->actions().size(), 3);
    tray->contextMenu()->actions().first()->trigger();
    QTRY_VERIFY(window.isVisible());
    tray->contextMenu()->actions().at(1)->trigger();
    QVERIFY(window.shouldRestart());
}

QTEST_MAIN(UiTests)
#include "ui_tests.moc"
