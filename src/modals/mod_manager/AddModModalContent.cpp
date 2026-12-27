#include "AddModModalContent.h"
#include "NexusDownloadModalContent.h"
#include "ItchDownloadModalContent.h"
#include "common/modals/MessageModal.h"
#include "common/modals/ModalManager.h"
#include "core/managers/ModManager.h"
#include "core/api/NexusModsClient.h"
#include "core/api/NexusModsAuth.h"
#include "core/api/ItchClient.h"
#include "core/utils/ArchiveExtractor.h"
#include "core/utils/Theme.h"
#include <QEvent>
#include <QPushButton>
#include <QVBoxLayout>
#include <QFileDialog>
#include <QFileInfo>
#include <QFile>
#include <QLabel>
#include <QProgressBar>
#include <QTimer>
#include <QCoreApplication>

AddModModalContent::AddModModalContent(ModManager *modManager,
                                       NexusModsClient *nexusClient,
                                       NexusModsAuth *nexusAuth,
                                       ItchClient *itchClient,
                                       ModalManager *modalManager,
                                       QWidget *parent)
    : BaseModalContent(parent)
    , m_modManager(modManager)
    , m_nexusClient(nexusClient)
    , m_nexusAuth(nexusAuth)
    , m_itchClient(itchClient)
    , m_modalManager(modalManager)
{
    setTitle(tr("Add Mod"));
    setupUi();
    setPreferredSize(QSize(350, 280));

    // Closing the modal stops whatever is unpacking or copying in the background.
    connect(this, &BaseModalContent::rejected, this, [this]() {
        m_cancelled = true;
        if (m_activeToken) {
            m_activeToken->cancel();
        }
        // The file being installed is deleted by the running job, the downloads behind it here.
        for (int i = m_currentFileIndex + (m_activeToken ? 1 : 0); i < m_filesToProcess.size(); ++i) {
            if (m_filesToProcess[i].downloaded) {
                QFile::remove(m_filesToProcess[i].filePath);
            }
        }
    });

    if (!m_modManager) {
        m_fromFileButton->setEnabled(false);
        m_fromNexusButton->setEnabled(false);
        m_fromItchButton->setEnabled(false);
    } else {
        m_fromNexusButton->setEnabled(m_nexusClient && m_nexusAuth);
        m_fromItchButton->setEnabled(m_itchClient);
    }
}

void AddModModalContent::setupUi() {
    bodyLayout()->setSpacing(16);

    m_fromFileButton = new QPushButton(tr("From File"), this);
    m_fromFileButton->setMinimumHeight(40);
    m_fromFileButton->setCursor(Qt::PointingHandCursor);
    connect(m_fromFileButton, &QPushButton::clicked, this, &AddModModalContent::onFromFileClicked);
    bodyLayout()->addWidget(m_fromFileButton);

    m_fromNexusButton = new QPushButton(tr("From Nexus Mods"), this);
    m_fromNexusButton->setMinimumHeight(40);
    m_fromNexusButton->setCursor(Qt::PointingHandCursor);
    connect(m_fromNexusButton, &QPushButton::clicked, this, &AddModModalContent::onFromNexusClicked);
    bodyLayout()->addWidget(m_fromNexusButton);

    m_fromItchButton = new QPushButton(tr("From itch.io"), this);
    m_fromItchButton->setMinimumHeight(40);
    m_fromItchButton->setCursor(Qt::PointingHandCursor);
    connect(m_fromItchButton, &QPushButton::clicked, this, &AddModModalContent::onFromItchClicked);
    bodyLayout()->addWidget(m_fromItchButton);

    bodyLayout()->addStretch();

    m_cancelButton = new QPushButton(tr("Cancel"), this);
    m_cancelButton->setCursor(Qt::PointingHandCursor);
    connect(m_cancelButton, &QPushButton::clicked, this, &AddModModalContent::reject);
    footerLayout()->addWidget(m_cancelButton);

    retranslateUi();
}

void AddModModalContent::changeEvent(QEvent *event) {
    if (event->type() == QEvent::LanguageChange) {
        retranslateUi();
    }
    BaseModalContent::changeEvent(event);
}

void AddModModalContent::retranslateUi() {
    setTitle(tr("Add Mod"));
    m_fromFileButton->setText(tr("From File"));
    m_fromNexusButton->setText(tr("From Nexus Mods"));
    m_fromItchButton->setText(tr("From itch.io"));
    m_cancelButton->setText(tr("Cancel"));
}

void AddModModalContent::onFromFileClicked() {
    QStringList filePaths = QFileDialog::getOpenFileNames(
        this,
        tr("Select Mod Files"),
        QString(),
        tr("Mod Files (*.pak *.zip *.rar *.7z *.tar.gz *.tar.bz2 *.tar.xz);;"
           "Pak Files (*.pak);;"
           "Archive Files (*.zip *.rar *.7z *.tar.gz *.tar.bz2 *.tar.xz);;"
           "All Files (*.*)")
    );

    if (filePaths.isEmpty()) {
        return;
    }

    QList<FileToProcess> filesToProcess;
    for (const QString &filePath : filePaths) {
        FileToProcess fileData;
        fileData.filePath = filePath;
        filesToProcess.append(fileData);
    }

    startProcessingFiles(filesToProcess);
}

