/**
 * @file AddModModalContent.h
 * @brief Modal for adding mods via local file, NexusMods URL, or itch.io URL.
 */
#ifndef ADDMODMODALCONTENT_H
#define ADDMODMODALCONTENT_H

#include "common/modals/BaseModalContent.h"
#include "core/utils/CancelToken.h"
#include "core/models/ItchUploadInfo.h"
#include "core/models/NexusFileInfo.h"
#include "views/mod_manager/ModInstallHelper.h"
#include <QString>
#include <QDateTime>

class QEvent;
class ModManager;
class NexusModsClient;
class NexusModsAuth;
class ItchClient;
class ModalManager;
class QPushButton;
class QLabel;
class QProgressBar;

/**
 * @brief Entry-point modal for adding new mods.
 *
 * Presents three paths: File (pak or archive), NexusMods URL, and itch.io URL.
 * Each path opens a sub-modal that collects the required metadata, which is
 * then handed back to this modal for batch processing.
 */
class AddModModalContent : public BaseModalContent {
    Q_OBJECT

public:
    explicit AddModModalContent(ModManager *modManager,
                               NexusModsClient *nexusClient,
                               NexusModsAuth *nexusAuth,
                               ItchClient *itchClient,
                               ModalManager *modalManager,
                               QWidget *parent = nullptr);

signals:
    void modAdded(const QString &modName);

private slots:
    void onFromFileClicked();
    void onFromNexusClicked();
    void onFromItchClicked();
    void processNextFile();

protected:
    void changeEvent(QEvent *event) override;

private:
    /**
     * @brief One file queued for installation and what is known about it.
     */
    struct FileToProcess {
        QString filePath;
        ModInstallHelper::Metadata meta;
        bool downloaded = false; ///< A temporary file of ours, deleted once it has been handled.
    };

    void setupUi();
    void retranslateUi();
    void startProcessingFiles(const QList<FileToProcess> &files);

    ModManager *m_modManager;
    NexusModsClient *m_nexusClient;
    NexusModsAuth *m_nexusAuth;
    ItchClient *m_itchClient;
    ModalManager *m_modalManager;
    QPushButton *m_fromFileButton;
    QPushButton *m_fromNexusButton;
    QPushButton *m_fromItchButton;
    QPushButton *m_cancelButton;
    QLabel *m_processingLabel = nullptr;
    QProgressBar *m_processingProgress = nullptr;
    QList<FileToProcess> m_filesToProcess;
    int m_currentFileIndex = 0;
    bool m_cancelled = false;
    CancelTokenPtr m_activeToken;
};

#endif // ADDMODMODALCONTENT_H
