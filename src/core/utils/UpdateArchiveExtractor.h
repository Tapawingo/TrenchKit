/**
 * @file UpdateArchiveExtractor.h
 * @brief Unpacks a whole archive (app updates and profile archives) into a directory.
 */
#pragma once

#include "CancelToken.h"

#include <QString>

/**
 * @brief Extracts every entry of an archive, unlike @c ArchiveExtractor, which only returns paks.
 */
class UpdateArchiveExtractor {
public:
    /**
     * @brief Extracts @p archivePath into @p destDir.
     * @param error Set to a human-readable message on failure.
     * @param cancel Optional; when it is cancelled the extraction stops and returns false.
     * @returns true on success.
     */
    static bool extractArchive(const QString &archivePath, const QString &destDir, QString *error,
                               const CancelToken *cancel = nullptr);
};
