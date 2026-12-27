#include "ItchClient.h"
#include "core/utils/AbortReply.h"
#include "core/utils/NetworkError.h"
#include <QSettings>
#include <QStringList>
#include <QNetworkRequest>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QFileInfo>

namespace {
const QString kInvalidKey = QStringLiteral("Invalid API key. Please authenticate again.");
}

QString ItchClient::responseError(const QJsonObject &body) {
    QStringList errors;
    for (const QJsonValue &error : body[QStringLiteral("errors")].toArray()) {
        errors.append(error.toString());
    }
    return errors.contains(QStringLiteral("invalid key")) ? kInvalidKey : errors.join(QStringLiteral(", "));
}

ItchClient::ItchClient(QObject *parent)
    : QObject(parent)
{
    connect(&m_download, &FileDownload::progress, this, &ItchClient::downloadProgress);
    connect(&m_download, &FileDownload::finished, this, &ItchClient::downloadFinished);
    connect(&m_download, &FileDownload::failed, this, &ItchClient::errorOccurred);
    loadApiKey();
}

bool ItchClient::hasApiKey() const {
    return !m_apiKey.isEmpty();
}

void ItchClient::setApiKey(const QString &key) {
    m_apiKey = key;
    saveApiKey();
}

void ItchClient::clearApiKey() {
    m_apiKey.clear();
    QSettings settings(QStringLiteral("TrenchKit"), QStringLiteral("FoxholeModManager"));
    settings.remove(QStringLiteral("itch/apiKey"));
}

void ItchClient::saveApiKey() {
    QSettings settings(QStringLiteral("TrenchKit"), QStringLiteral("FoxholeModManager"));
    settings.setValue(QStringLiteral("itch/apiKey"), m_apiKey);
}

void ItchClient::loadApiKey() {
    QSettings settings(QStringLiteral("TrenchKit"), QStringLiteral("FoxholeModManager"));
    m_apiKey = settings.value(QStringLiteral("itch/apiKey")).toString();
}

