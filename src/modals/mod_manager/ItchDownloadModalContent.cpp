#include "ItchDownloadModalContent.h"
#include "ItchUploadList.h"
#include "common/modals/MessageModal.h"
#include <algorithm>
#include "common/modals/ModalManager.h"
#include "core/api/ItchClient.h"
#include "core/utils/ItchUrlParser.h"
#include "core/utils/Theme.h"
#include <QPlainTextEdit>
#include <QLineEdit>
#include <QPushButton>
#include <QProgressBar>
#include <QLabel>
#include <QStackedWidget>
#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QFile>
#include <QStandardPaths>
#include <QDir>
#include <QDesktopServices>
#include <QUrl>
#include <QTimer>
#include <QRegularExpression>
#include <QEvent>

ItchDownloadModalContent::ItchDownloadModalContent(ItchClient *client,
                                                   ModalManager *modalManager,
                                                   QWidget *parent)
    : BaseModalContent(parent)
    , m_client(client)
    , m_modalManager(modalManager)
{
    setTitle(tr("Download from itch.io"));
    setupUi();
    setPreferredSize(QSize(500, 400));

    connect(m_client, &ItchClient::gameIdReceived, this, &ItchDownloadModalContent::onGameIdReceived);
    connect(m_client, &ItchClient::uploadsReceived, this, &ItchDownloadModalContent::onUploadsReceived);
    connect(m_client, &ItchClient::downloadLinkReceived, this, &ItchDownloadModalContent::onDownloadLinkReceived);
    connect(m_client, &ItchClient::downloadProgress, this, &ItchDownloadModalContent::onDownloadProgress);
    connect(m_client, &ItchClient::downloadFinished, this, &ItchDownloadModalContent::onDownloadFinished);
    connect(m_client, &ItchClient::errorOccurred, this, &ItchDownloadModalContent::onError);
    connect(m_client, &ItchClient::uploadsFailed, this, [this](const QString &gameId, const QString &error) {
        if (gameId == m_currentGameId) {
            onError(error);
        }
    });

    connect(this, &BaseModalContent::rejected, this, [this]() {
        if (isIdle()) {
            return;
        }
        m_client->cancelDownload();
        for (const ItchDownloadResult &result : std::as_const(m_results)) {
            QFile::remove(result.filePath);
        }
        m_pendingGames.clear(); // Late replies must not go on with the queue.
    });
}

void ItchDownloadModalContent::setupUi() {
    m_stack = new QStackedWidget(this);
    m_stack->addWidget(createInputPage());
    m_stack->addWidget(createAuthPage());
    m_stack->addWidget(createDownloadPage());

    bodyLayout()->addWidget(m_stack);

    m_downloadButton = new QPushButton(tr("Download"), this);
    m_downloadButton->setDefault(true);
    connect(m_downloadButton, &QPushButton::clicked, this, &ItchDownloadModalContent::onDownloadClicked);
    footerLayout()->addWidget(m_downloadButton);

    m_submitApiKeyButton = new QPushButton(tr("Submit"), this);
    m_submitApiKeyButton->setDefault(true);
    connect(m_submitApiKeyButton, &QPushButton::clicked, this, &ItchDownloadModalContent::onApiKeySubmit);
    footerLayout()->addWidget(m_submitApiKeyButton);

    m_cancelButton = new QPushButton(tr("Cancel"), this);
    m_cancelButton->setAutoDefault(false);
    connect(m_cancelButton, &QPushButton::clicked, this, &ItchDownloadModalContent::reject);
    footerLayout()->addWidget(m_cancelButton);

    showInputPage();
}

QWidget* ItchDownloadModalContent::createInputPage() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);

    m_inputInstructionLabel = new QLabel(tr("Enter one or more itch.io URLs:"), page);
    m_inputInstructionLabel->setStyleSheet(QString("QLabel { color: %1; font-size: 13px; }")
                                   .arg(Theme::Colors::TEXT_SECONDARY));
    layout->addWidget(m_inputInstructionLabel);

    m_urlEdit = new QPlainTextEdit(page);
    m_urlEdit->setPlaceholderText(tr("Enter one or more itch.io URLs (one per line)..."));
    m_urlEdit->setFixedHeight(80);
    layout->addWidget(m_urlEdit);

    layout->addStretch();

    return page;
}

