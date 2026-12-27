#include "UpdaterService.h"
#include "core/utils/AbortReply.h"
#include "core/utils/NetworkError.h"

#include <QCryptographicHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QFile>
#include <QFileInfo>
#include <QDir>
#include <QDebug>
#include <QMetaObject>
#include <algorithm>

namespace {
void emitDownloadFinishedQueued(UpdaterService *service, const QString &path) {
    if (!service) {
        return;
    }
    QMetaObject::invokeMethod(service, [service, path]() {
        emit service->downloadFinished(path);
    }, Qt::QueuedConnection);
}
}

QString UpdaterService::SemVer::toString() const {
    QString s = QStringLiteral("%1.%2.%3").arg(major).arg(minor).arg(patch);
    if (!preRelease.isEmpty()) {
        s += QLatin1Char('-') + preRelease;
    }
    return s;
}

UpdaterService::SemVer UpdaterService::SemVer::fromString(const QString& s) {
    QString t = s.trimmed();
    if (t.startsWith(QLatin1Char('v')) || t.startsWith(QLatin1Char('V'))) {
        t = t.mid(1);
    }

    SemVer result;
    const int dashIdx = t.indexOf(QLatin1Char('-'));
    const QString numericPart = dashIdx >= 0 ? t.left(dashIdx) : t;
    result.preRelease = dashIdx >= 0 ? t.mid(dashIdx + 1) : QString();

    const QStringList parts = numericPart.split(QLatin1Char('.'));
    bool ok = false;
    if (parts.size() >= 1) {
        result.major = parts[0].toInt(&ok);
        if (!ok) return {};
    }
    if (parts.size() >= 2) {
        result.minor = parts[1].toInt(&ok);
        if (!ok) return {};
    }
    if (parts.size() >= 3) {
        result.patch = parts[2].toInt(&ok);
        if (!ok) return {};
    }
    return result;
}

// Implements SemVer spec item 11 precedence rules.
int UpdaterService::SemVer::compare(const SemVer& a, const SemVer& b) {
    // 11.1 / 11.2: compare major, minor, patch numerically
    if (a.major != b.major) return a.major - b.major;
    if (a.minor != b.minor) return a.minor - b.minor;
    if (a.patch != b.patch) return a.patch - b.patch;

    // 11.3: a pre-release version has lower precedence than the associated normal version
    if (a.preRelease.isEmpty() && b.preRelease.isEmpty()) return 0;
    if (a.preRelease.isEmpty()) return 1;   // a is normal release, b is pre-release: a > b
    if (b.preRelease.isEmpty()) return -1;  // b is normal release, a is pre-release: a < b

    // 11.4: compare pre-release identifiers left-to-right, dot-separated
    const QStringList aIds = a.preRelease.split(QLatin1Char('.'));
    const QStringList bIds = b.preRelease.split(QLatin1Char('.'));
    const int minCount = std::min(aIds.size(), bIds.size());

    for (int i = 0; i < minCount; ++i) {
        const QString& aId = aIds[i];
        const QString& bId = bIds[i];

        bool aIsNum = false;
        bool bIsNum = false;
        const int aNum = aId.toInt(&aIsNum);
        const int bNum = bId.toInt(&bIsNum);

        if (aIsNum && bIsNum) {
            // 11.4.1.1: identifiers of only digits compared numerically
            if (aNum != bNum) return aNum - bNum;
        } else if (!aIsNum && !bIsNum) {
            // 11.4.1.2: identifiers with letters compared lexically in ASCII
            if (aId != bId) return aId < bId ? -1 : 1;
        } else {
            // 11.4.1.3: numeric identifiers have lower precedence than alphanumeric
            return aIsNum ? -1 : 1;
        }
    }

    // 11.4.4: larger set of fields has higher precedence
    return aIds.size() - bIds.size();
}

