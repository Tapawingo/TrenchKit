/**
 * @file UpdateCleanup.h
 * @brief Removes leftover update artifacts after a successful self-update.
 */
#pragma once

#include <QString>
#include <QStringList>

/**
 * @brief Cleans up temporary files and backup directories left by the updater.
 *
 * Called at application startup to remove any @c .old or @c .bak files that
 * the updater placed alongside the executable during the previous swap.
 */
class UpdateCleanup {
public:
    /**
     * @brief Cleans up in the per-user data folder, where updates are downloaded by default.
     */
    static void run();
    /**
     * @brief Cleans up in the explicitly specified @p appDir.
     */
    static void run(const QString &appDir);
    /**
     * @brief Notes the files of an update, so @c run() can delete them once it is installed.
     *
     * The download folder can be any folder of the user, so only these exact paths may be deleted there.
     */
    static void remember(const QString &archivePath, const QString &stagingDir);
    /**
     * @brief Deletes the files of an installed update; @p leftovers is what @c remember() stored.
     * @returns true when they are gone and can be forgotten.
     */
    static bool removeLeftovers(const QStringList &leftovers);
};