QWidget* ItchDownloadModalContent::createAuthPage() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);

    m_authTitleLabel = new QLabel(tr("<b>API Key Required</b>"), page);
    m_authTitleLabel->setStyleSheet(QString("QLabel { color: %1; font-size: 13px; }")
                             .arg(Theme::Colors::TEXT_SECONDARY));
    layout->addWidget(m_authTitleLabel);

    m_authInstructionLabel = new QLabel(page);
    m_authInstructionLabel->setTextFormat(Qt::RichText);
    m_authInstructionLabel->setOpenExternalLinks(true);
    m_authInstructionLabel->setWordWrap(true);
    m_authInstructionLabel->setText(
        tr("To download from itch.io, you need an API key.<br><br>"
           "1. Visit <a href='https://itch.io/user/settings/api-keys'>https://itch.io/user/settings/api-keys</a><br>"
           "2. Click \"Generate new API key\"<br>"
           "3. Copy the key and paste it below:")
    );
    m_authInstructionLabel->setStyleSheet(QString("QLabel { color: %1; font-size: 12px; }")
                                         .arg(Theme::Colors::TEXT_SECONDARY));
    layout->addWidget(m_authInstructionLabel);

    m_apiKeyEdit = new QLineEdit(page);
    m_apiKeyEdit->setPlaceholderText(tr("Paste your API key here..."));
    m_apiKeyEdit->setEchoMode(QLineEdit::Password);
    connect(m_apiKeyEdit, &QLineEdit::returnPressed, this, &ItchDownloadModalContent::onApiKeySubmit);
    layout->addWidget(m_apiKeyEdit);

    layout->addStretch();

    return page;
}

QWidget* ItchDownloadModalContent::createDownloadPage() {
    auto *page = new QWidget(this);
    auto *layout = new QVBoxLayout(page);
    layout->setContentsMargins(0, 0, 0, 0);

    m_statusLabel = new QLabel(tr("Preparing download..."), page);
    m_statusLabel->setStyleSheet(QString("QLabel { color: %1; font-size: 13px; }")
                                .arg(Theme::Colors::TEXT_SECONDARY));
    layout->addWidget(m_statusLabel);

    m_progressBar = new QProgressBar(page);
    m_progressBar->setRange(0, 100);
    m_progressBar->setValue(0);
    layout->addWidget(m_progressBar);

    layout->addStretch();

    return page;
}

void ItchDownloadModalContent::showInputPage() {
    m_stack->setCurrentIndex(InputPage);
    updateFooterButtons();
}

void ItchDownloadModalContent::showAuthPage() {
    m_submitApiKeyButton->setEnabled(true); // The last key may have been refused.
    retranslateUi(); // Brings back the instructions.
    m_stack->setCurrentIndex(AuthPage);
    updateFooterButtons();
}

void ItchDownloadModalContent::showDownloadPage() {
    m_progressBar->setValue(0);
    m_statusLabel->setText(tr("Preparing download..."));
    m_stack->setCurrentIndex(DownloadPage);
    updateFooterButtons();
}

void ItchDownloadModalContent::updateFooterButtons() {
    int currentPage = m_stack->currentIndex();

    m_downloadButton->setVisible(currentPage == InputPage);
    m_submitApiKeyButton->setVisible(currentPage == AuthPage);
    m_cancelButton->setVisible(true);
}

