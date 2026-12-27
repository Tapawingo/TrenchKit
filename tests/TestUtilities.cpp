#include <QtTest/QtTest>
#include <QtConcurrentRun>

#include "AppFileSwap.h"
#include "core/api/ItchClient.h"
#include "core/api/NexusModsClient.h"
#include "core/managers/ModManager.h"
#include "core/managers/ProfileManager.h"
#include "core/utils/ArchiveExtractor.h"
#include "core/utils/PakFileReader.h"
#include "core/utils/Rar5StoredCrc.h"
#include "core/utils/UpdateArchiveExtractor.h"
#include "core/utils/UpdateCleanup.h"
#include "core/services/ItchModUpdateService.h"
#include "core/services/ModConflictDetector.h"
#include "core/services/ModUpdateService.h"
#include "core/services/UpdaterService.h"
#include "core/utils/NexusUrlParser.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QProcess>
#include <QElapsedTimer>
#include <QTimer>
#include <QNetworkProxy>
#include <QScopeGuard>
#include <QSignalSpy>
#include <QTcpServer>
#include <QTcpSocket>
#include <QThread>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTextStream>
#include <archive.h>
#include <archive_entry.h>

static QString currentVersionString() {
#ifdef TRENCHKIT_VERSION
    return QStringLiteral(TRENCHKIT_VERSION);
#else
    return QStringLiteral("0.0.0");
#endif
}

static bool createZipFromDir(const QString &sourceDir,
                             const QString &zipPath,
                             QString *error) {
#if defined(Q_OS_WIN)
    const QStringList args = {
        "-NoProfile",
        "-Command",
        QString("Compress-Archive -Path \"%1\\*\" -DestinationPath \"%2\" -Force")
            .arg(QDir::toNativeSeparators(sourceDir),
                 QDir::toNativeSeparators(zipPath))
    };
    QProcess process;
    process.start("powershell", args);
    if (!process.waitForFinished(10000)) {
        if (error) {
            *error = "Compress-Archive timed out.";
        }
        return false;
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0) {
        if (error) {
            *error = "Compress-Archive failed.";
        }
        return false;
    }
    return true;
#else
    Q_UNUSED(sourceDir);
    Q_UNUSED(zipPath);
    if (error) {
        *error = "No zip tool available for this platform.";
    }
    return false;
#endif
}

static QString fixture(const QString &name) {
    return QDir(QStringLiteral(TEST_FIXTURES_DIR)).filePath(name);
}

static QByteArray readAll(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

static bool writeAll(const QString &path, const QByteArray &data) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
}

/// Smallest thing PakFileReader::hasPakFooter() accepts: filler plus a 44 byte footer.
static QByteArray validPakBytes() {
    QByteArray bytes(64, 'x');
    QDataStream stream(&bytes, QIODevice::Append);
    stream.setByteOrder(QDataStream::LittleEndian);
    stream << quint32(PakFileReader::PakFooter::MAGIC) << quint32(3) << quint64(0) << quint64(0);
    bytes.append(QByteArray(20, '\0'));
    return bytes;
}

/// A valid pak of roughly @p fillerSize bytes.
static QByteArray pakBytesOfSize(qsizetype fillerSize) {
    return QByteArray(fillerSize, 'y') + validPakBytes().right(44);
}

/// A pak that lists one file. @p blockCount above 0 claims that many compression blocks without having them.
static QByteArray pakWithFile(const QByteArray &mountPoint, const QByteArray &path, quint32 blockCount = 0,
                              const QByteArray &content = "data") {
    QByteArray bytes = QByteArray(53, '\0') + content; // The file's own record header comes before its data.
    QDataStream stream(&bytes, QIODevice::Append);
    stream.setByteOrder(QDataStream::LittleEndian);
    const auto writeString = [&stream](const QByteArray &utf8) {
        const QString text = QString::fromUtf8(utf8);
        if (text.toLatin1() != utf8) { // The game stores such names as UTF-16 with a negative length.
            stream << -static_cast<qint32>(text.size() + 1);
            for (const QChar letter : text) {
                stream << quint16(letter.unicode());
            }
            stream << quint16(0);
            return;
        }
        stream << quint32(utf8.size() + 1);
        stream.writeRawData(utf8.constData(), static_cast<int>(utf8.size()) + 1);
    };
    const auto writeZeros = [&stream](int count) {
        for (int i = 0; i < count; ++i) {
            stream << quint8(0);
        }
    };
    const quint64 indexOffset = bytes.size();
    writeString(mountPoint);
    stream << quint32(1);
    writeString(path);
    stream << quint64(0) << quint64(content.size()) << quint64(content.size()) << quint32(blockCount > 0 ? 1 : 0);
    writeZeros(20);
    if (blockCount > 0) {
        stream << blockCount;
    }
    writeZeros(5);
    const quint64 indexSize = bytes.size() - indexOffset;
    stream << quint32(PakFileReader::PakFooter::MAGIC) << quint32(3) << indexOffset << indexSize;
    writeZeros(20);
    return bytes;
}

static QStringList partFiles(const QString &dir) {
    return QDir(dir).entryList({QStringLiteral("*.part")}, QDir::Files);
}

/// A mod library plus a fake Foxhole install with an empty paks folder.
struct ModLibrary {
    QTemporaryDir storage;
    QTemporaryDir install;
    QTemporaryDir work;
    ModManager manager;

    ModLibrary() {
        manager.setModsStoragePath(storage.path());
        QDir().mkpath(paksPath());
        manager.setInstallPath(install.path());
    }

    QString paksPath() const { return install.filePath("War/Content/Paks"); }

    /// Adds a mod (not enabled) and returns its id.
    QString addMod(const QString &name, const QByteArray &bytes) {
        const QString source = work.filePath(name + ".pak");
        if (!writeAll(source, bytes) || !manager.addMod(source, {.name = name})) {
            return QString();
        }
        return manager.getMods().last().id;
    }

    QStringList paksFiles(const QString &pattern = QStringLiteral("*")) const {
        return QDir(paksPath()).entryList({pattern}, QDir::Files);
    }

    /// Enables a mod through the background job and waits for it.
    bool enableNow(const QString &id) {
        bool done = false;
        bool ok = false;
        manager.setModsEnabledAsync({id}, true, &manager, [&](const ModManager::EnableOutcome &outcome) {
            done = true;
            ok = outcome.ok();
        });
        QElapsedTimer timer;
        timer.start();
        while (!done && timer.elapsed() < 10000) {
            QTest::qWait(5);
        }
        return done && ok;
    }
};

static QStringList extractDirs() {
    return QDir(QStandardPaths::writableLocation(QStandardPaths::TempLocation))
        .entryList({QStringLiteral("TrenchKit_extract_*")}, QDir::Dirs | QDir::NoDotAndDotDot);
}

