#pragma once

#include "update_release.h"

#include <QCryptographicHash>
#include <QNetworkAccessManager>
#include <QSaveFile>

#include <memory>

class QNetworkReply;

namespace lp {

class UpdateDownload : public QObject {
    Q_OBJECT
public:
    explicit UpdateDownload(QObject *parent = nullptr);
    explicit UpdateDownload(QNetworkAccessManager &transport, QObject *parent = nullptr);
    bool busy() const { return reply != nullptr; }
    void check();
    void download(const UpdateRelease &release, const QString &fileName);
    void cancel();

signals:
    void checked(const lp::UpdateRelease &release);
    void progress(qint64 received, qint64 total);
    void verified(const QString &fileName);
    void failed(const QString &reason);
    void cancelled();

private:
    enum class Stage { Metadata, Asset, Storage };
    void request(const QUrl &url, Stage stage);
    void readAvailable();
    void finished();
    void clear();
    void fail(const QString &reason);

    QNetworkAccessManager network;
    QNetworkAccessManager *transport = &network;
    QNetworkReply *reply = nullptr;
    Stage stage = Stage::Metadata;
    QByteArray metadata;
    UpdateRelease candidate;
    std::unique_ptr<QSaveFile> output;
    QCryptographicHash hash{QCryptographicHash::Sha256};
    qint64 received = 0;
};

}
