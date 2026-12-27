/**
 * @file ModInstallHelper.h
 * @brief Installs a downloaded file (pak or archive) as a new mod, handling extraction.
 */
#ifndef MODINSTALLHELPER_H
#define MODINSTALLHELPER_H

#include "core/utils/CancelToken.h"
#include <QString>
#include <QStringList>
#include <QDateTime>
#include <functional>

class ModManager;
class ModalManager;
class QObject;

/// @brief Turns one downloaded file into an installed mod via @c ModManager::addModAsync().
/// Used by every way of adding a mod: the Add Mod dialog, drag and drop, and the in-app browser.
class ModInstallHelper {
public:
    /// Optional metadata to attach to the new mod; all fields are optional.
    struct Metadata {
        QString customModName; ///< Name shown in the list; empty derives it from the file name.
        QString fileName;      ///< Name in storage; empty keeps the name of the pak.
        QString nexusModId;
        QString nexusFileId;
        QString nexusUrl;
        QString author;
        QString description;
        QString version;
        QString itchGameId;
        QString itchUrl;
        QDateTime uploadDate;
    };

    /// @brief Installs @p filePath (a .pak or archive) as a new mod; @p onDone receives the
    /// names of the installed mods once finished, only while @p context is alive.
    /// @p deleteFileWhenDone removes @p filePath after. Cancelling @p token stops unpacking and copying.
    static void installFromFile(ModManager *modManager, ModalManager *modalManager,
                                const QString &filePath, const Metadata &meta,
                                bool deleteFileWhenDone, QObject *context,
                                std::function<void(const QStringList &)> onDone,
                                CancelTokenPtr token = {});

private:
    ModInstallHelper() = delete;

    static void installPaksSequentially(ModManager *modManager, ModalManager *modalManager,
                                        const QStringList &pakPaths, const Metadata &meta,
                                        QObject *context, const CancelTokenPtr &token,
                                        const QStringList &installedSoFar,
                                        const std::function<void(const QStringList &)> &onDone);
};

#endif // MODINSTALLHELPER_H