void ItchClient::getGameId(const QString &creator, const QString &gameName) {
    abortReply(m_gameIdReply, this);

    // data.json is public, no auth required
    QUrl url(QStringLiteral("https://%1.itch.io/%2/data.json").arg(creator, gameName));

    m_gameIdReply = m_nam.get(makeRequest(url, false));

    connect(m_gameIdReply, &QNetworkReply::finished, this, [this]() {
        if (!m_gameIdReply) {
            return;
        }

        QNetworkReply *reply = m_gameIdReply;
        m_gameIdReply = nullptr;

        const QByteArray body = reply->readAll();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

        if (reply->error() != QNetworkReply::NoError) {
            if (httpStatus == 404) {
                emit errorOccurred(QStringLiteral("Game not found. Check URL and try again."));
            } else {
                emit errorOccurred(formatNetworkError(QStringLiteral("Failed to fetch game ID"), reply, body, m_apiKey));
            }
            reply->deleteLater();
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(body);
        if (!doc.isObject()) {
            emit errorOccurred(QStringLiteral("Invalid response format from itch.io"));
            reply->deleteLater();
            return;
        }

        QJsonObject gameObj = doc.object();

        if (!gameObj.contains("id")) {
            emit errorOccurred(QStringLiteral("Unable to find game ID in response"));
            reply->deleteLater();
            return;
        }

        QString gameId = QString::number(gameObj["id"].toInt());
        QString title = gameObj["title"].toString();

        // Creators are under "authors" (an array), not a "user" object.
        QStringList authorNames;
        if (gameObj.contains("authors") && gameObj["authors"].isArray()) {
            for (const QJsonValue &value : gameObj["authors"].toArray()) {
                const QString name = value.toObject()[QStringLiteral("name")].toString();
                if (!name.isEmpty()) {
                    authorNames.append(name);
                }
            }
        }
        QString author = authorNames.join(QStringLiteral(", "));

        emit gameIdReceived(gameId, title, author);
        reply->deleteLater();
    });
}

void ItchClient::getGameUploads(const QString &gameId) {
    QUrl url(QStringLiteral("%1/%2/game/%3/uploads")
                .arg(API_BASE, m_apiKey, gameId));

    // Not aborted by the next call: an update check and a dialog may ask for different ids at the same time.
    QNetworkReply *reply = m_nam.get(makeRequest(url));

    connect(reply, &QNetworkReply::finished, this, [this, reply, gameId]() {
        const QByteArray body = reply->readAll();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

        if (reply->error() != QNetworkReply::NoError) {
            if (httpStatus == 401 || httpStatus == 403) {
                clearApiKey();
                emit uploadsFailed(gameId, kInvalidKey);
            } else {
                emit uploadsFailed(gameId, formatNetworkError(QStringLiteral("Failed to fetch uploads"), reply, body, m_apiKey));
            }
            reply->deleteLater();
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(body);
        if (!doc.isObject()) {
            emit uploadsFailed(gameId, QStringLiteral("Invalid response format from itch.io"));
            reply->deleteLater();
            return;
        }

        QJsonObject rootObj = doc.object();
        if (const QString error = responseError(rootObj); !error.isEmpty()) {
            if (error == kInvalidKey) {
                clearApiKey();
            }
            emit uploadsFailed(gameId, error);
            reply->deleteLater();
            return;
        }

        QJsonArray uploadsArray = rootObj["uploads"].toArray();
        QList<ItchUploadInfo> uploads;

        for (const QJsonValue &value : uploadsArray) {
            if (value.isObject()) {
                uploads.append(ItchUploadInfo::fromJson(value.toObject()));
            }
        }

        emit uploadsReceived(gameId, uploads);
        reply->deleteLater();
    });
}

void ItchClient::getDownloadLink(const QString &uploadId) {
    abortReply(m_linkReply, this);

    QUrl url(QStringLiteral("%1/%2/upload/%3/download")
                .arg(API_BASE, m_apiKey, uploadId));

    m_linkReply = m_nam.get(makeRequest(url));

    connect(m_linkReply, &QNetworkReply::finished, this, [this]() {
        if (!m_linkReply) {
            return;
        }

        QNetworkReply *reply = m_linkReply;
        m_linkReply = nullptr;

        const QByteArray body = reply->readAll();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

        if (reply->error() != QNetworkReply::NoError) {
            if (httpStatus == 401 || httpStatus == 403) {
                clearApiKey();
                emit errorOccurred(kInvalidKey);
            } else {
                emit errorOccurred(formatNetworkError(QStringLiteral("Failed to get download link"), reply, body, m_apiKey));
            }
            reply->deleteLater();
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(body);
        if (!doc.isObject()) {
            emit errorOccurred(QStringLiteral("Invalid response format from itch.io"));
            reply->deleteLater();
            return;
        }

        QJsonObject linkObj = doc.object();
        if (const QString error = responseError(linkObj); !error.isEmpty()) {
            if (error == kInvalidKey) {
                clearApiKey();
            }
            emit errorOccurred(error);
            reply->deleteLater();
            return;
        }

        if (!linkObj.contains("url")) {
            emit errorOccurred(QStringLiteral("Download URL not found in response"));
            reply->deleteLater();
            return;
        }

        QString downloadUrl = linkObj["url"].toString();
        emit downloadLinkReceived(downloadUrl);
        reply->deleteLater();
    });
}

void ItchClient::downloadFile(const QUrl &url, const QString &savePath) {
    m_download.start(m_nam, makeRequest(url, false), savePath, m_apiKey);
}

void ItchClient::cancelDownload() {
    m_download.cancel();
}

QNetworkRequest ItchClient::makeRequest(const QUrl &url, bool useAuth) const {
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("TrenchKit/1.0.1"));
    request.setTransferTimeout(30000);

    if (useAuth && !m_apiKey.isEmpty()) {
        // itch.io API uses Bearer token authentication
        request.setRawHeader("Authorization", QString("Bearer %1").arg(m_apiKey).toUtf8());
    }

    return request;
}
