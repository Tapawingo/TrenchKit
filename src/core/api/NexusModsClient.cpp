#include "NexusModsClient.h"
#include "core/utils/AbortReply.h"
#include "core/utils/NetworkError.h"
#include <QSettings>
#include <QNetworkRequest>
#include <QUrlQuery>
#include <QJsonDocument>
#include <QJsonArray>
#include <QJsonObject>
#include <QFileInfo>

NexusModsClient::NexusModsClient(QObject *parent)
    : QObject(parent)
{
    connect(&m_download, &FileDownload::progress, this, &NexusModsClient::downloadProgress);
    connect(&m_download, &FileDownload::finished, this, &NexusModsClient::downloadFinished);
    connect(&m_download, &FileDownload::failed, this, &NexusModsClient::errorOccurred);
    loadApiKey();
}

bool NexusModsClient::hasApiKey() const {
    return !m_apiKey.isEmpty();
}

void NexusModsClient::setApiKey(const QString &key) {
    m_apiKey = key;
    saveApiKey();
}

void NexusModsClient::clearApiKey() {
    m_apiKey.clear();
    QSettings settings(QStringLiteral("TrenchKit"), QStringLiteral("FoxholeModManager"));
    settings.remove(QStringLiteral("nexus/apiKey"));
}

void NexusModsClient::saveApiKey() {
    QSettings settings(QStringLiteral("TrenchKit"), QStringLiteral("FoxholeModManager"));
    settings.setValue(QStringLiteral("nexus/apiKey"), m_apiKey);
}

void NexusModsClient::loadApiKey() {
    QSettings settings(QStringLiteral("TrenchKit"), QStringLiteral("FoxholeModManager"));
    m_apiKey = settings.value(QStringLiteral("nexus/apiKey")).toString();
}

