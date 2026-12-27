#include "ModConflictDetector.h"
#include "core/managers/ModManager.h"
#include "core/utils/PakFileReader.h"
#include <QtConcurrent>
#include <QDebug>
#include <QFileInfo>
#include <QDir>
#include <QRegularExpression>
#include <algorithm>

ModConflictDetector::ModConflictDetector(ModManager *modManager, QObject *parent)
    : QObject(parent)
    , m_modManager(modManager)
    , m_scanWatcher(new QFutureWatcher<ScanResult>(this))
{
    connect(m_scanWatcher, &QFutureWatcher<ScanResult>::finished,
            this, &ModConflictDetector::onScanComplete);
}

ModConflictDetector::~ModConflictDetector() {
    if (m_scanWatcher && m_scanWatcher->isRunning()) {
        m_scanWatcher->cancel();
        m_scanWatcher->waitForFinished();
    }
}

ConflictInfo ModConflictDetector::getConflictInfo(const QString &modId) const {
    QMutexLocker locker(&m_cacheMutex);
    return m_conflictCache.value(modId);
}

void ModConflictDetector::scanForConflicts() {
    if (m_isScanning) {
        m_rescanNeeded = true; // The running scan works on an older list.
        return;
    }

    if (!m_modManager) {
        return;
    }

    ScanInput input;
    input.mods = m_modManager->getMods();
    input.modsStoragePath = m_modManager->getModsStoragePath();
    input.fileLists = m_fileLists;

    m_isScanning = true;

    QFuture<ScanResult> future =
        QtConcurrent::run(&ModConflictDetector::detectConflictsWorker, input);

    m_scanWatcher->setFuture(future);
}

void ModConflictDetector::onScanComplete() {
    m_isScanning = false;

    ScanResult result = m_scanWatcher->result();

    {
        QMutexLocker locker(&m_cacheMutex);
        m_conflictCache = result.conflicts;
    }

    m_fileLists = result.fileLists;

    emit scanComplete(result.conflicts);

    if (m_rescanNeeded) {
        m_rescanNeeded = false;
        scanForConflicts();
    }
}

namespace {

/// Where the game sees a file: two paks may name the same one through different mount points.
QString gamePath(const QString &mountPoint, const QString &path) {
    QString full = mountPoint + "/" + path;
    full.replace('\\', '/');
    full = QDir::cleanPath(full);
    static const QRegularExpression aboveRoot(QStringLiteral("^(?:\\.\\./|/)+"));
    return full.remove(aboveRoot);
}

} // namespace

ModConflictDetector::ScanResult ModConflictDetector::detectConflictsWorker(const ScanInput &input)
{
    ScanResult result;
    QList<ModFileCache> modCaches;

    for (const ModInfo &mod : input.mods) {
        if (!mod.enabled) {
            continue;
        }

        QString pakPath = input.modsStoragePath + "/" + mod.fileName;
        QFileInfo fileInfo(pakPath);

        QStringList filePaths;
        bool usedCache = false;

        if (input.fileLists.contains(mod.id)) {
            const CachedFileList &cached = input.fileLists[mod.id];

            if (cached.fileName == mod.fileName &&
                fileInfo.exists() &&
                cached.lastModified == fileInfo.lastModified() &&
                cached.fileSize == fileInfo.size()) {
                filePaths = cached.filePaths;
                usedCache = true;

                result.fileLists[mod.id] = cached;
            }
        }

        if (!usedCache) {
            auto parseResult = PakFileReader::extractFilePaths(pakPath);

            if (parseResult.success) {
                for (const QString &path : std::as_const(parseResult.filePaths)) {
                    filePaths.append(gamePath(parseResult.mountPoint, path));
                }

                CachedFileList newCache;
                newCache.fileName = mod.fileName;
                newCache.lastModified = fileInfo.lastModified();
                newCache.fileSize = fileInfo.size();
                newCache.filePaths = filePaths;
                result.fileLists[mod.id] = newCache;
            } else {
                qWarning() << "Failed to parse" << mod.fileName << ":" << parseResult.error;
                result.conflicts[mod.id].notChecked = true;
            }
        }

        if (!filePaths.isEmpty()) {
            filePaths.erase(std::remove_if(filePaths.begin(), filePaths.end(),
                [](const QString &path) {
                    return path.endsWith(QStringLiteral("mod/manifest.xml"), Qt::CaseInsensitive);
                }),
                filePaths.end());
        }

        if (!filePaths.isEmpty()) {
            ModFileCache cache;
            cache.modId = mod.id;
            cache.modName = mod.name;
            cache.priority = mod.priority;
            cache.filePaths = filePaths;
            modCaches.append(cache);
        }
    }

    // The game ignores upper and lower case in paths.
    QMap<QString, QList<const ModFileCache*>> fileToMods;
    QHash<QString, QString> displayPaths;
    for (const ModFileCache &cache : modCaches) {
        for (const QString &filePath : cache.filePaths) {
            fileToMods[filePath.toLower()].append(&cache);
            displayPaths.insert(filePath.toLower(), filePath);
        }
    }

    for (auto it = fileToMods.constBegin(); it != fileToMods.constEnd(); ++it) {
        if (it.value().size() <= 1) {
            continue;
        }

        auto modList = it.value();
        std::sort(modList.begin(), modList.end(),
            [](const ModFileCache *a, const ModFileCache *b) {
                return a->priority < b->priority;
            });

        const QString conflictingFile = displayPaths.value(it.key());
        const ModFileCache *winnerMod = modList.last();

        for (const ModFileCache *mod : modList) {
            ConflictInfo &info = result.conflicts[mod->modId];
            info.modPriority = mod->priority;
            info.fileConflictCount++;

            info.allConflictingFilePaths.append(conflictingFile);

            if (mod != winnerMod) {
                info.overwrittenFilePaths.insert(conflictingFile);
            }

            if (info.conflictingFilePaths.size() < 100) {
                info.conflictingFilePaths.append(conflictingFile);
            }

            for (const ModFileCache *otherMod : modList) {
                if (otherMod->modId != mod->modId) {
                    if (!info.conflictingModIds.contains(otherMod->modId)) {
                        info.conflictingModIds.append(otherMod->modId);
                        info.conflictingModNames.append(otherMod->modName);
                        info.conflictingModPriorities.append(otherMod->priority);
                    }
                }
            }
        }
    }

    return result;
}
