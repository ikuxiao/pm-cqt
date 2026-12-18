#include "update_release.h"
#include "update_download.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFile>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QSignalSpy>
#include <QTemporaryDir>
#include <QTimer>
#include <QTest>
#include "update_fixture.h"

namespace {

using pmc_test::FixtureNetwork;

QJsonObject sourceRelease()
{
    const auto installer = QJsonObject{
        {"name", "pmc-Setup-0.3.9-x64.exe"},
        {"state", "uploaded"},
        {"browser_download_url", "https://github.com/ikuxiao/pm-cqt/releases/download/v0.3.9/pmc-Setup-0.3.9-x64.exe"},
        {"size", 1024},
        {"digest", "sha256:" + QString(64, 'a')}
    };
    return {{"tag_name", "v0.3.9"}, {"draft", false}, {"prerelease", false},
            {"assets", QJsonArray{installer}}, {"body", "Synthetic release notes"}};
}

}

class UpdateTests : public QObject {
    Q_OBJECT
private slots:
    void trustedRelease();
    void invalidRelease();
    void downloadRedirect();
    void assetVerificationAndCancellation();
    void offlineCheck();
    void liveRelease();
};

void UpdateTests::trustedRelease()
{
    QString error;
    const auto release = lp::parseUpdateRelease(QJsonDocument(sourceRelease()).toJson(), error);
    QVERIFY2(release.has_value(), qPrintable(error));
    QCOMPARE(release->version, QVersionNumber(0, 3, 9));
    QCOMPARE(release->notes, QString("Synthetic release notes"));
    QCOMPARE(release->size, 1024);
    QCOMPARE(release->sha256, QByteArray(32, char(0xaa)));
    QCOMPARE(lp::updateReleaseEndpoint().host(), QString("api.github.com"));
}

void UpdateTests::invalidRelease()
{
    QString error;
    auto release = sourceRelease();
    release["tag_name"] = "v0.3.9-beta";
    QVERIFY(!lp::parseUpdateRelease(QJsonDocument(release).toJson(), error));
    release = sourceRelease();
    release["draft"] = true;
    QVERIFY(!lp::parseUpdateRelease(QJsonDocument(release).toJson(), error));
    release = sourceRelease();
    auto asset = release.value("assets").toArray().first().toObject();
    release["assets"] = QJsonArray{asset, asset};
    QVERIFY(!lp::parseUpdateRelease(QJsonDocument(release).toJson(), error));
    asset["browser_download_url"] = "https://example.invalid/pmc-Setup-0.3.9-x64.exe";
    release["assets"] = QJsonArray{asset};
    QVERIFY(!lp::parseUpdateRelease(QJsonDocument(release).toJson(), error));
    release = sourceRelease();
    asset = release.value("assets").toArray().first().toObject();
    asset.remove("digest");
    release["assets"] = QJsonArray{asset};
    QVERIFY(!lp::parseUpdateRelease(QJsonDocument(release).toJson(), error));
}

void UpdateTests::downloadRedirect()
{
    const auto path = QString("/github-production-release-asset-2e65be/example?temporary=synthetic");
    QVERIFY(lp::updateAssetRedirectAllowed(QUrl("https://release-assets.githubusercontent.com" + path)));
    QVERIFY(!lp::updateAssetRedirectAllowed(QUrl("http://release-assets.githubusercontent.com" + path)));
    QVERIFY(!lp::updateAssetRedirectAllowed(QUrl("https://release-assets.githubusercontent.com:444" + path)));
    QVERIFY(!lp::updateAssetRedirectAllowed(QUrl("https://example.invalid" + path)));
    QVERIFY(!lp::updateAssetRedirectAllowed(QUrl("https://user@release-assets.githubusercontent.com" + path)));
}

void UpdateTests::assetVerificationAndCancellation()
{
    FixtureNetwork network;
    network.payload = "synthetic installer";
    QString error;
    auto asset = lp::parseUpdateRelease(QJsonDocument(sourceRelease()).toJson(), error);
    QVERIFY(asset.has_value());
    asset->size = network.payload.size();
    asset->sha256 = QCryptographicHash::hash(network.payload, QCryptographicHash::Sha256);
    QTemporaryDir directory;
    QVERIFY(directory.isValid());
    const auto filename = directory.filePath("setup.exe");

    lp::UpdateDownload download(network);
    QSignalSpy verified(&download, &lp::UpdateDownload::verified);
    QSignalSpy failed(&download, &lp::UpdateDownload::failed);
    QSignalSpy cancelled(&download, &lp::UpdateDownload::cancelled);
    QSignalSpy progress(&download, &lp::UpdateDownload::progress);
    network.leaveOpen = true;
    download.download(*asset, filename);
    QTRY_VERIFY(!progress.isEmpty());
    QCOMPARE(network.requested, asset->installer);
    QVERIFY(download.busy());
    download.cancel();
    QCOMPARE(cancelled.size(), 1);
    QVERIFY(!download.busy() && !QFile::exists(filename));

    network.leaveOpen = false;
    network.payload[0] = 'X';
    download.download(*asset, filename);
    QTRY_COMPARE(failed.size(), 1);
    QVERIFY(verified.isEmpty() && !QFile::exists(filename));

    network.payload[0] = 's';
    download.download(*asset, filename);
    QTRY_COMPARE(verified.size(), 1);
    QFile installer(filename);
    QVERIFY(installer.open(QIODevice::ReadOnly));
    QCOMPARE(installer.readAll(), network.payload);
}

void UpdateTests::offlineCheck()
{
    FixtureNetwork network;
    network.offline = true;
    lp::UpdateDownload download(network);
    QSignalSpy failed(&download, &lp::UpdateDownload::failed);
    download.check();
    QTRY_COMPARE(failed.size(), 1);
    QCOMPARE(network.requested, lp::updateReleaseEndpoint());
    QVERIFY(!download.busy());
}

void UpdateTests::liveRelease()
{
    if (!qEnvironmentVariableIsSet("PMC_VERIFY_LIVE_GITHUB"))
        QSKIP("Live GitHub verification is opt-in.");
    lp::UpdateDownload downloader;
    std::optional<lp::UpdateRelease> release;
    QString failure;
    connect(&downloader, &lp::UpdateDownload::checked, this, [&](const auto &result) { release = result; });
    connect(&downloader, &lp::UpdateDownload::failed, this, [&](const auto &message) { failure = message; });
    downloader.check();
    QTRY_VERIFY_WITH_TIMEOUT(release.has_value() || !failure.isEmpty(), 35000);
    QVERIFY2(release.has_value(), qPrintable(failure));
    QVERIFY(release->version >= QVersionNumber(0, 3, 7));
    QCOMPARE(release->installer.host(), QString("github.com"));
    QCOMPARE(release->sha256.size(), 32);
    qInfo() << "Verified official pm-cqt release" << release->version.toString();
}

QTEST_GUILESS_MAIN(UpdateTests)
#include "update_tests.moc"
