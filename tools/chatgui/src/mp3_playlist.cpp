#include "mp3_playlist.h"
#include "chat/chat_core.h"
#include "debug_config.h"
#include "miniaudio.h"
#include <QCryptographicHash>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QSet>
#include <QUuid>
#include <algorithm>

Mp3Tracks moveMp3Tracks(const Mp3Tracks& tracks, const QStringList& ids, int before) {
    Mp3Tracks moved, remaining;
    const QSet<QString> selected(ids.cbegin(), ids.cend());
    int at = 0;
    for (int i = 0; i < tracks.size(); ++i) {
        const auto& track = tracks[i];
        if (selected.contains(track.id)) moved.append(track);
        else { remaining.append(track); if (i < before) ++at; }
    }
    const auto end = remaining.size();
    remaining += moved;
    std::rotate(remaining.begin() + at, remaining.begin() + end, remaining.end());
    return remaining;
}

Mp3PlaylistStore::Mp3PlaylistStore(const QString& base, const QString& group) {
    if (base.isEmpty() || group.size() != 64 || !chat_channel_valid(group.toLatin1().constData())) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 playlist: invalid directory or group=%s", qPrintable(group));
        return;
    }
    m_directory = QDir(base).absoluteFilePath(QStringLiteral("mp3_player/") + group);
}

static bool canonicalTrackId(const QString& id) {
    const QUuid uuid(id);
    return !uuid.isNull() && id == uuid.toString(QUuid::WithoutBraces);
}

QString Mp3PlaylistStore::path(const Mp3Track& track) const {
    if (m_directory.isEmpty() || !canonicalTrackId(track.id)) return {};
    return QDir(m_directory).filePath(track.id + QStringLiteral(".mp3"));
}

static bool storeError(QString& error, const char* operation, const QString& path, const QString& reason) {
    DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 playlist: %s path=%s reason=%s", operation, qPrintable(path), qPrintable(reason));
    error = reason;
    return false;
}

std::optional<Mp3Tracks> Mp3PlaylistStore::load(QString& error) const {
    error.clear();
    if (m_directory.isEmpty()) { storeError(error, "load", {}, QStringLiteral("invalid directory")); return {}; }
    if (QFileInfo info(m_directory); info.exists() && !info.isDir()) {
        storeError(error, "load", m_directory, QStringLiteral("not a directory"));
        return {};
    }
    QFile file(QDir(m_directory).filePath(QStringLiteral("playlist.json")));
    if (!file.exists()) return Mp3Tracks{};
    if (!file.open(QIODevice::ReadOnly)) { storeError(error, "open manifest", file.fileName(), file.errorString()); return {}; }
    QJsonParseError parse;
    const auto doc = QJsonDocument::fromJson(file.readAll(), &parse);
    if (file.error() != QFileDevice::NoError || !doc.isArray()) {
        storeError(error, "read manifest", file.fileName(), file.error() != QFileDevice::NoError ? file.errorString() :
            (parse.error == QJsonParseError::NoError ? QStringLiteral("expected a playlist array") : parse.errorString()));
        return {};
    }

    Mp3Tracks tracks;
    QSet<QString> seen;
    for (const auto item : doc.array()) {
        const auto row = item.toObject();
        bool ok = false;
        const auto frames = row.value(QStringLiteral("frames")).toString().toLongLong(&ok);
        const auto storedHash = row.value(QStringLiteral("sha256"));
        const auto hex = storedHash.toString().toLatin1();
        const auto sha256 = QByteArray::fromHex(hex);
        Mp3Track track{row.value(QStringLiteral("id")).toString(), row.value(QStringLiteral("title")).toString(),
                       frames, row.value(QStringLiteral("rate")).toInt(), sha256};
        if (!canonicalTrackId(track.id) || seen.contains(track.id) || track.title.isEmpty() ||
            !ok || track.frames <= 0 || track.frames > INT64_MAX / 1000 || track.rate <= 0 ||
            (!storedHash.isUndefined() && (sha256.size() != 32 || sha256.toHex() != hex))) {
            storeError(error, "read manifest", file.fileName(), QStringLiteral("invalid track at row %1").arg(tracks.size() + 1));
            return {};
        }
        seen.insert(track.id);
        tracks.append(std::move(track));
    }
    return tracks;
}