UpdaterService::UpdaterService(QString owner, QString repo, QObject* parent)
    : QObject(parent),
      m_owner(std::move(owner)),
      m_repo(std::move(repo)) {}

void UpdaterService::setRepository(const QString& owner, const QString& repo) {
    if (owner.isEmpty() || repo.isEmpty()) {
        return;
    }
    if (owner == m_owner && repo == m_repo) {
        return;
    }
    m_owner = owner;
    m_repo = repo;
    emit sourceChanged();
}

void UpdaterService::setIncludePrereleases(bool include) {
    if (include == m_includePrereleases) {
        return;
    }
    m_includePrereleases = include;
    emit sourceChanged();
}

UpdaterService::SemVer UpdaterService::currentVersion() const {
#ifdef TRENCHKIT_VERSION
    return SemVer::fromString(QStringLiteral(TRENCHKIT_VERSION));
#else
    return SemVer::fromString(QStringLiteral("0.0.0"));
#endif
}

QNetworkRequest UpdaterService::makeRequest(const QUrl& url) const {
    QNetworkRequest req(url);
    req.setHeader(QNetworkRequest::UserAgentHeader, QStringLiteral("TrenchKit-Updater"));
    req.setHeader(QNetworkRequest::KnownHeaders::ContentTypeHeader, QStringLiteral("application/json"));
    req.setRawHeader("Accept", "application/vnd.github+json");
    req.setTransferTimeout(30000);
    return req;
}

UpdaterService::SemVer UpdaterService::parseVersionFromTag(const QString& tag) {
    return SemVer::fromString(tag);
}

void UpdaterService::checkForUpdates() {
    emit checkingStarted();

    qInfo() << "Updater: checking for updates.";
    requestReleases(m_includePrereleases);
}

void UpdaterService::requestReleases(bool wholeList) {
    abortReply(m_activeReply, this);

    m_activeReply = m_nam.get(makeRequest(QUrl(QStringLiteral("https://api.github.com/repos/%1/%2/releases%3")
        .arg(m_owner, m_repo, wholeList ? QString() : QStringLiteral("/latest")))));
    connect(m_activeReply, &QNetworkReply::finished, this, [this, wholeList]() {
        if (!m_activeReply) return;

        QNetworkReply* const reply = m_activeReply;
        const auto err = reply->error();
        const QByteArray body = reply->readAll();
        const int httpStatus =
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        m_activeReply->deleteLater();
        m_activeReply = nullptr;

        if (!wholeList && httpStatus == 404) {
            qInfo() << "Updater: latest release not found, falling back to releases list.";
            requestReleases(true);
            return;
        }
        if (err != QNetworkReply::NoError || (httpStatus != 200 && httpStatus != 0)) {
            emit errorOccurred(formatNetworkError(
                QStringLiteral("Update check failed"), reply, body));
            return;
        }

        handleReleaseJson(body);
    });
}

void UpdaterService::handleReleaseJson(const QByteArray& json) {
    const auto doc = QJsonDocument::fromJson(json);
    if (doc.isNull()) {
        emit errorOccurred(QStringLiteral("Update check failed: invalid JSON response."));
        return;
    }

    QJsonObject relObj;
    if (doc.isObject()) {
        relObj = doc.object();
    } else if (doc.isArray()) {
        const auto arr = doc.array();
        for (const auto& v : arr) {
            if (!v.isObject()) continue;
            const auto o = v.toObject();
            const bool draft = o.value("draft").toBool();
            const bool prerelease = o.value("prerelease").toBool();
            if (draft) continue;
            if (!m_includePrereleases && prerelease) continue;
            relObj = o;
            break;
        }
        if (relObj.isEmpty()) {
            emit errorOccurred(QStringLiteral("No suitable releases found."));
            return;
        }
    } else {
        emit errorOccurred(QStringLiteral("Update check failed: unexpected JSON format."));
        return;
    }

    ReleaseInfo info;
    info.tagName = relObj.value("tag_name").toString();
    info.name = relObj.value("name").toString();
    info.body = relObj.value("body").toString();
    info.prerelease = relObj.value("prerelease").toBool();
    info.draft = relObj.value("draft").toBool();

    info.version = parseVersionFromTag(info.tagName);

    const auto assets = relObj.value("assets").toArray();
    for (const auto& a : assets) {
        if (!a.isObject()) continue;
        const auto ao = a.toObject();

        Asset asset;
        asset.name = ao.value("name").toString();
        asset.downloadUrl = QUrl(ao.value("browser_download_url").toString());
        asset.sizeBytes = static_cast<qint64>(ao.value("size").toDouble(-1));
        const QString digest = ao.value("digest").toString();
        if (digest.startsWith(QStringLiteral("sha256:"))) {
            asset.sha256 = QByteArray::fromHex(digest.mid(7).toLatin1());
        }
        info.assets.push_back(asset);
    }

    const auto cur = currentVersion();
    if (!info.version.isNull() && SemVer::compare(info.version, cur) > 0) {
        emit updateAvailable(info);
    } else {
        emit upToDate(info);
    }
}

