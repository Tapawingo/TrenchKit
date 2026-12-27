#include "PakFileReader.h"
#include <QStringDecoder>
#include <QDataStream>
#include <QtEndian>
#include <algorithm>

namespace {

/// Bytes from the pak magic to end of file for the footer layout of @p version.
bool footerLayoutMatches(quint32 version, qint64 magicToEof) {
    if (version >= 1 && version <= 7) {
        return magicToEof == 44;
    }
    if (version == 8) {
        return magicToEof == 172 || magicToEof == 204;
    }
    if (version >= 9 && version <= 11) {
        return magicToEof == 205;
    }
    return version <= 64 && magicToEof >= 44 && magicToEof <= 256;
}

} // namespace

bool PakFileReader::hasPakFooter(const QString &pakFilePath, QString *error) {
    const auto fail = [error](const QString &message) {
        if (error) {
            *error = message;
        }
        return false;
    };

    QFile file(pakFilePath);
    if (!file.open(QIODevice::ReadOnly)) {
        return fail(QStringLiteral("Failed to open file"));
    }

    const qint64 fileSize = file.size();
    if (fileSize < PakFooter::SIZE) {
        return fail(QStringLiteral("File is too small to be a .pak file"));
    }

    constexpr qint64 kTailSize = 256;
    const qint64 tailSize = qMin(fileSize, kTailSize);
    if (!file.seek(fileSize - tailSize)) {
        return fail(QStringLiteral("Failed to read file"));
    }

    const QByteArray tail = file.read(tailSize);
    if (tail.size() != tailSize) {
        return fail(QStringLiteral("Failed to read file"));
    }

    char magic[4];
    qToLittleEndian<quint32>(PakFooter::MAGIC, magic);
    const QByteArray magicBytes = QByteArray::fromRawData(magic, 4);

    // The magic may also appear inside stored (uncompressed) archive data, so only accept it
    // where the version implies the footer must end and with an index that fits in the file.
    for (qsizetype pos = tail.indexOf(magicBytes); pos >= 0; pos = tail.indexOf(magicBytes, pos + 1)) {
        const qint64 magicToEof = tail.size() - pos;
        if (magicToEof < PakFooter::SIZE) {
            break;
        }

        const char *fields = tail.constData() + pos;
        const quint32 version = qFromLittleEndian<quint32>(fields + 4);
        const quint64 indexOffset = qFromLittleEndian<quint64>(fields + 8);
        const quint64 indexSize = qFromLittleEndian<quint64>(fields + 16);
        const quint64 size = static_cast<quint64>(fileSize);

        if (footerLayoutMatches(version, magicToEof) && indexOffset <= size && indexSize <= size - indexOffset) {
            return true;
        }
    }

    return fail(QStringLiteral("Not a valid .pak file (missing pak footer)"));
}

PakFileReader::ParseResult PakFileReader::extractFilePaths(const QString &pakFilePath) {
    ParseResult result;
    result.success = false;

    QFile file(pakFilePath);
    PakFooter footer;
    QList<FileEntry> entries;
    if (!openPak(file, pakFilePath, footer, result.mountPoint, entries, result.error)) {
        return result;
    }
    for (const FileEntry &entry : std::as_const(entries)) {
        result.filePaths.append(entry.path);
    }
    result.success = true;
    return result;
}

