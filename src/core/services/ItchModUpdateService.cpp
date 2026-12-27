#include "ItchModUpdateService.h"
#include "core/managers/ModManager.h"
#include "core/api/ItchClient.h"
#include "core/models/ItchUploadInfo.h"
#include <QDebug>
#include <algorithm>

ItchModUpdateService::ItchModUpdateService(ModManager *modManager,
                                         ItchClient *itchClient,
                                         QObject *parent)
    : QObject(parent)
    , m_modManager(modManager)
    , m_itchClient(itchClient)
{
    if (!m_modManager || !m_itchClient) {
        qWarning() << "ItchModUpdateService: Invalid modManager or itchClient";
        return;
    }

    m_rateLimitTimer.setSingleShot(true);
    connect(&m_rateLimitTimer, &QTimer::timeout, this, &ItchModUpdateService::processNextMod);

    connect(m_itchClient, &ItchClient::uploadsReceived,
            this, &ItchModUpdateService::onUploadsReceived);
    connect(m_itchClient, &ItchClient::uploadsFailed,
            this, &ItchModUpdateService::onError);
}

void ItchModUpdateService::checkAllModsForUpdates() {
    if (m_isChecking) {
        qWarning() << "Update check already in progress";
        return;
    }

    if (!m_modManager) {
        emit errorOccurred("ModManager not available");
        return;
    }

    m_modsToCheck.clear();
    m_updateCache.clear();

    const QList<ModInfo> &allMods = m_modManager->getMods();
    for (const ModInfo &mod : allMods) {
        if (!mod.itchGameId.isEmpty()) {
            m_modsToCheck.append(mod);
        }
    }

    if (m_modsToCheck.isEmpty()) {
        emit checkComplete(0);
        return;
    }

    m_currentModIndex = 0;
    m_totalMods = m_modsToCheck.size();
    m_updatesFound = 0;
    m_lastError.clear();
    m_isChecking = true;

    processNextMod();
}

void ItchModUpdateService::processNextMod() {
    if (m_currentModIndex >= m_modsToCheck.size()) {
        finishCheck();
        return;
    }

    const ModInfo &mod = m_modsToCheck[m_currentModIndex];
    emit checkProgress(m_currentModIndex + 1, m_totalMods);

    m_itchClient->getGameUploads(mod.itchGameId);
}

void ItchModUpdateService::finishCheck() {
    m_isChecking = false;
    if (!m_lastError.isEmpty()) {
        emit errorOccurred(m_lastError);
    }
    emit checkComplete(m_updatesFound);
}

bool ItchModUpdateService::isCurrentRequest(const QString &gameId) const {
    return m_isChecking && m_currentModIndex < m_modsToCheck.size()
        && m_modsToCheck[m_currentModIndex].itchGameId == gameId;
}

void ItchModUpdateService::onUploadsReceived(const QString &gameId, const QList<ItchUploadInfo> &uploads) {
    if (!isCurrentRequest(gameId)) {
        return;
    }

    const ModInfo &mod = m_modsToCheck[m_currentModIndex];
    QDateTime currentDate = mod.uploadDate;
    if (!currentDate.isValid()) {
        // itch.io sends UTC without saying so, and the upload dates keep those numbers.
        const QDateTime utc = mod.installDate.toUTC();
        currentDate = QDateTime(utc.date(), utc.time());
    }

    QList<ItchUploadInfo> candidateUploads =
        findCandidateUploads(uploads, currentDate, mod.ignoredItchUploadIds);

    if (!candidateUploads.isEmpty()) {
        ItchUpdateInfo updateInfo(mod.id, mod.version, currentDate, candidateUploads);
        m_updateCache[mod.id] = updateInfo;
        emit updateFound(mod.id, updateInfo);
        m_updatesFound++;
    }

    m_currentModIndex++;
    m_rateLimitTimer.start(RATE_LIMIT_DELAY_MS);
}

void ItchModUpdateService::onError(const QString &gameId, const QString &error) {
    if (!isCurrentRequest(gameId)) {
        return;
    }

    qDebug() << "Itch update check error:" << error;
    m_lastError = m_modsToCheck[m_currentModIndex].name + QStringLiteral(": ") + error;

    // Without a key or while rate limited every further request fails too.
    if (!m_itchClient->hasApiKey() || error.contains(QStringLiteral("HTTP 429"))) {
        finishCheck();
        return;
    }

    m_currentModIndex++;
    m_rateLimitTimer.start(RATE_LIMIT_DELAY_MS);
}

bool ItchModUpdateService::hasUpdate(const QString &modId) const {
    return m_updateCache.contains(modId);
}

ItchUpdateInfo ItchModUpdateService::getUpdateInfo(const QString &modId) const {
    return m_updateCache.value(modId);
}

void ItchModUpdateService::clearUpdateForMod(const QString &modId) {
    m_updateCache.remove(modId);
}

void ItchModUpdateService::ignoreUpdatesForMod(const QString &modId, const QStringList &uploadIds) {
    ModInfo mod = m_modManager->getMod(modId);
    if (mod.id.isEmpty()) {
        return;
    }

    // Add upload IDs to ignore list (avoid duplicates)
    for (const QString &uploadId : uploadIds) {
        if (!mod.ignoredItchUploadIds.contains(uploadId)) {
            mod.ignoredItchUploadIds.append(uploadId);
        }
    }

    // Save the updated mod
    m_modManager->updateModMetadata(mod);

    // Remove from update cache so it won't show as having an update
    m_updateCache.remove(modId);
}

bool ItchModUpdateService::isUpdateAvailable(const QDateTime &currentDate, const QDateTime &availableDate) const {
    if (!currentDate.isValid() || !availableDate.isValid()) {
        return false;
    }
    return availableDate > currentDate;
}

QList<ItchUploadInfo> ItchModUpdateService::findCandidateUploads(
    const QList<ItchUploadInfo> &uploads,
    const QDateTime &currentDate,
    const QStringList &ignoredUploadIds) const
{
    QList<ItchUploadInfo> candidates;

    for (const ItchUploadInfo &upload : uploads) {
        // Skip ignored uploads
        if (ignoredUploadIds.contains(upload.id)) {
            continue;
        }

        if (isUpdateAvailable(currentDate, upload.createdAt)) {
            candidates.append(upload);
        }
    }

    std::sort(candidates.begin(), candidates.end(),
              [](const ItchUploadInfo &a, const ItchUploadInfo &b) {
        return a.createdAt > b.createdAt;
    });

    return candidates;
}
