/**
 * @file ModConflictDetector.h
 * @brief Async service that detects pak file conflicts between enabled mods.
 */
#ifndef MODCONFLICTDETECTOR_H
#define MODCONFLICTDETECTOR_H

#include <QObject>
#include <QString>
#include <QMap>
#include <QStringList>
#include <QSet>
#include <QFutureWatcher>
#include <QMutex>
#include <QDateTime>
#include "core/models/ModInfo.h"

/**
 * @brief Conflict summary for a single mod.
 *
 * @c conflictingFilePaths lists files that this mod shares with lower-priority
 * mods (i.e. files this mod overwrites). @c overwrittenFilePaths lists files
 * that are overwritten by a higher-priority mod, effectively hiding them.
 */
struct ConflictInfo {
    int modPriority = 0;
    QStringList conflictingModIds;     ///< IDs of mods that share at least one pak path with this mod.
    QStringList conflictingModNames;   ///< Display names corresponding to @c conflictingModIds.
    QList<int> conflictingModPriorities;
    QStringList conflictingFilePaths;  ///< Paths this mod shares with lower-priority mods.
    QStringList allConflictingFilePaths; ///< All shared paths regardless of direction.
    QSet<QString> overwrittenFilePaths; ///< Paths where a higher-priority mod wins over this mod.
    int fileConflictCount = 0;
    bool notChecked = false; ///< The file list of the pak could not be read, so conflicts are unknown.

    bool hasConflicts() const { return !conflictingModIds.isEmpty(); }
    /**
     * @brief Returns true when every conflicting file is overwritten by a higher-priority mod.
     */
    bool isEntirelyOverwritten() const {
        return !overwrittenFilePaths.isEmpty() &&
               overwrittenFilePaths.size() == fileConflictCount;
    }
};

class ModManager;

/**
 * @brief Scans enabled mods for pak path overlaps and caches the results.
 *
 * The scan runs on a background thread via @c QtConcurrent. Results are
 * persisted to @c conflict_cache.json so repeated launches are fast.
 */
class ModConflictDetector : public QObject {
    Q_OBJECT

public:
    explicit ModConflictDetector(ModManager *modManager, QObject *parent = nullptr);
    ~ModConflictDetector() override;

    /**
     * @brief Returns the cached conflict summary for @p modId, or a default if not yet scanned.
     */
    [[nodiscard]] ConflictInfo getConflictInfo(const QString &modId) const;
public slots:
    /**
     * @brief Starts an async scan; emits @c scanComplete when finished.
     *
     * A call during a scan makes another one follow, so the last result always matches the current list.
     */
    void scanForConflicts();

signals:
    /**
     * @brief Emitted when the scan finishes successfully with the full conflict map.
     */
    void scanComplete(QMap<QString, ConflictInfo> conflicts);
    void errorOccurred(QString message);

private slots:
    void onScanComplete();

private:
    struct ModFileCache {
        QString modId;
        QString modName;
        int priority;
        QStringList filePaths;
    };

    /// File list of a pak, reused by later scans while the pak has not changed.
    struct CachedFileList {
        QString fileName;
        QDateTime lastModified;
        qint64 fileSize;
        QStringList filePaths;
    };

    struct ScanInput {
        QList<ModInfo> mods;
        QString modsStoragePath;
        QMap<QString, CachedFileList> fileLists;
    };

    struct ScanResult {
        QMap<QString, ConflictInfo> conflicts;
        QMap<QString, CachedFileList> fileLists;
    };

    static ScanResult detectConflictsWorker(const ScanInput &input);

    ModManager *m_modManager;
    QFutureWatcher<ScanResult> *m_scanWatcher;
    QMap<QString, ConflictInfo> m_conflictCache;
    QMap<QString, CachedFileList> m_fileLists;
    mutable QMutex m_cacheMutex;
    bool m_isScanning = false;
    bool m_rescanNeeded = false;
};

#endif // MODCONFLICTDETECTOR_H
