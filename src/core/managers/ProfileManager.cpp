#include "ProfileManager.h"
#include "ModManager.h"
#include "core/utils/UpdateArchiveExtractor.h"
#include <QPointer>
#include <QSaveFile>
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QStandardPaths>
#include <QDebug>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QJsonArray>
#include <QSet>
#include <QCryptographicHash>
#include <QByteArrayView>
#include <algorithm>
#include <archive.h>
#include <archive_entry.h>

namespace {
constexpr const char* kProfileArchiveExtension = ".tkprofile";
constexpr const char* kProfileJsonName = "profile.json";
constexpr const char* kModsJsonName = "mods.json";
constexpr const char* kModsDirName = "mods";

bool hasArchiveExtension(const QString &filePath) {
    return filePath.endsWith(QLatin1String(kProfileArchiveExtension), Qt::CaseInsensitive);
}

QString ensureArchiveExtension(const QString &filePath) {
    if (hasArchiveExtension(filePath)) {
        return filePath;
    }
    return filePath + QLatin1String(kProfileArchiveExtension);
}

QByteArray computeFileHash(const QString &filePath) {
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        return {};
    }

    QCryptographicHash hash(QCryptographicHash::Sha256);
    QByteArray buffer(64 * 1024, Qt::Uninitialized);
    while (!file.atEnd()) {
        const qint64 readBytes = file.read(buffer.data(), buffer.size());
        if (readBytes > 0) {
            hash.addData(QByteArrayView(buffer.constData(), readBytes));
        }
    }

    return hash.result();
}

bool writeArchiveEntry(archive *a,
                       const QString &pathInArchive,
                       const QByteArray &data,
                       QString *error) {
    archive_entry *entry = archive_entry_new();
    archive_entry_set_pathname(entry, pathInArchive.toUtf8().constData());
    archive_entry_set_filetype(entry, AE_IFREG);
    archive_entry_set_perm(entry, 0644);
    archive_entry_set_size(entry, data.size());

    if (archive_write_header(a, entry) != ARCHIVE_OK) {
        if (error) {
            *error = QString("Failed to write archive header: %1")
                .arg(archive_error_string(a));
        }
        archive_entry_free(entry);
        return false;
    }

    if (!data.isEmpty()) {
        if (archive_write_data(a, data.constData(), data.size()) < 0) {
            if (error) {
                *error = QString("Failed to write archive data: %1")
                    .arg(archive_error_string(a));
            }
            archive_entry_free(entry);
            return false;
        }
    }

    archive_entry_free(entry);
    return true;
}

bool writeArchiveFile(archive *a,
                      const QString &pathInArchive,
                      const QString &sourcePath,
                      QString *error) {
    QFileInfo fileInfo(sourcePath);
    if (!fileInfo.exists() || !fileInfo.isFile()) {
        if (error) {
            *error = "Missing mod file: " + sourcePath;
        }
        return false;
    }

    QFile source(sourcePath);
    if (!source.open(QIODevice::ReadOnly)) {
        if (error) {
            *error = "Failed to read mod file: " + sourcePath;
        }
        return false;
    }

    archive_entry *entry = archive_entry_new();
    archive_entry_set_pathname(entry, pathInArchive.toUtf8().constData());
    archive_entry_set_filetype(entry, AE_IFREG);
    archive_entry_set_perm(entry, 0644);
    archive_entry_set_size(entry, fileInfo.size());

    if (archive_write_header(a, entry) != ARCHIVE_OK) {
        if (error) {
            *error = QString("Failed to write archive header: %1")
                .arg(archive_error_string(a));
        }
        archive_entry_free(entry);
        return false;
    }

    QByteArray buffer(64 * 1024, Qt::Uninitialized);
    while (!source.atEnd()) {
        const qint64 readBytes = source.read(buffer.data(), buffer.size());
        if (readBytes <= 0) {
            break;
        }
        if (archive_write_data(a, buffer.constData(), readBytes) < 0) {
            if (error) {
                *error = QString("Failed to write archive data: %1")
                    .arg(archive_error_string(a));
            }
            archive_entry_free(entry);
            return false;
        }
    }

    archive_entry_free(entry);
    return true;
}

