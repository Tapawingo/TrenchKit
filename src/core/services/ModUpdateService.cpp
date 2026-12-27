#include "ModUpdateService.h"
#include "core/managers/ModManager.h"
#include "core/api/NexusModsClient.h"
#include "core/models/NexusFileInfo.h"
#include <QVersionNumber>
#include <QDebug>
#include <QSet>
#include <algorithm>

ModUpdateService::ModUpdateService(ModManager *modManager,
                                   NexusModsClient *nexusClient,
                                   QObject *parent)
    : QObject(parent)
    , m_modManager(modManager)
    , m_nexusClient(nexusClient)
{
    connect(m_nexusClient, &NexusModsClient::modFilesReceived,
            this, &ModUpdateService::onModFilesReceived);
    connect(m_nexusClient, &NexusModsClient::modFilesFailed,
            this, &ModUpdateService::onError);

    m_rateLimitTimer.setSingleShot(true);
    connect(&m_rateLimitTimer, &QTimer::timeout, this, &ModUpdateService::processNextMod);
}

bool ModUpdateService::hasUpdate(const QString &modId) const {
    return m_updateCache.contains(modId) && m_updateCache[modId].updateAvailable;
}

ModUpdateInfo ModUpdateService::getUpdateInfo(const QString &modId) const {
    return m_updateCache.value(modId);
}

void ModUpdateService::clearUpdateForMod(const QString &modId) {
    m_updateCache.remove(modId);
}

void ModUpdateService::checkAllModsForUpdates() {
    if (m_isChecking) {
        qDebug() << "Update check already in progress";
        return;
    }

    if (!m_modManager || !m_nexusClient) {
        qDebug() << "ModUpdateService: Missing dependencies";
        return;
    }

    m_updateCache.clear();
    m_modsToCheck.clear();
    m_currentModIndex = 0;
    m_updatesFound = 0;
    m_lastError.clear();

    QList<ModInfo> allMods = m_modManager->getMods();
    for (const ModInfo &mod : allMods) {
        if (!mod.nexusModId.isEmpty() && !mod.nexusFileId.isEmpty()) {
            m_modsToCheck.append(mod);
        }
    }

    m_totalMods = m_modsToCheck.size();

    if (m_totalMods == 0) {
        emit checkComplete(0);
        return;
    }

    m_isChecking = true;
    emit checkProgress(0, m_totalMods);

    processNextMod();
}

void ModUpdateService::processNextMod() {
    if (!m_isChecking || m_currentModIndex >= m_modsToCheck.size()) {
        if (m_isChecking) {
            finishCheck();
            qDebug() << "Update check complete. Found" << m_updatesFound << "updates";
        }
        return;
    }

    const ModInfo &mod = m_modsToCheck[m_currentModIndex];
    emit checkProgress(m_currentModIndex + 1, m_totalMods);

    qDebug() << "Checking for updates:" << mod.name << "version" << mod.version;
    m_nexusClient->getModFiles(mod.nexusModId);
}

void ModUpdateService::finishCheck() {
    m_isChecking = false;
    if (!m_lastError.isEmpty()) {
        emit errorOccurred(m_lastError);
    }
    emit checkComplete(m_updatesFound);
}

bool ModUpdateService::isCurrentRequest(const QString &modId) const {
    return m_isChecking && m_currentModIndex < m_modsToCheck.size()
        && m_modsToCheck[m_currentModIndex].nexusModId == modId;
}

void ModUpdateService::onModFilesReceived(const QString &modId, const QList<NexusFileInfo> &files) {
    if (!isCurrentRequest(modId)) {
        return;
    }

    const ModInfo &mod = m_modsToCheck[m_currentModIndex];

    qDebug() << "Mod:" << mod.name << "| Current file ID:" << mod.nexusFileId << "| Version:" << mod.version;

    QString latestVersion;
    QString latestFileId;
    QDateTime latestDate;

    bool isExplicitUpdate = false;
    findLatestVersion(files, mod.nexusFileId, latestVersion, latestFileId, latestDate, isExplicitUpdate);

    if (!latestFileId.isEmpty()) {
        bool shouldUpdate = isExplicitUpdate || isUpdateAvailable(mod.version, latestVersion);

        if (shouldUpdate) {
            ModUpdateInfo updateInfo(mod.id, mod.version, latestVersion, latestFileId);
            m_updateCache[mod.id] = updateInfo;
            m_updatesFound++;

            qDebug() << "Update available for" << mod.name << ":"
                     << mod.version << "->" << latestVersion
                     << (isExplicitUpdate ? "(explicit)" : "(version)");
            emit updateFound(mod.id, updateInfo);
        } else {
            qDebug() << "No update for" << mod.name << "(current:" << mod.version
                     << "latest:" << latestVersion << ")";
        }
    }

    m_currentModIndex++;
    m_rateLimitTimer.start(RATE_LIMIT_DELAY_MS);
}

