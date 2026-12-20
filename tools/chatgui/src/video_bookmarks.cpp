#include "video_bookmarks.h"
#include "video_controls.h"
#include "../db/db_manager.h"
#include "../transport/gui_bridge.h"
#include "db_schema.h"
#include "debug_config.h"
extern "C" {
#include "utun_instance.h"
#include "mem.h"
}

#include <QCoreApplication>
#include <QCryptographicHash>
#include <QFile>
#include <QPointer>
#include <QThreadPool>
#include <atomic>
#include <cstring>

namespace {
// Одна команда соответствует одному законченному жесту. До исполнения мост владеет всем блоком.
struct Edit {
    UTUN_INSTANCE* inst;
    char hash[32];
    qint64 from, to;
};

int writeEdit(sqlite3* db, void* data) {
    auto* edit = static_cast<Edit*>(data);
    int rc = db_schema_table_ex(db, "video_bookmarks", nullptr);
    if (rc != SQLITE_OK) return rc;
    const char* sql = edit->from < 0 ? "INSERT OR IGNORE INTO video_bookmarks(content_hash,position_ms) VALUES(?1,?2)"
                    : edit->to < 0 ? "DELETE FROM video_bookmarks WHERE content_hash=?1 AND position_ms=?2"
                    : "UPDATE video_bookmarks SET position_ms=?3 WHERE content_hash=?1 AND position_ms=?2";
    sqlite3_stmt* stmt = nullptr;
    rc = sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr);
    if (rc == SQLITE_OK) rc = sqlite3_bind_blob(stmt, 1, edit->hash, sizeof(edit->hash), SQLITE_STATIC);
    if (rc == SQLITE_OK) rc = sqlite3_bind_int64(stmt, 2, edit->from < 0 ? edit->to : edit->from);
    if (rc == SQLITE_OK && edit->from >= 0 && edit->to >= 0) rc = sqlite3_bind_int64(stmt, 3, edit->to);
    if (rc == SQLITE_OK) rc = sqlite3_step(stmt);
    const int final = sqlite3_finalize(stmt);
    if (rc == SQLITE_DONE) rc = final;
    if (rc != SQLITE_OK) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video bookmark SQL failed rc=%d: %s", rc, sqlite3_errmsg(db));
    return rc;
}

void saveEdit(const QByteArray& hash, qint64 from, qint64 to) {
    auto* edit = static_cast<Edit*>(u_calloc(1, sizeof(Edit)));
    if (!edit) { DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video bookmark: command allocation failed"); return; }
    std::memcpy(edit->hash, hash.constData(), sizeof(edit->hash));
    edit->from = from;
    edit->to = to;
    const auto submit = [](void* data) {
        auto* edit = static_cast<Edit*>(data);
        db_async_submit(edit->inst->db_worker, "video-bookmark", DB_ASYNC_WRITE, writeEdit, edit,
            [](void* data, const db_async_result* result) {
                auto* edit = static_cast<Edit*>(data);
                if (result->status) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video bookmark: commit failed status=%d rc=%d %s",
                                                result->status, result->sqlite_code, result->message);
                else DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video bookmark: committed from=%lldms to=%lldms",
                                 (long long)edit->from, (long long)edit->to);
                u_free(edit);
            });
    };
    if (gui_bridge_post_bound_fn(submit, edit, &edit->inst) < 0) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video bookmark: command rejected, database unavailable");
        u_free(edit);
    }
}

// Открытие нового файла или закрытие плеера не должно потерять уже принятые правки.
struct Session {
    QPointer<VideoControls> controls;
    QPointer<DbManager> db;
    QByteArray hash;
    QVector<QPair<qint64, qint64>> pending;
    bool loading = true;
    std::atomic_bool cancelled{false}; // Прекратить чтение закрытого файла, если пользователь ничего не менял.

    void detach() {
        controls.clear();
        if (pending.isEmpty()) cancelled.store(true, std::memory_order_relaxed);
    }

