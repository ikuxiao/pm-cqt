#include "update_release.h"

#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QRegularExpression>

namespace lp {
namespace {

constexpr auto repository = "ikuxiao/pm-cqt";
constexpr auto maximumInstallerSize = 256 * 1024 * 1024;

bool cleanHttpsUrl(const QUrl &url)
{
    return url.isValid() && url.scheme() == "https" && url.port(443) == 443 &&
           url.userInfo().isEmpty() && !url.authority().contains('@') && !url.hasFragment();
}

}

QUrl updateReleaseEndpoint()
{
    return QUrl("https://api.github.com/repos/" + QString::fromLatin1(repository) + "/releases/latest");
}

std::optional<UpdateRelease> parseUpdateRelease(const QByteArray &json, QString &error)
{
    error.clear();
    QJsonParseError parseError;
    const auto document = QJsonDocument::fromJson(json, &parseError);
    if (parseError.error != QJsonParseError::NoError || !document.isObject()) {
        error = QStringLiteral("GitHub 返回的发布信息无法解析。");
        return {};
    }
    const auto release = document.object();
    const auto tag = release.value("tag_name").toString();
    static const QRegularExpression versionPattern(
        QStringLiteral(R"(\Av(?:0|[1-9][0-9]{0,4})\.(?:0|[1-9][0-9]{0,4})\.(?:0|[1-9][0-9]{0,4})\z)"));
    if (!versionPattern.match(tag).hasMatch() || release.value("draft") != QJsonValue(false) ||
        release.value("prerelease") != QJsonValue(false)) {
        error = QStringLiteral("GitHub 返回的发布信息缺少正式版本。");
        return {};
    }

    UpdateRelease result;
    result.version = QVersionNumber::fromString(tag.mid(1));
    result.notes = release.value("body").toString().left(12000);
    const QString releaseBase = "https://github.com/" + QString::fromLatin1(repository) + "/releases/";
    result.page = QUrl(releaseBase + "tag/" + tag);
    const QString assetName = "pmc-Setup-" + result.version.toString() + "-x64.exe";
    const QUrl assetUrl(releaseBase + "download/" + tag + '/' + assetName);
    static const QRegularExpression shaPattern(QStringLiteral(R"(\Asha256:([0-9a-fA-F]{64})\z)"));
    for (const auto &value : release.value("assets").toArray()) {
        const auto asset = value.toObject();
        if (asset.value("name").toString() != assetName)
            continue;
        const auto size = asset.value("size").toInteger();
        const auto digest = shaPattern.match(asset.value("digest").toString());
        if (!result.installer.isEmpty() || asset.value("state").toString() != "uploaded" ||
            asset.value("browser_download_url").toString() != assetUrl.toString() ||
            size <= 0 || size > maximumInstallerSize || !digest.hasMatch()) {
            error = QStringLiteral("Windows x64 安装程序的地址、大小或 SHA-256 无法核对。");
            return {};
        }
        result.installer = assetUrl;
        result.size = size;
        result.sha256 = QByteArray::fromHex(digest.captured(1).toLatin1());
    }
    if (result.installer.isEmpty()) {
        error = QStringLiteral("该版本没有可校验的 Windows x64 安装程序。");
        return {};
    }
    return result;
}

bool updateAssetRedirectAllowed(const QUrl &url)
{
    return cleanHttpsUrl(url) && url.host() == "release-assets.githubusercontent.com" &&
           url.path().startsWith("/github-production-release-asset-") &&
           !url.path().contains("/../") && !url.path().contains("/./");
}

}