/// Copies what the exporting side knew about a mod; the caller decides on the name.
void applyMetadata(ModInfo &mod, const ModInfo &meta) {
    mod.description = meta.description;
    mod.nexusModId = meta.nexusModId;
    mod.nexusFileId = meta.nexusFileId;
    mod.nexusUrl = meta.nexusUrl;
    mod.itchGameId = meta.itchGameId;
    mod.itchUrl = meta.itchUrl;
    mod.version = meta.version;
    mod.author = meta.author;
    mod.uploadDate = meta.uploadDate;
}
} // namespace

QString ProfileValidationResult::getMessage() const {
    if (isValid && !hasMissingMods()) {
        return "Profile is valid and all mods are available.";
    }

    QString msg;
    if (hasMissingMods()) {
        msg += QString("%1 of %2 mods are missing:\n")
            .arg(missingMods.size())
            .arg(totalModsCount);

        int autoInstallCount = 0;
        for (const MissingModInfo &info : missingMods) {
            if (info.hasNexusId()) {
                autoInstallCount++;
            }
        }

        if (autoInstallCount > 0) {
            msg += QString("\n%1 mod(s) have NexusMods IDs (available for auto-install).")
                .arg(autoInstallCount);
        }
    }

    return msg;
}

ProfileManager::ProfileManager(QObject *parent)
    : QObject(parent)
{
    QString appDataPath = QStandardPaths::writableLocation(QStandardPaths::AppDataLocation);
    m_storagePath = appDataPath + "/mods";
    QDir().mkpath(m_storagePath);
}

void ProfileManager::setModManager(ModManager *modManager) {
    m_modManager = modManager;
}

void ProfileManager::setStoragePath(const QString &storagePath) {
    m_storagePath = storagePath;
    QDir().mkpath(m_storagePath);
}

bool ProfileManager::createProfile(const QString &name) {
    if (!m_modManager) {
        emit errorOccurred("ModManager not set");
        return false;
    }

    if (name.trimmed().isEmpty()) {
        emit errorOccurred("Profile name cannot be empty");
        return false;
    }

    for (const ProfileInfo &profile : m_profiles) {
        if (profile.name == name) {
            emit errorOccurred("Profile with this name already exists");
            return false;
        }
    }

    ProfileInfo profile = captureCurrentState();
    profile.id = ProfileInfo::generateId();
    profile.name = name;

    m_profiles.append(profile);
    saveProfiles();
    setActiveProfile(profile.id);

    emit profileCreated(profile.id);
    emit profilesChanged();

    qDebug() << "Created profile:" << name << "with" << profile.modConfigs.size() << "mods";
    return true;
}

bool ProfileManager::updateProfile(const QString &profileId) {
    if (!m_modManager) {
        emit errorOccurred("ModManager not set");
        return false;
    }

    auto it = std::find_if(m_profiles.begin(), m_profiles.end(),
                          [&profileId](const ProfileInfo &p) { return p.id == profileId; });

    if (it == m_profiles.end()) {
        qWarning() << "Profile not found:" << profileId;
        emit errorOccurred(tr("Profile not found."));
        return false;
    }

    ProfileInfo currentState = captureCurrentState();
    it->modConfigs = currentState.modConfigs;
    it->modifiedDate = QDateTime::currentDateTime();

    saveProfiles();
    emit profilesChanged();

    qDebug() << "Updated profile:" << it->name;
    return true;
}

bool ProfileManager::renameProfile(const QString &profileId, const QString &newName) {
    if (newName.trimmed().isEmpty()) {
        emit errorOccurred("Profile name cannot be empty");
        return false;
    }

    auto it = std::find_if(m_profiles.begin(), m_profiles.end(),
                          [&profileId](const ProfileInfo &p) { return p.id == profileId; });

    if (it == m_profiles.end()) {
        emit errorOccurred("Profile not found");
        return false;
    }

    for (const ProfileInfo &profile : m_profiles) {
        if (profile.name == newName && profile.id != profileId) {
            emit errorOccurred("Profile with this name already exists");
            return false;
        }
    }

    it->name = newName;
    saveProfiles();
    emit profilesChanged();

    qDebug() << "Renamed profile to:" << newName;
    return true;
}