    void edit(qint64 from, qint64 to) {
        if (!db || !db->isOpen()) { DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video bookmark: profile closed"); return; }
        if (loading) pending.append({from, to});
        if (!hash.isEmpty()) saveEdit(hash, from, to);
        else if (!loading) DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video bookmark: no file hash, change is local to this playback");
    }

    void loaded(QVector<qint64> times) {
        loading = false;
        if (!controls || !db) return;
        for (auto [from, to] : pending) {
            if (from >= 0) times.removeOne(from);
            if (to >= 0 && !times.contains(to)) times.append(to);
        }
        DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video bookmarks: hash=%s count=%d pending=%d",
                    hash.left(6).toHex().constData(), int(times.size()), int(pending.size()));
        controls->setBookmarks(std::move(times));
        pending.clear();
    }
};

void load(const std::shared_ptr<Session>& session, const QByteArray& hash) {
    if (session->cancelled.load(std::memory_order_relaxed)) return;
    auto* db = session->db.data();
    if (!db || !db->isOpen() || hash.size() != 32) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video bookmarks: cannot load, database or file unavailable");
        session->loading = false;
        return;
    }
    session->hash = hash;
    for (auto [from, to] : session->pending) saveEdit(hash, from, to);
    if (!session->controls) return;
    if (!db->hasAsyncReader()) {
        session->loaded(db->videoBookmarks(hash));
        return;
    }
    const bool accepted = db->readAsync(db, [hash](DbReadView& view, QVariant* value) {
        *value = QVariant::fromValue(view.videoBookmarks(hash));
        return view.sqlError();
    }, [session](const db_async_result& result, const QVariant& value) {
        if (result.status) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video bookmarks: load failed rc=%d %s", result.sqlite_code, result.message);
            session->loading = false;
        } else session->loaded(value.value<QVector<qint64>>());
    });
    if (!accepted) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video bookmarks: read request rejected");
        session->loading = false;
    }
}
// Читаем последовательно без копии файла в памяти. Не используем имена вложений и хеши зашифрованных блоков.
void hashVideo(const QString& path, const std::shared_ptr<Session>& session) {
    QFile file(path);
    QCryptographicHash sha(QCryptographicHash::Sha256);
    QByteArray hash, block(1024 * 1024, Qt::Uninitialized);
    if (file.open(QIODevice::ReadOnly)) {
        const auto size = file.size();
        while (!session->cancelled.load(std::memory_order_relaxed)) {
            const auto count = file.read(block.data(), block.size());
            if (count < 0) break;
            if (!count) {
                if (size == file.pos() && size == file.size()) hash = sha.result();
                break;
            }
#if QT_VERSION >= QT_VERSION_CHECK(6, 0, 0)
            sha.addData(QByteArrayView(block.constData(), count));
#else
            sha.addData(block.constData(), int(count));
#endif
        }
    }
    if (session->cancelled.load(std::memory_order_relaxed)) return;
    if (hash.isEmpty()) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO, "Video bookmarks: SHA-256 failed path=%s: %s", qPrintable(path), qPrintable(file.errorString()));
    if (!QMetaObject::invokeMethod(QCoreApplication::instance(), [session, hash] { load(session, hash); }, Qt::QueuedConnection))
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video bookmarks: cannot deliver hash to GUI");
}

class Binding final : public QObject {
    std::shared_ptr<Session> current;
public:
    Binding(VideoControls* controls, DbManager* db) : QObject(controls) {
        connect(db, &DbManager::databaseChanged, this, [this] {
            if (current) { current->db.clear(); current->detach(); }
        });
        connect(controls, &VideoControls::bookmarkEdited, this, [this](qint64 from, qint64 to) {
            if (current) current->edit(from, to);
        });
        connect(controls, &VideoControls::bookmarkFile, db, [this, controls, db](const QString& path) {
            if (current) current->detach();
            current = std::make_shared<Session>();
            current->controls = controls;
            current->db = db;
            QThreadPool::globalInstance()->start([path, session = current] { hashVideo(path, session); }, -1);
        });
    }
    ~Binding() override { if (current) current->detach(); }
};
} // namespace

void bindVideoBookmarks(VideoControls* controls, DbManager* db) {
    if (db) new Binding(controls, db);
    else DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video bookmarks: standalone player without a profile");
}
