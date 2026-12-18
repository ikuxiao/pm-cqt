#include "update_download.h"

#include <QNetworkProxy>
#include <QNetworkReply>
#include <QNetworkRequest>

#include <utility>

namespace lp {
namespace {

constexpr auto maximumMetadataSize = 512 * 1024;

}

UpdateDownload::UpdateDownload(QObject *parent) : QObject(parent)
{
    network.setProxy(QNetworkProxy::NoProxy);
}

UpdateDownload::UpdateDownload(QNetworkAccessManager &transport, QObject *parent)
    : QObject(parent), transport(&transport)
{
}

void UpdateDownload::check()
{
    if (busy())
        return;
    metadata.clear();
    request(updateReleaseEndpoint(), Stage::Metadata);
}

void UpdateDownload::download(const UpdateRelease &release, const QString &fileName)
{
    if (busy())
        return;
    candidate = release;
    received = 0;
    hash.reset();
    output = std::make_unique<QSaveFile>(fileName);
    if (!output->open(QIODevice::WriteOnly)) {
        fail(QStringLiteral("无法创建本机安装包文件。"));
        return;
    }
    request(candidate.installer, Stage::Asset);
}

void UpdateDownload::request(const QUrl &url, Stage nextStage)
{
    stage = nextStage;
    QNetworkRequest request(url);
    request.setAttribute(QNetworkRequest::RedirectPolicyAttribute, QNetworkRequest::ManualRedirectPolicy);
    request.setAttribute(QNetworkRequest::CacheLoadControlAttribute, QNetworkRequest::AlwaysNetwork);
    request.setRawHeader("User-Agent", "pmc-windows-update");
    request.setTransferTimeout(30000);
    if (stage == Stage::Metadata) {
        request.setRawHeader("Accept", "application/vnd.github+json");
        request.setRawHeader("X-GitHub-Api-Version", "2022-11-28");
    } else {
        request.setRawHeader("Accept-Encoding", "identity");
    }
    reply = transport->get(request);
    reply->setReadBufferSize(128 * 1024);
    connect(reply, &QNetworkReply::readyRead, this, &UpdateDownload::readAvailable);
    connect(reply, &QNetworkReply::finished, this, &UpdateDownload::finished);
}

void UpdateDownload::readAvailable()
{
    if (!reply)
        return;
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (status != 200) {
        reply->readAll();
        return;
    }
    const auto bytes = reply->readAll();
    if (stage == Stage::Metadata) {
        if (bytes.size() > maximumMetadataSize - metadata.size()) {
            fail(QStringLiteral("GitHub 发布信息超过大小限制。"));
            return;
        }
        metadata.append(bytes);
        return;
    }
    if (!output || bytes.size() > candidate.size - received || output->write(bytes) != bytes.size()) {
        fail(QStringLiteral("安装包大小或本机写入结果与预期不符。"));
        return;
    }
    hash.addData(bytes);
    received += bytes.size();
    emit progress(received, candidate.size);
}

void UpdateDownload::finished()
{
    auto *completed = reply;
    readAvailable();
    if (!reply || reply != completed)
        return;
    const int status = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (stage == Stage::Asset && (status == 301 || status == 302 || status == 303 ||
                                  status == 307 || status == 308) && received == 0) {
        const auto url = reply->attribute(QNetworkRequest::RedirectionTargetAttribute).toUrl();
        if (updateAssetRedirectAllowed(url)) {
            std::exchange(reply, nullptr)->deleteLater();
            request(url, Stage::Storage);
            return;
        }
    }
    if (status != 200 || reply->error() != QNetworkReply::NoError) {
        fail(status == 0 ? QStringLiteral("无法连接 GitHub 或验证 HTTPS 证书。")
                         : QStringLiteral("GitHub 请求失败，HTTP %1。").arg(status));
        return;
    }
    if (stage == Stage::Metadata) {
        QString error;
        const auto release = parseUpdateRelease(metadata, error);
        if (!release) {
            fail(error);
            return;
        }
        clear();
        emit checked(*release);
        return;
    }
    if (received != candidate.size || hash.result() != candidate.sha256) {
        fail(QStringLiteral("下载的安装包大小或 SHA-256 校验失败。"));
        return;
    }
    const auto path = output->fileName();
    if (!output->commit()) {
        fail(QStringLiteral("无法保存通过校验的安装包。"));
        return;
    }
    clear();
    emit verified(path);
}

void UpdateDownload::clear()
{
    if (auto *old = std::exchange(reply, nullptr)) {
        disconnect(old, nullptr, this, nullptr);
        if (!old->isFinished())
            old->abort();
        old->deleteLater();
    }
    output.reset();
    metadata.clear();
}

void UpdateDownload::fail(const QString &reason)
{
    clear();
    emit failed(reason);
}

void UpdateDownload::cancel()
{
    if (!busy())
        return;
    clear();
    emit cancelled();
}

}