void ItchDownloadModalContent::onDownloadClicked() {
    QString text = m_urlEdit->toPlainText().trimmed();
    if (text.isEmpty()) {
        MessageModal::warning(m_modalManager, tr("Error"), tr("Please enter one or more URLs"));
        return;
    }

    QStringList lines = text.split('\n', Qt::SkipEmptyParts);
    QStringList errors;
    m_pendingGames.clear();

    for (const QString &line : lines) {
        QString url = line.trimmed();
        if (url.isEmpty()) {
            continue;
        }

        auto result = ItchUrlParser::parseUrl(url);
        if (!result.isValid) {
            errors.append(QString("%1: %2").arg(url, result.error));
        } else {
            QString canonicalUrl = QStringLiteral("https://%1.itch.io/%2").arg(result.creator, result.gameName);
            m_pendingGames.append({result.creator, result.gameName, canonicalUrl});
        }
    }

    if (m_pendingGames.isEmpty()) {
        QString errorMsg = errors.isEmpty()
            ? tr("No valid URLs entered")
            : tr("No valid URLs found:") + QStringLiteral("\n\n") + errors.join('\n');
        MessageModal::warning(m_modalManager, tr("Invalid URLs"), errorMsg);
        return;
    }

    if (!errors.isEmpty()) {
        QString errorMsg = tr("The following URLs were skipped:\n\n%1\n\n%2 valid URL(s) will be processed.")
            .arg(errors.join('\n'))
            .arg(m_pendingGames.size());
        auto *modal = new MessageModal(
            tr("Some URLs Invalid"),
            errorMsg,
            MessageModal::Information,
            MessageModal::Ok | MessageModal::Cancel
        );
        connect(modal, &MessageModal::finished, this, [this, modal]() {
            if (modal->clickedButton() == MessageModal::Ok) {
                startQueue();
            }
            modal->deleteLater();
        });
        m_modalManager->showModal(modal);
        return;
    }

    startQueue();
}

void ItchDownloadModalContent::startQueue() {
    m_currentGameIndex = 0;
    m_results.clear();
    m_errors.clear();

    m_pendingCreator = m_pendingGames[0].creator;
    m_pendingGameName = m_pendingGames[0].gameName;

    if (!m_client->hasApiKey()) {
        showAuthPage();
        return;
    }

    startDownloadProcess();
}

void ItchDownloadModalContent::onApiKeySubmit() {
    QString apiKey = m_apiKeyEdit->text().trimmed();
    if (apiKey.isEmpty()) {
        MessageModal::warning(m_modalManager, tr("Error"), tr("Please enter an API key"));
        return;
    }

    m_client->setApiKey(apiKey);
    m_submitApiKeyButton->setEnabled(false);
    m_authInstructionLabel->setText(tr("API key saved. Starting download..."));

    QTimer::singleShot(500, this, &ItchDownloadModalContent::startDownloadProcess);
}

void ItchDownloadModalContent::startDownloadProcess() {
    m_pendingUploads.clear();
    m_currentDownloadIndex = 0;
    showDownloadPage();

    if (m_pendingGames.size() > 1) {
        m_statusLabel->setText(tr("Game %1 of %2: Fetching game information...")
            .arg(m_currentGameIndex + 1).arg(m_pendingGames.size()));
    } else {
        m_statusLabel->setText(tr("Fetching game information..."));
    }

    m_client->getGameId(m_pendingCreator, m_pendingGameName);
}

void ItchDownloadModalContent::startNextDownload() {
    if (m_currentDownloadIndex >= m_pendingUploads.size()) {
        return;
    }

    const ItchUploadInfo &upload = m_pendingUploads[m_currentDownloadIndex];
    m_currentUploadId = upload.id;

    QString statusText;
    if (m_pendingGames.size() > 1) {
        statusText = tr("Game %1 of %2 - ").arg(m_currentGameIndex + 1).arg(m_pendingGames.size());
    }

    if (m_pendingUploads.size() > 1) {
        statusText += tr("Getting download link for file %1 of %2...")
            .arg(m_currentDownloadIndex + 1)
            .arg(m_pendingUploads.size());
    } else {
        statusText += tr("Getting download link...");
    }

    m_statusLabel->setText(statusText);
    m_client->getDownloadLink(m_currentUploadId);
}