bool PakFileReader::extractFile(const QString &pakFilePath,
                                const QStringList &candidatePaths,
                                QByteArray *data,
                                QString *error) {
    const auto fail = [error](const QString &message) {
        if (error) {
            *error = message;
        }
        return false;
    };

    if (!data) {
        return fail("No output buffer provided");
    }

    QFile file(pakFilePath);
    PakFooter footer;
    QString mountPoint;
    QList<FileEntry> entries;
    QString openError;
    if (!openPak(file, pakFilePath, footer, mountPoint, entries, openError)) {
        return fail(openError);
    }

    QStringList candidatesLower;
    candidatesLower.reserve(candidatePaths.size());
    for (const QString &path : candidatePaths) {
        QString normalized = path;
        normalized.replace('\\', '/');
        candidatesLower.append(normalized.toLower());
    }

    const auto match = std::ranges::find_if(entries, [&candidatesLower](const FileEntry &entry) {
        return matchesCandidate(entry.path, candidatesLower);
    });
    if (match == entries.end()) {
        return fail("Manifest not found in pak");
    }
    const FileEntry &entry = *match;

    if (entry.encrypted) {
        return fail("Manifest is encrypted in pak");
    }
    if (entry.uncompressedSize == 0 || entry.compressedSize == 0) {
        return fail("Manifest entry has invalid size");
    }

    static constexpr quint64 kMaxManifestSize = 512 * 1024;
    if (entry.uncompressedSize > kMaxManifestSize) {
        return fail("Manifest is too large");
    }

    if (entry.compressionMethod != 0) {
        // Up to version 7 the method is a fixed number, from version 8 on a position in the footer's list of names.
        const bool zlib = footer.version < 8
            ? entry.compressionMethod == 1
            : footer.compressionNames.value(entry.compressionMethod - 1).compare("Zlib", Qt::CaseInsensitive) == 0;
        if (!zlib) {
            return fail(QString("Unsupported compression method: %1").arg(entry.compressionMethod));
        }
        if (entry.compressionBlocks.isEmpty() || entry.compressionBlockSize == 0) {
            return fail("Compressed entry has no block info");
        }

        // Since version 5 the blocks are counted from the start of the entry, before that from the start of the pak.
        const quint64 base = footer.version >= 5 ? entry.offset : 0;
        QByteArray decompressed;
        decompressed.reserve(static_cast<qsizetype>(entry.uncompressedSize));
        quint64 remaining = entry.uncompressedSize;

        for (const auto &[relativeStart, relativeEnd] : entry.compressionBlocks) {
            // The positions come from the file: a false one must not make us ask for terabytes of memory.
            const quint64 start = base + relativeStart;
            const quint64 end = base + relativeEnd;
            if (start >= end || end > static_cast<quint64>(file.size()) || end - start > 2 * kMaxManifestSize) {
                return fail("Compression block has an invalid position");
            }
            if (!file.seek(static_cast<qint64>(start))) {
                return fail("Failed to seek to compression block");
            }
            const QByteArray compressed = file.read(static_cast<qint64>(end - start));
            if (static_cast<quint64>(compressed.size()) != end - start) {
                return fail("Failed to read compression block");
            }

            // qUncompress() expects the unpacked size in front of the data.
            const quint32 blockSize = qToBigEndian(static_cast<quint32>(
                qMin(remaining, static_cast<quint64>(entry.compressionBlockSize))));
            const QByteArray blockData =
                qUncompress(QByteArray(reinterpret_cast<const char *>(&blockSize), 4) + compressed);
            if (blockData.isEmpty() || static_cast<quint64>(blockData.size()) > remaining) {
                return fail("Failed to decompress zlib block");
            }

            decompressed.append(blockData);
            remaining -= static_cast<quint64>(blockData.size());
        }

        if (remaining != 0) {
            return fail("Decompressed size mismatch");
        }
        *data = decompressed;
        return true;
    }

    // The data follows a copy of the entry's index record:
    // offset(8) + compressedSize(8) + uncompressedSize(8) + method + sha1(20)
    quint64 headerSize = 8 + 8 + 8 + (footer.shortMethod ? 1 : 4) + 20;
    if (footer.version <= 1) {
        headerSize += 8; // timestamp
    }
    if (footer.version >= 3) {
        headerSize += 1 + 4; // encrypted flag, compression block size
    }

    if (!file.seek(static_cast<qint64>(entry.offset + headerSize))) {
        return fail("Failed to seek to manifest data");
    }
    const QByteArray buffer = file.read(static_cast<qint64>(entry.uncompressedSize));
    if (static_cast<quint64>(buffer.size()) != entry.uncompressedSize) {
        return fail("Failed to read manifest data");
    }
    *data = buffer;
    return true;
}

bool PakFileReader::openPak(QFile &file, const QString &path, PakFooter &footer, QString &mountPoint,
                            QList<FileEntry> &entries, QString &error) {
    file.setFileName(path);
    if (!file.open(QIODevice::ReadOnly)) {
        error = "Failed to open file";
        return false;
    }
    if (!readFooter(file, footer)) {
        error = "Not a .pak file, or its version is not supported";
        return false;
    }
    if (!file.seek(static_cast<qint64>(footer.indexOffset))) {
        error = "Failed to seek to index";
        return false;
    }

    mountPoint = readString(file);
    QDataStream stream(&file);
    stream.setByteOrder(QDataStream::LittleEndian);
    quint32 count = 0;
    stream >> count;
    if (mountPoint.isNull() || stream.status() != QDataStream::Ok) {
        error = "Failed to read index";
        return false;
    }

    for (quint32 i = 0; i < count; ++i) {
        FileEntry entry;
        entry.path = readString(file);
        if (entry.path.isNull() || !readEntry(file, footer, entry)) {
            error = "Failed to read index entry";
            return false;
        }
        entries.append(entry);
    }
    return true;
}

