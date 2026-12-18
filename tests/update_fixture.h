#pragma once

#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QNetworkRequest>
#include <QTimer>
#include <cstring>

namespace pmc_test {

class FixtureReply final : public QNetworkReply {
public:
    FixtureReply(const QNetworkRequest &request, QByteArray data, bool offline, bool leaveOpen, QObject *parent)
        : QNetworkReply(parent), payload(std::move(data))
    {
        setRequest(request);
        setUrl(request.url());
        open(QIODevice::ReadOnly | QIODevice::Unbuffered);
        QTimer::singleShot(0, this, [this, offline, leaveOpen] {
            if (isFinished())
                return;
            if (offline) {
                setError(HostNotFoundError, "Synthetic offline response");
            } else {
                setAttribute(QNetworkRequest::HttpStatusCodeAttribute, 200);
                emit readyRead();
            }
            if (!leaveOpen && !isFinished()) {
                setFinished(true);
                emit finished();
            }
        });
    }

    qint64 bytesAvailable() const override { return payload.size() - consumed + QNetworkReply::bytesAvailable(); }
    void abort() override { setFinished(true); }

protected:
    qint64 readData(char *destination, qint64 requested) override
    {
        const auto count = std::min<qint64>(requested, payload.size() - consumed);
        if (count == 0)
            return -1;
        std::memcpy(destination, payload.constData() + consumed, count);
        consumed += count;
        return count;
    }

private:
    QByteArray payload;
    qint64 consumed = 0;
};

class FixtureNetwork final : public QNetworkAccessManager {
public:
    QByteArray payload;
    QUrl requested;
    bool offline = false;
    bool leaveOpen = false;

protected:
    QNetworkReply *createRequest(Operation, const QNetworkRequest &request, QIODevice *) override
    {
        requested = request.url();
        return new FixtureReply(request, payload, offline, leaveOpen, this);
    }
};

} // namespace pmc_test