void ItchDownloadModalContent::startNextGame() {
    m_currentGameIndex++;

    if (m_currentGameIndex < m_pendingGames.size()) {
        m_pendingCreator = m_pendingGames[m_currentGameIndex].creator;
        m_pendingGameName = m_pendingGames[m_currentGameIndex].gameName;
        startDownloadProcess();
        return;
    }

    if (!m_errors.isEmpty()) {
        MessageModal::warning(m_modalManager, tr("Error"),
                              tr("These downloads failed:") + QStringLiteral("\n\n") + m_errors.join('\n'));
    }
    m_pendingGames.clear();
    if (m_results.isEmpty()) {
        showInputPage();
        return;
    }
    m_statusLabel->setText(tr("All downloads complete!"));
    m_progressBar->setValue(100);
    accept();
}

void ItchDownloadModalContent::onGameIdReceived(const QString &gameId, const QString &title, const QString &author) {
    if (isIdle()) {
        return;
    }
    m_currentGameId = gameId;
    m_gameTitle = title;
    m_author = author.isEmpty() ? m_pendingCreator : author;

    if (m_pendingGames.size() > 1) {
        m_statusLabel->setText(tr("Game %1 of %2: Fetching file list...")
            .arg(m_currentGameIndex + 1).arg(m_pendingGames.size()));
    } else {
        m_statusLabel->setText(tr("Fetching file list..."));
    }

    m_client->getGameUploads(gameId);
}

void ItchDownloadModalContent::onUploadsReceived(const QString &gameId, const QList<ItchUploadInfo> &uploads) {
    if (isIdle() || gameId != m_currentGameId) {
        return;
    }

    if (uploads.isEmpty()) {
        onError(tr("No files available for this game."));
        return;
    }

    QList<ItchUploadInfo> sorted = uploads;
    std::sort(sorted.begin(), sorted.end(), [](const ItchUploadInfo &a, const ItchUploadInfo &b) {
        return a.createdAt > b.createdAt;
    });

    if (sorted.size() == 1) {
        m_pendingUploads = {sorted.first()};
        m_currentDownloadIndex = 0;
        showDownloadPage();
        startNextDownload();
        return;
    }

    QString selectionTitle = m_pendingGames.size() > 1
        ? tr("Select Files - Game %1 of %2 - %3").arg(m_currentGameIndex + 1).arg(m_pendingGames.size()).arg(m_gameTitle)
        : tr("Select Files - %1").arg(m_gameTitle);

    auto *fileModal = new FileSelectionModalContent(
        itchUploadItems(sorted),
        selectionTitle,
        tr("Multiple files found. Select one or more (Ctrl+Click or Shift+Click):"),
        true
    );

    connect(fileModal, &FileSelectionModalContent::accepted, this, [this, fileModal, sorted]() {
        QStringList selectedIds = fileModal->getSelectedIds();
        m_pendingUploads.clear();
        for (const QString &id : selectedIds) {
            for (const ItchUploadInfo &upload : sorted) {
                if (upload.id == id) {
                    m_pendingUploads.append(upload);
                    break;
                }
            }
        }

        m_currentDownloadIndex = 0;

        showDownloadPage();
        startNextDownload();
    });

    connect(fileModal, &FileSelectionModalContent::rejected, this, [this]() {
        startNextGame(); // Skips this game; the ones downloaded before are kept.
    });

    m_modalManager->showModal(fileModal);
}

void ItchDownloadModalContent::onDownloadLinkReceived(const QString &url) {
    if (isIdle()) {
        return;
    }
    if (url.isEmpty()) {
        onError(tr("Failed to get download link."));
        return;
    }

    const ItchUploadInfo &upload = m_pendingUploads[m_currentDownloadIndex];
    QString fileName = upload.filename;

    if (fileName.isEmpty()) {
        QString cleanTitle = m_gameTitle;
        cleanTitle.replace(QRegularExpression("[^a-zA-Z0-9_-]"), "_");
        fileName = cleanTitle + ".pak";
    }

    QString tempPath = generateTempPath(fileName);

    m_statusLabel->setText(tr("Downloading file..."));
    m_client->downloadFile(QUrl(url), tempPath);
}