bool PakFileReader::readFooter(QFile &file, PakFooter &footer) {
    // Version 8 added compression names of 32 bytes each behind the old fields: five, or four in its first form.
    for (const int nameCount : {0, 5, 4}) {
        const qint64 size = PakFooter::SIZE + nameCount * 32;
        if (file.size() < size || !file.seek(file.size() - size)) {
            continue;
        }

        QDataStream stream(&file);
        stream.setByteOrder(QDataStream::LittleEndian);
        stream >> footer.magic >> footer.version >> footer.indexOffset >> footer.indexSize;
        for (quint8 &byte : footer.indexHash) {
            stream >> byte;
        }

        const bool versionFits = nameCount == 0 ? footer.version >= 1 && footer.version <= 7 : footer.version == 8;
        if (stream.status() != QDataStream::Ok || footer.magic != PakFooter::MAGIC || !versionFits) {
            continue;
        }

        footer.shortMethod = nameCount == 4;
        for (int i = 0; i < nameCount; ++i) {
            const QByteArray name = file.read(32);
            footer.compressionNames.append(name.left(qstrnlen(name.constData(), name.size())));
        }
        return true;
    }
    return false;
}

bool PakFileReader::readEntry(QFile &file, const PakFooter &footer, FileEntry &entry) {
    QDataStream stream(&file);
    stream.setByteOrder(QDataStream::LittleEndian);

    stream >> entry.offset;
    stream >> entry.compressedSize;
    stream >> entry.uncompressedSize;
    if (footer.shortMethod) {
        quint8 method = 0;
        stream >> method;
        entry.compressionMethod = method;
    } else {
        stream >> entry.compressionMethod;
    }

    if (footer.version <= 1) {
        quint64 timestamp = 0;
        stream >> timestamp;
    }

    quint8 hash[20];
    for (quint8 &byte : hash) {
        stream >> byte;
    }

    if (footer.version >= 3) {
        if (entry.compressionMethod != 0) {
            quint32 blockCount = 0;
            stream >> blockCount;
            for (quint32 i = 0; i < blockCount; ++i) {
                quint64 blockStart = 0;
                quint64 blockEnd = 0;
                stream >> blockStart >> blockEnd;
                if (stream.status() != QDataStream::Ok) {
                    return false; // The count comes from the file and may be far too high.
                }
                entry.compressionBlocks.append({blockStart, blockEnd});
            }
        }

        quint8 encrypted = 0;
        stream >> encrypted;
        entry.encrypted = (encrypted != 0);
        stream >> entry.compressionBlockSize;
    }

    return stream.status() == QDataStream::Ok;
}

bool PakFileReader::matchesCandidate(const QString &fileName, const QStringList &candidatesLower) {
    QString normalized = fileName;
    normalized.replace('\\', '/');
    QString lower = normalized.toLower();
    for (const QString &candidate : candidatesLower) {
        if (lower == candidate) {
            return true;
        }
        if (lower.endsWith('/' + candidate)) {
            return true;
        }
    }
    return false;
}

QString PakFileReader::readString(QIODevice &device) {
    QDataStream stream(&device);
    stream.setByteOrder(QDataStream::LittleEndian);

    qint32 length = 0;
    stream >> length;

    // Names with letters outside ASCII are stored as UTF-16 and marked by a negative length.
    const bool utf16 = length < 0;
    const qint64 size = utf16 ? -2 * static_cast<qint64>(length) : length;
    if (stream.status() != QDataStream::Ok || size == 0 || size > 1024 * 1024) {
        return QString();
    }

    QByteArray data(size, '\0');
    if (stream.readRawData(data.data(), size) != size) {
        return QString();
    }

    data.chop(utf16 ? 2 : 1); // The closing zero.
    return utf16 ? QString(QStringDecoder(QStringDecoder::Utf16LE)(data)) : QString::fromUtf8(data);
}
