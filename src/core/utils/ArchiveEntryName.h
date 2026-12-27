/**
 * @file ArchiveEntryName.h
 * @brief Reads the name of an archive entry as Unicode.
 */
#pragma once

#include <QString>
#include <QStringDecoder>
#include <archive_entry.h>

/**
 * @brief Returns the path of @p entry inside its archive, or an empty string if it cannot be read.
 *
 * On Windows libarchive returns no or a code page name when the stored Unicode name does not fit the C locale;
 * the wide name is right then. Names without a stated encoding are usually raw UTF-8 and only the narrow one keeps them.
 */
inline QString archiveEntryName(archive_entry *entry) {
    if (const char *name = archive_entry_pathname(entry)) {
#ifdef _WIN32
        QStringDecoder utf8(QStringDecoder::Utf8);
        const QString decoded = utf8(QByteArrayView(name));
        if (!utf8.hasError()) {
            return decoded;
        }
#else
        return QString::fromUtf8(name);
#endif
    }
#ifdef _WIN32
    if (const wchar_t *name = archive_entry_pathname_w(entry)) {
        return QString::fromWCharArray(name);
    }
#endif
    return QString();
}
