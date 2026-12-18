#include "window.h"
#include "update_download.h"

#include <QApplication>
#include <QDesktopServices>
#include <QDialog>
#include <QDialogButtonBox>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QLabel>
#include <QPlainTextEdit>
#include <QProcess>
#include <QProgressBar>
#include <QPushButton>
#include <QSettings>
#include <QTemporaryDir>
#include <QVBoxLayout>
#include <windows.h>

namespace {

bool registeredInstall(const QString &directory, const QString &version, bool isolated)
{
    QString key = QStringLiteral("HKEY_CURRENT_USER\\Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\LocalPulse");
    if (isolated) {
        if (!QFile::exists(QDir(directory).filePath(".pmc-isolated")))
            return false;
        key += '-' + QFileInfo(directory).fileName();
    }
    const QSettings registration(key, QSettings::NativeFormat);
    const auto registered = QFileInfo(registration.value("InstallLocation").toString()).canonicalFilePath();
    const auto current = QFileInfo(directory).canonicalFilePath();
    return !registered.isEmpty() && registered.compare(current, Qt::CaseInsensitive) == 0 &&
           registration.value("DisplayVersion").toString() == version;
}

bool runInstallerHandoff(const lp::UpdateRelease &release, const QString &setup, const QString &data,
                         bool isolated, bool listen)
{
    QFile script(":/pmc-update/Apply-Update.ps1");
    if (!script.open(QIODevice::ReadOnly))
        return false;
    const auto source = QString::fromUtf8(script.readAll());
    const auto encoded = QByteArray(reinterpret_cast<const char *>(source.utf16()),
                                    source.size() * qsizetype(sizeof(char16_t))).toBase64();
    wchar_t systemDirectory[MAX_PATH];
    const auto length = GetSystemDirectoryW(systemDirectory, MAX_PATH);
    if (!length || length >= MAX_PATH)
        return false;
    QProcess process;
    process.setProgram(QDir(QString::fromWCharArray(systemDirectory, length))
        .filePath("WindowsPowerShell/v1.0/powershell.exe"));
    process.setArguments({"-NoProfile", "-NonInteractive", "-EncodedCommand", QString::fromLatin1(encoded)});
    auto environment = QProcessEnvironment::systemEnvironment();
    environment.insert("PMC_UPDATE_SETUP", QDir::toNativeSeparators(setup));
    environment.insert("PMC_UPDATE_APPLICATION", QDir::toNativeSeparators(QCoreApplication::applicationFilePath()));
    environment.insert("PMC_UPDATE_DATA", QDir::toNativeSeparators(data));
    environment.insert("PMC_UPDATE_PROCESS", QString::number(QCoreApplication::applicationPid()));
    environment.insert("PMC_UPDATE_CURRENT", QCoreApplication::applicationVersion());
    environment.insert("PMC_UPDATE_VERSION", release.version.toString());
    environment.insert("PMC_UPDATE_HASH", QString::fromLatin1(release.sha256.toHex()));
    environment.insert("PMC_UPDATE_ISOLATED", isolated ? "1" : "0");
    environment.insert("PMC_UPDATE_LISTEN", listen ? "1" : "0");
    process.setProcessEnvironment(environment);
    process.setWorkingDirectory(QDir::tempPath());
    process.setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *parameters) {
        parameters->flags |= CREATE_NO_WINDOW;
    });
    return process.startDetached();
}

}

void MainWindow::checkForUpdates()
{
    lp::UpdateDownload download;
    const bool installed = registeredInstall(QCoreApplication::applicationDirPath(),
                                             QCoreApplication::applicationVersion(), isolatedManager);
    showUpdateDialog(download, installed);
}

