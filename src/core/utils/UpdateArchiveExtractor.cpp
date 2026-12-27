#include "UpdateArchiveExtractor.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <archive.h>
#include <archive_entry.h>

bool UpdateArchiveExtractor::extractArchive(const QString &archivePath,
                                           const QString &destDir,
                                           QString *error,
                                           const CancelToken *cancel) {
    QFileInfo archiveInfo(archivePath);
    if (!archiveInfo.exists() || !archiveInfo.isFile()) {
        if (error) {
            *error = "Archive file does not exist.";
        }
        return false;
    }

    struct archive *a = archive_read_new();
    archive_read_support_format_all(a);
    archive_read_support_filter_all(a);

#ifdef _WIN32
    int r = archive_read_open_filename_w(a, reinterpret_cast<const wchar_t *>(archivePath.utf16()), 10240);
#else
    int r = archive_read_open_filename(a, archivePath.toUtf8().constData(), 10240);
#endif
    if (r != ARCHIVE_OK) {
        if (error) {
            *error = QString("Failed to open archive: %1").arg(archive_error_string(a));
        }
        archive_read_free(a);
        return false;
    }

    QDir dir;
    if (!dir.mkpath(destDir)) {
        if (error) {
            *error = "Failed to create destination directory.";
        }
        archive_read_free(a);
        return false;
    }

    struct archive_entry *entry;
    for (;;) {
        if (cancel && cancel->isCancelled()) {
            if (error) {
                *error = "Cancelled.";
            }
            archive_read_free(a);
            return false;
        }
        const int headerResult = archive_read_next_header(a, &entry);
        if (headerResult == ARCHIVE_EOF) {
            break;
        }
        if (headerResult < ARCHIVE_WARN) {
            if (error) {
                *error = QString("Failed to read archive: %1").arg(archive_error_string(a));
            }
            archive_read_free(a);
            return false;
        }

        const char *entryName = archive_entry_pathname(entry);
        if (!entryName) {
            continue;
        }

        const QString entryPath = QString::fromUtf8(entryName).replace(u'\\', u'/');
        const QString cleanPath = QDir::cleanPath(entryPath);
        if (cleanPath.startsWith(QLatin1String("..")) || QDir::isAbsolutePath(cleanPath) || cleanPath.contains(u':')) {
            archive_read_data_skip(a);
            continue;
        }
        const QString outputPath = QDir(destDir).filePath(cleanPath);

        if (archive_entry_filetype(entry) == AE_IFDIR) {
            dir.mkpath(outputPath);
            continue;
        }

        QFileInfo outInfo(outputPath);
        if (!dir.mkpath(outInfo.path())) {
            if (error) {
                *error = "Failed to create output directory.";
            }
            archive_read_free(a);
            return false;
        }

        QFile outFile(outputPath);
        if (!outFile.open(QIODevice::WriteOnly)) {
            if (error) {
                *error = "Failed to write extracted file.";
            }
            archive_read_free(a);
            return false;
        }

        const void *buff = nullptr;
        size_t size = 0;
        int64_t offset = 0;
        int readResult = ARCHIVE_OK;
        qint64 totalWritten = 0;

        while ((readResult = archive_read_data_block(a, &buff, &size, &offset)) == ARCHIVE_OK) {
            if (cancel && cancel->isCancelled()) {
                if (error) {
                    *error = "Cancelled.";
                }
                outFile.close();
                archive_read_free(a);
                return false;
            }
            const qint64 written = outFile.write(static_cast<const char*>(buff),
                                                 static_cast<qint64>(size));
            if (written != static_cast<qint64>(size)) {
                if (error) {
                    *error = "Failed to write extracted file.";
                }
                outFile.close();
                archive_read_free(a);
                return false;
            }
            totalWritten += written;
        }

        if (readResult != ARCHIVE_EOF) {
            if (error) {
                *error = QString("Failed to read archive entry: %1")
                    .arg(archive_error_string(a));
            }
            outFile.close();
            archive_read_free(a);
            return false;
        }

        if (archive_entry_size_is_set(entry) && archive_entry_size(entry) != totalWritten) {
            if (error) {
                *error = QString("Archive entry %1 is incomplete.").arg(cleanPath);
            }
            outFile.close();
            archive_read_free(a);
            return false;
        }

        if (!outFile.flush()) {
            if (error) {
                *error = "Failed to write extracted file.";
            }
            outFile.close();
            archive_read_free(a);
            return false;
        }

#ifndef _WIN32
        // Without this the launcher script and QtWebEngineProcess cannot be started after an update.
        if (archive_entry_perm(entry) & 0100) {
            outFile.setPermissions(outFile.permissions() | QFileDevice::ExeOwner
                                   | QFileDevice::ExeGroup | QFileDevice::ExeOther);
        }
#endif
        outFile.close();
    }

    archive_read_free(a);
    return true;
}
