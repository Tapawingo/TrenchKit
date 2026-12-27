#include "ModUpdateModalContent.h"
#include "common/modals/MessageModal.h"
#include "common/modals/ModalManager.h"
#include "core/managers/ModManager.h"
#include "core/api/NexusModsClient.h"
#include "core/utils/NexusUrlParser.h"
#include "core/utils/Theme.h"
#include "common/widgets/BrowserWidget.h"
#include <QLabel>
#include <QProgressBar>
#include <QPushButton>
#include <QVBoxLayout>
#include <QStandardPaths>
#include <QDir>
#include <QFile>
#include <QPointer>
#include <QTimer>
#include <QUrl>

ModUpdateModalContent::ModUpdateModalContent(const ModInfo &mod,
                                             const ModUpdateInfo &updateInfo,
                                             ModManager *modManager,
                                             NexusModsClient *nexusClient,
                                             ModalManager *modalManager,
                                             QWidget *parent)
    : BaseModalContent(parent)
    , m_mod(mod)
    , m_updateInfo(updateInfo)
    , m_modManager(modManager)
    , m_nexusClient(nexusClient)
    , m_modalManager(modalManager)
{
    setTitle(tr("Updating Mod"));
    setupUi();
    setPreferredSize(QSize(400, 220));

    connect(m_nexusClient, &NexusModsClient::downloadLinkReceived,
            this, &ModUpdateModalContent::onDownloadLinkReceived);
    connect(m_nexusClient, &NexusModsClient::downloadProgress,
            this, &ModUpdateModalContent::onDownloadProgress);
    connect(m_nexusClient, &NexusModsClient::downloadFinished,
            this, &ModUpdateModalContent::onDownloadFinished);
    connect(m_nexusClient, &NexusModsClient::errorOccurred,
            this, &ModUpdateModalContent::onError);

    QTimer::singleShot(0, this, &ModUpdateModalContent::startDownload);
}

void ModUpdateModalContent::setupUi() {
    m_titleLabel = new QLabel(tr("Updating: %1").arg(m_mod.name), this);
    m_titleLabel->setTextFormat(Qt::PlainText);
    m_titleLabel->setWordWrap(true);
    m_titleLabel->setStyleSheet(QString("QLabel { color: %1; font-size: 13px; font-weight: bold; }")
                               .arg(Theme::Colors::TEXT_SECONDARY));
    bodyLayout()->addWidget(m_titleLabel);

    m_versionLabel = new QLabel(tr("Version %1 → %2")
                                   .arg(m_updateInfo.currentVersion,
                                        m_updateInfo.availableVersion),
                               this);
    m_versionLabel->setStyleSheet(QString("QLabel { color: %1; font-size: 12px; }")
                                 .arg(Theme::Colors::TEXT_SECONDARY));
    m_versionLabel->setVisible(!m_updateInfo.availableVersion.isEmpty());
    bodyLayout()->addWidget(m_versionLabel);

    m_progressBar = new QProgressBar(this);
    m_progressBar->setRange(0, 100);
    m_progressBar->setValue(0);
    bodyLayout()->addWidget(m_progressBar);

    m_statusLabel = new QLabel(tr("Preparing download..."), this);
    m_statusLabel->setStyleSheet(QString("QLabel { color: %1; font-size: 12px; }")
                                .arg(Theme::Colors::TEXT_MUTED));
    bodyLayout()->addWidget(m_statusLabel);

    bodyLayout()->addStretch();

    m_cancelButton = new QPushButton(tr("Cancel"), this);
    m_cancelButton->setCursor(Qt::PointingHandCursor);
    connect(m_cancelButton, &QPushButton::clicked, this, &ModUpdateModalContent::onCancelClicked);
    footerLayout()->addWidget(m_cancelButton);
}

void ModUpdateModalContent::startDownload() {
    if (!m_nexusClient || !m_modManager) {
        MessageModal::critical(m_modalManager, tr("Error"), tr("Missing required services"));
        reject();
        return;
    }

    m_statusLabel->setText(tr("Getting download link..."));
    m_nexusClient->getDownloadLink(m_mod.nexusModId, m_updateInfo.availableFileId);
}

void ModUpdateModalContent::onDownloadLinkReceived(const QString &url) {
    QString fileName = QString("update_%1_%2.tmp")
                          .arg(m_mod.nexusModId, m_updateInfo.availableFileId);
    QString savePath = generateTempPath(fileName);

    m_statusLabel->setText(tr("Downloading..."));
    m_nexusClient->downloadFile(QUrl(url), savePath);
}

