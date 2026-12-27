/**
 * @file FileDownload.h
 * @brief Saves a file from the internet, shared by the Nexus Mods and itch.io clients.
 */
#ifndef FILEDOWNLOAD_H
#define FILEDOWNLOAD_H

#include <QFile>
#include <QNetworkAccessManager>
#include <QNetworkReply>
#include <QObject>
#include <QPointer>

/**
 * @brief One download at a time; an unfinished file is always deleted.
 */
class FileDownload : public QObject {
    Q_OBJECT

public:
    using QObject::QObject;

    /**
     * @brief Replaces a running download. @p secret is masked in error messages.
     */
    void start(QNetworkAccessManager &network, const QNetworkRequest &request, const QString &savePath,
               const QString &secret = {});
    /**
     * @brief Stops without any signal.
     */
    void cancel();

signals:
    void progress(qint64 received, qint64 total);
    void finished(const QString &savePath);
    void failed(const QString &error);

private:
    void failWrite();

    QPointer<QNetworkReply> m_reply;
    QFile m_file;
};

#endif // FILEDOWNLOAD_H