class TestUtilities : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QStandardPaths::setTestModeEnabled(true);
    }

    void testParseNxmUrl() {
        auto result = NexusUrlParser::parseNxmUrl(
            "nxm://foxhole/mods/123/files/456?key=abc123&expires=1700000000&user_id=1");
        QVERIFY(result.isValid);
        QCOMPARE(result.gameDomain, QStringLiteral("foxhole"));
        QCOMPARE(result.modId, QStringLiteral("123"));
        QCOMPARE(result.fileId, QStringLiteral("456"));
        QCOMPARE(result.key, QStringLiteral("abc123"));
        QCOMPARE(result.expires, QStringLiteral("1700000000"));
    }

    void testParseNxmUrlRejectsOtherGame() {
        auto result = NexusUrlParser::parseNxmUrl("nxm://skyrim/mods/1/files/2?key=k&expires=1");
        QVERIFY(!result.isValid);
        QVERIFY(!result.error.isEmpty());
    }

    void testParseNxmUrlRejectsMalformedPath() {
        auto result = NexusUrlParser::parseNxmUrl("nxm://foxhole/mods/abc/files/2");
        QVERIFY(!result.isValid);

        auto notNxm = NexusUrlParser::parseNxmUrl("https://www.nexusmods.com/foxhole/mods/1");
        QVERIFY(!notNxm.isValid);
    }

    void testParseVersionFromTag() {
        auto v1 = UpdaterService::parseVersionFromTag("v1.2.3");
        QCOMPARE(v1.major, 1);
        QCOMPARE(v1.minor, 2);
        QCOMPARE(v1.patch, 3);
        QVERIFY(v1.preRelease.isEmpty());

        auto v2 = UpdaterService::parseVersionFromTag("1.2.3-beta");
        QCOMPARE(v2.major, 1);
        QCOMPARE(v2.minor, 2);
        QCOMPARE(v2.patch, 3);
        QCOMPARE(v2.preRelease, QStringLiteral("beta"));
    }

    void testUpdateArchiveExtractor() {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString sourceDir = QDir(tempDir.path()).filePath("source");
        QDir().mkpath(QDir(sourceDir).filePath("bin"));
        QDir().mkpath(QDir(sourceDir).filePath("data"));

        QFile appFile(QDir(sourceDir).filePath("bin/app.exe"));
        QVERIFY(appFile.open(QIODevice::WriteOnly));
        appFile.write("test-binary");
        appFile.close();

        QFile configFile(QDir(sourceDir).filePath("data/config.json"));
        QVERIFY(configFile.open(QIODevice::WriteOnly));
        configFile.write("{}");
        configFile.close();

        const QString zipPath = QDir(tempDir.path()).filePath("update.zip");
        QString error;
        if (!createZipFromDir(sourceDir, zipPath, &error)) {
            QSKIP(qPrintable(error));
        }

        const QString outputDir = QDir(tempDir.path()).filePath("out");
        QVERIFY(UpdateArchiveExtractor::extractArchive(zipPath, outputDir, &error));

        QFileInfo extractedApp(QDir(outputDir).filePath("bin/app.exe"));
        QVERIFY(extractedApp.exists());
        QFileInfo extractedConfig(QDir(outputDir).filePath("data/config.json"));
        QVERIFY(extractedConfig.exists());
    }

    void testArchiveExtractorPak() {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString sourceDir = QDir(tempDir.path()).filePath("source");
        QDir().mkpath(QDir(sourceDir).filePath("mods"));

        QFile pakFile(QDir(sourceDir).filePath("mods/test.pak"));
        QVERIFY(pakFile.open(QIODevice::WriteOnly));
        pakFile.write(validPakBytes());
        pakFile.close();

        QFile readmeFile(QDir(sourceDir).filePath("mods/readme.txt"));
        QVERIFY(readmeFile.open(QIODevice::WriteOnly));
        readmeFile.write("ignore");
        readmeFile.close();

        const QString zipPath = QDir(tempDir.path()).filePath("mods.zip");
        QString error;
        if (!createZipFromDir(sourceDir, zipPath, &error)) {
            QSKIP(qPrintable(error));
        }

        ArchiveExtractor extractor;
        const auto result = extractor.extractPakFiles(zipPath);
        QVERIFY(result.success);
        QCOMPARE(result.pakFiles.size(), 1);
        QFileInfo extracted(result.pakFiles.first());
        QVERIFY(extracted.exists());

        ArchiveExtractor::cleanupTempDir(result.tempDir);
    }

    void testArchiveExtractor7zLzma() {
        ArchiveExtractor extractor;
        const auto result = extractor.extractPakFiles(fixture("mod_lzma.7z"));
        QVERIFY2(result.success, qPrintable(result.error));
        QCOMPARE(result.pakFiles.size(), 1);
        QCOMPARE(QFileInfo(result.pakFiles.first()).fileName(), QStringLiteral("Fixture.pak"));
        QCOMPARE(QFileInfo(result.pakFiles.first()).size(), qint64(4444));
        QVERIFY(PakFileReader::hasPakFooter(result.pakFiles.first()));
        ArchiveExtractor::cleanupTempDir(result.tempDir);
    }

    void testArchiveExtractorRar() {
        ArchiveExtractor extractor;
        const auto result = extractor.extractPakFiles(fixture("mod_stored.rar"));
        QVERIFY2(result.success, qPrintable(result.error));
        QCOMPARE(result.pakFiles.size(), 1);
        QCOMPARE(QFileInfo(result.pakFiles.first()).size(), qint64(4444));
        QVERIFY(PakFileReader::hasPakFooter(result.pakFiles.first()));
        ArchiveExtractor::cleanupTempDir(result.tempDir);
    }

    void testArchiveExtractorRejectsDamagedArchives_data() {
        QTest::addColumn<QString>("fixtureName");
        QTest::addColumn<int>("keepBytes");
        QTest::newRow("7z truncated") << "mod_lzma.7z" << 150;
        QTest::newRow("7z header only") << "mod_lzma.7z" << 40;
        QTest::newRow("rar truncated in data") << "mod_stored.rar" << 2000;
        QTest::newRow("rar truncated in header") << "mod_stored.rar" << 30;
    }

    void testArchiveExtractorRejectsDamagedArchives() {
        QFETCH(QString, fixtureName);
        QFETCH(int, keepBytes);

        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString damaged = tempDir.filePath(fixtureName);
        QVERIFY(writeAll(damaged, readAll(fixture(fixtureName)).left(keepBytes)));

        const QStringList dirsBefore = extractDirs();
        ArchiveExtractor extractor;
        const auto result = extractor.extractPakFiles(damaged);
        QVERIFY(!result.success);
        QVERIFY(!result.error.isEmpty());
        QVERIFY(result.pakFiles.isEmpty());
        QCOMPARE(extractDirs(), dirsBefore);
    }

    void testArchiveExtractorRejectsCorruptedData() {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        // The packed LZMA stream sits right after the 32 byte signature header.
        QByteArray bytes = readAll(fixture("mod_lzma.7z"));
        for (int i = 40; i < 70; ++i) {
            bytes[i] = static_cast<char>(bytes[i] ^ 0xFF);
        }
        const QString damaged = tempDir.filePath("corrupt.7z");
        QVERIFY(writeAll(damaged, bytes));

        const QStringList dirsBefore = extractDirs();
        ArchiveExtractor extractor;
        const auto result = extractor.extractPakFiles(damaged);
        QVERIFY2(!result.success, "corrupt packed data must fail the extraction");
        QVERIFY(!result.error.isEmpty());
        QCOMPARE(extractDirs(), dirsBefore);
    }

    void testCrc32KnownAnswer() {
        Crc32 crc;
        crc.update("1234", 4);
        crc.update("56789", 5);
        QCOMPARE(crc.value(), quint32(0xCBF43926));
    }

    void testArchiveExtractorRejectsCorruptedStoredRar() {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        // libarchive does not verify stored RAR5 entries, so the extractor has to.
        QByteArray bytes = readAll(fixture("mod_stored.rar"));
        bytes[2000] = static_cast<char>(bytes[2000] ^ 0xFF);
        const QString damaged = tempDir.filePath("corrupt.rar");
        QVERIFY(writeAll(damaged, bytes));

        const QStringList dirsBefore = extractDirs();
        ArchiveExtractor extractor;
        const auto result = extractor.extractPakFiles(damaged);
        QVERIFY2(!result.success, "a CRC mismatch in a stored entry must fail the extraction");
        QVERIFY2(result.error.contains("CRC32"), qPrintable(result.error));
        QCOMPARE(extractDirs(), dirsBefore);
    }

    void testNonAsciiNamesInArchives_data() {
        QTest::addColumn<QString>("archiveName");
        QTest::addColumn<QString>("pakName");
        const QString cyrillic = QStringLiteral("\u041c\u043e\u0434.pak");
        const QString latin = QStringLiteral("J\u00f6rg.pak");
        QTest::newRow("zip cyrillic") << "mod_cyrillic.zip" << cyrillic;
        QTest::newRow("tar cyrillic") << "mod_cyrillic.tar.gz" << cyrillic;
        QTest::newRow("zip latin") << "mod_latin.zip" << latin;
        QTest::newRow("tar latin") << "mod_latin.tar.gz" << latin;
    }

    void testNonAsciiNamesInArchives() {
        QFETCH(QString, archiveName);
        QFETCH(QString, pakName);

        ArchiveExtractor extractor;
        const auto result = extractor.extractPakFiles(fixture(archiveName));
        QVERIFY2(result.success, qPrintable(result.error));
        QCOMPARE(result.pakFiles.size(), 1);
        QCOMPARE(QFileInfo(result.pakFiles.first()).fileName(), pakName);
        ArchiveExtractor::cleanupTempDir(result.tempDir);

        QTemporaryDir dir;
        QString error;
        QVERIFY2(UpdateArchiveExtractor::extractArchive(fixture(archiveName), dir.path(), &error), qPrintable(error));
        QVERIFY(QFile::exists(dir.filePath(pakName)));
    }

    void testArchiveExtractorOtherFormats_data() {
        QTest::addColumn<QString>("archiveName");
        QTest::newRow("tar.gz") << "mod.tar.gz";
        QTest::newRow("tar.bz2") << "mod.tar.bz2";
        QTest::newRow("tar.xz") << "mod.tar.xz";
        QTest::newRow("zip (deflate)") << "mod_deflate.zip";
        QTest::newRow("zip (zstd)") << "mod_zstd.zip";
    }

    void testArchiveExtractorOtherFormats() {
        QFETCH(QString, archiveName);

        // Once by extension and once by signature only, as downloads arrive as *.tmp.
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());
        const QString renamed = tempDir.filePath("download.tmp");
        QVERIFY(QFile::copy(fixture(archiveName), renamed));

        for (const QString &path : {fixture(archiveName), renamed}) {
            ArchiveExtractor extractor;
            const auto result = extractor.extractPakFiles(path);
            QVERIFY2(result.success, qPrintable(path + ": " + result.error));
            QCOMPARE(result.pakFiles.size(), 1);
            QCOMPARE(QFileInfo(result.pakFiles.first()).size(), qint64(4444));
            QVERIFY(PakFileReader::hasPakFooter(result.pakFiles.first()));
            ArchiveExtractor::cleanupTempDir(result.tempDir);
        }
    }

    void testExtractAsyncDeliversOnCallingThread() {
        QObject context;
        bool finished = false;
        bool success = false;
        QThread *callbackThread = nullptr;
        QString tempDir;

        ArchiveExtractor::extractPakFilesAsync(fixture("mod_lzma.7z"), &context,
            [&](const ArchiveExtractor::ExtractResult &result) {
            finished = true;
            success = result.success;
            tempDir = result.tempDir;
            callbackThread = QThread::currentThread();
        });

        QTRY_VERIFY_WITH_TIMEOUT(finished, 10000);
        QVERIFY(success);
        QCOMPARE(callbackThread, QThread::currentThread());
        ArchiveExtractor::cleanupTempDir(tempDir);
    }

    void testExtractAsyncReportsFailures() {
        QObject context;
        bool finished = false;
        bool success = true;
        QString error;

        ArchiveExtractor::extractPakFilesAsync(fixture("not_a_pak.pak"), &context,
            [&](const ArchiveExtractor::ExtractResult &result) {
            finished = true;
            success = result.success;
            error = result.error;
        });

        QTRY_VERIFY_WITH_TIMEOUT(finished, 10000);
        QVERIFY(!success);
        QVERIFY(!error.isEmpty());
    }

    void testExtractAsyncCleansUpWhenContextIsDestroyed() {
        const QStringList before = extractDirs();

        bool called = false;
        auto *context = new QObject;
        ArchiveExtractor::extractPakFilesAsync(fixture("mod_lzma.7z"), context,
            [&](const ArchiveExtractor::ExtractResult &) { called = true; });
        delete context;

        QTest::qWait(300);
        QVERIFY2(!called, "the callback must not run once its context is gone");
        QTRY_COMPARE_WITH_TIMEOUT(extractDirs(), before, 5000);
    }

    void testArchiveExtractorRejectsNonPakEntry() {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString sourceDir = QDir(tempDir.path()).filePath("source");
        QVERIFY(QDir().mkpath(sourceDir));
        QVERIFY(writeAll(QDir(sourceDir).filePath("fake.pak"), readAll(fixture("not_a_pak.pak"))));

        const QString zipPath = QDir(tempDir.path()).filePath("fake.zip");
        QString error;
        if (!createZipFromDir(sourceDir, zipPath, &error)) {
            QSKIP(qPrintable(error));
        }

        const QStringList dirsBefore = extractDirs();
        ArchiveExtractor extractor;
        const auto result = extractor.extractPakFiles(zipPath);
        QVERIFY(!result.success);
        QVERIFY2(result.error.contains("not a valid .pak"), qPrintable(result.error));
        QCOMPARE(extractDirs(), dirsBefore);
    }

    void testIsArchiveFileRecognisesSignatures() {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        for (const QString &name : {QStringLiteral("mod_lzma.7z"), QStringLiteral("mod_stored.rar")}) {
            const QString renamed = tempDir.filePath(name + ".tmp");
            QVERIFY(QFile::copy(fixture(name), renamed));
            QVERIFY2(ArchiveExtractor::isArchiveFile(renamed), qPrintable(name));
        }

        const QString pak = tempDir.filePath("real.tmp");
        QVERIFY(writeAll(pak, validPakBytes()));
        QVERIFY(!ArchiveExtractor::isArchiveFile(pak));
    }

    void testHasPakFooter() {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        const QString good = tempDir.filePath("good.pak");
        QVERIFY(writeAll(good, validPakBytes()));
        QVERIFY(PakFileReader::hasPakFooter(good));

        QString error;
        QVERIFY(!PakFileReader::hasPakFooter(fixture("not_a_pak.pak"), &error));
        QVERIFY(!error.isEmpty());

        const QString tiny = tempDir.filePath("tiny.pak");
        QVERIFY(writeAll(tiny, QByteArray(10, 'x')));
        QVERIFY(!PakFileReader::hasPakFooter(tiny));

        QVERIFY(!PakFileReader::hasPakFooter(fixture("mod_lzma.7z")));
        QVERIFY(!PakFileReader::hasPakFooter(tempDir.filePath("missing.pak")));
    }

    void testModManagerRefusesNonPak() {
        QTemporaryDir storage;
        QVERIFY(storage.isValid());
        ModManager manager;
        manager.setModsStoragePath(storage.path());
        QSignalSpy errors(&manager, &ModManager::errorOccurred);

        QVERIFY(!manager.addMod(fixture("not_a_pak.pak"), {.name = "Fake"}));
        QVERIFY(!manager.addMod(fixture("mod_stored.rar"), {.name = "Archive"}));
        QCOMPARE(errors.size(), 2);
        QVERIFY(manager.getMods().isEmpty());
    }

    void testModManagerReplaceModNeverInstallsAnArchive() {
        QTemporaryDir storage;
        QTemporaryDir work;
        QVERIFY(storage.isValid() && work.isValid());
        ModManager manager;
        manager.setModsStoragePath(storage.path());

        const QString original = work.filePath("Fixture.pak");
        QVERIFY(writeAll(original, validPakBytes()));
        QVERIFY(manager.addMod(original, {.name = "Fixture"}));
        const ModInfo mod = manager.getMods().first();
        const QString storedPath = (manager.getModsStoragePath() + "/" + mod.fileName);
        const QByteArray before = readAll(storedPath);
        QVERIFY(!before.isEmpty());

        QSignalSpy errors(&manager, &ModManager::errorOccurred);
        QVERIFY(!manager.replaceMod(mod.id, fixture("mod_stored.rar"), "2.0", "2"));
        QVERIFY(!manager.replaceMod(mod.id, fixture("mod_lzma.7z"), "2.0", "2"));
        QCOMPARE(errors.size(), 2);
        QCOMPARE(readAll(storedPath), before);
        QCOMPARE(manager.getMod(mod.id).version, mod.version);
    }

    void testModManagerReplaceModFromArchive_data() {
        QTest::addColumn<QString>("archiveName");
        QTest::newRow("rar") << "mod_stored.rar";
        QTest::newRow("7z") << "mod_lzma.7z";
    }

    void testModManagerReplaceModFromArchive() {
        QFETCH(QString, archiveName);

        QTemporaryDir storage;
        QTemporaryDir work;
        QVERIFY(storage.isValid() && work.isValid());
        ModManager manager;
        manager.setModsStoragePath(storage.path());

        const QString original = work.filePath("Fixture.pak");
        QVERIFY(writeAll(original, validPakBytes()));
        QVERIFY(manager.addMod(original, {.name = "Fixture", .version = "1.0"}));
        const ModInfo mod = manager.getMods().first();

        // Downloads arrive as *.tmp, so detection must not depend on the extension.
        const QString download = work.filePath("update_1_2.tmp");
        QVERIFY(QFile::copy(fixture(archiveName), download));

        bool finished = false;
        bool installed = false;
        manager.replaceModFromFile(mod.id, download, "2.0", "42", QDateTime(), &manager, [&](bool ok) {
            finished = true;
            installed = ok;
        });
        QTRY_VERIFY_WITH_TIMEOUT(finished, 10000);
        QVERIFY(installed);

        const QByteArray stored = readAll((manager.getModsStoragePath() + "/" + mod.fileName));
        QCOMPARE(stored.size(), qsizetype(4444));
        QVERIFY(stored != validPakBytes());
        QCOMPARE(manager.getMod(mod.id).version, QStringLiteral("2.0"));
        QVERIFY(!QFileInfo::exists((manager.getModsStoragePath() + "/" + mod.fileName) + ".new"));
    }

    void testModManagerReplaceModFromDamagedArchiveKeepsOldMod() {
        QTemporaryDir storage;
        QTemporaryDir work;
        QVERIFY(storage.isValid() && work.isValid());
        ModManager manager;
        manager.setModsStoragePath(storage.path());

        const QString original = work.filePath("Fixture.pak");
        QVERIFY(writeAll(original, validPakBytes()));
        QVERIFY(manager.addMod(original, {.name = "Fixture", .version = "1.0"}));
        const ModInfo mod = manager.getMods().first();
        const QByteArray before = readAll((manager.getModsStoragePath() + "/" + mod.fileName));

        const QString damaged = work.filePath("update.7z");
        QVERIFY(writeAll(damaged, readAll(fixture("mod_lzma.7z")).left(150)));

        QSignalSpy errors(&manager, &ModManager::errorOccurred);
        bool finished = false;
        bool installed = true;
        manager.replaceModFromFile(mod.id, damaged, "2.0", "42", QDateTime(), &manager, [&](bool ok) {
            finished = true;
            installed = ok;
        });
        QTRY_VERIFY_WITH_TIMEOUT(finished, 10000);
        QVERIFY(!installed);
        QCOMPARE(errors.size(), 1);
        QCOMPARE(readAll((manager.getModsStoragePath() + "/" + mod.fileName)), before);
        QCOMPARE(manager.getMod(mod.id).version, QStringLiteral("1.0"));
    }

    void testCleanupTempDirNeverTouchesOtherDirectories() {
        QTemporaryDir sandbox;
        QVERIFY(sandbox.isValid());
        const QString previousCwd = QDir::currentPath();
        QVERIFY(QDir::setCurrent(sandbox.path()));

        QVERIFY(writeAll(sandbox.filePath("precious.txt"), "keep"));
        QVERIFY(QDir(sandbox.path()).mkpath("other/nested"));
        QVERIFY(writeAll(sandbox.filePath("other/nested/file.txt"), "keep"));
        QVERIFY(QDir(sandbox.path()).mkpath("TrenchKit_extract_test"));
        QVERIFY(writeAll(sandbox.filePath("TrenchKit_extract_test/a.pak"), "x"));

        // A failed extraction reports an empty temp dir; QDir("") is the current directory.
        ArchiveExtractor::cleanupTempDir(QString());
        ArchiveExtractor::cleanupTempDir(QStringLiteral("."));
        ArchiveExtractor::cleanupTempDir(sandbox.filePath("other"));
        QVERIFY(QFileInfo::exists(sandbox.filePath("precious.txt")));
        QVERIFY(QFileInfo::exists(sandbox.filePath("other/nested/file.txt")));

        ArchiveExtractor::cleanupTempDir(sandbox.filePath("TrenchKit_extract_test"));
        QVERIFY(!QFileInfo::exists(sandbox.filePath("TrenchKit_extract_test")));

        QVERIFY(QDir::setCurrent(previousCwd));
    }

    void testIsSolidRar() {
        QVERIFY(!isSolidRar(fixture("mod_stored.rar")));
        QVERIFY(isSolidRar(fixture("mod_stored_solid.rar")));
        QVERIFY(!isSolidRar(fixture("mod_lzma.7z")));
        QVERIFY(!isSolidRar(fixture("not_a_pak.pak")));
        QVERIFY(!isSolidRar(fixture("missing.rar")));

        // RAR 1.5-4.x: signature, CRC16, type 0x73, then the 16 bit flags (0x0008 = solid).
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString solid4 = dir.filePath("solid4.rar");
        const QString plain4 = dir.filePath("plain4.rar");
        QVERIFY(writeAll(solid4, QByteArray::fromHex("526172211a0700" "0000" "73" "0800" "0d00" "00000000")));
        QVERIFY(writeAll(plain4, QByteArray::fromHex("526172211a0700" "0000" "73" "0000" "0d00" "00000000")));
        QVERIFY(isSolidRar(solid4));
        QVERIFY(!isSolidRar(plain4));
    }

    void testSolidArchiveIsExtractedAndCancelsMidEntry() {
        // The archive holds 1 GiB of zeros ahead of the pak. Skipping it means decoding all of it.
        const QString path = fixture("mod_solid_bigfiller.7z");

        QElapsedTimer full;
        full.start();
        {
            ArchiveExtractor extractor;
            const auto result = extractor.extractPakFiles(path);
            QVERIFY2(result.success, qPrintable(result.error));
            QCOMPARE(result.pakFiles.size(), 1);
            // libarchive's own skip of an entry this big makes the next one read back empty.
            QCOMPARE(QFileInfo(result.pakFiles.first()).size(), qint64(4444));
            ArchiveExtractor::cleanupTempDir(result.tempDir);
        }
        const qint64 fullMs = full.elapsed();

        QObject context;
        bool finished = false;
        bool wasCancelled = false;
        qint64 finishedAt = 0;
        QElapsedTimer clock;
        clock.start();
        const auto token = ArchiveExtractor::extractPakFilesAsync(path, &context,
            [&](const ArchiveExtractor::ExtractResult &result) {
            finished = true;
            wasCancelled = result.cancelled;
            finishedAt = clock.elapsed();
        });

        QTest::qWait(static_cast<int>(qMin<qint64>(150, fullMs / 4)));
        const qint64 cancelledAt = clock.elapsed();
        token->cancel();
        QTRY_VERIFY_WITH_TIMEOUT(finished, 30000);

        QVERIFY(wasCancelled);
        // Without block-wise skipping the cancel would only be seen after the whole 1 GiB was decoded.
        if (fullMs > 1000) {
            QVERIFY2(finishedAt - cancelledAt < 500,
                     qPrintable(QStringLiteral("stopped %1 ms after cancel (full extraction: %2 ms)")
                                    .arg(finishedAt - cancelledAt).arg(fullMs)));
        }
    }

    void testExtractorHonoursCancellation() {
        CancelToken token;
        token.cancel();

        for (const QString &name : {QStringLiteral("mod_lzma.7z"), QStringLiteral("mod_stored.rar"),
                                    QStringLiteral("mod.tar.gz"), QStringLiteral("mod_deflate.zip")}) {
            ArchiveExtractor extractor;
            const auto result = extractor.extractPakFiles(fixture(name), &token);
            QVERIFY2(!result.success, qPrintable(name));
            QVERIFY2(result.cancelled, qPrintable(name));
            QVERIFY2(result.tempDir.isEmpty(), qPrintable(name));
        }
    }

    void testUpdateExtractorHonoursCancellation() {
        QTemporaryDir out;
        QVERIFY(out.isValid());
        CancelToken token;
        token.cancel();

        for (const QString &name : {QStringLiteral("mod_deflate.zip"), QStringLiteral("mod_lzma.7z")}) {
            QString error;
            QVERIFY2(!UpdateArchiveExtractor::extractArchive(fixture(name), out.filePath("staging"), &error, &token),
                     qPrintable(name));
            QCOMPARE(error, QStringLiteral("Cancelled."));
        }
    }

    void testModManagerAddModAsync() {
        QTemporaryDir storage;
        QTemporaryDir work;
        QVERIFY(storage.isValid() && work.isValid());
        ModManager manager;
        manager.setModsStoragePath(storage.path());

        const QString pak = work.filePath("Async.pak");
        QVERIFY(writeAll(pak, pakBytesOfSize(1 << 20)));

        bool done = false;
        bool added = false;
        QThread *callbackThread = nullptr;
        const auto token = manager.addModAsync(pak, {.name = "Async"}, &manager, [&](bool ok) {
            done = true;
            added = ok;
            callbackThread = QThread::currentThread();
        });
        QVERIFY(token);
        QTRY_VERIFY_WITH_TIMEOUT(done, 10000);

        QVERIFY(added);
        QCOMPARE(callbackThread, QThread::currentThread());
        QCOMPARE(int(manager.getMods().size()), 1);
        QCOMPARE(readAll(storage.filePath("Async.pak")), readAll(pak));
        QVERIFY(partFiles(storage.path()).isEmpty());
    }

    void testModManagerAddModAsyncReportsInvalidFilesAtOnce() {
        QTemporaryDir storage;
        QVERIFY(storage.isValid());
        ModManager manager;
        manager.setModsStoragePath(storage.path());
        QSignalSpy errors(&manager, &ModManager::errorOccurred);

        bool done = false;
        bool added = true;
        const auto token = manager.addModAsync(fixture("not_a_pak.pak"), {.name = "Fake"}, &manager, [&](bool ok) {
            done = true;
            added = ok;
        });

        QVERIFY2(done, "validation failures are reported before the call returns");
        QVERIFY(!added);
        QVERIFY(!token);
        QCOMPARE(errors.size(), 1);
        QVERIFY(manager.getMods().isEmpty());
    }

    void testModManagerAddModAsyncDroppedContextLeavesNothing() {
        QTemporaryDir storage;
        QTemporaryDir work;
        QVERIFY(storage.isValid() && work.isValid());
        ModManager manager;
        manager.setModsStoragePath(storage.path());

        const QString pak = work.filePath("Gone.pak");
        QVERIFY(writeAll(pak, pakBytesOfSize(8 << 20)));

        bool called = false;
        auto *context = new QObject;
        manager.addModAsync(pak, {.name = "Gone"}, context, [&](bool) { called = true; });
        delete context;

        QTest::qWait(300);
        QVERIFY2(!called, "the callback must not run once its context is gone");
        QVERIFY(manager.getMods().isEmpty());
        QVERIFY(!QFile::exists(storage.filePath("Gone.pak")));
        QTRY_VERIFY_WITH_TIMEOUT(partFiles(storage.path()).isEmpty(), 5000);
    }

    void testModManagerAddModAsyncCancelStaysConsistent() {
        QTemporaryDir storage;
        QTemporaryDir work;
        QVERIFY(storage.isValid() && work.isValid());
        ModManager manager;
        manager.setModsStoragePath(storage.path());
        QSignalSpy errors(&manager, &ModManager::errorOccurred);

        const QString pak = work.filePath("Big.pak");
        QVERIFY(writeAll(pak, pakBytesOfSize(64 << 20)));

        bool done = false;
        bool added = false;
        const auto token = manager.addModAsync(pak, {.name = "Big"}, &manager, [&](bool ok) {
            done = true;
            added = ok;
        });
        QVERIFY(token);
        token->cancel();
        QTRY_VERIFY_WITH_TIMEOUT(done, 20000);

        // Whether the cancel landed in time or not, the outcome must be all or nothing.
        QCOMPARE(int(manager.getMods().size()), added ? 1 : 0);
        QCOMPARE(QFile::exists(storage.filePath("Big.pak")), added);
        QVERIFY(partFiles(storage.path()).isEmpty());
        QCOMPARE(errors.size(), 0);
    }

    void testModManagerReplaceModAsync() {
        QTemporaryDir storage;
        QTemporaryDir work;
        QVERIFY(storage.isValid() && work.isValid());
        ModManager manager;
        manager.setModsStoragePath(storage.path());

        const QString original = work.filePath("Fixture.pak");
        QVERIFY(writeAll(original, validPakBytes()));
        QVERIFY(manager.addMod(original, {.name = "Fixture", .version = "1.0"}));
        const ModInfo mod = manager.getMods().first();

        const QString update = work.filePath("Update.pak");
        const QByteArray updateBytes = pakBytesOfSize(2 << 20);
        QVERIFY(writeAll(update, updateBytes));

        bool done = false;
        bool replaced = false;
        manager.replaceModAsync(mod.id, update, "2.0", "42", QDateTime(), &manager, [&](bool ok) {
            done = true;
            replaced = ok;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 10000);

        QVERIFY(replaced);
        QCOMPARE(readAll(storage.filePath(mod.fileName)), updateBytes);
        QCOMPARE(manager.getMod(mod.id).version, QStringLiteral("2.0"));
        QVERIFY(partFiles(storage.path()).isEmpty());
    }

    void testModManagerReplaceFromArchiveCancelStaysConsistent() {
        QTemporaryDir storage;
        QTemporaryDir work;
        QVERIFY(storage.isValid() && work.isValid());
        ModManager manager;
        manager.setModsStoragePath(storage.path());

        const QString original = work.filePath("Fixture.pak");
        QVERIFY(writeAll(original, validPakBytes()));
        QVERIFY(manager.addMod(original, {.name = "Fixture", .version = "1.0"}));
        const ModInfo mod = manager.getMods().first();
        const QStringList dirsBefore = extractDirs();
        QSignalSpy errors(&manager, &ModManager::errorOccurred);

        bool done = false;
        bool replaced = false;
        const auto token = manager.replaceModFromFile(mod.id, fixture("mod_lzma.7z"), "2.0", "42", QDateTime(),
                                                      &manager, [&](bool ok) {
            done = true;
            replaced = ok;
        });
        QVERIFY(token);
        token->cancel();
        QTRY_VERIFY_WITH_TIMEOUT(done, 10000);

        const QByteArray stored = readAll(storage.filePath(mod.fileName));
        if (replaced) {
            QCOMPARE(stored.size(), qsizetype(4444));
            QCOMPARE(manager.getMod(mod.id).version, QStringLiteral("2.0"));
        } else {
            QCOMPARE(stored, validPakBytes());
            QCOMPARE(manager.getMod(mod.id).version, QStringLiteral("1.0"));
            QCOMPARE(errors.size(), 0);
        }
        QVERIFY(partFiles(storage.path()).isEmpty());
        QTRY_COMPARE_WITH_TIMEOUT(extractDirs(), dirsBefore, 5000);
    }

    void testEnableModsAsync() {
        ModLibrary lib;
        QVERIFY(lib.storage.isValid() && lib.install.isValid() && lib.work.isValid());
        const QByteArray bytesA = pakBytesOfSize(1 << 20);
        const QByteArray bytesB = pakBytesOfSize(3 << 20);
        const QString idA = lib.addMod("Alpha", bytesA);
        const QString idB = lib.addMod("Bravo", bytesB);
        QVERIFY(!idA.isEmpty() && !idB.isEmpty());

        QSignalSpy enabledSignals(&lib.manager, &ModManager::modEnabled);
        QSignalSpy progress(&lib.manager, &ModManager::enableProgress);
        QSignalSpy errors(&lib.manager, &ModManager::errorOccurred);

        bool done = false;
        ModManager::EnableOutcome outcome;
        QThread *callbackThread = nullptr;
        const auto token = lib.manager.setModsEnabledAsync({idA, idB}, true, &lib.manager,
            [&](const ModManager::EnableOutcome &result) {
            done = true;
            outcome = result;
            callbackThread = QThread::currentThread();
        });
        QVERIFY(token);
        QTRY_VERIFY_WITH_TIMEOUT(done, 10000);

        QVERIFY(outcome.ok());
        QCOMPARE(outcome.enabled, 2);
        QCOMPARE(callbackThread, QThread::currentThread());
        QCOMPARE(enabledSignals.size(), 2);
        QCOMPARE(errors.size(), 0);
        QVERIFY(!progress.isEmpty());
        QCOMPARE(progress.last().at(0).toInt(), 2);
        QCOMPARE(progress.last().at(1).toInt(), 2);

        const ModInfo a = lib.manager.getMod(idA);
        const ModInfo b = lib.manager.getMod(idB);
        QVERIFY(a.enabled && b.enabled);
        QCOMPARE(readAll(lib.paksPath() + "/" + a.numberedFileName), bytesA);
        QCOMPARE(readAll(lib.paksPath() + "/" + b.numberedFileName), bytesB);
        QCOMPARE(lib.paksFiles().size(), 2);
        QVERIFY(lib.paksFiles("*.part").isEmpty());
    }

    void testEnableModsAsyncReportsFailuresAndKeepsTheRest() {
        ModLibrary lib;
        QVERIFY(lib.storage.isValid() && lib.install.isValid() && lib.work.isValid());
        const QString good = lib.addMod("Good", pakBytesOfSize(1 << 20));
        const QString broken = lib.addMod("Broken", pakBytesOfSize(1 << 20));
        QVERIFY(QFile::remove(lib.storage.filePath(lib.manager.getMod(broken).fileName)));
        QSignalSpy errors(&lib.manager, &ModManager::errorOccurred);

        bool done = false;
        ModManager::EnableOutcome outcome;
        lib.manager.setModsEnabledAsync({broken, good}, true, &lib.manager,
                                        [&](const ModManager::EnableOutcome &result) {
            done = true;
            outcome = result;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 10000);

        QVERIFY(!outcome.ok());
        QCOMPARE(outcome.enabled, 1);
        QCOMPARE(outcome.failed, 1);
        QCOMPARE(errors.size(), 1);
        QVERIFY(lib.manager.getMod(good).enabled);
        QVERIFY(!lib.manager.getMod(broken).enabled);
        QCOMPARE(lib.paksFiles().size(), 1);
    }

    void testEnableModsAsyncWithoutPaksFolderFails() {
        ModLibrary lib;
        QVERIFY(lib.storage.isValid() && lib.install.isValid() && lib.work.isValid());
        const QString id = lib.addMod("Solo", pakBytesOfSize(1 << 16));
        QVERIFY(QDir(lib.paksPath()).removeRecursively());
        QSignalSpy errors(&lib.manager, &ModManager::errorOccurred);

        bool done = false;
        ModManager::EnableOutcome outcome;
        lib.manager.setModsEnabledAsync({id}, true, &lib.manager, [&](const ModManager::EnableOutcome &result) {
            done = true;
            outcome = result;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 10000);

        QCOMPARE(outcome.failed, 1);
        QCOMPARE(outcome.enabled, 0);
        QCOMPARE(errors.size(), 1);
        QVERIFY(!lib.manager.getMod(id).enabled);
    }

    void testEnableModsAsyncCancelStaysConsistent() {
        ModLibrary lib;
        QVERIFY(lib.storage.isValid() && lib.install.isValid() && lib.work.isValid());
        QStringList ids;
        for (const QString &name : {QStringLiteral("One"), QStringLiteral("Two"), QStringLiteral("Three")}) {
            ids << lib.addMod(name, pakBytesOfSize(48 << 20));
        }
        QSignalSpy errors(&lib.manager, &ModManager::errorOccurred);

        bool done = false;
        ModManager::EnableOutcome outcome;
        const auto token = lib.manager.setModsEnabledAsync(ids, true, &lib.manager,
            [&](const ModManager::EnableOutcome &result) {
            done = true;
            outcome = result;
        });
        QVERIFY(token);
        token->cancel();
        QTRY_VERIFY_WITH_TIMEOUT(done, 20000);

        // Whatever the cancel caught, state and the paks folder must agree, with nothing half-written.
        int enabledMods = 0;
        for (const QString &id : ids) {
            const ModInfo mod = lib.manager.getMod(id);
            QCOMPARE(QFile::exists(lib.paksPath() + "/" + mod.numberedFileName) && mod.enabled, mod.enabled);
            enabledMods += mod.enabled ? 1 : 0;
        }
        QCOMPARE(lib.paksFiles().size(), enabledMods);
        QCOMPARE(outcome.enabled, enabledMods);
        QVERIFY(lib.paksFiles("*.part").isEmpty());
        QCOMPARE(errors.size(), 0);
        if (enabledMods < ids.size()) {
            QVERIFY(outcome.cancelled);
        }
    }

    void testEnableJobsRunOneAfterAnother() {
        ModLibrary lib;
        QVERIFY(lib.storage.isValid() && lib.install.isValid() && lib.work.isValid());
        const QString id = lib.addMod("Queued", pakBytesOfSize(8 << 20));

        QList<int> enabledCounts;
        for (int i = 0; i < 2; ++i) {
            lib.manager.setModsEnabledAsync({id}, true, &lib.manager, [&](const ModManager::EnableOutcome &result) {
                enabledCounts.append(result.enabled);
            });
        }
        QTRY_COMPARE_WITH_TIMEOUT(enabledCounts.size(), 2, 10000);

        QCOMPARE(enabledCounts, (QList<int>{1, 0}));
        QVERIFY(lib.manager.getMod(id).enabled);
        QCOMPARE(lib.paksFiles().size(), 1);
    }

    void testEnableJobFinishesEvenIfItsContextIsDestroyed() {
        ModLibrary lib;
        QVERIFY(lib.storage.isValid() && lib.install.isValid() && lib.work.isValid());
        const QString id = lib.addMod("Orphan", pakBytesOfSize(8 << 20));

        bool called = false;
        auto *context = new QObject;
        lib.manager.setModsEnabledAsync({id}, true, context, [&](const ModManager::EnableOutcome &) { called = true; });
        delete context;

        QTRY_VERIFY_WITH_TIMEOUT(lib.manager.getMod(id).enabled, 10000);
        QVERIFY2(!called, "the callback must not run once its context is gone");
        QVERIFY(QFile::exists(lib.paksPath() + "/" + lib.manager.getMod(id).numberedFileName));
        QVERIFY(lib.paksFiles("*.part").isEmpty());
    }

    void testModsBeingEnabledCannotBeDisabledRemovedOrReplaced() {
        ModLibrary lib;
        QVERIFY(lib.storage.isValid() && lib.install.isValid() && lib.work.isValid());
        const QString a = lib.addMod("Alpha", pakBytesOfSize(4 << 20));
        const QString b = lib.addMod("Bravo", pakBytesOfSize(4 << 20));
        const QString c = lib.addMod("Charlie", pakBytesOfSize(4 << 20));
        const QString update = lib.work.filePath("AlphaUpdate.pak");
        QVERIFY(writeAll(update, pakBytesOfSize(1 << 20)));
        QSignalSpy errors(&lib.manager, &ModManager::errorOccurred);

        bool done = false;
        lib.manager.setModsEnabledAsync({a, b}, true, &lib.manager,
                                        [&](const ModManager::EnableOutcome &) { done = true; });

        // Nothing has been processed yet, so the job cannot have finished.
        QVERIFY(lib.manager.isEnabling(a));
        QVERIFY(lib.manager.isEnabling(b));
        QVERIFY(!lib.manager.isEnabling(c));

        QVERIFY(!lib.manager.disableMod(a));
        QCOMPARE(errors.size(), 1);
        QVERIFY(errors.last().at(0).toString().contains("still being enabled"));
        QVERIFY(!lib.manager.removeMod(a));
        QCOMPARE(errors.size(), 2);
        QVERIFY(!lib.manager.replaceMod(a, update, "2.0", "1"));
        QCOMPARE(errors.size(), 3);
        bool replaceAnswered = false;
        bool replaceOk = true;
        lib.manager.replaceModAsync(a, update, "2.0", "1", QDateTime(), &lib.manager, [&](bool ok) {
            replaceAnswered = true;
            replaceOk = ok;
        });
        QVERIFY(replaceAnswered && !replaceOk);
        QCOMPARE(errors.size(), 4);
        QVERIFY(!lib.manager.disableMods({a, c}));
        QCOMPARE(errors.size(), 5);
        QVERIFY(!lib.manager.disableAllMods());
        QCOMPARE(errors.size(), 7);

        QTRY_VERIFY_WITH_TIMEOUT(done, 10000);
        QVERIFY(lib.manager.getMod(a).enabled && lib.manager.getMod(b).enabled);
        QVERIFY(!lib.manager.isEnabling(a) && !lib.manager.isEnabling(b));
        QCOMPARE(errors.size(), 7);

        // Once the job is over the same calls work.
        QVERIFY(lib.manager.disableMod(a));
        QVERIFY(lib.manager.removeMod(b));
    }

    void testEnableJobsThatNeverRunReleaseTheirMods() {
        ModLibrary lib;
        QVERIFY(lib.storage.isValid() && lib.install.isValid() && lib.work.isValid());
        const QString a = lib.addMod("Alpha", pakBytesOfSize(4 << 20));
        const QString b = lib.addMod("Bravo", pakBytesOfSize(4 << 20));
        const QString c = lib.addMod("Charlie", pakBytesOfSize(4 << 20));

        bool firstDone = false;
        bool cancelledDone = false;
        bool cancelledFlag = false;
        lib.manager.setModsEnabledAsync({a}, true, &lib.manager,
                                        [&](const ModManager::EnableOutcome &) { firstDone = true; });
        const auto queued = lib.manager.setModsEnabledAsync({b}, true, &lib.manager,
                                                            [&](const ModManager::EnableOutcome &outcome) {
            cancelledDone = true;
            cancelledFlag = outcome.cancelled;
        });
        auto *gone = new QObject;
        lib.manager.setModsEnabledAsync({c}, true, gone, [](const ModManager::EnableOutcome &) {});
        delete gone;

        QVERIFY(lib.manager.isEnabling(b) && lib.manager.isEnabling(c));
        queued->cancel();

        QTRY_VERIFY_WITH_TIMEOUT(firstDone && cancelledDone, 10000);
        QVERIFY(cancelledFlag);
        QTRY_VERIFY_WITH_TIMEOUT(lib.manager.getMod(c).enabled || !lib.manager.isEnabling(c), 10000);
        QVERIFY(!lib.manager.isEnabling(a));
        QVERIFY(!lib.manager.isEnabling(b));
        QVERIFY(!lib.manager.getMod(b).enabled);
        QVERIFY(lib.manager.disableMod(b));
    }

    void testClosingWhileEnablingKeepsTheModsThatFinished() {
        QTemporaryDir storage;
        QTemporaryDir install;
        QTemporaryDir work;
        QVERIFY(storage.isValid() && install.isValid() && work.isValid());
        const QString paks = install.filePath("War/Content/Paks");
        QVERIFY(QDir().mkpath(paks));

        auto manager = std::make_unique<ModManager>();
        manager->setModsStoragePath(storage.path());
        manager->setInstallPath(install.path());
        QStringList ids;
        for (const QString &name : {QStringLiteral("One"), QStringLiteral("Two"), QStringLiteral("Three"),
                                    QStringLiteral("Four")}) {
            const QString source = work.filePath(name + ".pak");
            QVERIFY(writeAll(source, pakBytesOfSize(64 << 20)));
            QVERIFY(manager->addMod(source, {.name = name}));
            ids << manager->getMods().last().id;
        }
        manager->setModsEnabledAsync(ids, true, manager.get(), [](const ModManager::EnableOutcome &) {});

        // Close as soon as the first pak is in place, with the rest still to copy.
        QElapsedTimer timer;
        timer.start();
        while (QDir(paks).entryList({QStringLiteral("*.pak")}, QDir::Files).isEmpty() && timer.elapsed() < 20000) {
            QTest::qWait(2);
        }
        QVERIFY(!QDir(paks).entryList({QStringLiteral("*.pak")}, QDir::Files).isEmpty());
        manager.reset();

        ModManager reopened;
        reopened.setModsStoragePath(storage.path());
        reopened.setInstallPath(install.path());
        QVERIFY(reopened.loadMods());
        QCOMPARE(int(reopened.getMods().size()), 4);

        QStringList registered;
        for (const ModInfo &mod : reopened.getMods()) {
            if (mod.enabled) {
                registered << mod.numberedFileName;
            }
        }
        registered.sort();
        QStringList onDisk = QDir(paks).entryList({QStringLiteral("*")}, QDir::Files);
        onDisk.sort();

        QVERIFY2(!registered.isEmpty(), "a mod that had finished enabling must stay enabled");
        QCOMPARE(onDisk, registered);
    }

    void testInterruptedCopiesAreCleanedUpAtStartup() {
        QTemporaryDir storage;
        QTemporaryDir install;
        QVERIFY(storage.isValid() && install.isValid());
        const QString paks = install.filePath("War/Content/Paks");
        QVERIFY(QDir().mkpath(paks));
        QVERIFY(writeAll(QDir(paks).filePath("001_Killed.pak.part"), "half"));
        QVERIFY(writeAll(QDir(paks).filePath("War-WindowsNoEditor.pak"), "base game"));
        QVERIFY(writeAll(storage.filePath("abc123.part"), "half"));
        QVERIFY(writeAll(storage.filePath("abc123.update.part"), "half"));

        ModManager manager;
        manager.setModsStoragePath(storage.path());
        manager.setInstallPath(install.path());
        QVERIFY(!QFileInfo::exists(QDir(paks).filePath("001_Killed.pak.part")));
        QVERIFY2(QFileInfo::exists(QDir(paks).filePath("War-WindowsNoEditor.pak")), "only our own copies may go");
        QVERIFY(!QFileInfo::exists(storage.filePath("abc123.part")));
        QVERIFY(!QFileInfo::exists(storage.filePath("abc123.update.part")));
    }

    void testReplaceModAsyncKeepsAnEnabledModEnabled() {
        ModLibrary lib;
        QVERIFY(lib.storage.isValid() && lib.install.isValid() && lib.work.isValid());
        const QString id = lib.addMod("Live", validPakBytes());
        QVERIFY(lib.enableNow(id));
        QVERIFY(lib.manager.getMod(id).enabled);

        const QByteArray updateBytes = pakBytesOfSize(4 << 20);
        const QString update = lib.work.filePath("LiveUpdate.pak");
        QVERIFY(writeAll(update, updateBytes));

        bool done = false;
        bool replaced = false;
        lib.manager.replaceModAsync(id, update, "2.0", "42", QDateTime(), &lib.manager, [&](bool ok) {
            done = true;
            replaced = ok;
        });
        QTRY_VERIFY_WITH_TIMEOUT(done, 10000);

        QVERIFY(replaced);
        const ModInfo mod = lib.manager.getMod(id);
        QVERIFY2(mod.enabled, "an enabled mod must be enabled again once the update is installed");
        QCOMPARE(mod.version, QStringLiteral("2.0"));
        QCOMPARE(readAll(lib.storage.filePath(mod.fileName)), updateBytes);
        QCOMPARE(readAll(lib.paksPath() + "/" + mod.numberedFileName), updateBytes);
        QCOMPARE(lib.paksFiles().size(), 1);
        QVERIFY(lib.paksFiles("*.part").isEmpty());
    }

    void testReorderingRenamesPaksInsteadOfCopyingThem() {
        ModLibrary lib;
        QVERIFY(lib.storage.isValid() && lib.install.isValid() && lib.work.isValid());
        const QByteArray bytesA = pakBytesOfSize(2 << 20);
        const QByteArray bytesB = pakBytesOfSize(3 << 20);
        const QString idA = lib.addMod("Alpha", bytesA);
        const QString idB = lib.addMod("Bravo", bytesB);
        QVERIFY(lib.enableNow(idA));
        QVERIFY(lib.enableNow(idB));

        const ModInfo before = lib.manager.getMod(idA);
        const QDateTime born = QFileInfo(lib.paksPath() + "/" + before.numberedFileName).birthTime();
        QTest::qWait(50);

        QVERIFY(lib.manager.batchSetModPriorities({{idA, 5}}));
        const ModInfo after = lib.manager.getMod(idA);
        QVERIFY(after.numberedFileName != before.numberedFileName);
        QVERIFY(!QFile::exists(lib.paksPath() + "/" + before.numberedFileName));
        QCOMPARE(readAll(lib.paksPath() + "/" + after.numberedFileName), bytesA);
        QCOMPARE(readAll(lib.paksPath() + "/" + lib.manager.getMod(idB).numberedFileName), bytesB);
        QCOMPARE(lib.paksFiles().size(), 2);
        if (born.isValid()) {
            QCOMPARE(QFileInfo(lib.paksPath() + "/" + after.numberedFileName).birthTime(), born);
        }
    }

    void testUpdateArchiveExtractorRejectsTruncatedArchive() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());

        // A truncated update must fail with an error, never leave a half-extracted staging directory that looks valid.
        for (const QString &name : {QStringLiteral("mod_deflate.zip"), QStringLiteral("mod_lzma.7z")}) {
            const QByteArray bytes = readAll(fixture(name));
            const QString truncated = dir.filePath("truncated_" + name);
            QVERIFY(writeAll(truncated, bytes.left(bytes.size() / 2)));

            QString error;
            QVERIFY2(!UpdateArchiveExtractor::extractArchive(truncated, dir.filePath("staging_" + name), &error),
                     qPrintable(name));
            QVERIFY(!error.isEmpty());
        }
    }

    void testProfileRoundTripInNonAsciiFolder() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString folder = dir.filePath(QStringLiteral("J\u00f6rg \u0418\u0432\u0430\u043d"));
        QVERIFY(QDir().mkpath(folder));
        const QString archive = folder + "/shared.tkprofile";

        ModLibrary source;
        const QString id = source.addMod("Shared", validPakBytes());
        QVERIFY(source.enableNow(id));
        ProfileManager exporter;
        exporter.setModManager(&source.manager);
        exporter.setStoragePath(source.storage.path());
        QVERIFY(exporter.createProfile("Mine"));
        QVERIFY(exporter.exportProfile(exporter.getActiveProfileId(), archive));
        QVERIFY(QFile::exists(archive));

        ModLibrary target;
        const QString existing = target.addMod("Shared", pakBytesOfSize(100));
        ProfileManager importer;
        importer.setModManager(&target.manager);
        importer.setStoragePath(target.storage.path());
        QVERIFY(importer.createProfile("Mine"));

        // Kept twice: the existing mod stays and the imported one gets its own name.
        QString importedId;
        QVERIFY(importer.importProfile(archive, importedId, [](const ModInfo &, const ModInfo &, bool) {
            return ProfileManager::ImportConflictAction::Duplicate;
        }));
        QCOMPARE(target.manager.getMods().size(), 2);
        QCOMPARE(target.manager.getMod(existing).fileName, QStringLiteral("Shared.pak"));
        QCOMPARE(readAll(target.storage.filePath("Shared_dup1.pak")), validPakBytes());
        QCOMPARE(importer.getProfile(importedId).name, QStringLiteral("Mine (1)"));
        QCOMPARE(importer.getProfile(importedId).modConfigs.first().modId, target.manager.getMods().last().id);
    }

    void testRestoreBackupOverActiveMod() {
        ModLibrary lib;
        const QString a = lib.addMod("A", validPakBytes());
        const QString backup = lib.work.filePath("backup");
        int count = 0;
        QVERIFY(lib.manager.createBackup(backup, &count));
        QCOMPARE(count, 1);

        // The backup has A disabled and unchanged; now it is a different pak and active.
        QVERIFY(writeAll(lib.storage.filePath("A.pak"), pakBytesOfSize(500)));
        QVERIFY(lib.enableNow(a));
        QCOMPARE(lib.paksFiles().size(), 1);

        QVERIFY(lib.manager.restoreBackup(backup, &count));
        QCOMPARE(count, 1);
        QVERIFY(!lib.manager.getMod(a).enabled);
        QVERIFY(lib.paksFiles().isEmpty());
        QCOMPARE(readAll(lib.storage.filePath("A.pak")), validPakBytes());
        QVERIFY(partFiles(lib.storage.path()).isEmpty());

        // An unreadable backup changes nothing.
        QVERIFY(lib.enableNow(a));
        QVERIFY(writeAll(backup + "/mods.json", "{ damaged"));
        QVERIFY(!lib.manager.restoreBackup(backup, &count));
        QVERIFY(lib.manager.getMod(a).enabled);
        QCOMPARE(lib.paksFiles().size(), 1);
    }

    void testDamagedModListIsNotOverwritten() {
        ModLibrary lib;
        const QString id = lib.addMod("A", validPakBytes());
        QVERIFY(lib.enableNow(id));
        const QString backup = lib.work.filePath("backup");
        int count = 0;
        QVERIFY(lib.manager.createBackup(backup, &count));

        const QByteArray damaged = "[ { \"id\": ";
        QVERIFY(writeAll(lib.storage.filePath("mods.json"), damaged));

        ModManager next;
        next.setModsStoragePath(lib.storage.path());
        next.setInstallPath(lib.install.path());
        QVERIFY(!next.loadMods());
        next.detectUnregisteredMods();
        const QString other = lib.work.filePath("B.pak");
        QVERIFY(writeAll(other, validPakBytes()));
        QVERIFY(!next.addMod(other, {}));
        QCOMPARE(readAll(lib.storage.filePath("mods.json")), damaged);

        QVERIFY(next.restoreBackup(backup, &count));
        QVERIFY(next.getMod(id).enabled);
        QVERIFY(next.addMod(other, {}));
    }

    void testDamagedProfilesAreNotOverwritten() {
        ModLibrary lib;
        ProfileManager profiles;
        profiles.setModManager(&lib.manager);
        profiles.setStoragePath(lib.storage.path());
        QVERIFY(profiles.createProfile("Mine"));
        const QString file = lib.storage.filePath("profiles.json");
        QVERIFY(QFile::exists(file));
        QVERIFY(writeAll(file, "{ damaged"));

        ProfileManager next;
        next.setModManager(&lib.manager);
        next.setStoragePath(lib.storage.path());
        QVERIFY(!next.loadProfiles());
        next.createProfile("Other");
        QCOMPARE(readAll(file), QByteArray("{ damaged"));
    }

    void testNewModsGoAfterTheHighestPriority() {
        ModLibrary lib;
        const QString a = lib.addMod("A", validPakBytes());
        lib.addMod("B", validPakBytes());
        const QString c = lib.addMod("C", validPakBytes());
        QVERIFY(lib.manager.removeMod(a));
        const QString d = lib.addMod("D", validPakBytes());
        QVERIFY(lib.manager.getMod(d).priority > lib.manager.getMod(c).priority);
    }

    void testBaseGamePakIsNeverDeleted_data() {
        QTest::addColumn<QString>("name");
        QTest::newRow("main") << "War-WindowsNoEditor";
        QTest::newRow("other case") << "war-windowsnoeditor";
        QTest::newRow("chunk") << "pakchunk0-WindowsNoEditor";
    }

    void testBaseGamePakIsNeverDeleted() {
        QFETCH(QString, name);
        ModLibrary lib;
        const QString gamePak = lib.paksPath() + "/" + name + ".pak";
        QVERIFY(writeAll(gamePak, "game"));

        const QString id = lib.addMod(name, validPakBytes());
        const QString other = lib.addMod("Other", validPakBytes());
        QVERIFY(lib.enableNow(id) && lib.enableNow(other));
        QCOMPARE(lib.paksFiles().size(), 3);
        lib.manager.batchSetModPriorities({{id, 1}, {other, 0}});
        const QString update = lib.work.filePath("update.pak");
        QVERIFY(writeAll(update, validPakBytes()));
        QVERIFY(lib.manager.replaceMod(id, update, "2", {}));
        QVERIFY(lib.manager.disableAllMods());
        QVERIFY(lib.manager.disableMod(id));
        QVERIFY(lib.manager.removeMod(id));
        QCOMPARE(lib.paksFiles(), QStringList{name + ".pak"});
        QCOMPARE(readAll(gamePak), QByteArray("game"));
    }

    void testPakOfADisabledModInTheGameFolderCountsAsOn() {
        ModLibrary lib;
        const QString id = lib.addMod("A", validPakBytes());
        QVERIFY(writeAll(lib.paksPath() + "/A.pak", validPakBytes()));
        lib.manager.detectUnregisteredMods();
        QCOMPARE(lib.manager.getMods().size(), 1);
        QVERIFY(lib.manager.getMod(id).enabled);
        lib.manager.syncEnabledModsWithPaks();
        QCOMPARE(lib.paksFiles(), QStringList{"000_A.pak"});
        QVERIFY(lib.manager.disableMod(id));
        QVERIFY(lib.paksFiles().isEmpty());
    }

    void testRenamingAnEnabledModLeavesOnePak() {
        ModLibrary lib;
        const QString id = lib.addMod("Old", validPakBytes());
        QVERIFY(lib.enableNow(id));
        ModInfo mod = lib.manager.getMod(id);
        mod.fileName = "New.pak";
        QVERIFY(lib.manager.updateModMetadata(mod));
        QCOMPARE(lib.paksFiles(), QStringList{"000_New.pak"});
        QVERIFY(QFile::exists(lib.storage.filePath("New.pak")));
        QVERIFY(lib.manager.disableAllMods());
        QVERIFY(lib.paksFiles().isEmpty());

        // A name that is taken is refused before anything changes.
        lib.addMod("Taken", validPakBytes());
        mod = lib.manager.getMod(id);
        mod.fileName = "Taken.pak";
        QVERIFY(!lib.manager.updateModMetadata(mod));
        QCOMPARE(lib.manager.getMod(id).fileName, QStringLiteral("New.pak"));
    }