void UpdaterService::downloadAsset(const Asset& asset, const QString& savePath) {
    if (!asset.downloadUrl.isValid()) {
        emit errorOccurred(QStringLiteral("Invalid download URL."));
        return;
    }

    m_currentAsset = asset;
    m_currentSavePath = savePath;
    m_restartAttempted = false;

    startDownload(true, false);
}

void UpdaterService::startDownload(bool allowResume, bool forceRestart) {
    if (!m_currentAsset.downloadUrl.isValid()) {
        emit errorOccurred(QStringLiteral("Invalid download URL."));
        return;
    }

    qInfo() << "Updater: starting download for" << m_currentAsset.name;
    abortReply(m_downloadReply, this);

    m_downloadFile.close();
    m_resumeFrom = 0;

    QFileInfo fi(m_currentSavePath);
    if (!fi.dir().exists()) {
        fi.dir().mkpath(".");
    }

    m_downloadFile.setFileName(m_currentSavePath);
    if (!forceRestart && m_downloadFile.exists() && m_currentAsset.sizeBytes > 0) {
        const qint64 existingSize = m_downloadFile.size();
        if (existingSize == m_currentAsset.sizeBytes && existingSize > 0) {
            finishDownload();
            return;
        }
        if (existingSize > m_currentAsset.sizeBytes) {
            forceRestart = true;
            allowResume = false;
        }
    }

    if (!forceRestart && allowResume && m_downloadFile.exists()) {
        m_resumeFrom = m_downloadFile.size();
        if (!m_downloadFile.open(QIODevice::Append)) {
            emit errorOccurred(QStringLiteral("Failed to open file for resume."));
            return;
        }
    } else {
        if (!m_downloadFile.open(QIODevice::WriteOnly)) {
            emit errorOccurred(QStringLiteral("Failed to create file."));
            return;
        }
    }

    QNetworkRequest req = makeRequest(m_currentAsset.downloadUrl);
    req.setAttribute(QNetworkRequest::RedirectPolicyAttribute,
                     QNetworkRequest::NoLessSafeRedirectPolicy);

    if (m_resumeFrom > 0) {
        req.setRawHeader("Range",
            QByteArray("bytes=") + QByteArray::number(m_resumeFrom) + "-");
    }

    m_downloadReply = m_nam.get(req);

    connect(m_downloadReply, &QNetworkReply::metaDataChanged, this, [this]() {
        if (!m_downloadReply || m_resumeFrom <= 0 || m_restartAttempted) return;
        const int httpStatus =
            m_downloadReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (httpStatus == 200) {
            qInfo() << "Updater: server ignored Range, restarting download.";
            restartDownloadFromScratch();
        }
    });

    connect(m_downloadReply, &QNetworkReply::downloadProgress,
            this, [this](qint64 received, qint64 total) {
        if (total > 0) {
            emit downloadProgress(m_resumeFrom + received,
                                  m_resumeFrom + total);
        }
    });

    connect(m_downloadReply, &QNetworkReply::readyRead, this, [this]() {
        if (!m_downloadReply || !m_downloadFile.isOpen()) return;
        // An error page must not end up in the file: a later resume would build on it.
        const int httpStatus =
            m_downloadReply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        if (httpStatus != 200 && httpStatus != 206) return;
        const QByteArray data = m_downloadReply->readAll();
        if (m_downloadFile.write(data) != data.size()) {
            failDownload(QStringLiteral("Failed to write the update: %1").arg(m_downloadFile.errorString()));
        }
    });

    connect(m_downloadReply, &QNetworkReply::finished, this, [this]() {
        if (!m_downloadReply) return;

        QNetworkReply* reply = m_downloadReply;
        const auto err = reply->error();
        const int httpStatus =
            reply->attribute(QNetworkRequest::HttpStatusCodeAttribute).toInt();
        const QByteArray body = reply->readAll();

        reply->deleteLater();
        m_downloadReply = nullptr;

        const bool flushed = m_downloadFile.flush();
        m_downloadFile.close();

        if (httpStatus == 416 && m_resumeFrom > 0 && !m_restartAttempted) {
            QFileInfo completedFileInfo(m_currentSavePath);
            if (m_currentAsset.sizeBytes > 0 && completedFileInfo.exists() && completedFileInfo.size() == m_currentAsset.sizeBytes) {
                finishDownload();
                return;
            }
            restartDownloadFromScratch();
            return;
        }

        if (err != QNetworkReply::NoError) {
            emit errorOccurred(formatNetworkError(
                QStringLiteral("Download failed"), reply, body));
            return;
        }

        if (httpStatus != 200 && httpStatus != 206) {
            emit errorOccurred(QStringLiteral("Unexpected HTTP status: %1").arg(httpStatus));
            return;
        }

        if (m_resumeFrom > 0 && httpStatus == 200 && !m_restartAttempted) {
            emit errorOccurred(QStringLiteral("Server returned full response during resume."));
            return;
        }

        const qint64 size = QFileInfo(m_currentSavePath).size();
        if (!flushed || (m_currentAsset.sizeBytes > 0 && size != m_currentAsset.sizeBytes)) {
            failDownload(QStringLiteral("The downloaded update is incomplete (%1 of %2 bytes).")
                             .arg(size).arg(m_currentAsset.sizeBytes));
            return;
        }

        finishDownload();
    });
}