void MainWindow::showUpdateDialog(lp::UpdateDownload &download, bool installed)
{
    const auto current = QCoreApplication::applicationVersion();
    const auto currentVersion = QVersionNumber::fromString(current);
    QDialog dialog(this);
    dialog.setObjectName("pmcUpdateDialog");
    dialog.setWindowTitle(QStringLiteral("检查 pmc 更新"));
    dialog.resize(580, 380);
    auto *layout = new QVBoxLayout(&dialog);
    auto *version = new QLabel(QStringLiteral("当前版本 %1").arg(current), &dialog);
    auto *status = new QLabel(QStringLiteral("正在向 GitHub 检查正式版…"), &dialog);
    status->setObjectName("updateStatus");
    status->setWordWrap(true);
    auto *notes = new QPlainTextEdit(&dialog);
    notes->setReadOnly(true);
    auto *progress = new QProgressBar(&dialog);
    progress->hide();
    auto *actions = new QDialogButtonBox(&dialog);
    auto *retry = actions->addButton(QStringLiteral("重新检查"), QDialogButtonBox::ActionRole);
    auto *page = actions->addButton(QStringLiteral("查看发布页面"), QDialogButtonBox::ActionRole);
    auto *install = new QPushButton(QStringLiteral("直接更新"), &dialog);
    install->setProperty("role", "primary");
    install->setDefault(true);
    actions->addButton(install, QDialogButtonBox::ActionRole);
    auto *close = actions->addButton(QStringLiteral("取消"), QDialogButtonBox::RejectRole);
    retry->setObjectName("retryUpdate");
    retry->setEnabled(false);
    page->setEnabled(false);
    install->setObjectName("directUpdate");
    install->setEnabled(false);
    layout->addWidget(version);
    layout->addWidget(status);
    layout->addWidget(notes, 1);
    layout->addWidget(progress);
    layout->addWidget(actions);

    std::optional<lp::UpdateRelease> release;
    QTemporaryDir staging(QDir::temp().filePath("pmc-update-XXXXXX"));
    const auto canInstall = [&] { return release && installed && release->version > currentVersion; };
    const auto recover = [&](const QString &message) {
        status->setText(message);
        progress->hide();
        retry->setEnabled(true);
        page->setEnabled(release.has_value());
        install->setEnabled(canInstall());
        close->setText(QStringLiteral("关闭"));
    };
    connect(close, &QPushButton::clicked, &dialog, &QDialog::reject);
    connect(&dialog, &QDialog::rejected, &download, &lp::UpdateDownload::cancel);
    connect(retry, &QPushButton::clicked, &dialog, [&] {
        if (download.busy())
            return;
        release.reset();
        version->setText(QStringLiteral("当前版本 %1").arg(current));
        notes->clear();
        retry->setEnabled(false);
        page->setEnabled(false);
        install->setEnabled(false);
        close->setText(QStringLiteral("取消"));
        status->setText(QStringLiteral("正在向 GitHub 检查正式版…"));
        download.check();
    });
    connect(&download, &lp::UpdateDownload::checked, &dialog, [&](const lp::UpdateRelease &next) {
        release = next;
        version->setText(QStringLiteral("当前版本 %1    GitHub 正式版 %2").arg(current, next.version.toString()));
        notes->setPlainText(next.notes);
        retry->setEnabled(true);
        page->setEnabled(true);
        install->setEnabled(canInstall());
        close->setText(QStringLiteral("关闭"));
        if (next.version == currentVersion)
            status->setText(QStringLiteral("当前版本与 GitHub 正式版相同。需要重装时，请从发布页面下载同版本安装包。"));
        else if (next.version < currentVersion)
            status->setText(QStringLiteral("当前版本比 GitHub 正式版更新。直接更新不会降级。"));
        else if (!installed)
            status->setText(QStringLiteral("已找到新版本。便携版或未登记的安装请从发布页面下载对应文件后手动更新。"));
        else
            status->setText(QStringLiteral("点击直接更新即可下载、校验并安装。安装后管理端会重新打开。"));
    });
    connect(page, &QPushButton::clicked, &dialog, [&] {
        if (release)
            QDesktopServices::openUrl(release->page);
    });
    connect(install, &QPushButton::clicked, &dialog, [&] {
        if (!canInstall() || download.busy())
            return;
        if (!staging.isValid()) {
            recover(QStringLiteral("无法创建安装包临时目录。"));
            return;
        }
        install->setEnabled(false);
        retry->setEnabled(false);
        page->setEnabled(false);
        progress->setValue(0);
        progress->show();
        close->setText(QStringLiteral("取消"));
        status->setText(QStringLiteral("正在下载并校验 Windows x64 安装包…"));
        download.download(*release, staging.filePath("pmc-Setup-" + release->version.toString() + "-x64.exe"));
    });
    connect(&download, &lp::UpdateDownload::progress, &dialog, [&](qint64 received, qint64 total) {
        progress->setValue(total > 0 ? int(received * 100 / total) : 0);
    });
    connect(&download, &lp::UpdateDownload::failed, &dialog, recover);
    connect(&download, &lp::UpdateDownload::verified, &dialog, [&](const QString &path) {
        if (!canInstall() || !registeredInstall(QCoreApplication::applicationDirPath(), current, isolatedManager)) {
            recover(QStringLiteral("原安装路径或版本已经变更，请重新打开管理端后再检查。"));
            return;
        }
        if (runtime.hasOperations() || dockerDesktopOperation || configTransferWriting || nginxOperation) {
            recover(QStringLiteral("请在当前操作结束后安装更新。"));
            return;
        }
        if (!allowDiscard()) {
            recover(QStringLiteral("安装已取消。"));
            return;
        }
        if (!runInstallerHandoff(*release, path, store.directory(), isolatedManager,
                                 !remoteAddress().isEmpty())) {
            recover(QStringLiteral("无法启动更新交接。"));
            return;
        }
        staging.setAutoRemove(false);
        dialog.accept();
        QApplication::quit();
    });
    download.check();
    dialog.exec();
}