#ifdef Q_OS_WIN
    void testRemovingAModInUseKeepsIt() {
        ModLibrary lib;
        const QString id = lib.addMod("A", validPakBytes());
        QVERIFY(lib.enableNow(id));
        QFile inUse(lib.paksPath() + "/" + lib.paksFiles().first()); // Windows refuses to delete an open file.
        QVERIFY(inUse.open(QIODevice::ReadOnly));
        QVERIFY(!lib.manager.removeMod(id));
        QVERIFY(lib.manager.getMod(id).enabled);
        QVERIFY(QFile::exists(lib.storage.filePath("A.pak")));

        // The same for a restore: the mod that could be disabled comes back on.
        const QString other = lib.addMod("B", validPakBytes());
        QVERIFY(lib.enableNow(other));
        const QString backup = lib.work.filePath("backup");
        int count = 0;
        QVERIFY(lib.manager.createBackup(backup, &count));
        QVERIFY(!lib.manager.restoreBackup(backup, &count));
        QVERIFY(lib.manager.getMod(id).enabled && lib.manager.getMod(other).enabled);
        QCOMPARE(lib.paksFiles().size(), 2);
        QVERIFY(lib.manager.removeMod(other));

        inUse.close();
        QVERIFY(lib.manager.removeMod(id));
        QVERIFY(lib.paksFiles().isEmpty());
    }