bool ProfileManager::deleteProfile(const QString &profileId) {
    auto it = std::find_if(m_profiles.begin(), m_profiles.end(),
                          [&profileId](const ProfileInfo &p) { return p.id == profileId; });

    if (it == m_profiles.end()) {
        qWarning() << "Profile not found:" << profileId;
        emit errorOccurred(tr("Profile not found."));
        return false;
    }

    QString name = it->name;
    m_profiles.erase(it);

    if (m_activeProfileId == profileId) {
        clearActiveProfile();
    }

    saveProfiles();
    emit profileDeleted(profileId);
    emit profilesChanged();

    qDebug() << "Deleted profile:" << name;
    return true;
}

bool ProfileManager::reorderProfiles(const QList<QString> &orderedProfileIds) {
    if (orderedProfileIds.size() != m_profiles.size()) {
        emit errorOccurred("Profile count mismatch during reordering");
        return false;
    }

    QList<ProfileInfo> reorderedProfiles;
    for (const QString &profileId : orderedProfileIds) {
        auto it = std::find_if(m_profiles.begin(), m_profiles.end(),
                              [&profileId](const ProfileInfo &p) { return p.id == profileId; });
        if (it == m_profiles.end()) {
            qWarning() << "Profile not found during reordering:" << profileId;
            emit errorOccurred(tr("Profile not found."));
            return false;
        }
        reorderedProfiles.append(*it);
    }

    m_profiles = reorderedProfiles;
    saveProfiles();
    emit profilesChanged();

    return true;
}

ProfileInfo ProfileManager::getProfile(const QString &profileId) const {
    auto it = std::find_if(m_profiles.begin(), m_profiles.end(),
                          [&profileId](const ProfileInfo &p) { return p.id == profileId; });
    return it != m_profiles.end() ? *it : ProfileInfo();
}

QList<ProfileInfo> ProfileManager::getProfiles() const {
    return m_profiles;
}

ProfileValidationResult ProfileManager::validateProfile(const QString &profileId) const {
    ProfileValidationResult result;
    result.isValid = false;

    if (!m_modManager) {
        return result;
    }

    ProfileInfo profile = getProfile(profileId);
    if (profile.id.isEmpty()) {
        return result;
    }

    QList<ModInfo> availableMods = m_modManager->getMods();
    result.totalModsCount = profile.modConfigs.size();
    result.availableModsCount = 0;

    for (const ModConfig &config : profile.modConfigs) {
        bool found = false;
        QString nexusId;

        for (const ModInfo &mod : availableMods) {
            if (mod.id == config.modId) {
                found = true;
                result.availableModsCount++;
                if (!mod.nexusModId.isEmpty()) {
                    nexusId = mod.nexusModId;
                }
                break;
            }
        }

        if (!found) {
            MissingModInfo missingInfo;
            missingInfo.modId = config.modId;
            missingInfo.nexusModId = nexusId;
            result.missingMods.append(missingInfo);
        }
    }

    result.isValid = !result.hasMissingMods();
    return result;
}

CancelTokenPtr ProfileManager::applyProfileAsync(const QString &profileId, bool ignoreWarnings, QObject *context,
                                                 std::function<void(bool)> onFinished) {
    const auto fail = [&](const QString &message) {
        emit errorOccurred(message);
        onFinished(false);
        return CancelTokenPtr();
    };

    if (!m_modManager) {
        return fail("ModManager not set");
    }

    ProfileInfo profile = getProfile(profileId);
    if (profile.id.isEmpty()) {
        qWarning() << "Profile not found:" << profileId;
        return fail(tr("Profile not found."));
    }

    if (!ignoreWarnings && validateProfile(profileId).hasMissingMods()) {
        return fail("Cannot apply profile: some mods are missing. Use validation to see details.");
    }

    const QStringList idsToEnable = prepareProfile(profile);

    QPointer<ProfileManager> self(this);
    return m_modManager->setModsEnabledAsync(idsToEnable, true, context,
        [self, profileId, name = profile.name, onFinished = std::move(onFinished)](const ModManager::EnableOutcome &outcome) {
        // Mods that could not be enabled were already reported one by one; the profile still counts as applied.
        if (!self || outcome.cancelled) {
            onFinished(false);
            return;
        }
        self->setActiveProfile(profileId);
        emit self->profileApplied(profileId);
        qDebug() << "Applied profile:" << name;
        onFinished(true);
    });
}

