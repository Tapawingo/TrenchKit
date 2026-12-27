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
    return hash.addData(&file) ? hash.result() : QByteArray();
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
    qint64 written = 0;
    while (!source.atEnd()) {
        const qint64 readBytes = source.read(buffer.data(), buffer.size());
        if (readBytes <= 0) {
            break;
        }
        written += readBytes;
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
    if (written != fileInfo.size()) {
        if (error) {
            *error = "Failed to read mod file: " + sourcePath;
        }
        return false;
    }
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
    if (it == m_profiles.end()) {
        return {};
    }

    // A mod that was removed and added again has a new id, but still its file name.
    ProfileInfo profile = *it;
    const QList<ModInfo> mods = m_modManager ? m_modManager->getMods() : QList<ModInfo>{};
    for (ModConfig &config : profile.modConfigs) {
        if (std::ranges::find(mods, config.modId, &ModInfo::id) != mods.end()) {
            continue;
        }
        const auto sameFile = std::ranges::find_if(mods, [&config](const ModInfo &mod) {
            return mod.fileName.compare(config.fileName, Qt::CaseInsensitive) == 0;
        });
        if (sameFile != mods.end()) {
            config.modId = sameFile->id;
        }
    }
    return profile;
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
        for (const ModInfo &mod : availableMods) {
            if (mod.id == config.modId) {
                found = true;
                result.availableModsCount++;
                break;
            }
        }

        if (!found) {
            result.missingMods.append(config);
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

    QStringList idsToEnable;
    for (const ModConfig &config : std::as_const(profile.modConfigs)) {
        if (config.enabled) {
            idsToEnable.append(config.modId);
        }
    }

    // Mods that are on before and after stay in the game folder, so their paks are not copied again.
    // Another mod that stays on would be mixed into the profile; the reason was already reported.
    if (!m_modManager->disableAllMods(idsToEnable)) {
        onFinished(false);
        return nullptr;
    }
    m_modManager->setPendingRestore({});

    QMap<QString, int> priorities;
    for (const ModConfig &config : std::as_const(profile.modConfigs)) {
        priorities.insert(config.modId, config.priority);
    }
    m_modManager->batchSetModPriorities(priorities);

    QPointer<ProfileManager> self(this);
    return m_modManager->setModsEnabledAsync(idsToEnable, true, context,
        [self, profileId, name = profile.name, onFinished = std::move(onFinished)](const ModManager::EnableOutcome &outcome) {
        // Mods that could not be enabled were already reported one by one; the profile still counts as applied.
        if (self && outcome.cancelled) {
            self->clearActiveProfile(); // Only some of its mods are on, so no profile matches.
        }
        if (!self || outcome.cancelled) {
            onFinished(false);
            return;
        }
        self->setActiveProfile(profileId);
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
    // Written under another name first, so a failed export never replaces an older good one.
    const QString partPath = archivePath + ".part";

    archive *a = archive_write_new();
    archive_write_set_format_zip(a);
#ifdef _WIN32
    const int openResult = archive_write_open_filename_w(a, reinterpret_cast<const wchar_t *>(partPath.utf16()));
#else
    const int openResult = archive_write_open_filename(a, partPath.toUtf8().constData());
#endif
    if (openResult != ARCHIVE_OK) {
        emit errorOccurred(QString("Failed to create archive: %1").arg(archive_error_string(a)));
        archive_write_free(a);
        return false;
    }

    const auto fail = [&](const QString &message) {
        archive_write_free(a);
        QFile::remove(partPath);
        emit errorOccurred(message);
        return false;
    };

    if (!writeArchiveEntry(a, QLatin1String(kProfileJsonName),
                           profileDoc.toJson(QJsonDocument::Indented), &error)
        || !writeArchiveEntry(a, QLatin1String(kModsJsonName),
                              modsDoc.toJson(QJsonDocument::Indented), &error)) {
        return fail(error);
    }

    for (auto it = modsById.constBegin(); it != modsById.constEnd(); ++it) {
        const ModInfo &mod = it.value();
        const QString sourcePath = m_modManager->getModsStoragePath() + "/" + mod.fileName;
        const QString archiveName = QString("%1/%2")
            .arg(QLatin1String(kModsDirName))
            .arg(mod.fileName);
        if (!writeArchiveFile(a, archiveName, sourcePath, &error)) {
            return fail(error);
        }
    }

    // Closing writes the zip directory; without it the archive cannot be read.
    if (archive_write_close(a) != ARCHIVE_OK) {
        return fail(QString("Failed to write archive: %1").arg(archive_error_string(a)));
    }
    archive_write_free(a);

    if ((QFile::exists(archivePath) && !QFile::remove(archivePath)) || !QFile::rename(partPath, archivePath)) {
        QFile::remove(partPath);
        emit errorOccurred("Failed to write file: " + archivePath);
        return false;
    }

    qDebug() << "Exported profile to:" << archivePath;
    return true;
}

QString ProfileManager::finishImport(const ImportPlan &plan) {
    ProfileInfo profile = plan.profile;
    profile.id = ProfileInfo::generateId();

    const QString baseName = profile.name;
    for (int suffix = 1; std::ranges::any_of(m_profiles, [&profile](const ProfileInfo &existing) {
             return existing.name == profile.name;
         }); ++suffix) {
        profile.name = baseName + QString(" (%1)").arg(suffix);
    }

    m_profiles.append(profile);
    saveProfiles();
    emit profilesChanged();

    qDebug() << "Imported profile:" << profile.name;
    return profile.id;
}

bool ProfileManager::importProfile(const QString &filePath, QString &importedProfileId,
                                   ImportConflictResolver resolver) {
    std::optional<ImportPlan> plan = readImport(filePath);
    if (!plan) {
        return false;
    }
    resolveImport(*plan, resolver);
    if (!installImport(*plan)) {
        return false;
    }
    importedProfileId = finishImport(*plan);
    return true;
}

std::optional<ProfileManager::ImportPlan> ProfileManager::readImport(const QString &filePath) {
    ImportPlan plan;
    if (!m_modManager) {
        emit errorOccurred("ModManager not set");
        return std::nullopt;
    }

    plan.files = std::make_shared<QTemporaryDir>();
    const QTemporaryDir &tempDir = *plan.files;
    if (!tempDir.isValid()) {
        emit errorOccurred("Failed to create temporary directory");
        return std::nullopt;
    }

    QString error;
    if (!UpdateArchiveExtractor::extractArchive(filePath, tempDir.path(), &error)) {
        emit errorOccurred(error);
        return std::nullopt;
    }

    QFile profileFile(tempDir.path() + "/" + QLatin1String(kProfileJsonName));
    if (!profileFile.open(QIODevice::ReadOnly)) {
        emit errorOccurred("Profile archive missing profile.json");
        return std::nullopt;
    }

    QJsonDocument profileDoc = QJsonDocument::fromJson(profileFile.readAll());
    profileFile.close();
    if (!profileDoc.isObject()) {
        emit errorOccurred("Invalid profile archive format");
        return std::nullopt;
    }

    QJsonObject profileRoot = profileDoc.object();
    if (!profileRoot.contains("profile")) {
        emit errorOccurred("Invalid profile archive: missing profile metadata");
        return std::nullopt;
    }

    plan.profile = ProfileInfo::fromJson(profileRoot["profile"].toObject());

    QFile modsFile(tempDir.path() + "/" + QLatin1String(kModsJsonName));
    if (!modsFile.open(QIODevice::ReadOnly)) {
        emit errorOccurred("Profile archive missing mods.json");
        return std::nullopt;
    }

    QJsonDocument modsDoc = QJsonDocument::fromJson(modsFile.readAll());
    modsFile.close();
    if (!modsDoc.isObject()) {
        emit errorOccurred("Invalid mods metadata in profile archive");
        return std::nullopt;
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
        return std::nullopt;
    }

    QMap<QString, ModInfo> existingByFileName;
    QMap<QByteArray, ModInfo> existingByHash;
    const QList<ModInfo> existingMods = m_modManager->getMods();
    const QString modsStoragePath = m_modManager->getModsStoragePath();

    // Reading a whole pak is slow, so only those that can be equal to an imported one are hashed.
    QSet<qint64> incomingSizes;
    for (const QFileInfo &info : modsDir.entryInfoList(QDir::Files)) {
        incomingSizes.insert(info.size());
    }

    for (const ModInfo &mod : existingMods) {
        const QString key = mod.fileName.toLower();
        existingByFileName.insert(key, mod);

        const QString existingPath = modsStoragePath + "/" + mod.fileName;
        if (incomingSizes.contains(QFileInfo(existingPath).size())) {
            const QByteArray hash = computeFileHash(existingPath);
            if (!hash.isEmpty()) {
                existingByHash.insert(hash, mod);
            }
        }
    }

    for (const ModConfig &config : std::as_const(plan.profile.modConfigs)) {
        if (!modsById.contains(config.modId)) {
            continue;
        }
        ImportItem item;
        item.profileModId = config.modId;
        item.incoming = modsById[config.modId];
        // Profiles come from other players: a path instead of a plain name would leave the unpacked folder.
        const QString &name = item.incoming.fileName;
        if (name.contains('\\') || QFileInfo(name).fileName() != name) {
            emit errorOccurred(tr("The profile contains an invalid mod file name: %1").arg(name));
            return std::nullopt;
        }
        item.pakPath = modsDir.filePath(name);
        if (!QFile::exists(item.pakPath)) {
            emit errorOccurred("Missing mod file in profile archive: " + item.incoming.fileName);
            return std::nullopt;
        }

        const QString fileNameKey = item.incoming.fileName.toLower();
        if (existingByFileName.contains(fileNameKey)) {
            item.existing = existingByFileName.value(fileNameKey);
        } else {
            const QByteArray incomingHash = computeFileHash(item.pakPath);
            if (!incomingHash.isEmpty() && existingByHash.contains(incomingHash)) {
                item.existing = existingByHash.value(incomingHash);
                item.checksumMatch = true;
            }
        }
        plan.items.append(item);
    }
    return plan;
}

void ProfileManager::resolveImport(ImportPlan &plan, const ImportConflictResolver &resolver) {
    for (ImportItem &item : plan.items) {
        if (!item.existing.id.isEmpty() && resolver) {
            item.action = resolver(item.incoming, item.existing, item.checksumMatch);
        }
    }
}

bool ProfileManager::installImport(ImportPlan &plan) {
    QSet<QString> existingFileNames;
    for (const ModInfo &mod : m_modManager->getMods()) {
        existingFileNames.insert(mod.fileName.toLower());
    }

    QMap<QString, QString> idMap;
    for (const ImportItem &item : std::as_const(plan.items)) {
        const ModInfo &meta = item.incoming;
        const bool hasExisting = !item.existing.id.isEmpty();

        if (hasExisting && item.action == ImportConflictAction::Ignore) {
            idMap.insert(item.profileModId, item.existing.id);
            continue;
        }

        if (hasExisting && item.action == ImportConflictAction::Overwrite) {
            if (!item.checksumMatch
                && !m_modManager->replaceMod(item.existing.id, item.pakPath, meta.version, meta.nexusFileId,
                                             meta.uploadDate)) {
                return false;
            }

            ModInfo updated = item.existing;
            if (!meta.name.isEmpty()) {
                updated.name = meta.name;
            }
            applyMetadata(updated, meta);
            m_modManager->updateModMetadata(updated);

            idMap.insert(item.profileModId, item.existing.id);
            continue;
        }

        // A conflicting mod that is kept twice needs a file name of its own.
        QString duplicateName;
        QString duplicateFile;
        if (hasExisting) {
            const QFileInfo metaFile(meta.fileName);
            int suffix = 1;
            do {
                duplicateName = QString("%1_dup%2").arg(metaFile.completeBaseName()).arg(suffix++);
                duplicateFile = duplicateName + ".pak";
            } while (existingFileNames.contains(duplicateFile.toLower()));
        }

        QString addedId;
        if (!m_modManager->addMod(item.pakPath, {.fileName = duplicateFile}, &addedId)) {
            return false;
        }

        ModInfo added = m_modManager->getMod(addedId);
        if (!duplicateName.isEmpty()) {
            added.name = duplicateName;
        } else if (!meta.name.isEmpty()) {
            added.name = meta.name;
        }
        applyMetadata(added, meta);
        m_modManager->updateModMetadata(added);

        existingFileNames.insert(added.fileName.toLower());
        idMap.insert(item.profileModId, added.id);
    }

    QList<ModConfig> remappedConfigs;
    for (ModConfig config : std::as_const(plan.profile.modConfigs)) {
        if (idMap.contains(config.modId)) {
            config.modId = idMap.value(config.modId);
            config.fileName = m_modManager->getMod(config.modId).fileName;
            remappedConfigs.append(config);
        }
    }
    plan.profile.modConfigs = remappedConfigs;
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
        config.fileName = mod.fileName;
        config.enabled = mod.enabled;
        config.priority = mod.priority;
        profile.modConfigs.append(config);
    }

    return profile;
}