#endif

#ifdef Q_OS_WIN
    void testReorderingAModInUseLeavesNoSecondCopy() {
        ModLibrary lib;
        const QString a = lib.addMod("A", validPakBytes());
        const QString b = lib.addMod("B", validPakBytes());
        QVERIFY(lib.enableNow(a) && lib.enableNow(b));
        QSignalSpy errors(&lib.manager, &ModManager::errorOccurred);

        QFile inUse(lib.paksPath() + "/000_A.pak");
        QVERIFY(inUse.open(QIODevice::ReadOnly));
        lib.manager.batchSetModPriorities({{a, 1}, {b, 0}});
        QCOMPARE(lib.paksFiles(), (QStringList{"000_A.pak", "000_B.pak"}));
        QCOMPARE(errors.size(), 1);

        // Once the game is closed the next start puts the order right.
        inUse.close();
        lib.manager.syncEnabledModsWithPaks();
        QCOMPARE(lib.paksFiles(), (QStringList{"000_B.pak", "001_A.pak"}));
        QVERIFY(lib.manager.disableAllMods());
        QVERIFY(lib.paksFiles().isEmpty());
    }

    void testProfileCannotNameFilesOutsideItsFolder() {
        const auto entry = [](const QByteArray &name, const QByteArray &data) {
            return std::pair<QByteArray, QByteArray>(name, data);
        };
        ModLibrary lib;
        ProfileManager profiles;
        profiles.setModManager(&lib.manager);
        profiles.setStoragePath(lib.storage.path());
        const QString outside = lib.work.filePath("outside.pak");
        QVERIFY(writeAll(outside, validPakBytes()));

        const QStringList names{"a.pak", "../a.pak", "..\\a.pak", outside, "\\\\127.0.0.1\\x\\a.pak"};
        for (const QString &name : names) {
            const QJsonObject profile{{"id", "p"}, {"name", "P"},
                                      {"mods", QJsonArray{QJsonObject{{"modId", "m"}, {"enabled", true}}}}};
            const QJsonObject mod{{"id", "m"}, {"name", "M"}, {"fileName", name}};
            const QString archivePath = lib.work.filePath("shared.tkprofile");
            archive *a = archive_write_new();
            archive_write_set_format_zip(a);
            QCOMPARE(archive_write_open_filename(a, archivePath.toUtf8().constData()), ARCHIVE_OK);
            for (const auto &[path, data] : {
                     entry("profile.json", QJsonDocument(QJsonObject{{"profile", profile}}).toJson()),
                     entry("mods.json", QJsonDocument(QJsonObject{{"mods", QJsonArray{mod}}}).toJson()),
                     entry("mods/a.pak", validPakBytes()), entry("a.pak", validPakBytes())}) {
                archive_entry *e = archive_entry_new();
                archive_entry_set_pathname(e, path.constData());
                archive_entry_set_size(e, data.size());
                archive_entry_set_filetype(e, AE_IFREG);
                archive_entry_set_perm(e, 0644);
                QCOMPARE(archive_write_header(a, e), ARCHIVE_OK);
                archive_write_data(a, data.constData(), data.size());
                archive_entry_free(e);
            }
            archive_write_free(a);

            QCOMPARE(profiles.readImport(archivePath).has_value(), name == names.first());
        }
    }

    void testCancelledProfileIsNotShownAsActive() {
        ModLibrary lib;
        const QString a = lib.addMod("A", pakBytesOfSize(1000));
        ProfileManager profiles;
        profiles.setModManager(&lib.manager);
        profiles.setStoragePath(lib.storage.path());
        QVERIFY(lib.enableNow(a));
        QVERIFY(profiles.createProfile("On"));
        const QString on = profiles.getActiveProfileId();
        QVERIFY(lib.manager.disableMod(a)); // A mod that is on already would need no copy to cancel.

        int result = -1;
        const CancelTokenPtr token =
            profiles.applyProfileAsync(on, false, &lib.manager, [&](bool ok) { result = ok; });
        QVERIFY(token);
        token->cancel();
        QTRY_COMPARE_WITH_TIMEOUT(result, 0, 5000);
        QVERIFY(profiles.getActiveProfileId().isEmpty());
    }

    void testSwitchingProfilesKeepsPaksThatStayOn() {
        ModLibrary lib;
        const QString a = lib.addMod("A", validPakBytes());
        const QString b = lib.addMod("B", validPakBytes());
        ProfileManager profiles;
        profiles.setModManager(&lib.manager);
        profiles.setStoragePath(lib.storage.path());
        QVERIFY(lib.enableNow(b));
        QVERIFY(profiles.createProfile("Only B"));
        const QString onlyB = profiles.getActiveProfileId();
        QVERIFY(lib.enableNow(a));
        QVERIFY(profiles.createProfile("Both"));

        int result = -1;
        const auto apply = [&]() {
            result = -1;
            profiles.applyProfileAsync(onlyB, false, &lib.manager, [&](bool ok) { result = ok; });
            return QTest::qWaitFor([&]() { return result != -1; }, 5000) && result == 1;
        };
        // Different bytes show whether the pak was copied from storage again.
        const QString pakB = lib.paksPath() + "/001_B.pak";
        QVERIFY(writeAll(pakB, "same file"));
        QVERIFY(apply());
        QCOMPARE(lib.paksFiles(), QStringList{"001_B.pak"});
        QCOMPARE(readAll(pakB), QByteArray("same file"));

        QVERIFY(QFile::remove(pakB)); // A missing pak still comes back.
        QVERIFY(apply());
        QCOMPARE(readAll(pakB), validPakBytes());
    }

    void testProfileImportEndsWhenAModCannotBeRead() {
#ifdef Q_OS_WIN
        ModLibrary from;
        QVERIFY(from.enableNow(from.addMod("A", validPakBytes()))); // Only mods that are on are exported.
        ProfileManager profiles;
        profiles.setModManager(&from.manager);
        profiles.setStoragePath(from.work.path());
        QVERIFY(profiles.createProfile("P"));
        const QString shared = from.work.filePath("p.tkprofile");
        QVERIFY(profiles.exportProfile(profiles.getActiveProfileId(), shared));

        ModLibrary to;
        QVERIFY(!to.addMod("Other", validPakBytes()).isEmpty());
        profiles.setModManager(&to.manager);
        const QString other = QDir::toNativeSeparators(to.storage.filePath("Other.pak"));
        HANDLE file = CreateFileW(reinterpret_cast<const wchar_t *>(other.utf16()), GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
        QVERIFY(file != INVALID_HANDLE_VALUE);
        const auto close = qScopeGuard([file]() { CloseHandle(file); });
        OVERLAPPED start{};
        QVERIFY(LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK, 0, MAXDWORD, 0, &start));
        QVERIFY(profiles.readImport(shared).has_value());
#else
        QSKIP("Only Windows can lock a part of a file against reading");
#endif
    }

    void testScanDoesNotTakeOverAnOldFileInStorage() {
        ModLibrary lib;
        QVERIFY(writeAll(lib.storage.filePath("A.pak"), "cut off"));
        QVERIFY(writeAll(lib.paksPath() + "/A.pak", validPakBytes()));
        lib.manager.detectUnregisteredMods();
        QCOMPARE(lib.manager.getMods().size(), 1);
        QCOMPARE(readAll(lib.storage.filePath("A.pak")), validPakBytes());
        QVERIFY(QDir(lib.storage.path()).entryList({"*.part"}).isEmpty());
    }

    void testScanLeavesAModOffThatWasSwitchedOffMeanwhile() {
        ModLibrary lib;
        // The scan handles this one after the big foreign pak.
        const QString id = lib.addMod("War-WindowsNoEditor_Z", validPakBytes());
        QVERIFY(lib.enableNow(id));
        QVERIFY(writeAll(lib.paksPath() + "/A.pak", pakBytesOfSize(100 * 1024 * 1024)));
        QFuture<void> scan = QtConcurrent::run([&]() { lib.manager.detectUnregisteredMods(); });
        QVERIFY(QTest::qWaitFor([&]() { return !QDir(lib.storage.path()).entryList({"*.part"}).isEmpty(); }, 5000));
        QVERIFY(lib.manager.disableMod(id));
        scan.waitForFinished();
        QCOMPARE(lib.manager.getMods().size(), 2);
        QVERIFY(!lib.manager.getMod(id).enabled);
    }

    void testLoadingAProfileForgetsTheModsToRestore() {
        ModLibrary lib;
        ProfileManager profiles;
        profiles.setStoragePath(lib.storage.path());
        profiles.setModManager(&lib.manager);
        const QString a = lib.addMod("A", validPakBytes());
        const QString b = lib.addMod("B", validPakBytes());
        QVERIFY(lib.enableNow(b));
        QVERIFY(profiles.createProfile("only B"));
        QVERIFY(lib.manager.disableAllMods());

        lib.manager.setPendingRestore({a}); // "Play without mods" switched A off.
        QCOMPARE(lib.manager.pendingRestore(), QStringList{a});
        bool done = false;
        profiles.applyProfileAsync(profiles.getProfiles().first().id, false, &lib.manager, [&](bool ok) { done = ok; });
        QTRY_VERIFY(done);
        QVERIFY(lib.manager.pendingRestore().isEmpty());
        ModManager next;
        next.setModsStoragePath(lib.storage.path());
        QVERIFY(next.loadMods());
        QVERIFY(next.pendingRestore().isEmpty());
    }

    void testPakCopiedByHandReplacesTheStoredOne() {
        for (const bool enabled : {false, true}) {
            ModLibrary lib;
            const QString id = lib.addMod("A", validPakBytes());
            if (enabled) {
                QVERIFY(lib.enableNow(id));
            }
            const QByteArray newer = pakBytesOfSize(5000);
            QVERIFY(writeAll(lib.paksPath() + "/A.pak", newer));
            lib.manager.detectUnregisteredMods();
            lib.manager.syncEnabledModsWithPaks();

            QCOMPARE(lib.manager.getMods().size(), 1);
            QVERIFY(lib.manager.getMod(id).enabled);
            QCOMPARE(readAll(lib.storage.filePath("A.pak")), newer);
            const QStringList files = lib.paksFiles();
            QCOMPARE(files, QStringList{lib.manager.getMod(id).numberedFileName});
            QCOMPARE(readAll(lib.paksPath() + "/" + files.first()), newer);
            QVERIFY(lib.manager.disableMod(id));
            QVERIFY(lib.paksFiles().isEmpty());
            QCOMPARE(readAll(lib.storage.filePath("A.pak")), newer);
        }
    }

    void testProfileFindsAModThatWasAddedAgain() {
        ModLibrary lib;
        ProfileManager profiles;
        profiles.setStoragePath(lib.storage.path());
        profiles.setModManager(&lib.manager);
        const QString oldId = lib.addMod("A", validPakBytes());
        QVERIFY(lib.enableNow(oldId));
        QVERIFY(profiles.createProfile("p"));
        QVERIFY(lib.manager.removeMod(oldId));

        ProfileManager next; // After a restart.
        next.setStoragePath(lib.storage.path());
        next.setModManager(&lib.manager);
        QVERIFY(next.loadProfiles());
        const QString profileId = next.getProfiles().first().id;
        const ProfileValidationResult missing = next.validateProfile(profileId);
        QCOMPARE(missing.missingMods.size(), 1);
        QCOMPARE(missing.missingMods.first().fileName, QStringLiteral("A.pak"));

        const QString newId = lib.addMod("A", validPakBytes());
        QVERIFY(newId != oldId);
        QVERIFY(!next.validateProfile(profileId).hasMissingMods());
        bool done = false;
        next.applyProfileAsync(profileId, false, &lib.manager, [&](bool ok) { done = ok; });
        QTRY_VERIFY(done);
        QVERIFY(lib.manager.getMod(newId).enabled);
    }

    void testUpdaterReportsOnlyARealSourceChange() {
        UpdaterService updater("owner", "repo");
        QSignalSpy changed(&updater, &UpdaterService::sourceChanged);
        updater.setRepository("owner", "repo");
        updater.setIncludePrereleases(false);
        QCOMPARE(changed.size(), 0);
        updater.setRepository("owner", "fork");
        updater.setIncludePrereleases(true);
        QCOMPARE(changed.size(), 2);
    }

    void testAddingALostModAgainReplacesIt() {
        ModLibrary lib;
        const QString first = lib.addMod("A", validPakBytes());
        const QString id = lib.addMod("Lost", validPakBytes());
        const QString last = lib.addMod("Z", validPakBytes());
        QVERIFY(lib.enableNow(id));
        const ModInfo before = lib.manager.getMod(id);

        QVERIFY(QFile::remove(lib.storage.filePath("Lost.pak")));
        const QByteArray newBytes = pakBytesOfSize(5000);
        QVERIFY(writeAll(lib.work.filePath("Lost.pak"), newBytes));
        QString addedId;
        QVERIFY(lib.manager.addMod(lib.work.filePath("Lost.pak"), {.version = "2.0"}, &addedId));

        QCOMPARE(addedId, id);
        QCOMPARE(lib.manager.getMods().size(), 3);
        QCOMPARE(lib.manager.getMod(id).version, QStringLiteral("2.0"));
        QCOMPARE(lib.manager.getMod(id).priority, before.priority);
        // It was on, so the new file goes to the game folder too.
        QTRY_VERIFY(lib.manager.getMod(id).enabled);
        QCOMPARE(lib.paksFiles(), QStringList{before.numberedFileName});
        QCOMPARE(readAll(lib.paksPath() + "/" + before.numberedFileName), newBytes);
        QVERIFY(!first.isEmpty() && !last.isEmpty());
    }

    void testDownloadsOfBothClients() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, &server, [&]() {
            QTcpSocket *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket]() {
                const bool good = socket->readAll().startsWith("GET /good");
                socket->write(good ? "HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: close\r\n\r\nabc"
                                   : "HTTP/1.1 404 Not Found\r\nContent-Length: 4\r\nConnection: close\r\n\r\noops");
                socket->disconnectFromHost();
            });
        });
        const QString url = QStringLiteral("http://127.0.0.1:%1/").arg(server.serverPort());
        QTemporaryDir dir;
        const QString path = dir.filePath("file");

        const auto check = [&](auto &client) {
            QSignalSpy finished(&client, SIGNAL(downloadFinished(QString)));
            QSignalSpy errors(&client, SIGNAL(errorOccurred(QString)));
            client.downloadFile(QUrl(url + "good"), path);
            QTRY_COMPARE(finished.size(), 1);
            QCOMPARE(readAll(path), QByteArray("abc"));
            client.downloadFile(QUrl(url + "bad"), path);
            QTRY_COMPARE(errors.size(), 1);
            QVERIFY(finished.size() == 1 && !QFile::exists(path));
            client.downloadFile(QUrl(url + "good"), dir.filePath("missing/file"));
            QCOMPARE(errors.size(), 2);
        };
        NexusModsClient nexus;
        check(nexus);
        ItchClient itch;
        check(itch);
    }

    void testItchFileNamesStayInTheirFolder() {
        const auto shown = [](const QString &name) { return ItchUploadInfo::fromJson({{"filename", name}}).filename; };
        QCOMPARE(shown("My Mod_v1.2.pak"), QStringLiteral("My Mod_v1.2.pak"));
        QCOMPARE(shown("a/../../evil.txt"), QStringLiteral("a_.._.._evil.txt"));
        QCOMPARE(shown("..\\Map: night?.pak"), QStringLiteral(".._Map_ night_.pak"));
    }

    void testProfileIsNotAppliedWhileAModIsInUse() {
        ModLibrary lib;
        const QString a = lib.addMod("A", validPakBytes());
        ProfileManager profiles;
        profiles.setModManager(&lib.manager);
        profiles.setStoragePath(lib.storage.path());
        QVERIFY(profiles.createProfile("Off"));
        const QString off = profiles.getActiveProfileId();
        QVERIFY(lib.enableNow(a));
        QVERIFY(profiles.createProfile("On"));
        const QString on = profiles.getActiveProfileId();
        QVERIFY(on != off);

        int result = -1;
        const auto apply = [&]() {
            result = -1;
            profiles.applyProfileAsync(off, false, &lib.manager, [&](bool ok) { result = ok; });
        };
        QFile inUse(lib.paksPath() + "/" + lib.paksFiles().first());
        QVERIFY(inUse.open(QIODevice::ReadOnly));
        apply();
        QTRY_COMPARE_WITH_TIMEOUT(result, 0, 5000);
        QCOMPARE(profiles.getActiveProfileId(), on);
        QVERIFY(lib.manager.getMod(a).enabled);

        inUse.close();
        apply();
        QTRY_COMPARE_WITH_TIMEOUT(result, 1, 5000);
        QCOMPARE(profiles.getActiveProfileId(), off);
        QVERIFY(lib.paksFiles().isEmpty());
    }

    void testFailedReplaceKeepsTheOldPak() {
        ModLibrary lib;
        const QString id = lib.addMod("A", validPakBytes());
        const QString update = lib.work.filePath("update.pak");
        QVERIFY(writeAll(update, pakBytesOfSize(300)));
        QFile inUse(lib.storage.filePath("A.pak"));
        QVERIFY(inUse.open(QIODevice::ReadOnly));
        QVERIFY(!lib.manager.replaceMod(id, update, "2", {}));
        inUse.close();
        QCOMPARE(readAll(lib.storage.filePath("A.pak")), validPakBytes());
        QVERIFY(lib.manager.replaceMod(id, update, "2", {}));
        QCOMPARE(readAll(lib.storage.filePath("A.pak")), pakBytesOfSize(300));
        QCOMPARE(QDir(lib.storage.path()).entryList({"A.pak*"}, QDir::Files), QStringList{"A.pak"});
    }