bool ProfileManager::exportProfile(const QString &profileId, const QString &filePath) {
    ProfileInfo profile = getProfile(profileId);
    if (profile.id.isEmpty()) {
        qWarning() << "Profile not found:" << profileId;
        emit errorOccurred(tr("Profile not found."));
        return false;
    }

    if (!m_modManager) {
        emit errorOccurred("ModManager not set");
        return false;
    }

    if (filePath.endsWith(".json", Qt::CaseInsensitive)) {
        QJsonObject rootObj;
        rootObj["profile"] = profile.toJson();

        QJsonDocument doc(rootObj);
        QFile file(filePath);

        if (!file.open(QIODevice::WriteOnly)) {
            emit errorOccurred("Failed to open file for writing: " + filePath);
            return false;
        }

        file.write(doc.toJson(QJsonDocument::Indented));
        file.close();

        qDebug() << "Exported profile to:" << filePath;
        return true;
    }

    ProfileInfo exportProfile = profile;
    QList<ModConfig> enabledConfigs;
    for (const ModConfig &config : profile.modConfigs) {
        if (config.enabled) {
            enabledConfigs.append(config);
        }
    }
    exportProfile.modConfigs = enabledConfigs;

    QJsonObject rootObj;
    rootObj["profile"] = exportProfile.toJson();
    QJsonDocument profileDoc(rootObj);

    QJsonArray modsArray;
    QMap<QString, ModInfo> modsById;
    QList<ModInfo> allMods = m_modManager->getMods();
    for (const ModConfig &config : exportProfile.modConfigs) {
        auto it = std::find_if(allMods.begin(), allMods.end(),
                               [&config](const ModInfo &mod) { return mod.id == config.modId; });
        if (it == allMods.end()) {
            ModInfo missingMod = m_modManager->getMod(config.modId);
            QString label = missingMod.name.isEmpty() ? config.modId : missingMod.name;
            qWarning() << "Profile export: missing mod file for" << label;
            emit errorOccurred(tr("Cannot export profile: mod file missing for \"%1\". "
                                  "Try removing and re-adding the mod.").arg(label));
            return false;
        }
        modsById.insert(it->id, *it);
        modsArray.append(it->toJson());
    }

    QJsonObject modsObj;
    modsObj["mods"] = modsArray;
    QJsonDocument modsDoc(modsObj);

    QString error;
    QString archivePath = ensureArchiveExtension(filePath);

    archive *a = archive_write_new();
    archive_write_set_format_zip(a);
#ifdef _WIN32
    const int openResult = archive_write_open_filename_w(a, reinterpret_cast<const wchar_t *>(archivePath.utf16()));
#else
    const int openResult = archive_write_open_filename(a, archivePath.toUtf8().constData());
#endif
    if (openResult != ARCHIVE_OK) {
        emit errorOccurred(QString("Failed to create archive: %1").arg(archive_error_string(a)));
        archive_write_free(a);
        return false;
    }

    if (!writeArchiveEntry(a, QLatin1String(kProfileJsonName),
                           profileDoc.toJson(QJsonDocument::Indented), &error)
        || !writeArchiveEntry(a, QLatin1String(kModsJsonName),
                              modsDoc.toJson(QJsonDocument::Indented), &error)) {
        emit errorOccurred(error);
        archive_write_close(a);
        archive_write_free(a);
        return false;
    }

    for (auto it = modsById.constBegin(); it != modsById.constEnd(); ++it) {
        const ModInfo &mod = it.value();
        const QString sourcePath = m_modManager->getModsStoragePath() + "/" + mod.fileName;
        const QString archiveName = QString("%1/%2")
            .arg(QLatin1String(kModsDirName))
            .arg(mod.fileName);
        if (!writeArchiveFile(a, archiveName, sourcePath, &error)) {
            emit errorOccurred(error);
            archive_write_close(a);
            archive_write_free(a);
            return false;
        }
    }

    archive_write_close(a);
    archive_write_free(a);

    qDebug() << "Exported profile to:" << archivePath;
    return true;
}