void NexusModsClient::getModInfo(const QString &modId) {
    abortReply(m_modInfoReply, this);

    QUrl url(QStringLiteral("%1/games/%2/mods/%3.json")
                .arg(API_BASE, GAME_DOMAIN, modId));

    m_modInfoReply = m_nam.get(makeRequest(url));

    connect(m_modInfoReply, &QNetworkReply::finished, this, [this]() {
        if (!m_modInfoReply) {
            return;
        }

        QNetworkReply *reply = m_modInfoReply;
        m_modInfoReply = nullptr;

        const QByteArray body = reply->readAll();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

        if (reply->error() != QNetworkReply::NoError) {
            if (httpStatus == 401) {
                clearApiKey();
                emit errorOccurred(QStringLiteral("Invalid API key. Please authenticate again."));
            } else {
                emit errorOccurred(formatNetworkError(QStringLiteral("Failed to fetch mod info"), reply, body));
            }
            reply->deleteLater();
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(body);
        if (!doc.isObject()) {
            emit errorOccurred(QStringLiteral("Invalid response format from Nexus Mods API"));
            reply->deleteLater();
            return;
        }

        QJsonObject modObj = doc.object();
        QString author = modObj[QStringLiteral("author")].toString();
        QString description = modObj[QStringLiteral("summary")].toString();
        QString version = modObj[QStringLiteral("version")].toString();

        emit modInfoReceived(author, description, version);
        reply->deleteLater();
    });
}

void NexusModsClient::getModFiles(const QString &modId) {
    QUrl url(QStringLiteral("%1/games/%2/mods/%3/files.json")
                .arg(API_BASE, GAME_DOMAIN, modId));

    // Not aborted by the next call: an update check and a dialog may ask for different ids at the same time.
    QNetworkReply *reply = m_nam.get(makeRequest(url));

    connect(reply, &QNetworkReply::finished, this, [this, reply, modId]() {
        const QByteArray body = reply->readAll();
        const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();

        if (reply->error() != QNetworkReply::NoError) {
            if (httpStatus == 401) {
                clearApiKey();
                emit modFilesFailed(modId, QStringLiteral("Invalid API key. Please authenticate again."));
            } else {
                emit modFilesFailed(modId, formatNetworkError(QStringLiteral("Failed to fetch mod files"), reply, body));
            }
            reply->deleteLater();
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(body);
        if (!doc.isObject()) {
            emit modFilesFailed(modId, QStringLiteral("Invalid response format from Nexus Mods API"));
            reply->deleteLater();
            return;
        }

        QJsonObject rootObj = doc.object();
        QJsonArray filesArray = rootObj[QStringLiteral("files")].toArray();
        QList<NexusFileInfo> files;

        for (const QJsonValue &value : filesArray) {
            if (value.isObject()) {
                files.append(NexusFileInfo::fromJson(value.toObject()));
            }
        }

        QJsonArray fileUpdatesArray = rootObj[QStringLiteral("file_updates")].toArray();
        qDebug() << "Found" << fileUpdatesArray.size() << "file_updates entries";

        for (const QJsonValue &updateValue : fileUpdatesArray) {
            if (!updateValue.isObject()) continue;

            QJsonObject updateObj = updateValue.toObject();
            QString oldFileId = QString::number(updateObj[QStringLiteral("old_file_id")].toInt());
            QString newFileId = QString::number(updateObj[QStringLiteral("new_file_id")].toInt());

            if (oldFileId == "0" || newFileId == "0") continue;

            for (NexusFileInfo &file : files) {
                if (file.id == newFileId) {
                    file.fileUpdates.append(qMakePair(oldFileId, newFileId));
                    qDebug() << "  File" << newFileId << "replaces" << oldFileId;
                    break;
                }
            }
        }

        emit modFilesReceived(modId, files);
        reply->deleteLater();
    });
}

void NexusModsClient::getDownloadLink(const QString &modId, const QString &fileId,
                                      const QString &key, const QString &expires) {
    abortReply(m_linkReply, this);

    QUrl url(QStringLiteral("%1/games/%2/mods/%3/files/%4/download_link.json")
                .arg(API_BASE, GAME_DOMAIN, modId, fileId));

    if (!key.isEmpty() && !expires.isEmpty()) {
        QUrlQuery query;
        query.addQueryItem(QStringLiteral("key"), key);
        query.addQueryItem(QStringLiteral("expires"), expires);
        url.setQuery(query);
    }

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
            if (httpStatus == 401) {
                clearApiKey();
                emit errorOccurred(QStringLiteral("Invalid API key. Please authenticate again."));
            } else if (httpStatus == 403) {
                // Parse the error response to check if it's actually a premium requirement
                QJsonDocument errorDoc = QJsonDocument::fromJson(body);
                QString errorMessage = errorDoc.object()[QStringLiteral("message")].toString();

                qDebug() << "403 error from Nexus Mods API. Response body:" << body;
                qDebug() << "Error message:" << errorMessage;

                // Only treat as premium requirement if the error message indicates it
                if (errorMessage.contains("premium", Qt::CaseInsensitive)) {
                    emit errorOccurred(QStringLiteral("PREMIUM_REQUIRED"));
                } else {
                    emit errorOccurred(formatNetworkError(QStringLiteral("Access denied"), reply, body));
                }
            } else {
                emit errorOccurred(formatNetworkError(QStringLiteral("Failed to get download link"), reply, body));
            }
            reply->deleteLater();
            return;
        }

        QJsonDocument doc = QJsonDocument::fromJson(body);
        if (!doc.isArray() || doc.array().isEmpty()) {
            emit errorOccurred(QStringLiteral("No download links available"));
            reply->deleteLater();
            return;
        }

        QString downloadUrl = doc.array().first().toObject()[QStringLiteral("URI")].toString();
        if (downloadUrl.isEmpty()) {
            emit errorOccurred(QStringLiteral("Invalid download link response"));
            reply->deleteLater();
            return;
        }

        emit downloadLinkReceived(downloadUrl);
        reply->deleteLater();
    });
}

void NexusModsClient::downloadFile(const QUrl &url, const QString &savePath) {
    // Not makeRequest(): the key must not go to the file server.
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("TrenchKit/1.0.1"));
    request.setTransferTimeout(30000);
    m_download.start(m_nam, request, savePath);
}

void NexusModsClient::cancelDownload() {
    m_download.cancel();
}

QNetworkRequest NexusModsClient::makeRequest(const QUrl &url) const {
    QNetworkRequest request(url);
    request.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("TrenchKit/1.0.1"));
    request.setRawHeader("apikey", m_apiKey.toUtf8());
    request.setTransferTimeout(30000);
    return request;
}