void ModUpdateModalContent::onDownloadProgress(qint64 received, qint64 total) {
    if (total > 0) {
        int percentage = static_cast<int>((received * 100) / total);
        m_progressBar->setValue(percentage);

        qint64 receivedMB = received / (1024 * 1024);
        qint64 totalMB = total / (1024 * 1024);
        m_statusLabel->setText(tr("Downloading: %1 MB / %2 MB")
                                  .arg(receivedMB).arg(totalMB));
    }
}

void ModUpdateModalContent::onDownloadFinished(const QString &savePath) {
    m_statusLabel->setText(tr("Installing update..."));
    m_progressBar->setRange(0, 0);

    // The manager is the context, so the download is also deleted when this dialog is closed first.
    m_installToken = m_modManager->replaceModFromFile(m_mod.id, savePath,
                                     m_updateInfo.availableVersion,
                                     m_updateInfo.availableFileId,
                                     QDateTime(), m_modManager,
                                     [this, self = QPointer(this), savePath](bool installed) {
        QFile::remove(savePath);
        if (!self || m_cancelled) {
            return;
        }
        m_progressBar->setRange(0, 100);
        m_progressBar->setValue(100);

        if (!installed) {
            MessageModal::critical(m_modalManager, tr("Error"), tr("Failed to install mod update"));
            reject();
            return;
        }

        m_statusLabel->setText(tr("Update complete!"));
        MessageModal::information(m_modalManager, tr("Success"),
                                 m_updateInfo.availableVersion.isEmpty()
                                     ? tr("Mod updated successfully!")
                                     : tr("Mod updated successfully to version %1").arg(m_updateInfo.availableVersion));
        accept();
    });
    if (m_installToken) {
        connect(this, &QObject::destroyed, m_modManager, [token = m_installToken]() { token->cancel(); });
    }
}

void ModUpdateModalContent::onError(const QString &error) {
    m_statusLabel->setText(tr("Error: %1").arg(error));

    if (error == "PREMIUM_REQUIRED") {
        // Direct updates via the API require Premium; fall back to the in-app browser
        // straight away rather than asking the user to confirm first.
        startManualUpdateDownload();
    } else {
        MessageModal::critical(m_modalManager, tr("Error"), error);
        reject();
    }
}

void ModUpdateModalContent::ensureBrowserPage() {
    if (m_browser) {
        return;
    }

    // The trailing stretch from setupUi() keeps things top-aligned when there is no browser;
    // once the browser view is added it should fill that space instead.
    if (QLayoutItem *stretch = bodyLayout()->takeAt(bodyLayout()->count() - 1)) {
        delete stretch;
    }

    m_browser = new BrowserWidget(this);
    bodyLayout()->addWidget(m_browser, 1);

    connect(m_browser, &BrowserWidget::nxmLinkRequested, this, &ModUpdateModalContent::onNxmLinkRequested);
    connect(m_browser, &BrowserWidget::fileDownloaded, this, &ModUpdateModalContent::onBrowserFileDownloaded);
    connect(m_browser, &BrowserWidget::downloadFailed, this, [this](const QString &reason) {
        MessageModal::warning(m_modalManager, tr("Download Failed"), reason);
    });
}

void ModUpdateModalContent::showBrowserPage() {
    ensureBrowserPage();
    setPreferredSize(QSize(800, 620));
}

void ModUpdateModalContent::startManualUpdateDownload() {
    showBrowserPage();

    const QString modUrl = QString("https://www.nexusmods.com/foxhole/mods/%1?tab=files&file_id=%2")
                                .arg(m_mod.nexusModId, m_updateInfo.availableFileId);
    m_browser->navigate(QUrl(modUrl));
}

void ModUpdateModalContent::onNxmLinkRequested(const QUrl &url) {
    NexusUrlParser::NxmResult nxm = NexusUrlParser::parseNxmUrl(url.toString());
    if (!nxm.isValid) {
        MessageModal::warning(m_modalManager, tr("Error"), nxm.error);
        return;
    }
    if (nxm.modId != m_mod.nexusModId || nxm.fileId != m_updateInfo.availableFileId) {
        MessageModal::warning(m_modalManager, tr("Error"),
                              tr("That download link is for a different file than the update being installed."));
        return;
    }

    m_statusLabel->setText(tr("Getting download link..."));
    m_nexusClient->getDownloadLink(nxm.modId, nxm.fileId, nxm.key, nxm.expires);
}

void ModUpdateModalContent::onBrowserFileDownloaded(const QString &filePath, const QString &) {
    onDownloadFinished(filePath);
}

void ModUpdateModalContent::onCancelClicked() {
    m_cancelled = true;
    if (m_installToken) {
        m_installToken->cancel();
    }
    m_nexusClient->cancelDownload();
    reject();
}

QString ModUpdateModalContent::generateTempPath(const QString &fileName) const {
    QString tempDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    return QDir(tempDir).filePath(fileName);
}