QString ProfileManager::addImportedProfile(ProfileInfo profile) {
    profile.id = ProfileInfo::generateId();

    const QString baseName = profile.name;
    for (int suffix = 1; std::ranges::any_of(m_profiles, [&profile](const ProfileInfo &existing) {
             return existing.name == profile.name;
         }); ++suffix) {
        profile.name = baseName + QString(" (%1)").arg(suffix);
    }

    m_profiles.append(profile);
    saveProfiles();
    emit profileCreated(profile.id);
    emit profilesChanged();

    qDebug() << "Imported profile:" << profile.name;
    return profile.id;
}

bool ProfileManager::importProfile(const QString &filePath, QString &importedProfileId,
                                   ImportConflictResolver resolver) {
    if (filePath.endsWith(".json", Qt::CaseInsensitive)) {
    QFile file(filePath);
    if (!file.open(QIODevice::ReadOnly)) {
        emit errorOccurred("Failed to open file for reading: " + filePath);
        return false;
    }

    QByteArray data = file.readAll();
    file.close();

    QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) {
        emit errorOccurred("Invalid profile file format");
        return false;
    }

    QJsonObject rootObj = doc.object();
    if (!rootObj.contains("profile")) {
        emit errorOccurred("Invalid profile file: missing 'profile' key");
        return false;
    }

    ProfileInfo profile = ProfileInfo::fromJson(rootObj["profile"].toObject());

    importedProfileId = addImportedProfile(profile);
    return true;
    }

    if (!m_modManager) {
        emit errorOccurred("ModManager not set");
        return false;
    }

    QTemporaryDir tempDir;
    if (!tempDir.isValid()) {
        emit errorOccurred("Failed to create temporary directory");
        return false;
    }

    QString error;
    if (!UpdateArchiveExtractor::extractArchive(filePath, tempDir.path(), &error)) {
        emit errorOccurred(error);
        return false;
    }

    QFile profileFile(tempDir.path() + "/" + QLatin1String(kProfileJsonName));
    if (!profileFile.open(QIODevice::ReadOnly)) {
        emit errorOccurred("Profile archive missing profile.json");
        return false;
    }

    QJsonDocument profileDoc = QJsonDocument::fromJson(profileFile.readAll());
    profileFile.close();
    if (!profileDoc.isObject()) {
        emit errorOccurred("Invalid profile archive format");
        return false;
    }

    QJsonObject profileRoot = profileDoc.object();
    if (!profileRoot.contains("profile")) {
        emit errorOccurred("Invalid profile archive: missing profile metadata");
        return false;
    }

    ProfileInfo profile = ProfileInfo::fromJson(profileRoot["profile"].toObject());

    QFile modsFile(tempDir.path() + "/" + QLatin1String(kModsJsonName));
    if (!modsFile.open(QIODevice::ReadOnly)) {
        emit errorOccurred("Profile archive missing mods.json");
        return false;
    }

    QJsonDocument modsDoc = QJsonDocument::fromJson(modsFile.readAll());
    modsFile.close();
    if (!modsDoc.isObject()) {
        emit errorOccurred("Invalid mods metadata in profile archive");
        return false;
    }

    QJsonArray modsArray = modsDoc.object()["mods"].toArray();
    QMap<QString, ModInfo> modsById;
    for (const QJsonValue &value : modsArray) {
        ModInfo mod = ModInfo::fromJson(value.toObject());
        if (!mod.id.isEmpty()) {
            modsById.insert(mod.id, mod);
        }
    }

    const QString modsDirPath = tempDir.path() + "/" + QLatin1String(kModsDirName);
    QDir modsDir(modsDirPath);
    if (!modsDir.exists()) {
        emit errorOccurred("Profile archive missing mods directory");
        return false;
    }

    QMap<QString, ModInfo> existingByFileName;
    QMap<QByteArray, ModInfo> existingByHash;
    QSet<QString> existingFileNames;
    const QList<ModInfo> existingMods = m_modManager->getMods();
    const QString modsStoragePath = m_modManager->getModsStoragePath();

    for (const ModInfo &mod : existingMods) {
        const QString key = mod.fileName.toLower();
        existingByFileName.insert(key, mod);
        existingFileNames.insert(key);

        const QString existingPath = modsStoragePath + "/" + mod.fileName;
        if (QFile::exists(existingPath)) {
            const QByteArray hash = computeFileHash(existingPath);
            if (!hash.isEmpty()) {
                existingByHash.insert(hash, mod);
            }
        }
    }

    QMap<QString, QString> idMap;
    for (const ModConfig &config : profile.modConfigs) {
        if (!modsById.contains(config.modId)) {
            continue;
        }
        const ModInfo &meta = modsById[config.modId];
        const QString pakPath = modsDir.filePath(meta.fileName);
        if (!QFile::exists(pakPath)) {
            emit errorOccurred("Missing mod file in profile archive: " + meta.fileName);
            return false;
        }

        const QString fileNameKey = meta.fileName.toLower();
        ModInfo existingMod;
        bool checksumMatch = false;

        if (existingByFileName.contains(fileNameKey)) {
            existingMod = existingByFileName.value(fileNameKey);
        } else {
            const QByteArray incomingHash = computeFileHash(pakPath);
            if (!incomingHash.isEmpty() && existingByHash.contains(incomingHash)) {
                existingMod = existingByHash.value(incomingHash);
                checksumMatch = true;
            }
        }

        ImportConflictAction action = ImportConflictAction::Ignore;
        if (!existingMod.id.isEmpty() && resolver) {
            action = resolver(meta, existingMod, checksumMatch);
        }

        if (!existingMod.id.isEmpty()) {
            if (action == ImportConflictAction::Ignore) {
                idMap.insert(config.modId, existingMod.id);
                continue;
            }

            if (action == ImportConflictAction::Overwrite) {
                if (!checksumMatch) {
                    if (!m_modManager->replaceMod(existingMod.id, pakPath,
                                                  meta.version, meta.nexusFileId,
                                                  meta.uploadDate)) {
                        return false;
                    }
                }

                ModInfo updated = existingMod;
                if (!meta.name.isEmpty()) {
                    updated.name = meta.name;
                }
                applyMetadata(updated, meta);
                m_modManager->updateModMetadata(updated);

                idMap.insert(config.modId, existingMod.id);
                continue;
            }
        }

        // A conflicting mod that is kept twice needs a file name of its own.
        QString duplicateName;
        if (!existingMod.id.isEmpty()) {
            const QFileInfo metaFile(meta.fileName);
            int suffix = 1;
            do {
                duplicateName = QString("%1_dup%2").arg(metaFile.completeBaseName()).arg(suffix++);
            } while (existingFileNames.contains((duplicateName + "." + metaFile.suffix()).toLower()));
        }

        if (!m_modManager->addMod(pakPath, {.name = duplicateName})) {
            return false;
        }

        ModInfo added = m_modManager->getMods().last();
        if (!duplicateName.isEmpty()) {
            added.name = duplicateName;
        } else if (!meta.name.isEmpty()) {
            added.name = meta.name;
        }
        applyMetadata(added, meta);
        m_modManager->updateModMetadata(added);

        existingFileNames.insert(added.fileName.toLower());
        idMap.insert(config.modId, added.id);
    }

    QList<ModConfig> remappedConfigs;
    for (ModConfig config : profile.modConfigs) {
        if (idMap.contains(config.modId)) {
            config.modId = idMap.value(config.modId);
            remappedConfigs.append(config);
        }
    }
    profile.modConfigs = remappedConfigs;
    importedProfileId = addImportedProfile(profile);
    return true;
}

