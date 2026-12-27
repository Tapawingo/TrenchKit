/**
 * @file NexusFileList.h
 * @brief Prepares the files of a Nexus mod for a selection dialog.
 */
#ifndef NEXUSFILELIST_H
#define NEXUSFILELIST_H

#include "FileSelectionModalContent.h"
#include "core/models/NexusFileInfo.h"
#include <QLocale>
#include <algorithm>

/**
 * @brief Drops archived files and sorts the rest: main files first, newest first within a category.
 */
inline QList<NexusFileInfo> selectableNexusFiles(QList<NexusFileInfo> files) {
    files.removeIf([](const NexusFileInfo &file) { return file.categoryName.toUpper() == "ARCHIVED"; });

    const auto priority = [](const NexusFileInfo &file) {
        static const QStringList order{"MAIN", "UPDATE", "OPTIONAL", "MISCELLANEOUS", "OLD_VERSION"};
        const qsizetype index = order.indexOf(file.categoryName.toUpper());
        return index < 0 ? order.size() : index;
    };
    std::sort(files.begin(), files.end(), [&priority](const NexusFileInfo &a, const NexusFileInfo &b) {
        const qsizetype priorityA = priority(a);
        const qsizetype priorityB = priority(b);
        return priorityA != priorityB ? priorityA < priorityB : a.uploadedTime > b.uploadedTime;
    });
    return files;
}

/**
 * @brief One line per file: name, version, size and category.
 */
inline QList<FileItem> nexusFileItems(const QList<NexusFileInfo> &files) {
    QList<FileItem> items;
    for (const NexusFileInfo &file : files) {
        QString text = file.name;
        if (!file.version.isEmpty()) {
            text += QString(" (v%1)").arg(file.version);
        }
        if (file.sizeBytes > 0) {
            text += QString(" - %1").arg(QLocale().formattedDataSize(file.sizeBytes, 2, QLocale::DataSizeTraditionalFormat));
        }
        if (!file.categoryName.isEmpty()) {
            text += QString(" [%1]").arg(file.categoryName);
        }
        items.append({file.id, text});
    }
    return items;
}

#endif // NEXUSFILELIST_H
