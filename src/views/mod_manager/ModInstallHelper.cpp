#include "ModInstallHelper.h"
#include "modals/mod_manager/FileSelectionModalContent.h"
#include "common/modals/MessageModal.h"
#include "common/modals/ModalManager.h"
#include "core/managers/ModManager.h"
#include "core/utils/ArchiveExtractor.h"
#include <QDebug>
#include <QFile>
#include <QFileInfo>

void ModInstallHelper::installFromFile(ModManager *modManager, ModalManager *modalManager,
                                       const QString &filePath, const Metadata &meta,
                                       bool deleteFileWhenDone, QObject *context,
                                       std::function<void(const QStringList &)> onDone,
                                       CancelTokenPtr token) {
    if (!token) {
        token = std::make_shared<CancelToken>();
    }
    qDebug() << "ModInstallHelper::installFromFile" << filePath
             << "name:" << meta.customModName << "author:" << meta.author
             << "nexusModId:" << meta.nexusModId << "itchGameId:" << meta.itchGameId;

    if (!ArchiveExtractor::isArchiveFile(filePath)) {
        // A bare .pak (or something claiming to be one; addModAsync() rejects anything that isn't).
        installPaksSequentially(modManager, modalManager, {filePath}, meta, context, token, {},
            [onDone, filePath, deleteFileWhenDone](const QStringList &installed) {
                if (deleteFileWhenDone) {
                    QFile::remove(filePath);
                }
                onDone(installed);
            });
        return;
    }

    ArchiveExtractor::extractPakFilesAsync(filePath, context,
        [=](const ArchiveExtractor::ExtractResult &result) {
            if (deleteFileWhenDone) {
                QFile::remove(filePath);
            }

            if (result.cancelled) {
                ArchiveExtractor::cleanupTempDir(result.tempDir);
                onDone({});
                return;
            }

            if (!result.success) {
                MessageModal::warning(modalManager, QObject::tr("Error"), result.error);
                ArchiveExtractor::cleanupTempDir(result.tempDir);
                onDone({});
                return;
            }

            if (result.pakFiles.isEmpty()) {
                MessageModal::warning(modalManager, QObject::tr("Error"),
                                      QObject::tr("No .pak files found in archive"));
                ArchiveExtractor::cleanupTempDir(result.tempDir);
                onDone({});
                return;
            }

            const auto finish = [=](const QStringList &installed) {
                ArchiveExtractor::cleanupTempDir(result.tempDir);
                onDone(installed);
            };

            if (result.pakFiles.size() == 1) {
                installPaksSequentially(modManager, modalManager, result.pakFiles, meta, context, token, {},
                                        finish);
                return;
            }

            // The site's name and file name describe the download, not each of several paks in it.
            Metadata pakMeta = meta;
            pakMeta.customModName.clear();
            pakMeta.fileName.clear();

            QStringList fileNames;
            for (const QString &path : result.pakFiles) {
                fileNames.append(QFileInfo(path).fileName());
            }

            auto *fileModal = new FileSelectionModalContent(fileNames, QFileInfo(filePath).fileName(), true);
            QObject::connect(fileModal, &FileSelectionModalContent::accepted, context,
                             [=]() {
                QStringList selectedPaks;
                for (const QString &fileName : fileModal->getSelectedFiles()) {
                    for (const QString &pakPath : result.pakFiles) {
                        if (QFileInfo(pakPath).fileName() == fileName) {
                            selectedPaks.append(pakPath);
                            break;
                        }
                    }
                }
                installPaksSequentially(modManager, modalManager, selectedPaks, pakMeta, context, token, {}, finish);
            });
            QObject::connect(fileModal, &FileSelectionModalContent::rejected, context,
                             [finish]() { finish({}); });

            modalManager->showModal(fileModal);
        }, token);
}

void ModInstallHelper::installPaksSequentially(ModManager *modManager, ModalManager *modalManager,
                                               const QStringList &pakPaths, const Metadata &meta,
                                               QObject *context, const CancelTokenPtr &token,
                                               const QStringList &installedSoFar,
                                               const std::function<void(const QStringList &)> &onDone) {
    if (pakPaths.isEmpty() || token->isCancelled()) {
        onDone(installedSoFar);
        return;
    }

    const QString pakPath = pakPaths.first();
    const QString fileName = QFileInfo(!meta.fileName.isEmpty() ? meta.fileName : pakPath).completeBaseName();
    const QString modName = !meta.customModName.isEmpty() ? meta.customModName : fileName;

    qDebug() << "ModInstallHelper: installing" << pakPath << "name:" << modName << "author:" << meta.author;

    modManager->addModAsync(pakPath, {
            .name = meta.customModName,
            .fileName = meta.fileName,
            .nexusModId = meta.nexusModId,
            .nexusFileId = meta.nexusFileId,
            .nexusUrl = meta.nexusUrl,
            .author = meta.author,
            .description = meta.description,
            .version = meta.version,
            .itchGameId = meta.itchGameId,
            .itchUrl = meta.itchUrl,
            .uploadDate = meta.uploadDate
        }, context, [=, rest = pakPaths.mid(1)](bool added) {
        if (!added && !token->isCancelled()) {
            MessageModal::warning(modalManager, QObject::tr("Error"),
                                  QObject::tr("Failed to add mod: %1").arg(modName));
        }
        installPaksSequentially(modManager, modalManager, rest, meta, context, token,
                                added ? installedSoFar + QStringList{modName} : installedSoFar, onDone);
    }, token);
}