bool ProfileManager::loadProfiles() {
    QString filePath = getStorageFilePath();
    QFile file(filePath);

    // Until a load succeeds nothing is saved, so an unreadable file is not replaced by an empty one.
    m_loadFailed = true;

    if (!file.open(QIODevice::ReadOnly)) {
        if (file.exists()) {
            emit errorOccurred(tr("The profiles could not be read: %1").arg(filePath));
            return false;
        }
        m_loadFailed = false;
        qDebug() << "No profiles file found, starting fresh";
        return true;
    }

    QByteArray data = file.readAll();
    file.close();

    QJsonDocument doc = QJsonDocument::fromJson(data);
    if (!doc.isObject()) {
        emit errorOccurred(tr("The profiles could not be read: %1").arg(filePath));
        return false;
    }
    m_loadFailed = false;

    QJsonObject rootObj = doc.object();
    QJsonArray profilesArray = rootObj["profiles"].toArray();

    m_profiles.clear();
    for (const QJsonValue &value : profilesArray) {
        ProfileInfo profile = ProfileInfo::fromJson(value.toObject());
        m_profiles.append(profile);
    }

    m_activeProfileId = rootObj["activeProfileId"].toString();

    qDebug() << "Loaded" << m_profiles.size() << "profiles";
    return true;
}