bool Mp3PlaylistStore::save(const Mp3Tracks& tracks, QString& error) const {
    error.clear();
    if (m_directory.isEmpty() || !QDir().mkpath(m_directory))
        return storeError(error, "create cache directory", m_directory, QStringLiteral("cannot create directory"));
    QJsonArray rows;
    for (const auto& track : tracks) {
        QJsonObject row{{"id", track.id}, {"title", track.title}, {"frames", QString::number(track.frames)}, {"rate", track.rate}};
        if (!track.sha256.isEmpty()) row.insert(QStringLiteral("sha256"), QString::fromLatin1(track.sha256.toHex()));
        rows.append(row);
    }
    const auto json = QJsonDocument(rows).toJson(QJsonDocument::Compact);
    QSaveFile file(QDir(m_directory).filePath(QStringLiteral("playlist.json")));
    if (!file.open(QIODevice::WriteOnly) || file.write(json) != json.size() || !file.commit())
        return storeError(error, "save manifest", file.fileName(), file.errorString());
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 playlist: saved group=%s tracks=%lld",
                qPrintable(QFileInfo(m_directory).fileName()), (long long)tracks.size());
    return true;
}

Mp3PlayerState Mp3PlaylistStore::loadState(QString& error) const {
    error.clear();
    if (m_directory.isEmpty()) { storeError(error, "load state", {}, QStringLiteral("invalid directory")); return {}; }
    QFile file(QDir(m_directory).filePath(QStringLiteral("resume.json")));
    if (!file.exists()) return {};
    if (!file.open(QIODevice::ReadOnly)) { storeError(error, "open state", file.fileName(), file.errorString()); return {}; }
    QJsonParseError parse;
    const auto doc = QJsonDocument::fromJson(file.readAll(), &parse);
    if (file.error() != QFileDevice::NoError || !doc.isObject()) {
        storeError(error, "read state", file.fileName(), file.error() != QFileDevice::NoError ? file.errorString() :
            (parse.error == QJsonParseError::NoError ? QStringLiteral("expected a player state object") : parse.errorString()));
        return {};
    }
    const auto obj = doc.object();
    Mp3PlayerState state;
    const auto mode = obj.value("mode");
    if (!mode.isUndefined()) {
        const int value = mode.toInt(-1);
        if (isMp3PlaybackMode(value)) state.mode = Mp3PlaybackMode(value);
        else storeError(error, "read state", file.fileName(), QStringLiteral("invalid playback mode"));
    }
    if (!obj.contains("id") && !obj.contains("frame")) return state;
    bool ok = false;
    auto& resume = state.resume;
    resume = {obj.value("id").toString(), obj.value("frame").toString().toLongLong(&ok)};
    if (!ok || resume.frame < 0 || !canonicalTrackId(resume.trackId)) {
        storeError(error, "read state", file.fileName(), QStringLiteral("invalid track or frame"));
        resume = {};
    }
    return state;
}

bool Mp3PlaylistStore::saveState(const Mp3PlayerState& state, QString& error) const {
    error.clear();
    if (m_directory.isEmpty()) return storeError(error, "save state", {}, QStringLiteral("invalid directory"));
    const auto path = QDir(m_directory).filePath(QStringLiteral("resume.json"));
    const auto& resume = state.resume;
    if (resume.trackId.isEmpty() && state.mode == Mp3PlaybackMode::Single) {
        QFile file(path);
        if (file.exists() && !file.remove()) return storeError(error, "remove state", path, file.errorString());
        return true;
    }
    if (!isMp3PlaybackMode(int(state.mode))) return storeError(error, "save state", path, QStringLiteral("invalid playback mode"));
    QJsonObject fields{{"mode", int(state.mode)}};
    if (!resume.trackId.isEmpty()) {
        if (!canonicalTrackId(resume.trackId) || resume.frame < 0)
            return storeError(error, "save state", path, QStringLiteral("invalid track or frame"));
        fields.insert("id", resume.trackId);
        fields.insert("frame", QString::number(resume.frame));
    }
    if (!QDir().mkpath(m_directory)) return storeError(error, "create cache directory", m_directory, QStringLiteral("cannot create directory"));
    const auto json = QJsonDocument(fields).toJson(QJsonDocument::Compact);
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly) || file.write(json) != json.size() || !file.commit())
        return storeError(error, "save state", path, file.errorString());
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 player: saved state group=%s mode=%d track=%s frame=%lld",
                qPrintable(QFileInfo(m_directory).fileName()), int(state.mode), qPrintable(resume.trackId), (long long)resume.frame);
    return true;
}

