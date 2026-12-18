#pragma once

#include <QByteArray>
#include <QString>
#include <QUrl>
#include <QVersionNumber>

#include <optional>

namespace lp {

struct UpdateRelease {
    QVersionNumber version;
    QString notes;
    QUrl page;
    QUrl installer;
    QByteArray sha256;
    qint64 size = 0;
};

QUrl updateReleaseEndpoint();
std::optional<UpdateRelease> parseUpdateRelease(const QByteArray &json, QString &error);
bool updateAssetRedirectAllowed(const QUrl &url);

}