bool ProfileManager::saveProfiles() {
    if (m_loadFailed) {
        emit errorOccurred(tr("Profiles were not saved because the stored ones could not be read: %1")
                               .arg(getStorageFilePath()));
        return false;
    }

    QJsonArray profilesArray;
    for (const ProfileInfo &profile : m_profiles) {
        profilesArray.append(profile.toJson());
    }

    QJsonObject rootObj;
    rootObj["profiles"] = profilesArray;
    rootObj["activeProfileId"] = m_activeProfileId;

    QJsonDocument doc(rootObj);
    QString filePath = getStorageFilePath();
    QSaveFile file(filePath);

    if (!file.open(QIODevice::WriteOnly) || file.write(doc.toJson(QJsonDocument::Indented)) < 0 || !file.commit()) {
        emit errorOccurred("Failed to save profiles");
        return false;
    }

    qDebug() << "Saved" << m_profiles.size() << "profiles";
    return true;
}

void ProfileManager::setActiveProfile(const QString &profileId) {
    if (m_activeProfileId != profileId) {
        m_activeProfileId = profileId;
        saveProfiles();
        emit activeProfileChanged(profileId);
    }
}

void ProfileManager::clearActiveProfile() {
    if (!m_activeProfileId.isEmpty()) {
        m_activeProfileId.clear();
        saveProfiles();
        emit activeProfileChanged(QString());
    }
}

bool ProfileManager::isProfileActive(const QString &profileId) const {
    return m_activeProfileId == profileId;
}

QString ProfileManager::getStorageFilePath() const {
    return m_storagePath + "/profiles.json";
}

ProfileInfo ProfileManager::captureCurrentState() const {
    ProfileInfo profile;

    if (!m_modManager) {
        return profile;
    }

    QList<ModInfo> mods = m_modManager->getMods();
    for (const ModInfo &mod : mods) {
        ModConfig config;
        config.modId = mod.id;
        config.enabled = mod.enabled;
        config.priority = mod.priority;
        profile.modConfigs.append(config);
    }

    return profile;
}

QStringList ProfileManager::prepareProfile(const ProfileInfo &profile) {
    QList<ModInfo> allMods = m_modManager->getMods();
    for (const ModInfo &mod : allMods) {
        if (mod.enabled) {
            m_modManager->disableMod(mod.id);
        }
    }

    QMap<QString, int> priorityMap;
    for (const ModConfig &config : profile.modConfigs) {
        priorityMap.insert(config.modId, config.priority);
    }

    m_modManager->batchSetModPriorities(priorityMap);

    QStringList idsToEnable;
    for (const ModConfig &config : profile.modConfigs) {
        if (config.enabled) {
            idsToEnable.append(config.modId);
        }
    }
    return idsToEnable;
}
