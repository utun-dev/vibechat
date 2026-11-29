#include "blockchain_read.h"
#include "db_manager.h"
#include "../src/debug_ui.h"

#include <QCoreApplication>
#include <QHash>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <cstring>
#include <limits>
#include <memory>

extern "C" {
#include "chat/chat_log_priv.h"
#include "chat/chat_poll.h"
#include "group/admin_replay.h"
#include "group/admin_state.h"
}

namespace Blockchain {
namespace {
constexpr int PageSize = 64;
constexpr int GroupProof = -1;
constexpr auto Context = "BlockchainWindow";

QString tr(const char* text) { return QCoreApplication::translate(Context, text); }

const uint8_t* bytes(const QByteArray& value) { return reinterpret_cast<const uint8_t*>(value.constData()); }
QByteArray blob(const uint8_t* value, int size) { return QByteArray(reinterpret_cast<const char*>(value), size); }
QString hex(const uint8_t* value, int size) { return QString::fromLatin1(blob(value, size).toHex()); }

int bindKey(sqlite3_stmt* stmt, int index, const QByteArray& key) {
    return sqlite3_bind_blob(stmt, index, key.constData(), int(key.size()), SQLITE_STATIC);
}

bool validTarget(const Target& target) {
    return target.group.size() == 32 && (target.member.isEmpty() || target.member.size() == 32);
}

int finish(sqlite3_stmt* stmt, int rc) {
    const int final = sqlite3_finalize(stmt);
    return rc == SQLITE_ROW || rc == SQLITE_DONE ? final : rc;
}

QString participantLabel(DbReadView& db, const QByteArray& key, const QByteArray& group) {
    if (key == group) return tr("Group key");
    if (key == QByteArray(32, '\0')) return {};
    const QString id = QString::fromLatin1(key.toHex());
    // Имена из локальных узлов и контактов. У архивной записи имя может отсутствовать.
    const QString name = db.getDisplayName(key);
    return name.isEmpty() || name == id ? id.left(12) : QStringLiteral("%1 · %2").arg(name, id.left(12));
}

int readProof(DbReadView& db, const Target& target, Head& head) {
    uint64_t seq = 0;
    uint8_t hashes[64];
    const QByteArray channel = target.group.toHex();
    if (member_log_fault_info(db.m_db, channel.constData(), bytes(target.member), &seq, hashes, &head.proofKind) < 0)
        return SQLITE_CORRUPT;
    head.invalidFrom = qint64(seq);
    if (seq) head.proofHashes = blob(hashes, sizeof(hashes));
    admin_member_state member{};
    const int rc = admin_state_member(db.m_db, bytes(target.group), bytes(target.member), &member);
    // Доказательство может прийти сначала с административной цепочкой, до личного обмена.
    if (!rc && member.invalid_from && (!seq || member.invalid_from < seq)) {
        head.invalidFrom = qint64(member.invalid_from);
        head.proofKind = GroupProof;
        head.proofHashes.clear();
    }
    return rc;
}

int readHead(DbReadView& db, const Target& target, Head& head) {
    sqlite3_stmt* stmt = db.prepareOrNull("SELECT name,group_type FROM channels WHERE ed25519_pubkey=?");
    if (!stmt) return db.sqlError();
    int rc = bindKey(stmt, 1, target.group);
    if (!rc) rc = sqlite3_step(stmt);
    if (rc == SQLITE_ROW) {
        head.groupName = db.colText(stmt, 0);
        head.chat = db.colText(stmt, 1) == QStringLiteral("chat");
    } else if (rc == SQLITE_DONE) rc = SQLITE_NOTFOUND;
    rc = finish(stmt, rc);
    if (rc) return rc;
    if (target.member.isEmpty()) {
        struct admin_log_head info{};
        rc = admin_log_head(db.m_db, bytes(target.group), &info);
        if (!rc) {
            head.seq = qint64(info.seq);
            head.id = blob(info.signature, sizeof(info.signature));
        }
        return rc;
    }
    if (!head.chat) return SQLITE_MISMATCH;
    const QByteArray channel = target.group.toHex();
    struct member_log_head info{};
    if (member_log_head(db.m_db, channel.constData(), bytes(target.member), &info)) return SQLITE_CORRUPT;
    head.seq = qint64(info.seq);
    head.id = blob(info.hash, sizeof(info.hash));
    head.memberName = participantLabel(db, target.member, target.group);
    return readProof(db, target, head);
}

/* Закреплённый префикс остаётся пригодным при дописывании. Смена позиции обесценивает страницы. */
int checkHead(DbReadView& db, const Target& target, const Head& head, bool& changed) {
    const bool group = target.member.isEmpty();
    if (head.seq) {
        sqlite3_stmt* stmt = db.prepareOrNull(group
            ? "SELECT signature FROM group_admin_chain WHERE group_id=?1 AND seq=?2"
            : "SELECT block_hash FROM member_log WHERE group_id=?1 AND seq=?2 AND member_id=?3");
        if (!stmt) return db.sqlError();
        int rc = bindKey(stmt, 1, target.group);
        if (!rc) rc = sqlite3_bind_int64(stmt, 2, head.seq);
        if (!rc && !group) rc = bindKey(stmt, 3, target.member);
        if (!rc) rc = sqlite3_step(stmt);
        changed = rc == SQLITE_DONE || (rc == SQLITE_ROW && db.colBlob(stmt, 0) != head.id);
        rc = finish(stmt, rc);
        if (rc || changed) return rc;
    }
    if (group) return SQLITE_OK;
    Head proof;
    const int rc = readProof(db, target, proof);
    changed = proof.invalidFrom != head.invalidFrom || proof.proofHashes != head.proofHashes || proof.proofKind != head.proofKind;
    return rc;
}

QString adminAction(int action) {
    switch (action) {
        case ADMIN_LOG_GENESIS: return tr("Group created");
        case ADMIN_LOG_BEGIN: return tr("Transaction started");
        case ADMIN_LOG_END: return tr("Transaction ended");
        case ADMIN_LOG_JOIN: return tr("Member joined");
        case ADMIN_LOG_LEAVE: return tr("Member left");
        case ADMIN_LOG_EXCLUDE: return tr("Member removed");
        case ADMIN_LOG_PROOF: return tr("Violation recorded");
        case ADMIN_LOG_MEMBER_FLAGS: return tr("Member properties changed");
        case ADMIN_LOG_ADMIN_RIGHTS: return tr("Admin rights changed");
        case ADMIN_LOG_POLICY: return tr("Group policy changed");
        case ADMIN_LOG_GROUP_INFO: return tr("Group details changed");
        case ADMIN_LOG_GROUP_AVATAR: return tr("Group avatar changed");
        case ADMIN_LOG_MESSAGE_EDIT: return tr("Message edited by admin");
        case ADMIN_LOG_MESSAGE_DELETE: return tr("Message removed by admin");
        case ADMIN_LOG_CUTOFF: return tr("Member rights boundary set");
        case ADMIN_LOG_TRANSFER: return tr("Action carried over");
    }
    return tr("Unknown action");
}

QJsonObject jsonObject(const uint8_t* data, size_t size) {
    return QJsonDocument::fromJson(blob(data, int(size))).object();
}

QString shortText(const QString& text) { return text.left(160).simplified(); }

void line(QStringList& lines, const QString& name, const QString& value) {
    lines.append(QStringLiteral("%1\n%2").arg(name, value));
}

/* Группа хранит точный wire; использовать тот же декодер, что и при сверке. */
int groupRow(DbReadView& db, const Target& target, sqlite3_stmt* stmt, QHash<QByteArray, QString>& names, Row& row, Detail* detail) {
    const admin_log_frame frame{static_cast<const uint8_t*>(sqlite3_column_blob(stmt, 1)), size_t(sqlite3_column_bytes(stmt, 1))};
    struct admin_log_record record{};
    int rc = admin_log_decode(&frame, bytes(target.group), &record);
    if (rc) return rc;
    if (record.seq != uint64_t(row.seq) || record.timestamp > uint64_t(std::numeric_limits<qint64>::max()) ||
        db.colBlob(stmt, 2) != blob(record.signature, 64)) return SQLITE_CORRUPT;
    row.timeUs = qint64(record.timestamp);
    row.action = adminAction(record.action);
    const auto getName = [&](const QByteArray& key) {
        const auto found = names.constFind(key);
        return found == names.cend() ? names.insert(key, participantLabel(db, key, target.group)).value() : found.value();
    };
    const QByteArray subject = blob(record.subject, 32), signer = blob(record.signer, 32);
    row.summary = getName(signer);
    const QString to = getName(subject);
    if (!to.isEmpty() && subject != signer) row.summary += QStringLiteral(" → ") + to;
    if (record.tx_start) row.summary += QStringLiteral(" · ") + tr("Transaction #%1").arg(record.tx_start);
    if (!detail) return SQLITE_OK;

    QStringList lines{QStringLiteral("#%1 · %2").arg(row.seq).arg(row.action)};
    line(lines, tr("Signed time (µs)"), QString::number(row.timeUs));
    line(lines, tr("Signer"), hex(record.signer, 32));
    line(lines, tr("Subject"), hex(record.subject, 32));
    line(lines, tr("Previous record and signature"), QStringLiteral("#%1\n%2").arg(record.prev_seq).arg(hex(record.prev_signature, 64)));
    if (record.tx_start) {
        // Первая завершённая позиция после выбранной записи — END этой транзакции.
        sqlite3_stmt* end = db.prepareOrNull("SELECT seq FROM group_admin_chain WHERE group_id=?1 AND seq>=?2 AND boundary=1 ORDER BY seq LIMIT 1");
        if (!end) return db.sqlError();
        rc = bindKey(end, 1, target.group);
        if (!rc) rc = sqlite3_bind_int64(end, 2, row.seq);
        if (!rc) rc = sqlite3_step(end);
        if (rc == SQLITE_ROW) line(lines, tr("Transaction boundaries"),
            QStringLiteral("#%1 – #%2").arg(record.tx_start).arg(sqlite3_column_int64(end, 0)));
        rc = finish(end, rc == SQLITE_DONE ? SQLITE_CORRUPT : rc);
        if (rc) return rc;
    }
    if (record.cut_seq || record.action == ADMIN_LOG_LEAVE || record.action == ADMIN_LOG_EXCLUDE ||
        record.action == ADMIN_LOG_CUTOFF || record.action == ADMIN_LOG_TRANSFER)
        line(lines, tr("Member chain boundary"), QStringLiteral("#%1\n%2").arg(record.cut_seq).arg(hex(record.cut_hash, 32)));
    if (record.action == ADMIN_LOG_PROOF) {
        uint64_t invalid = 0;
        rc = admin_state_proof_cut(db.m_db, &record, &invalid);
        if (rc) return rc;
        const int kind = jsonObject(record.body, record.body_size).value(QStringLiteral("kind")).toInt();
        line(lines, tr("Proof"), tr("%1 · first invalid record #%2").arg(proofName(kind)).arg(invalid));
    }
    line(lines, tr("Signature"), hex(record.signature, 64));
    if (record.action == ADMIN_LOG_TRANSFER || record.action == ADMIN_LOG_BEGIN || record.action == ADMIN_LOG_END) {
        admin_log_frame originalFrame{};
        admin_log_record original{};
        rc = admin_transfer_decode(db.m_db, &record, &originalFrame, &original);
        const auto freeWire = [](const uint8_t* data) { u_free(const_cast<uint8_t*>(data)); };
        const std::unique_ptr<const uint8_t, decltype(freeWire)> wire(originalFrame.data, freeWire);
        if (rc) return rc;
        if (wire) {
            line(lines, tr("Original record"), QStringLiteral("#%1 · %2\n%3\n%4").arg(original.seq)
                .arg(adminAction(original.action), hex(original.signer, 32), hex(original.signature, 64)));
            line(lines, tr("Original predecessor"), QStringLiteral("#%1\n%2").arg(original.prev_seq).arg(hex(original.prev_signature, 64)));
            line(lines, tr("Original signed JSON"), QString::fromUtf8(reinterpret_cast<const char*>(original.body), int(original.body_size)));
        }
    }
    line(lines, tr("Signed JSON"), QString::fromUtf8(reinterpret_cast<const char*>(record.body), int(record.body_size)));
    detail->text = lines.join(QStringLiteral("\n\n"));
    if (subject != target.group && subject != QByteArray(32, '\0') && record.action != ADMIN_LOG_BEGIN && record.action != ADMIN_LOG_END)
        detail->member = subject;
    return SQLITE_OK;
}

struct MemberAction {
    QString name, description, json;
};

int memberAction(const member_log_record& record, MemberAction& action) {
    const int type = record.body[0];
    if (type == MEMBER_LOG_INVITATION) {
        if (record.body_size <= MEMBER_LOG_INVITATION_PREFIX) return SQLITE_CORRUPT;
        action.name = tr("Invitation recorded");
        action.description = tr("Inviter: %1").arg(hex(record.body + 1, 32));
        action.json = QString::fromUtf8(reinterpret_cast<const char*>(record.body + MEMBER_LOG_INVITATION_PREFIX),
                                       int(record.body_size - MEMBER_LOG_INVITATION_PREFIX));
        return SQLITE_OK;
    }
    if (type == CL_FEEDBACK) {
        chat_feedback_record feedback{};
        if (cl_decode_feedback(&record, &feedback)) return SQLITE_CORRUPT;
        if (feedback.kind == CHAT_FEEDBACK_REACTION) {
            uint8_t ids[CHAT_REACTION_SELECTED_MAX];
            size_t count = 0;
            if (chat_reactions_decode(feedback.data, feedback.data_len, ids, &count)) return SQLITE_CORRUPT;
            action.name = count ? tr("Reaction set") : tr("Reaction removed");
            if (count) action.description = QString::fromUtf8(chat_reaction_emoji(ids[0]));
        } else {
            chat_poll_answer answer{};
            if (chat_answer_decode(feedback.data, feedback.data_len, &answer)) return SQLITE_CORRUPT;
            action.name = answer.count || answer.custom[0] ? tr("Vote cast") : tr("Vote withdrawn");
            QStringList choices;
            for (unsigned i = 0; i < answer.count; ++i) choices.append(QStringLiteral("#%1").arg(answer.choices[i] + 1));
            if (answer.custom[0]) choices.append(QString::fromUtf8(answer.custom));
            action.description = choices.join(QStringLiteral(", "));
        }
        return SQLITE_OK;
    }

    db_sync_record msg{};
    if (cl_decode_message(&record, &msg)) return SQLITE_CORRUPT;
    const QByteArray raw(msg.data, int(msg.size));
    const auto json = QJsonDocument::fromJson(raw).object();
    if (json.isEmpty()) return SQLITE_CORRUPT;
    const QString kind = json.value(QStringLiteral("ct")).toString(), text = json.value(QStringLiteral("d")).toString();
    action.json = QString::fromUtf8(raw);
    if (type == CL_DELETE) {
        action.name = tr("Message deleted");
    } else if (kind == QStringLiteral("poll")) {
        if (!text.startsWith(QStringLiteral("b64:"))) return SQLITE_CORRUPT;
        const QByteArray data = QByteArray::fromBase64(text.mid(4).toLatin1());
        chat_poll poll{};
        if (chat_poll_decode(bytes(data), size_t(data.size()), &poll)) return SQLITE_CORRUPT;
        action.name = tr("Poll created");
        QStringList options{QString::fromUtf8(poll.question)};
        for (unsigned i = 0; i < poll.option_count; ++i) options.append(QStringLiteral("#%1  %2").arg(i + 1).arg(QString::fromUtf8(poll.options[i])));
        action.description = options.join(QLatin1Char('\n'));
    } else if (kind == QStringLiteral("text") || kind == QStringLiteral("text/plain")) {
        action.name = type == CL_EDIT ? tr("Message edited") : tr("Message sent");
        action.description = text;
    } else {
        action.name = type == CL_EDIT ? tr("Message edited") : tr("Attachment sent");
        const QString file = json.value(QStringLiteral("fn")).toString();
        action.description = file.isEmpty() ? kind : file;
    }
    return SQLITE_OK;
}

int memberRow(DbReadView& db, const Target& target, const Head& head, sqlite3_stmt* stmt, Row& row, Detail* detail) {
    const QByteArray hash = db.colBlob(stmt, 2), previous = db.colBlob(stmt, 3), scope = db.colBlob(stmt, 4);
    const QByteArray grant = db.colBlob(stmt, 5), signature = db.colBlob(stmt, 6);
    const QByteArray body = db.colBlob(stmt, 7);
    row.timeUs = sqlite3_column_int64(stmt, 1);
    if (row.timeUs <= 0 || body.isEmpty() || body.size() > MEMBER_LOG_BODY_MAX || signature.size() != 64 ||
        hash.size() != 32 || previous.size() != 32 || scope.size() != 32 || grant.size() != 32) return SQLITE_CORRUPT;

    member_log_record record{};
    record.seq = uint64_t(row.seq);
    record.time_us = uint64_t(row.timeUs);
    record.body = bytes(body);
    record.body_size = size_t(body.size());
    memcpy(record.member, target.member.constData(), 32);
    memcpy(record.scope, scope.constData(), 32);
    memcpy(record.grant, grant.constData(), 32);
    memcpy(record.signature, signature.constData(), 64);
    MemberAction action;
    const int rc = memberAction(record, action);
    if (rc) return rc;
    row.action = action.name;
    row.summary = shortText(action.description);
    if (row.summary.isEmpty() && body[0] != MEMBER_LOG_INVITATION) row.summary = QString::fromLatin1(scope.toHex().left(12));
    row.invalid = head.invalidFrom && row.seq >= head.invalidFrom;
    if (!detail) return SQLITE_OK;

    uint8_t wire[MEMBER_LOG_WIRE_MAX];
    size_t size = sizeof(wire);
    const QByteArray channel = target.group.toHex();
    const auto found = member_log_get(db.m_db, channel.constData(), bytes(target.member), uint64_t(row.seq), wire, &size);
    member_log_record verified{};
    if (found != 1 || member_log_decode(wire, size, bytes(target.member), &verified))
        return found < 0 ? -found : SQLITE_CORRUPT;

    QStringList lines{QStringLiteral("#%1 · %2").arg(row.seq).arg(row.action)};
    if (row.invalid) lines.append(tr("Outside valid prefix"));
    if (!action.description.isEmpty()) lines.append(action.description);
    line(lines, tr("Signed time (µs)"), QString::number(row.timeUs));
    line(lines, tr("Block hash"), QString::fromLatin1(hash.toHex()));
    line(lines, tr("Previous block hash"), QString::fromLatin1(previous.toHex()));
    line(lines, tr("Object ID"), QString::fromLatin1(scope.toHex()));
    line(lines, tr("Permission grant"), QString::fromLatin1(grant.toHex()));
    line(lines, tr("Signature"), QString::fromLatin1(signature.toHex()));
    if (!action.json.isEmpty()) line(lines, tr("Signed JSON"), action.json);
    else line(lines, tr("Signed payload (hex)"), QString::fromLatin1(body.toHex()));
    detail->text = lines.join(QStringLiteral("\n\n"));
    return SQLITE_OK;
}

int readRows(DbReadView& db, const Target& target, const Head& head, qint64 from, Page* page, Detail* detail) {
    const bool group = target.member.isEmpty();
    const char* sql = group
        ? "SELECT c.seq,r.wire,c.signature FROM group_admin_chain c JOIN group_admin_records r USING(group_id,signature)"
          " WHERE c.group_id=?1 AND c.seq<=?2 ORDER BY c.seq DESC LIMIT ?3"
        : "SELECT seq,time_us,block_hash,prev_hash,scope_id,grant_id,signature,body FROM member_log"
          " WHERE group_id=?1 AND seq<=?2 AND member_id=?4 ORDER BY seq DESC LIMIT ?3";
    sqlite3_stmt* stmt = db.prepareOrNull(sql);
    if (!stmt) return db.sqlError();
    int rc = bindKey(stmt, 1, target.group);
    if (!rc) rc = sqlite3_bind_int64(stmt, 2, from);
    if (!rc) rc = sqlite3_bind_int(stmt, 3, page ? PageSize + 1 : 1);
    if (!rc && !group) rc = bindKey(stmt, 4, target.member);

    QHash<QByteArray, QString> names;
    qint64 expected = from;
    while (!rc && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
        Row row;
        row.seq = sqlite3_column_int64(stmt, 0);
        if (row.seq != expected--) { rc = SQLITE_CORRUPT; break; }
        if (page && page->rows.size() == PageSize) { page->more = true; break; }
        rc = group ? groupRow(db, target, stmt, names, row, detail) : memberRow(db, target, head, stmt, row, detail);
        if (rc) {
            GUI_ERROR("blockchain row decode failed group=%s member=%s seq=%lld rc=%d",
                target.group.toHex().constData(), target.member.toHex().constData(), static_cast<long long>(row.seq), rc);
            break;
        }
        if (detail) { rc = SQLITE_ROW; break; }
        page->rows.append(std::move(row));
    }
    if (rc == SQLITE_DONE && expected > 0) rc = SQLITE_CORRUPT;
    return finish(stmt, rc);
}

int logRead(const Target& target, const char* stage, qint64 seq, int rc) {
    if (rc) GUI_ERROR("blockchain %s failed group=%s member=%s seq=%lld rc=%d: %s", stage,
        target.group.toHex().constData(), target.member.toHex().constData(), static_cast<long long>(seq), rc, sqlite3_errstr(rc));
    return rc;
}
}

QString proofName(int kind) {
    if (kind == ADMIN_LOG_PROOF_FORK) return tr("Fork");
    if (kind == ADMIN_LOG_PROOF_TIME) return tr("Timestamp violation");
    if (kind == GroupProof) return tr("Proof in group blockchain");
    return tr("Unknown proof");
}

int readPage(DbReadView& db, const Target& target, const Head* head, qint64 from, Page& page) {
    page = {};
    if (!validTarget(target)) return logRead(target, "page target", from, SQLITE_MISUSE);
    int rc = head ? checkHead(db, target, *head, page.changed) : readHead(db, target, page.head);
    if (!rc && head) page.head = *head;
    if (!rc && !page.changed && page.head.seq) {
        if (!from) from = page.head.seq;
        rc = from < 1 || from > page.head.seq ? SQLITE_RANGE : readRows(db, target, page.head, from, &page, nullptr);
    }
    return logRead(target, "page", from, rc);
}

int readDetail(DbReadView& db, const Target& target, const Head& head, qint64 seq, Detail& detail) {
    detail = {};
    if (!validTarget(target)) return logRead(target, "detail target", seq, SQLITE_MISUSE);
    int rc = seq < 1 || seq > head.seq ? SQLITE_RANGE : checkHead(db, target, head, detail.changed);
    if (!rc && !detail.changed) {
        rc = readRows(db, target, head, seq, nullptr, &detail);
        if (!head.chat) detail.member.clear();
    }
    return logRead(target, "detail", seq, rc);
}
}