#endif

    void testAModMissingFromARestoredBackupCanBeAddedAgain() {
        ModLibrary lib;
        lib.addMod("A", validPakBytes());
        const QString backup = lib.work.filePath("backup");
        int count = 0;
        QVERIFY(lib.manager.createBackup(backup, &count));
        QVERIFY(!lib.addMod("B", validPakBytes()).isEmpty());
        QVERIFY(lib.manager.restoreBackup(backup, &count));
        QCOMPARE(lib.manager.getMods().size(), 1);

        QVERIFY(!lib.addMod("B", pakBytesOfSize(200)).isEmpty());
        QCOMPARE(readAll(lib.storage.filePath("B.pak")), pakBytesOfSize(200));
        QVERIFY(lib.addMod("B", validPakBytes()).isEmpty()); // Now it is in the list.
    }

    void testUpdateTakesOverTheNewDependencies() {
        const auto pakNeeding = [](const QByteArray &dependency) {
            return pakWithFile("../../../", "Mod/manifest.xml", 0,
                               "<?xml version=\"1.0\"?><ModManifest version=\"1\"><Id>me</Id><Name>Me</Name>"
                               "<Version>1.0</Version><Dependencies>" + dependency + "</Dependencies></ModManifest>");
        };
        ModLibrary lib;
        const QString id = lib.addMod("A", pakNeeding(""));
        QCOMPARE(lib.manager.getMod(id).manifestId, QStringLiteral("me"));
        QVERIFY(lib.manager.getMod(id).manifestDependencies.isEmpty());

        const QString update = lib.work.filePath("update.pak");
        QVERIFY(writeAll(update, pakNeeding("<Dependency id=\"other\"/>")));
        QVERIFY(lib.manager.replaceMod(id, update, "2.0", {}));
        QCOMPARE(lib.manager.getMod(id).manifestDependencies.size(), 1);
        QCOMPARE(lib.manager.getMod(id).version, QStringLiteral("2.0"));
    }

    void testUpdateKeepsANameTheUserChose() {
        const auto pakNamed = [](const QByteArray &name) {
            return pakWithFile("../../../", "Mod/manifest.xml", 0,
                               "<?xml version=\"1.0\"?><ModManifest version=\"1\"><Id>me</Id><Name>" + name
                                   + "</Name></ModManifest>");
        };
        ModLibrary lib;
        const QString id = lib.addMod("A", pakNamed("Old"));
        QCOMPARE(lib.manager.getMod(id).name, QStringLiteral("Old"));
        const QString update = lib.work.filePath("update.pak");
        QVERIFY(writeAll(update, pakNamed("New")));
        QVERIFY(lib.manager.replaceMod(id, update, "2.0", {}));
        QCOMPARE(lib.manager.getMod(id).name, QStringLiteral("New"));

        ModInfo mod = lib.manager.getMod(id);
        mod.name = "My map";
        QVERIFY(lib.manager.updateModMetadata(mod));
        QVERIFY(writeAll(update, pakNamed("Newer")));
        QVERIFY(lib.manager.replaceMod(id, update, "3.0", {}));
        QCOMPARE(lib.manager.getMod(id).name, QStringLiteral("My map"));
    }

    void testFailedCopiesToTheGameFolderAreReported() {
        ModLibrary lib;
        const QString id = lib.addMod("A", validPakBytes());
        QVERIFY(lib.enableNow(id));
        QVERIFY(!lib.manager.enabledPaksMissing());
        QVERIFY(QDir(lib.paksPath()).removeRecursively());
        QVERIFY(lib.manager.enabledPaksMissing());

        QSignalSpy errors(&lib.manager, &ModManager::errorOccurred);
        lib.manager.syncEnabledModsWithPaks();
        QCOMPARE(errors.size(), 1);

        QVERIFY(QDir().mkpath(lib.paksPath()));
        lib.manager.syncEnabledModsWithPaks();
        QCOMPARE(errors.size(), 1);
        QCOMPARE(lib.paksFiles(), QStringList{"000_A.pak"});
        QVERIFY(!lib.manager.enabledPaksMissing());
    }

    void testRenamingOnlyTheCaseKeepsThePak() {
        ModLibrary lib;
        const QString id = lib.addMod("Icons", validPakBytes());
        QVERIFY(lib.enableNow(id));
        ModInfo mod = lib.manager.getMod(id);
        mod.fileName = "icons.pak";
        QVERIFY(lib.manager.updateModMetadata(mod));
        QCOMPARE(lib.paksFiles(), QStringList{"000_icons.pak"});
    }

    void testDisplayNamesAreNotFileNames() {
        ModLibrary lib;
        const QString source = lib.work.filePath("icons.tmp");
        QVERIFY(writeAll(source, validPakBytes()));
        QVERIFY(lib.manager.addMod(source, {.name = "..\\Foxhole: Icons 64/32"}));
        const ModInfo mod = lib.manager.getMods().last();
        QCOMPARE(mod.name, QStringLiteral("..\\Foxhole: Icons 64/32"));
        QCOMPARE(mod.fileName, QStringLiteral("icons.pak"));

        for (const QString &bad : {"../out.pak", "a\\b.pak", "a:b.pak", "a?.pak"}) {
            QVERIFY2(!lib.manager.addMod(source, {.fileName = bad}), qPrintable(bad));
        }
        ModInfo renamed = mod;
        renamed.fileName = "icons";
        QVERIFY(!lib.manager.updateModMetadata(renamed));
        QCOMPARE(QDir(lib.storage.path()).entryList({"*.pak"}, QDir::Files), QStringList{"icons.pak"});
    }

    void testPakWithAFalseBlockCountIsRejectedAtOnce() {
        QTemporaryDir dir;
        const QString path = dir.filePath("bad.pak");
        QVERIFY(writeAll(path, pakWithFile("../../../", "a", 4000000000u)));
        QElapsedTimer timer;
        timer.start();
        QVERIFY(!PakFileReader::extractFilePaths(path).success);
        QByteArray data;
        QVERIFY(!PakFileReader::extractFile(path, {"a"}, &data));
        QVERIFY(timer.elapsed() < 2000);
    }

    void testPakWithNonEnglishFileNamesIsRead() {
        QTemporaryDir dir;
        const QString path = dir.filePath("names.pak");
        const QString name = QStringLiteral("War/\u043a\u0430\u0440\u0442\u0430.uasset");
        QVERIFY(writeAll(path, pakWithFile("../../../", name.toUtf8())));
        const PakFileReader::ParseResult result = PakFileReader::extractFilePaths(path);
        QVERIFY2(result.success, qPrintable(result.error));
        QCOMPARE(result.filePaths, QStringList{name});
        QCOMPARE(result.mountPoint, QStringLiteral("../../../"));
    }

    void testItchErrorsArriveWithStatus200() {
        const auto error = [](const QByteArray &body) {
            return ItchClient::responseError(QJsonDocument::fromJson(body).object());
        };
        QVERIFY(error("{\"errors\":[\"invalid key\"]}").contains("Invalid API key"));
        QCOMPARE(error("{\"errors\":[\"invalid game\"]}"), QStringLiteral("invalid game"));
        QCOMPARE(error("{\"uploads\":[]}"), QString());
    }

    void testNexusFileSizeIsInKilobytes() {
        QCOMPARE(NexusFileInfo::fromJson({{"size", 5120}}).sizeBytes, 5 * 1024 * 1024);
    }

    void testConflictsUseTheRealGamePath() {
        ModLibrary lib;
        const QString a = lib.addMod("A", pakWithFile("../../../War/Content/", "T/x.uasset"));
        const QString b = lib.addMod("B", pakWithFile("../../../", "War/Content/t/X.uasset"));
        const QString c = lib.addMod("C", pakWithFile("../../../War/Content/Other/", "T/x.uasset"));
        QVERIFY(lib.enableNow(a) && lib.enableNow(b) && lib.enableNow(c));

        ModConflictDetector detector(&lib.manager);
        QSignalSpy scans(&detector, &ModConflictDetector::scanComplete);
        detector.scanForConflicts();
        QTRY_COMPARE(scans.size(), 1);
        QCOMPARE(detector.getConflictInfo(a).conflictingModIds, QStringList{b});
        QCOMPARE(detector.getConflictInfo(b).conflictingModIds, QStringList{a});
        QVERIFY(!detector.getConflictInfo(c).hasConflicts());

        // A pak whose file list cannot be read is not shown as free of conflicts.
        QVERIFY(!detector.getConflictInfo(c).notChecked);
        const QString d = lib.addMod("D", validPakBytes());
        QVERIFY(lib.enableNow(d));
        detector.scanForConflicts();
        QTRY_COMPARE(scans.size(), 2);
        QVERIFY(detector.getConflictInfo(d).notChecked);

        // A change during a scan is not lost.
        detector.scanForConflicts();
        QVERIFY(lib.manager.disableMod(b));
        detector.scanForConflicts();
        QTRY_COMPARE(scans.size(), 4);
        QVERIFY(!detector.getConflictInfo(a).hasConflicts());
    }

    void testFailedExportKeepsTheOldFile() {
        ModLibrary lib;
        const QString id = lib.addMod("A", validPakBytes());
        QVERIFY(lib.enableNow(id));
        ProfileManager profiles;
        profiles.setModManager(&lib.manager);
        profiles.setStoragePath(lib.storage.path());
        QVERIFY(profiles.createProfile("Mine"));
        const QString target = lib.work.filePath("out.tkprofile");
        QVERIFY(profiles.exportProfile(profiles.getActiveProfileId(), target));
        const QByteArray good = readAll(target);

        QVERIFY(QFile::remove(lib.storage.filePath("A.pak")));
        QVERIFY(!profiles.exportProfile(profiles.getActiveProfileId(), target));
        QCOMPARE(readAll(target), good);
        QVERIFY(partFiles(lib.work.path()).isEmpty());
    }

    void testIncompleteUpdateIsDeletedAndReported() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        connect(&server, &QTcpServer::newConnection, &server, [&]() {
            QTcpSocket *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket]() {
                socket->readAll();
                socket->write("HTTP/1.1 200 OK\r\nContent-Length: 3\r\nConnection: close\r\n\r\nabc");
                socket->disconnectFromHost();
            });
        });
        QTemporaryDir dir;
        UpdaterService updater("owner", "repo");
        QSignalSpy errors(&updater, &UpdaterService::errorOccurred);
        QSignalSpy finished(&updater, &UpdaterService::downloadFinished);
        UpdaterService::Asset asset;
        asset.downloadUrl = QUrl(QStringLiteral("http://127.0.0.1:%1/file").arg(server.serverPort()));
        asset.sizeBytes = 10;
        updater.downloadAsset(asset, dir.filePath("update"));
        QTRY_COMPARE(errors.size(), 1);
        QVERIFY(finished.isEmpty() && !QFile::exists(dir.filePath("update")));

        asset.sizeBytes = 3;
        updater.downloadAsset(asset, dir.filePath("update"));
        QTRY_COMPARE(finished.size(), 1);
        QCOMPARE(readAll(dir.filePath("update")), QByteArray("abc"));

        // An old file of the same size is replaced once its checksum turns out to be wrong.
        asset.sha256 = QCryptographicHash::hash("abc", QCryptographicHash::Sha256);
        QVERIFY(writeAll(dir.filePath("update"), "old"));
        updater.downloadAsset(asset, dir.filePath("update"));
        QTRY_COMPARE(finished.size(), 2);
        QCOMPARE(readAll(dir.filePath("update")), QByteArray("abc"));

        asset.sha256 = QCryptographicHash::hash("other", QCryptographicHash::Sha256);
        updater.downloadAsset(asset, dir.filePath("update"));
        QTRY_COMPARE(errors.size(), 2);
        QVERIFY(finished.size() == 2 && !QFile::exists(dir.filePath("update")));
    }

    void testPendingRestoreSurvivesARestartAndAFailure() {
        ModLibrary lib;
        const QString a = lib.addMod("A", validPakBytes());
        const QString b = lib.addMod("B", validPakBytes());
        lib.manager.setPendingRestore({a, b, "removed-mod"});

        ModManager next;
        next.setModsStoragePath(lib.storage.path());
        next.setInstallPath(lib.install.path());
        QVERIFY(next.loadMods());
        QCOMPARE(next.pendingRestore(), QStringList({a, b}));

        const auto restore = [&next]() {
            bool done = false;
            next.restorePendingAsync(next.pendingRestore(), &next, [&](const ModManager::EnableOutcome &) { done = true; });
            return QTest::qWaitFor([&]() { return done; }, 10000);
        };
        const QString pak = lib.storage.filePath("B.pak");
        QVERIFY(QFile::rename(pak, pak + ".away"));
        QVERIFY(restore());
        QVERIFY(next.getMod(a).enabled);
        QCOMPARE(next.pendingRestore(), QStringList{b});

        QVERIFY(QFile::rename(pak + ".away", pak));
        QVERIFY(restore());
        QVERIFY(next.getMod(b).enabled);
        QVERIFY(next.disableAllMods());
        QVERIFY(next.pendingRestore().isEmpty()); // Turning mods off by hand must not bring them back later.
    }

    void testUpdateChecksIgnoreOtherModsAndSurviveErrors() {
        // Requests go to a proxy that never answers, so nothing leaves this computer; replies are emitted by hand.
        QTcpServer silent;
        QVERIFY(silent.listen(QHostAddress::LocalHost));
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, "127.0.0.1", silent.serverPort()));
        const auto resetProxy = qScopeGuard([]() { QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy); });

        ModLibrary lib;
        for (const QString &id : {QStringLiteral("1"), QStringLiteral("2")}) {
            const QString pak = lib.work.filePath(id + ".pak");
            QVERIFY(writeAll(pak, validPakBytes()));
            QVERIFY(lib.manager.addMod(pak, {.nexusModId = id, .nexusFileId = "10", .version = "1.0"}));
        }
        NexusFileInfo file;
        file.id = "20";
        file.version = "2.0";
        file.categoryName = "MAIN";
        file.uploadedTime = QDateTime::currentDateTime();

        NexusModsClient nexus;
        ModUpdateService service(&lib.manager, &nexus);
        int current = 0;
        int found = -1;
        connect(&service, &ModUpdateService::checkProgress, this, [&](int index, int) { current = index; });
        connect(&service, &ModUpdateService::checkComplete, this, [&](int updates) { found = updates; });
        service.checkAllModsForUpdates();
        emit nexus.modFilesReceived("2", {file}); // A dialog's reply while mod 1 is being checked.
        emit nexus.modFilesFailed("2", "error");
        QTest::qWait(700);
        QCOMPARE(current, 1);
        emit nexus.modFilesReceived("1", {});
        QTRY_COMPARE_WITH_TIMEOUT(current, 2, 3000);
        emit nexus.modFilesReceived("2", {file});
        QTRY_COMPARE_WITH_TIMEOUT(found, 1, 3000);
        QVERIFY(service.hasUpdate(lib.manager.getMods().last().id));

        // Without a key the first failure ends the check instead of asking for every mod.
        // The key is only read here: changing it would change the settings of the installed app.
        found = -1;
        service.checkAllModsForUpdates();
        emit nexus.modFilesFailed("1", "error");
        QCOMPARE(found, nexus.hasApiKey() ? -1 : 0);

        ModLibrary itchLib;
        const QString pak = itchLib.work.filePath("itch.pak");
        QVERIFY(writeAll(pak, validPakBytes()));
        QVERIFY(itchLib.manager.addMod(pak, {.itchGameId = "5"}));
        ItchClient itch;
        ItchModUpdateService itchService(&itchLib.manager, &itch);
        found = -1;
        connect(&itchService, &ItchModUpdateService::checkComplete, this, [&](int updates) { found = updates; });
        QSignalSpy itchErrors(&itchService, &ItchModUpdateService::errorOccurred);
        itchService.checkAllModsForUpdates();
        emit itch.uploadsFailed("6", "error");
        QTest::qWait(700);
        QCOMPARE(found, -1);
        emit itch.uploadsFailed("5", "error");
        QTRY_COMPARE_WITH_TIMEOUT(found, 0, 3000);
        QCOMPARE(itchErrors.size(), 1); // A check that failed must not look like "no updates".

        // Without a saved file date the install time counts; itch.io's times are UTC.
        const auto offered = [&](int minutes) {
            found = -1;
            itchService.checkAllModsForUpdates();
            const QString time = QDateTime::currentDateTimeUtc().addSecs(minutes * 60).toString("yyyy-MM-dd HH:mm:ss");
            emit itch.uploadsReceived("5", {ItchUploadInfo::fromJson({{"id", 7}, {"filename", "a.pak"}, {"created_at", time}})});
            (void)QTest::qWaitFor([&]() { return found >= 0; }, 3000);
            return found;
        };
        QCOMPARE(offered(30), 1);
        QCOMPARE(offered(-30), 0);

        // The author only edited the details of the installed file: that is no new version.
        ModInfo mod = itchLib.manager.getMods().first();
        mod.uploadDate = QDateTime(QDate(2025, 12, 1), QTime(9, 0));
        QVERIFY(itchLib.manager.updateModMetadata(mod));
        found = -1;
        itchService.checkAllModsForUpdates();
        emit itch.uploadsReceived("5", {ItchUploadInfo::fromJson({{"id", 7}, {"filename", "a.pak"},
            {"created_at", "2025-12-01 09:00:00"}, {"updated_at", "2025-12-20 09:00:00"}})});
        QTRY_COMPARE_WITH_TIMEOUT(found, 0, 3000);
        QCOMPARE(itchErrors.size(), 1);
    }

    void testUpdateCheckFollowsTheWholeChain() {
        QTcpServer silent; // As above: nothing leaves this computer.
        QVERIFY(silent.listen(QHostAddress::LocalHost));
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, "127.0.0.1", silent.serverPort()));
        const auto resetProxy = qScopeGuard([]() { QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy); });

        ModLibrary lib;
        const QString pak = lib.work.filePath("a.pak");
        QVERIFY(writeAll(pak, validPakBytes()));
        QVERIFY(lib.manager.addMod(pak, {.nexusModId = "1", .nexusFileId = "10", .version = "1.0"}));
        const QString id = lib.manager.getMods().last().id;

        const auto file = [](const QString &fileId, const QString &replaces, const QString &category, int day) {
            NexusFileInfo info;
            info.id = fileId;
            info.version = fileId;
            info.categoryName = category;
            info.uploadedTime = QDateTime(QDate(2025, 1, day), QTime(0, 0));
            info.fileUpdates = {{replaces, fileId}};
            return info;
        };
        NexusModsClient nexus;
        ModUpdateService service(&lib.manager, &nexus);
        for (const QString &middle : {QStringLiteral("OLD_VERSION"), QStringLiteral("ARCHIVED")}) {
            service.checkAllModsForUpdates();
            // The newest file replaces an unrelated one and must not be offered.
            emit nexus.modFilesReceived("1", {file("30", "20", "MAIN", 3), file("20", "10", middle, 2),
                                              file("99", "98", "MAIN", 4)});
            QCOMPARE(service.getUpdateInfo(id).availableFileId, QStringLiteral("30"));
            QTest::qWait(700);
        }
    }

    void testUpdateCheckOffersNoOtherVariant() {
        QTcpServer silent; // As above: nothing leaves this computer.
        QVERIFY(silent.listen(QHostAddress::LocalHost));
        QNetworkProxy::setApplicationProxy(QNetworkProxy(QNetworkProxy::HttpProxy, "127.0.0.1", silent.serverPort()));
        const auto resetProxy = qScopeGuard([]() { QNetworkProxy::setApplicationProxy(QNetworkProxy::NoProxy); });

        const auto offered = [](const QString &version, const QString &category, bool linked) {
            ModLibrary lib;
            const QString pak = lib.work.filePath("a.pak");
            writeAll(pak, validPakBytes());
            lib.manager.addMod(pak, {.nexusModId = "1", .nexusFileId = "10", .version = version});
            NexusFileInfo mine;
            mine.id = "10";
            mine.version = version;
            mine.categoryName = category;
            mine.uploadedTime = QDateTime(QDate(2025, 1, 1), QTime(0, 0));
            NexusFileInfo newer = mine;
            newer.id = "20";
            newer.version = version.isEmpty() ? QString() : QStringLiteral("1.1");
            newer.categoryName = "MAIN";
            newer.uploadedTime = mine.uploadedTime.addDays(1);
            if (linked) {
                newer.fileUpdates = {{"10", "20"}};
            }
            NexusModsClient nexus;
            ModUpdateService service(&lib.manager, &nexus);
            service.checkAllModsForUpdates();
            emit nexus.modFilesReceived("1", {mine, newer});
            return service.getUpdateInfo(lib.manager.getMods().last().id).availableFileId;
        };
        QCOMPARE(offered("1.0", "MAIN", false), QString());
        QCOMPARE(offered("1.0", "MAIN", true), QStringLiteral("20"));
        QCOMPARE(offered("1.0", "OLD_VERSION", false), QStringLiteral("20"));
        QCOMPARE(offered("", "OLD_VERSION", true), QStringLiteral("20")); // The link needs no version.
        QCOMPARE(offered("", "OLD_VERSION", false), QString());
    }

    void testCancellingADownload() {
        // Sends part of a file and then nothing, so the download is still running when it is cancelled.
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;
        connect(&server, &QTcpServer::newConnection, &server, [&]() {
            QTcpSocket *socket = server.nextPendingConnection();
            connect(socket, &QTcpSocket::readyRead, socket, [socket, &requests]() {
                socket->readAll();
                ++requests;
                socket->write("HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\nabc");
            });
        });
        const QUrl url(QStringLiteral("http://127.0.0.1:%1/file").arg(server.serverPort()));
        QTemporaryDir dir;

        const auto cancelsQuietly = [&](auto &client, const QString &path, const auto &start) {
            QSignalSpy errors(&client, SIGNAL(errorOccurred(QString)));
            for (int round = 0; round < 2; ++round) {
                const int before = requests;
                start(path); // The second one replaces the running download.
                if (!QTest::qWaitFor([&]() { return requests > before; }, 5000)) {
                    return false;
                }
                QTest::qWait(100);
            }
            client.cancelDownload();
            QTest::qWait(50);
            return errors.isEmpty();
        };

        NexusModsClient nexus;
        QVERIFY(cancelsQuietly(nexus, dir.filePath("nexus"), [&](const QString &path) { nexus.downloadFile(url, path); }));
        QVERIFY(!QFile::exists(dir.filePath("nexus")));

        ItchClient itch;
        QVERIFY(cancelsQuietly(itch, dir.filePath("itch"), [&](const QString &path) { itch.downloadFile(url, path); }));
        QVERIFY(!QFile::exists(dir.filePath("itch")));

        UpdaterService updater("owner", "repo");
        UpdaterService::Asset asset;
        asset.downloadUrl = url;
        asset.sizeBytes = 1000;
        QVERIFY(cancelsQuietly(updater, dir.filePath("update"),
                               [&](const QString &path) { updater.downloadAsset(asset, path); }));
    }

    void testAppFileSwap() {
        namespace fs = std::filesystem;
        QTemporaryDir dir;
        const auto write = [&dir](const QString &name, const QByteArray &data) {
            const QString path = dir.filePath(name);
            return QDir().mkpath(QFileInfo(path).path()) && writeAll(path, data);
        };
        QVERIFY(write("app/a.txt", "old") && write("app/lib/x.txt", "old") && write("app/lib/gone.txt", "old")
                && write("app/z.txt", "old") && write("app/mine.txt", "user"));
        QVERIFY(write("new/a.txt", "new") && write("new/lib/x.txt", "new") && write("new/z.txt", "new"));
        const fs::path app = dir.filePath("app").toStdU16String();
        const fs::path next = dir.filePath("new").toStdU16String();
        const auto log = [](const std::string &message) { qDebug() << message.c_str(); };

        // One file cannot be replaced: everything has to go back to the old version.
#ifdef Q_OS_WIN
        QFile blocker(dir.filePath("app/z.txt"));
        QVERIFY(blocker.open(QIODevice::ReadOnly));
#else
        const QString blocker = dir.filePath("new/broken");
        QVERIFY(QFile::link(dir.filePath("missing"), blocker));
#endif
        QVERIFY(AppFileSwap::replaceAppFiles(app, next, log, 1) == AppFileSwap::Result::KeptOld);
        QCOMPARE(readAll(dir.filePath("app/a.txt")), QByteArray("old"));
        QCOMPARE(readAll(dir.filePath("app/lib/x.txt")), QByteArray("old"));
        QCOMPARE(readAll(dir.filePath("app/lib/gone.txt")), QByteArray("old"));
        QCOMPARE(readAll(dir.filePath("app/z.txt")), QByteArray("old"));
        QVERIFY(!fs::exists(app / AppFileSwap::BackupDirName));

        // Cut off while copying a.txt: the backup has the only good copy, and the next try fails as well.
        QVERIFY(write("app/.update-backup/a.txt", "old") && write("app/.update-in-progress", "")
                && write("app/a.txt", "half"));
        QVERIFY(AppFileSwap::replaceAppFiles(app, next, log, 1) == AppFileSwap::Result::KeptOld);
        QCOMPARE(readAll(dir.filePath("app/a.txt")), QByteArray("old"));
        QVERIFY(!fs::exists(app / AppFileSwap::InProgressName));

#ifdef Q_OS_WIN
        blocker.close();
#else
        QVERIFY(QFile::remove(blocker));
#endif
        QVERIFY(AppFileSwap::replaceAppFiles(app, next, log, 1) == AppFileSwap::Result::Installed);
        QCOMPARE(readAll(dir.filePath("app/a.txt")), QByteArray("new"));
        QCOMPARE(readAll(dir.filePath("app/lib/x.txt")), QByteArray("new"));
        QCOMPARE(readAll(dir.filePath("app/z.txt")), QByteArray("new"));
        QVERIFY(!QFile::exists(dir.filePath("app/lib/gone.txt")));
        QCOMPARE(readAll(dir.filePath("app/mine.txt")), QByteArray("user"));
        QVERIFY(!fs::exists(app / AppFileSwap::BackupDirName));
    }

    void testOnlyFilesOfAnInstalledUpdateAreDeleted() {
        QTemporaryDir dir;
        const QString zip = dir.filePath("windows-9.zip");
        const QString staging = dir.filePath("staging/9");
        QVERIFY(QDir().mkpath(staging) && writeAll(staging + "/a", "a") && writeAll(zip, "z"));
        QVERIFY(writeAll(dir.filePath("mine.zip"), "user"));

        QVERIFY(!UpdateCleanup::removeLeftovers({}));
        QVERIFY(!UpdateCleanup::removeLeftovers({currentVersionString(), zip, staging})); // Not installed yet.
        QVERIFY(QFile::exists(zip));
        QVERIFY(UpdateCleanup::removeLeftovers({"0.0.1-old", zip, staging}));
        QCOMPARE(QDir(dir.path()).entryList(QDir::AllEntries | QDir::NoDotAndDotDot), QStringList{"mine.zip"});
    }

    void testUpdateCleanup() {
        QTemporaryDir tempDir;
        QVERIFY(tempDir.isValid());

        QDir appDir(tempDir.path());
        QDir updatesDir(appDir.filePath("updates"));
        QVERIFY(updatesDir.mkpath("staging/v1"));
        QVERIFY(updatesDir.mkpath("staging/v2"));
        QVERIFY(updatesDir.mkpath("staging/v3"));

        QFile archive(updatesDir.filePath("old.zip"));
        QVERIFY(archive.open(QIODevice::WriteOnly));
        archive.write("old");
        archive.close();

        QFile marker(updatesDir.filePath("last_installed_version.txt"));
        QVERIFY(marker.open(QIODevice::WriteOnly));
        marker.write("0.9.0");
        marker.close();

        UpdateCleanup::run(appDir.path());

        QVERIFY(!QFileInfo::exists(archive.fileName()));
        QDir stagingDir(updatesDir.filePath("staging"));
        const QStringList remaining = stagingDir.entryList(
            QDir::Dirs | QDir::NoDotAndDotDot);
        QVERIFY(remaining.size() <= 2);

        QFile updatedMarker(updatesDir.filePath("last_installed_version.txt"));
        QVERIFY(updatedMarker.open(QIODevice::ReadOnly));
        const QString stored = QString::fromUtf8(updatedMarker.readAll()).trimmed();
        QCOMPARE(stored, currentVersionString());
    }
};

QTEST_GUILESS_MAIN(TestUtilities)

#include "TestUtilities.moc"
