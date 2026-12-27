#include "FileDownload.h"
#include "core/utils/AbortReply.h"
#include "core/utils/NetworkError.h"

void FileDownload::start(QNetworkAccessManager &network, const QNetworkRequest &request, const QString &savePath,
                         const QString &secret) {
    cancel();

    m_file.setFileName(savePath);
    if (!m_file.open(QIODevice::WriteOnly)) {
        emit failed(QStringLiteral("Failed to create file: ") + savePath);
        return;
    }

    m_reply = network.get(request);
    connect(m_reply, &QNetworkReply::downloadProgress, this, &FileDownload::progress);

    connect(m_reply, &QNetworkReply::readyRead, this, [this]() {
        if (!m_reply || !m_file.isOpen()) {
            return;
        }
        const QByteArray data = m_reply->readAll();
        if (m_file.write(data) != data.size()) {
            failWrite();
        }
    });

    connect(m_reply, &QNetworkReply::finished, this, [this, savePath, secret]() {
        if (!m_reply) {
            return;
        }

        QNetworkReply *reply = m_reply;
        m_reply = nullptr;
        reply->deleteLater();

        if (reply->error() != QNetworkReply::NoError) {
            m_file.close();
            QFile::remove(savePath);
            emit failed(formatNetworkError(QStringLiteral("Download failed"), reply, {}, secret));
            return;
        }

        const QByteArray rest = reply->readAll();
        if (m_file.write(rest) != rest.size() || !m_file.flush()) {
            failWrite();
            return;
        }
        m_file.close();
        emit finished(savePath);
    });
}

void FileDownload::cancel() {
    abortReply(m_reply, this);

    if (m_file.isOpen()) {
        m_file.close();
        m_file.remove();
    }
}

void FileDownload::failWrite() {
    const QString message = QStringLiteral("Failed to write the download: %1").arg(m_file.errorString());
    cancel();
    emit failed(message);
}
