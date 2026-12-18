#pragma once

#include "runtime.h"
#include "docker_monitor.h"
#include "remote.h"
#include "operation_history.h"
#include "workspace.h"
#include <QMainWindow>
#include <functional>

class QCloseEvent;
class QComboBox;
class QLabel;
class QLineEdit;
class QListWidget;
class QPlainTextEdit;
class QPushButton;
class QStackedWidget;
class QSystemTrayIcon;
class QTabBar;
class QTableWidget;
class QTreeWidget;

namespace lp { class UpdateDownload; }

class MainWindow : public QMainWindow {
public:
    explicit MainWindow(const QString &dataDirectory, bool loopbackOnly = false);
    bool shouldRestart() const { return restartManager; }
    bool startRemoteListener(QString &error);
    QString remoteAddress() const { return remoteListener.address(); }
protected:
    void closeEvent(QCloseEvent *event) override;
private:
    enum Page { Overview, Logs, Config, Environment, Git, Nginx, Remote, Docker, Operations };
    QWidget *overviewPage();
    QWidget *logsPage();
    QWidget *configPage();
    QWidget *environmentPage();
    QWidget *gitPage();
    QWidget *nginxPage();
    QWidget *remotePage();
    QWidget *dockerPage();
    QWidget *operationsPage();
    void renderOperations();
    void tickOperations();
    QWidget *dockerDesktopControls();
    void setDockerMonitoring();
    void renderDocker();
    QWidget *logDrawer();
    void navigate(Page page);
    void rebuild();
    void reloadConfiguration();
    void selectConfigTransfer(bool restore);
    void exportConfigBackup();
    void reviewConfigTransfer(const QString &path, bool restore);
    void applyTransferredCatalog(lp::Store candidate);
    void updateConfigActions();
    void updateStatus();
    void select(const QString &id);
    QList<lp::Service> services() const;
    lp::Service service(const QString &id) const;
    lp::Service selection() const;
    void addProject();
    void removeProject();
    void openTrash();
    void showProject(const QString &name);
    bool confirmArchive(const QString &name);
    void editService(lp::Service entry = {});
    void editCommands(const QString &id);
    void removeService(const lp::Service &entry);
    bool persist(const QStringList &projects, const QList<lp::Service> &entries,
                 const QString &action, const QString &target);
    void batch(lp::Action action);
    void switchMysql(const QString &mode);
    void scanListeners();
    void applyLogs();
    void openLogs(const QString &id);
    void openLogHistory();
    void loadSelectedConfig();
    bool allowDiscard();
    void previewConfig(bool restore);
    void scanEnvironment(bool manual = false);
    void renderEnvironment();
    void refreshGit(bool manual = false);
    void changeBranch(const lp::GitState &state, const QString &branch);
    void palette();
    void checkForUpdates();
    void showUpdateDialog(lp::UpdateDownload &download, bool installed);
    friend class UiTests;
    void exitApp(bool restart = false);
    void say(const QString &message);
    void error(const QString &message);

    lp::Store store;
    lp::OperationHistory operationHistory;
    lp::Runtime runtime;
    lp::DockerMonitor dockerMonitor;
    lp::RemoteListener remoteListener;
    lp::RemoteClient remoteClient;
    QString activeProject, selected, boundId, boundPath;
    QList<lp::Service> projectBuild;
    QHash<QString, QString> projectBuildSummaries;
    bool canSave = true, envBusy = false, gitBusy = false, restartManager = false;
    bool drawerAll = false, configReady = false;
    bool dockerDesktopOperation = false, nginxOperation = false;
    bool configTransferBusy = false, configTransferWriting = false;
    bool isolatedManager = false;
    std::function<void(const QList<lp::NginxRoute> &, quint32, bool)> applyNginxConfiguration;
    lp::ConfigFile openedConfig;
    lp::Environment currentEnvironment;
    QList<lp::LogEntry> lastLogView, lastDrawerView;
    bool environmentReady = false;
    QHash<QString, lp::GitState> gitStates;
    QListWidget *navigation = nullptr, *bindings = nullptr;
    QTreeWidget *tree = nullptr;
    QTabBar *project = nullptr;
    QComboBox *mysql = nullptr, *logScope = nullptr, *logLevel = nullptr;
    QLineEdit *logSearch = nullptr;
    QPlainTextEdit *logView = nullptr, *drawerView = nullptr, *configEditor = nullptr;
    QTableWidget *overview = nullptr, *environment = nullptr, *gitTable = nullptr;
    QTableWidget *dockerTable = nullptr;
    QTableWidget *operationTable = nullptr;
    QLabel *operationStatus = nullptr, *operationWarning = nullptr;
    quint64 dockerRefreshOperation = 0;
    QLabel *dockerStatus = nullptr, *dockerSample = nullptr;
    QPushButton *dockerRefresh = nullptr, *dockerCancel = nullptr;
    QStackedWidget *pages = nullptr;
    QWidget *drawer = nullptr;
    QLabel *metrics[4]{}, *empty = nullptr, *configPath = nullptr, *envSummary = nullptr, *drawerScope = nullptr;
    QLabel *buildSummary = nullptr;
    QList<QPushButton *> batchButtons;
    QPushButton *projectBuildButton = nullptr;
    QPushButton *envScan = nullptr, *envSave = nullptr, *gitRefresh = nullptr, *errorJump = nullptr;
    QPushButton *configSave = nullptr, *configRestore = nullptr, *configReload = nullptr;
    QPushButton *configTransfer = nullptr;
    QPushButton *sharedNginx = nullptr;
    QWidget *sharedDocker = nullptr;
    QSystemTrayIcon *tray = nullptr;
};
