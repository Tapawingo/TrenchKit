/**
 * @file NetworkError.h
 * @brief Turns a failed network request into a message for the user and the log.
 */
#pragma once

#include <QNetworkReply>
#include <QString>
#include <QStringList>

/**
 * @brief Joins @p context, the HTTP status, Qt's error text and the start of @p body.
 *
 * Qt's text contains the URL, so pass a key that is part of it as @p secret to have it masked.
 */
inline QString formatNetworkError(const QString &context, const QNetworkReply *reply, const QByteArray &body,
                                  const QString &secret = {}) {
    QStringList parts{context};
    const int httpStatus = reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
    if (httpStatus > 0) {
        parts << QStringLiteral("HTTP %1").arg(httpStatus);
    }
    const QString error = reply->errorString().trimmed();
    if (!error.isEmpty()) {
        parts << error;
    }
    const QString snippet = QString::fromUtf8(body.left(200)).simplified();
    if (!snippet.isEmpty()) {
        parts << QStringLiteral("Response: %1").arg(snippet);
    }

    QString message = parts.join(QStringLiteral(" - "));
    if (!secret.isEmpty()) {
        message.replace(secret, QStringLiteral("***"));
    }
    return message;
}