void ModUpdateService::onError(const QString &modId, const QString &error) {
    if (!isCurrentRequest(modId)) {
        return;
    }

    qDebug() << "Update check error:" << error;
    m_lastError = m_modsToCheck[m_currentModIndex].name + QStringLiteral(": ") + error;

    // Without a key or while rate limited every further request fails too.
    if (!m_nexusClient->hasApiKey() || error.contains(QStringLiteral("HTTP 429"))) {
        finishCheck();
        return;
    }

    m_currentModIndex++;
    m_rateLimitTimer.start(RATE_LIMIT_DELAY_MS);
}

bool ModUpdateService::isUpdateAvailable(const QString &currentVersion,
                                         const QString &availableVersion) const {
    QVersionNumber current = QVersionNumber::fromString(currentVersion);
    QVersionNumber available = QVersionNumber::fromString(availableVersion);

    if (current.isNull() || available.isNull()) {
        return false;
    }

    return QVersionNumber::compare(available, current) > 0;
}

void ModUpdateService::findLatestVersion(const QList<NexusFileInfo> &files,
                                         const QString &currentFileId,
                                         QString &latestVersion,
                                         QString &latestFileId,
                                         QDateTime &latestDate,
                                         bool &isExplicit) const {
    latestVersion.clear();
    latestFileId.clear();
    latestDate = QDateTime();
    isExplicit = false;

    qDebug() << "Looking for updates for file ID:" << currentFileId;

    // A replaced file may itself have been replaced, so the whole chain is followed.
    QSet<QString> chain{currentFileId};
    for (qsizetype size = 0; size != chain.size();) {
        size = chain.size();
        for (const NexusFileInfo &file : files) {
            if (std::ranges::any_of(file.fileUpdates, [&](const auto &update) { return chain.contains(update.first); })) {
                chain.insert(file.id);
            }
        }
    }
    chain.remove(currentFileId);

    QList<NexusFileInfo> explicitUpdates;
    for (const NexusFileInfo &file : files) {
        if (chain.contains(file.id) && file.categoryName != QStringLiteral("ARCHIVED")) {
            explicitUpdates.append(file);
        }
    }

    if (!explicitUpdates.isEmpty()) {
        qDebug() << "  Using" << explicitUpdates.size() << "explicit update(s)";
        for (const NexusFileInfo &file : explicitUpdates) {
            if (file.uploadedTime > latestDate) {
                latestVersion = file.version;
                latestFileId = file.id;
                latestDate = file.uploadedTime;
            }
        }
        qDebug() << "  Selected file" << latestFileId << "version" << latestVersion;
        isExplicit = true;
        return;
    }

    // While the author still offers the installed file, another file is a variant or a different mod, not its update.
    static const QStringList active{"MAIN", "UPDATE", "OPTIONAL", "MISCELLANEOUS"};
    if (std::ranges::any_of(files, [&](const NexusFileInfo &file) {
            return file.id == currentFileId && active.contains(file.categoryName);
        })) {
        return;
    }

    qDebug() << "  No explicit updates found, using fallback logic";

    for (const NexusFileInfo &file : files) {
        if (file.categoryName == QStringLiteral("ARCHIVED")) {
            continue;
        }

        bool isPreferred = (file.categoryName == QStringLiteral("MAIN") ||
                           file.categoryName == QStringLiteral("UPDATE"));

        if (isPreferred && file.uploadedTime > latestDate) {
            latestVersion = file.version;
            latestFileId = file.id;
            latestDate = file.uploadedTime;
        }
    }

    if (latestVersion.isEmpty() && !files.isEmpty()) {
        for (const NexusFileInfo &file : files) {
            if (file.categoryName != QStringLiteral("ARCHIVED") &&
                file.uploadedTime > latestDate) {
                latestVersion = file.version;
                latestFileId = file.id;
                latestDate = file.uploadedTime;
            }
        }
    }
}
