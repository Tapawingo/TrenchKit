/**
 * @file ItchUploadList.h
 * @brief Prepares the uploads of an itch.io page for a selection dialog.
 */
#ifndef ITCHUPLOADLIST_H
#define ITCHUPLOADLIST_H

#include "FileSelectionModalContent.h"
#include "core/models/ItchUploadInfo.h"
#include <QLocale>

/**
 * @brief One line per upload: name, size and date.
 */
inline QList<FileItem> itchUploadItems(const QList<ItchUploadInfo> &uploads) {
    QList<FileItem> items;
    for (const ItchUploadInfo &upload : uploads) {
        QString text = upload.filename;
        if (!upload.displayName.isEmpty()) {
            text = upload.displayName + QString(" (%1)").arg(upload.filename);
        }
        if (upload.sizeBytes > 0) {
            text += QString(" - %1").arg(QLocale().formattedDataSize(upload.sizeBytes, 2, QLocale::DataSizeTraditionalFormat));
        }
        if (upload.createdAt.isValid()) {
            text += QString(" [%1]").arg(upload.createdAt.toString("yyyy-MM-dd"));
        }
        items.append({upload.id, text});
    }
    return items;
}

#endif // ITCHUPLOADLIST_H