void UpdaterService::finishDownload() {
    // shortcut: the check blocks the window for a moment, move it to a worker once updates are over about 1 GB.
    if (!m_currentAsset.sha256.isEmpty()) {
        QFile file(m_currentSavePath);
        QCryptographicHash hash(QCryptographicHash::Sha256);
        if (!file.open(QIODevice::ReadOnly) || !hash.addData(&file) || hash.result() != m_currentAsset.sha256) {
            file.close();
            if (!m_restartAttempted) {
                qWarning() << "Updater: checksum does not match, downloading the whole file again.";
                restartDownloadFromScratch(); // It may be a mix of two releases, continued after a break.
                return;
            }
            failDownload(QStringLiteral("The downloaded update is damaged."));
            return;
        }
    }
    emitDownloadFinishedQueued(this, m_currentSavePath);
}

void UpdaterService::failDownload(const QString &message) {
    cancelDownload();
    QFile::remove(m_currentSavePath);
    emit errorOccurred(message);
}

void UpdaterService::restartDownloadFromScratch() {
    if (m_restartAttempted) return;
    m_restartAttempted = true;
    startDownload(false, true);
}

void UpdaterService::cancelDownload() {
    abortReply(m_downloadReply, this);
    if (m_downloadFile.isOpen()) {
        m_downloadFile.flush();
        m_downloadFile.close();
    }
}