bool Mp3PlaylistStore::removeCopy(const Mp3Track& track, QString& error) const {
    const auto name = path(track);
    if (name.isEmpty()) return storeError(error, "remove copy", m_directory, QStringLiteral("invalid track ID"));
    QFile file(name);
    if (QFileInfo(name).isSymLink() || file.exists()) {
        if (!file.remove()) return storeError(error, "remove copy", name, file.errorString());
    }
    return true;
}

Mp3PlaylistStore::ImportBatch::~ImportBatch() {
    if (saved) return;
    for (const auto& track : tracks) {
        QFile file(QDir(directory).filePath(track.id + QStringLiteral(".mp3")));
        if (!file.remove() && file.exists())
            DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 import: rollback failed path=%s reason=%s", qPrintable(file.fileName()), qPrintable(file.errorString()));
    }
}

// Одна проходка по файлу: SHA-256 читаемых байтов и, при наличии output, копирование этих же блоков.
static bool readTrack(QFile& input, QSaveFile* output, const std::atomic_bool& cancel, QByteArray& digest, QString& reason) {
    QCryptographicHash hash(QCryptographicHash::Sha256);
    QByteArray buffer(128 * 1024, Qt::Uninitialized);
    while (!cancel.load()) {
        const auto size = input.read(buffer.data(), buffer.size());
        if (size < 0) { reason = input.errorString(); return false; }
        if (size == 0) { digest = hash.result(); return true; }
        hash.addData(QByteArray::fromRawData(buffer.constData(), int(size)));
        if (output && output->write(buffer.constData(), size) != size) { reason = output->errorString(); return false; }
    }
    return false;
}

enum class TrackCopy { Copied, Duplicate, Failed };

// До commit существует только временный файл QSaveFile, в том числе при совпадении хеша.
static TrackCopy copyTrack(const QString& source, const QString& destination, const QSet<QByteArray>& known,
                           const std::atomic_bool& cancel, QByteArray& digest, QString& reason) {
    QFile input(source);
    if (!input.open(QIODevice::ReadOnly)) { reason = input.errorString(); return TrackCopy::Failed; }
    QSaveFile output(destination);
    if (!output.open(QIODevice::WriteOnly)) { reason = output.errorString(); return TrackCopy::Failed; }
    if (!readTrack(input, &output, cancel, digest, reason) || cancel.load()) return TrackCopy::Failed;
    if (known.contains(digest)) return TrackCopy::Duplicate;
    if (!output.commit()) { reason = output.errorString(); return TrackCopy::Failed; }
    return TrackCopy::Copied;
}

static bool isMp3(const QFileInfo& info) { return info.suffix().compare(QStringLiteral("mp3"), Qt::CaseInsensitive) == 0; }

static bool insideCache(const QDir& cache, const QString& path) {
    const auto relative = cache.relativeFilePath(path);
    return !QDir::isAbsolutePath(relative) && relative != QStringLiteral("..") && !relative.startsWith(QStringLiteral("../"));
}

static QStringList scanMp3Folder(const QString& root, const QDir& cache, const std::atomic_bool& cancel, QStringList& errors) {
    QStringList files, folders{QFileInfo(root).canonicalFilePath()};
    while (!folders.isEmpty() && !cancel.load()) {
        const auto folder = folders.takeLast();
        if (!folder.isEmpty() && insideCache(cache, folder)) continue;
        const QFileInfo info(folder);
        if (folder.isEmpty() || !info.isDir() || !info.isReadable()) {
            const auto failed = folder.isEmpty() ? root : folder;
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 import: cannot scan directory path=%s", qPrintable(failed));
            errors.append(QStringLiteral("%1 — cannot scan directory").arg(failed));
            continue;
        }
        QDirIterator entries(folder, QDir::Dirs | QDir::Files | QDir::NoDotAndDotDot | QDir::NoSymLinks | QDir::Hidden);
        while (!cancel.load() && entries.hasNext()) {
            const auto path = entries.next();
            const auto entry = entries.fileInfo();
            if (entry.isDir()) folders.append(path);
            else if (isMp3(entry)) files.append(path);
        }
    }
    std::sort(files.begin(), files.end());
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 import: scanned directory path=%s files=%lld cancelled=%d",
                qPrintable(root), (long long)files.size(), cancel.load());
    return files;
}