void ItchDownloadModalContent::onDownloadProgress(qint64 received, qint64 total) {
    if (total > 0) {
        int percentage = static_cast<int>((received * 100) / total);
        m_progressBar->setValue(percentage);

        QString status;
        if (m_pendingGames.size() > 1) {
            status = tr("Game %1 of %2 - ").arg(m_currentGameIndex + 1).arg(m_pendingGames.size());
        }

        if (m_pendingUploads.size() > 1) {
            status += tr("Downloading file %1 of %2... %3 MB / %4 MB")
                .arg(m_currentDownloadIndex + 1)
                .arg(m_pendingUploads.size())
                .arg(received / (1024.0 * 1024.0), 0, 'f', 2)
                .arg(total / (1024.0 * 1024.0), 0, 'f', 2);
        } else {
            status += tr("Downloading... %1 MB / %2 MB")
                .arg(received / (1024.0 * 1024.0), 0, 'f', 2)
                .arg(total / (1024.0 * 1024.0), 0, 'f', 2);
        }
        m_statusLabel->setText(status);
    } else {
        m_progressBar->setRange(0, 0);

        QString status;
        if (m_pendingGames.size() > 1) {
            status = tr("Game %1 of %2 - ").arg(m_currentGameIndex + 1).arg(m_pendingGames.size());
        }

        if (m_pendingUploads.size() > 1) {
            status += tr("Downloading file %1 of %2...")
                .arg(m_currentDownloadIndex + 1)
                .arg(m_pendingUploads.size());
        } else {
            status += tr("Downloading...");
        }
        m_statusLabel->setText(status);
    }
}

void ItchDownloadModalContent::onDownloadFinished(const QString &savePath) {
    if (isIdle()) {
        return;
    }
    if (m_currentDownloadIndex < m_pendingUploads.size()) {
        m_results.append({
            savePath,
            m_currentGameId,
            m_pendingGames[m_currentGameIndex].url,
            m_gameTitle,
            m_author,
            m_pendingUploads[m_currentDownloadIndex]
        });
    }

    startNextFile();
}

void ItchDownloadModalContent::startNextFile() {
    m_currentDownloadIndex++;

    if (m_currentDownloadIndex < m_pendingUploads.size()) {
        m_progressBar->setValue(0);
        startNextDownload();
    } else {
        startNextGame();
    }
}

void ItchDownloadModalContent::onError(const QString &error) {
    if (isIdle()) {
        return;
    }

    // One failed file must not cost the user the finished ones: note it and go on.
    const bool fileFailed = m_currentDownloadIndex < m_pendingUploads.size();
    const QString url = m_pendingGames[m_currentGameIndex].url;
    m_errors.append((fileFailed ? url + " (" + m_pendingUploads[m_currentDownloadIndex].filename + ")" : url)
                    + ": " + error);
    startNextFile();
}

QString ItchDownloadModalContent::generateTempPath(const QString &fileName) const {
    QString tempDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    QString uniqueName = QString("itch_game_%1_%2_%3")
        .arg(m_currentGameId)
        .arg(m_currentUploadId)
        .arg(fileName);

    return QDir(tempDir).filePath(uniqueName);
}

void ItchDownloadModalContent::changeEvent(QEvent *event) {
    if (event->type() == QEvent::LanguageChange) {
        retranslateUi();
    }
    BaseModalContent::changeEvent(event);
}

void ItchDownloadModalContent::retranslateUi() {
    setTitle(tr("Download from itch.io"));
    if (m_downloadButton) m_downloadButton->setText(tr("Download"));
    if (m_submitApiKeyButton) m_submitApiKeyButton->setText(tr("Submit"));
    if (m_cancelButton) m_cancelButton->setText(tr("Cancel"));
    if (m_inputInstructionLabel) m_inputInstructionLabel->setText(tr("Enter one or more itch.io URLs:"));
    if (m_authTitleLabel) m_authTitleLabel->setText(tr("<b>API Key Required</b>"));
    if (m_authInstructionLabel) {
        m_authInstructionLabel->setText(
            tr("To download from itch.io, you need an API key.<br><br>"
               "1. Visit <a href='https://itch.io/user/settings/api-keys'>https://itch.io/user/settings/api-keys</a><br>"
               "2. Click \"Generate new API key\"<br>"
               "3. Copy the key and paste it below:")
        );
    }
}
