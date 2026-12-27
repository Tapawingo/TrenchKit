/**
 * @file AbortReply.h
 * @brief Drops a running network request without reporting anything.
 */
#pragma once

#include <QNetworkReply>
#include <QPointer>

/**
 * @brief Clears @p member, then aborts the request it held; @p receiver gets no more signals from it.
 *
 * abort() emits finished() before it returns, so the handler must be disconnected first.
 */
inline void abortReply(QPointer<QNetworkReply> &member, const QObject *receiver) {
    QNetworkReply *reply = member;
    if (!reply) {
        return;
    }
    member = nullptr;
    reply->disconnect(receiver);
    reply->abort();
    reply->deleteLater();
}