// Декодер задан явно, иначе файл другого формата с расширением mp3 тоже мог бы открыться.
static ma_result probeMp3(const QString& path, Mp3Track& track) {
    ma_decoder decoder{};
    auto config = ma_decoder_config_init_default();
    config.encodingFormat = ma_encoding_format_mp3;
    const auto filename = path.toStdWString();
    auto result = ma_decoder_init_file_w(filename.c_str(), &config, &decoder);
    if (result != MA_SUCCESS) return result;
    ma_uint64 frames = 0;
    ma_uint32 rate = 0;
    result = ma_decoder_get_length_in_pcm_frames(&decoder, &frames);
    if (result == MA_SUCCESS) result = ma_decoder_get_data_format(&decoder, nullptr, nullptr, &rate, nullptr, 0);
    ma_decoder_uninit(&decoder);
    if (result != MA_SUCCESS) return result;
    if (!frames || frames > INT64_MAX / 1000 || !rate || rate > INT_MAX) return MA_INVALID_FILE;
    track.frames = qint64(frames);
    track.rate = int(rate);
    return MA_SUCCESS;
}

std::shared_ptr<Mp3PlaylistStore::ImportBatch> Mp3PlaylistStore::import(const QStringList& paths, const std::atomic_bool& cancel) const {
    auto batch = std::make_shared<ImportBatch>(m_directory);
    const auto existing = load(batch->loadError);
    if (!existing || cancel.load()) return batch;
    if (m_directory.isEmpty() || !QDir().mkpath(m_directory)) {
        QString error;
        storeError(error, "create import directory", m_directory, QStringLiteral("cannot create directory"));
        batch->errors.append(error);
        return batch;
    }
    QSet<QByteArray> known;
    for (const auto& track : *existing) {
        if (cancel.load()) return batch;
        auto digest = track.sha256;
        if (digest.isEmpty()) {
            QFile file(path(track));
            QString reason;
            if (!file.open(QIODevice::ReadOnly)) reason = file.errorString();
            else readTrack(file, nullptr, cancel, digest, reason);
            if (digest.isEmpty()) {
                if (!cancel.load()) DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 import: cannot hash old copy path=%s reason=%s",
                                               qPrintable(file.fileName()), qPrintable(reason));
                continue;
            }
            batch->upgradedHashes.insert(track.id, digest);
        }
        known.insert(digest);
    }

    const auto cacheParent = QFileInfo(m_directory).dir();
    const auto canonicalCache = cacheParent.canonicalPath();
    const QDir cache(canonicalCache.isEmpty() ? cacheParent.absolutePath() : canonicalCache);
    QStringList files;
    for (const auto& entry : paths) {
        if (cancel.load()) return batch;
        if (QFileInfo(entry).isDir()) files += scanMp3Folder(entry, cache, cancel, batch->errors);
        else files.append(entry);
    }
    for (const auto& source : files) {
        if (cancel.load()) break;
        const QFileInfo info(source);
        Mp3Track track{QUuid::createUuid().toString(QUuid::WithoutBraces), info.fileName(), 0, 0, {}};
        const auto destination = path(track);
        QString reason;
        if (!info.isFile() || !isMp3(info)) reason = QStringLiteral("not an MP3 file");
        else {
            const auto copy = copyTrack(source, destination, known, cancel, track.sha256, reason);
            if (copy == TrackCopy::Duplicate) {
                ++batch->duplicates;
                DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 import: skipped identical audio path=%s sha256=%s",
                            qPrintable(source), track.sha256.toHex().constData());
                continue;
            }
            if (copy == TrackCopy::Copied) {
                const auto result = probeMp3(destination, track);
                if (result == MA_SUCCESS) {
                    known.insert(track.sha256);
                    batch->tracks.append(std::move(track));
                    continue;
                }
                reason = QStringLiteral("invalid MP3 (%1)").arg(QString::fromLatin1(ma_result_description(result)));
                QString cleanupError;
                if (!removeCopy(track, cleanupError)) reason += QStringLiteral(" / ") + cleanupError;
            }
        }
        if (cancel.load()) break;
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 import: group=%s file=%s reason=%s",
                    qPrintable(QFileInfo(m_directory).fileName()), qPrintable(source), qPrintable(reason));
        batch->errors.append(QStringLiteral("%1 — %2").arg(info.fileName(), reason));
    }
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 import: group=%s files=%lld new=%lld duplicates=%d upgraded=%lld",
                qPrintable(QFileInfo(m_directory).fileName()), (long long)files.size(), (long long)batch->tracks.size(),
                batch->duplicates, (long long)batch->upgradedHashes.size());
    return batch;
}