void AddModModalContent::onFromNexusClicked() {
    if (!m_nexusClient || !m_nexusAuth) {
        return;
    }

    auto * const nexusModal = new NexusDownloadModalContent(m_nexusClient, m_nexusAuth, m_modalManager);
    connect(nexusModal, &NexusDownloadModalContent::accepted, this, [this, nexusModal]() {
        QList<NexusDownloadResult> results = nexusModal->getDownloadResults();
        if (results.isEmpty()) {
            return;
        }

        QList<FileToProcess> filesToProcess;
        for (const auto &result : results) {
            FileToProcess fileData;
            fileData.filePath = result.filePath;
            fileData.downloaded = true;
            fileData.meta.nexusModId = result.modId;
            fileData.meta.nexusFileId = result.fileInfo.id;
            fileData.meta.nexusUrl = result.url;
            fileData.meta.author = result.author;
            fileData.meta.description = result.description;
            fileData.meta.version = result.fileInfo.version;
            filesToProcess.append(fileData);
        }

        startProcessingFiles(filesToProcess);
    });
    m_modalManager->showModal(nexusModal);
}

void AddModModalContent::onFromItchClicked() {
    if (!m_itchClient) {
        return;
    }

    auto * const itchModal = new ItchDownloadModalContent(m_itchClient, m_modalManager);
    connect(itchModal, &ItchDownloadModalContent::accepted, this, [this, itchModal]() {
        QList<ItchDownloadResult> results = itchModal->getDownloadResults();
        if (results.isEmpty()) {
            return;
        }

        QList<FileToProcess> filesToProcess;
        for (const auto &result : results) {
            FileToProcess fileData;
            fileData.filePath = result.filePath;
            fileData.downloaded = true;
            fileData.meta.itchGameId = result.gameId;
            fileData.meta.itchUrl = result.url;
            fileData.meta.author = result.author;
            fileData.meta.description = result.gameTitle;

            fileData.meta.uploadDate = result.uploadInfo.createdAt;

            QFileInfo fileInfo(result.filePath);
            QString fileName = fileInfo.fileName();
            if (fileName.startsWith("itch_game_")) {
                int secondUnderscore = fileName.indexOf('_', 10);
                int thirdUnderscore = fileName.indexOf('_', secondUnderscore + 1);
                if (thirdUnderscore != -1) {
                    fileData.meta.fileName = QFileInfo(fileName.mid(thirdUnderscore + 1)).completeBaseName() + ".pak";
                }
            }

            filesToProcess.append(fileData);
        }

        startProcessingFiles(filesToProcess);
    });
    m_modalManager->showModal(itchModal);
}

void AddModModalContent::startProcessingFiles(const QList<FileToProcess> &files) {
    m_filesToProcess = files;
    m_currentFileIndex = 0;

    setTitle(tr("Processing Files"));

    m_fromFileButton->setVisible(false);
    m_fromNexusButton->setVisible(false);
    m_fromItchButton->setVisible(false);

    if (!m_processingLabel) {
        m_processingLabel = new QLabel(this);
        m_processingLabel->setAlignment(Qt::AlignCenter);
        m_processingLabel->setStyleSheet("QLabel { font-size: 14px; color: #e1d0ab; padding: 20px; }");
        bodyLayout()->insertWidget(0, m_processingLabel);
    }

    if (!m_processingProgress) {
        m_processingProgress = new QProgressBar(this);
        m_processingProgress->setMinimumHeight(30);
        bodyLayout()->insertWidget(1, m_processingProgress);
    }

    m_processingProgress->setMaximum(files.size());
    m_processingProgress->setValue(0);
    m_processingLabel->setVisible(true);
    m_processingProgress->setVisible(true);

    QTimer::singleShot(100, this, &AddModModalContent::processNextFile);
}

void AddModModalContent::processNextFile() {
    if (m_currentFileIndex >= m_filesToProcess.size()) {
        setTitle(tr("Add Mod"));
        m_fromFileButton->setVisible(true);
        m_fromNexusButton->setVisible(true);
        m_fromItchButton->setVisible(true);
        m_processingLabel->setVisible(false);
        m_processingProgress->setVisible(false);
        m_filesToProcess.clear();
        accept();
        return;
    }

    if (m_cancelled) {
        return;
    }

    const FileToProcess fileData = m_filesToProcess[m_currentFileIndex];
    m_processingLabel->setText(tr("Processing file %1 of %2...")
        .arg(m_currentFileIndex + 1).arg(m_filesToProcess.size()));
    m_processingProgress->setRange(0, static_cast<int>(m_filesToProcess.size()));
    m_processingProgress->setValue(m_currentFileIndex);

    if (ArchiveExtractor::isArchiveFile(fileData.filePath)) {
        m_processingLabel->setText(tr("Unpacking %1...").arg(QFileInfo(fileData.filePath).fileName()));
        m_processingProgress->setRange(0, 0);
    }

    m_activeToken = std::make_shared<CancelToken>();
    ModInstallHelper::installFromFile(m_modManager, m_modalManager, fileData.filePath, fileData.meta,
        fileData.downloaded, this, [this](const QStringList &installed) {
        m_activeToken.reset();
        for (const QString &name : installed) {
            emit modAdded(name);
        }
        if (m_cancelled) {
            return;
        }
        m_currentFileIndex++;
        QTimer::singleShot(200, this, &AddModModalContent::processNextFile);
    }, m_activeToken);
}
