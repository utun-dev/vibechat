#include <QCoreApplication>
#include "memberlistmodel.h"
#include <QPixmapCache>
#include "chat_style.h"
#include "debug_ui.h"
#include "flagpainter.h"
#include "avatars/avatarmanager.h"
#include "../transport/gui_bridge.h"
#include <QPainter>
#include <QPainterPath>
#include <QLinearGradient>
#include <QFont>
#include <QHash>
#include <QColor>
#include <QIcon>
#include <algorithm>
#include <utility>
#include <cstring>

extern "C" {
#include "../../../src/chat/chat_core.h"
#include "../../../src/chat/chat_member.h"
#include "../../../src/routing_layer/topo_node.h"
#include "../../../lib/mem.h"
}

static void renderAvatar(MemberListItem& item, const QString& channel, int size = MemberListModel::kAvatarSize);

static bool applyPhoto(MemberListItem& item, const QString& channel, int size) {
    auto* manager = AvatarManager::instance(); if (!manager) return false;
    const QImage image = manager->image(channel, QByteArray(reinterpret_cast<const char*>(item.snapshot.ed25519), 32));
    if (image.isNull()) return false;
    QPixmap pixmap(size, size); pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap); painter.setRenderHint(QPainter::Antialiasing);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    QPainterPath clip; clip.addEllipse(QRectF(0, 0, size, size)); painter.setClipPath(clip);
    painter.drawImage(QRect(0, 0, size, size), image); painter.setClipping(false);
    if (item.snapshot.flags & CHAT_MEMBER_FLAG_SUPERNODE) FlagPainter::drawServer(&painter, 0, 0, size / 3);
    if (item.snapshot.storage) FlagPainter::drawStorage(&painter, size * 2 / 3, 0, size / 3);
    if (size == MemberListModel::kAvatarSize)
        ChatStyle::drawPresence(painter, pixmap.rect(), item.snapshot.online ? QColor("#4CAF50") : QColor("#9E9E9E"), Qt::transparent);
    painter.end(); item.avatar = pixmap;
    item.hasAvatar = true;
    return true;
}

MemberListModel::MemberListModel(QObject* parent)
    : QAbstractListModel(parent)
    , m_rttTimer(new QTimer(this))
{
    if (auto* manager = AvatarManager::instance()) connect(manager, &AvatarManager::changed, this,
        [this](const QString& channel, const QByteArray& owner) {
            if (channel != m_channelId) return;
            for (int row = 0; row < m_members.size(); ++row) if (owner.size() == 32 && !memcmp(m_members[row].snapshot.ed25519, owner.constData(), 32)) {
                renderAvatar(m_members[row], channel);
                emit dataChanged(index(row), index(row), {Qt::DecorationRole, HasAvatarRole});
            }
        });
    m_rttTimer->setInterval(2000);
    connect(m_rttTimer, &QTimer::timeout, this, &MemberListModel::refreshRtt);
    m_rttTimer->start();
}

int MemberListModel::rowCount(const QModelIndex& parent) const {
    return parent.isValid() ? 0 : int(m_members.size());
}

QVariant MemberListModel::data(const QModelIndex& index, int role) const {
    if (!index.isValid() || index.model() != this || index.column() != 0 || index.row() < 0 || index.row() >= m_members.size())
        return {};

    const auto& item = m_members.at(index.row());
    if (role == ProtocolWarningRole) return item.snapshot.protocol_state == 2 ?
        QCoreApplication::translate("ChatGui", "Incompatible group protocol: local %1, peer %2")
            .arg(item.snapshot.protocol_local).arg(item.snapshot.protocol_remote) : QString();
    if (role == Qt::DisplayRole) return item.name;
    if (role == Qt::DecorationRole) return QVariant::fromValue(QIcon(item.avatar));
    if (role == HasAvatarRole) return item.hasAvatar;
    if (role == Qt::UserRole + 1) return routeText(item.snapshot, false);
    if (role == RouteRole) {
        if (!item.snapshot.online || item.snapshot.is_self) return {};
        if (item.snapshot.conn_up & NCONN_DIRECT) return -2;
        if (item.snapshot.conn_up & NCONN_INDIRECT) return -1;
        return int(item.snapshot.intermediaries);
    }
    if (role == LatencyRole) return item.snapshot.rtt == UINT16_MAX ? QVariant() : QVariant(int(item.snapshot.rtt));
    if (role == DeviceTypeRole) return item.snapshot.client_type;
    if (role == Qt::ToolTipRole || role == Qt::AccessibleDescriptionRole) {
        QString device;
        if (item.snapshot.client_type == CLIENT_TYPE_MOBILE) device = QCoreApplication::translate("ChatGui", "Phone");
        if (item.snapshot.client_type == CLIENT_TYPE_DESKTOP) device = QCoreApplication::translate("ChatGui", "Desktop");
        if (role == Qt::AccessibleDescriptionRole) return device;
        return QCoreApplication::translate("ChatGui", item.snapshot.online ? "online" : "offline") +
               (device.isEmpty() ? QString() : QStringLiteral(" · ") + device) + " | 0x" +
               QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(item.snapshot.ed25519), 32).toHex()) +
               ((item.snapshot.flags & CHAT_MEMBER_FLAG_RADIO) ? QCoreApplication::translate("ChatGui", " · Radio enabled") : QString());
    }
    if (role == Qt::UserRole + 2) return item.snapshot.is_self;
    if (role == Qt::UserRole + 3) return item.snapshot.flags;
    if (role == Qt::UserRole + 4) return bool(item.snapshot.storage);
    if (role == RadioSpeakingRole) return item.snapshot.is_self ? m_selfTransmitting : m_radioTalkers.contains(QByteArray(reinterpret_cast<const char*>(item.snapshot.ed25519), 32));
    if (role == OnlineRole) return item.snapshot.online;
    if (role == Ed25519Role) return QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(item.snapshot.ed25519), 32).toHex());
    if (role == AvatarEdRole) return QByteArray(reinterpret_cast<const char*>(item.snapshot.ed25519), 32);
    if (role == ActiveDevgroupRole && (item.snapshot.flags & CHAT_MEMBER_FLAG_DELETED)) return QString();
    if (role == DevgroupRole || role == ActiveDevgroupRole) return item.snapshot.devgroup_name[0] ?
        QString::fromLatin1(QByteArray(reinterpret_cast<const char*>(item.snapshot.devgroup), 32).toHex()) : QString();
    return {};
}

QString MemberListModel::routeText(const chat_member_display& peer, bool detailed) const {
    if (!peer.online) return QCoreApplication::translate("ChatGui", "offline");
    if (peer.is_self) return QStringLiteral("SELF");
    QString route;
    if (peer.conn_up & NCONN_DIRECT) {
        route = QStringLiteral("DIR");
        if (detailed) {
            uint8_t localNat = 255;
            for (const auto& item : m_members) if (item.snapshot.is_self) { localNat = item.snapshot.nat_type; break; }
            auto nat = [](uint8_t type) {
                static const char* names[] = {"NET", "NONE", "EIM", "STRICT", "NAT?", "CONTACT", "EIM?", "EIM-PUNCH", "IP?"};
                return QString::fromLatin1(type < sizeof(names) / sizeof(names[0]) ? names[type] : "?");
            };
            route += QStringLiteral("(%1-%2)").arg(nat(localNat), nat(peer.nat_type));
        }
    } else if (peer.conn_up & NCONN_INDIRECT) route = QStringLiteral("IND");
    else route = detailed ? QStringLiteral("BGP(%1 hop)").arg(peer.intermediaries) : QStringLiteral("B%1").arg(peer.intermediaries);
    if (peer.rtt != UINT16_MAX) {
        QString rtt = QString::number(peer.rtt / 10.0, 'f', peer.rtt % 10 ? 1 : 0);
        route += (detailed ? QStringLiteral(" RTT=%1ms") : QStringLiteral(", RTT=%1ms")).arg(rtt);
    }
    return route;
}

void MemberListModel::setChannel(const QString& channelId, bool isOwner) {
    const QByteArray channel = channelId.toUtf8();
    if (channel.size() >= int(sizeof(chat_member_list_req::ch_id)) || channel.contains('\0')) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member channel rejected: bytes=%lld embedded_nul=%d limit=64",
                    (long long)channel.size(), channel.contains('\0')); return;
    }
    const bool changed = m_channelId != channelId;
    if (changed || (m_isOwner && !isOwner)) {
        beginResetModel();
        if (changed) {
            DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "radio members: channel %s -> %s cleared talkers=%d self_tx=%d",
                        qPrintable(m_channelId), qPrintable(channelId), int(m_radioTalkers.size()), m_selfTransmitting);
            m_channelId = channelId;
            m_radioTalkers.clear(); m_radioActive = false; m_selfTransmitting = false;
            m_members.clear();
        } else {
            m_members.erase(std::remove_if(m_members.begin(), m_members.end(), [](const MemberListItem& item) {
                return item.snapshot.flags & CHAT_MEMBER_FLAG_DELETED;
            }), m_members.end());
        }
        m_isOwner = isOwner;
        endResetModel();
        emit snapshotChanged({});
    } else m_isOwner = isOwner;
    refresh();
}

void MemberListModel::refresh() {
    if (!m_channelId.isEmpty() && gui_bridge_is_uasync_ready()) {
        struct chat_member_list_req* req = (struct chat_member_list_req*)u_calloc(1, sizeof(*req));
        if (!req) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member list request allocation failed"); return; }
        req->inst = gui_bridge_get_inst();
        strncpy(req->ch_id, m_channelId.toUtf8().constData(), sizeof(req->ch_id) - 1);
        if (gui_bridge_post_uasync_owned_fn(chat_core_request_member_list_trampoline, req) < 0) {
            DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "member list request rejected ch=%s", qPrintable(m_channelId)); u_free(req);
        }
    }
}

void MemberListModel::refreshRtt() {
    if (m_channelId.isEmpty() || !gui_bridge_is_uasync_ready()) return;
    struct chat_member_list_req* req = (struct chat_member_list_req*)u_calloc(1, sizeof(*req));
    if (!req) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member RTT request allocation failed"); return; }
    req->inst = gui_bridge_get_inst();
    strncpy(req->ch_id, m_channelId.toUtf8().constData(), sizeof(req->ch_id) - 1);
    if (gui_bridge_post_uasync_owned_fn(chat_core_request_member_rtt_trampoline, req) < 0) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "member RTT request rejected ch=%s", qPrintable(m_channelId)); u_free(req);
    }
}

QPixmap MemberListModel::routeAvatarAt(int row) const {
    if (row < 0 || row >= m_members.size()) return {};
    const auto& source = m_members.at(row);
    const auto key = QStringLiteral("member-route-%1").arg(source.avatar.cacheKey());
    QPixmap result;
    if (QPixmapCache::find(key, &result)) return result;
    auto copy = source;
    renderAvatar(copy, m_channelId, 96);
    QPixmapCache::insert(key, copy.avatar);
    DEBUG_TRACE(DEBUG_CATEGORY_CONNECTION, "member route avatar rendered row=%d photo=%d", row, copy.hasAvatar);
    return copy.avatar;
}

QByteArray MemberListModel::memberKeyAt(int row) const {
    return index(row).data(AvatarEdRole).toByteArray();
}

static QByteArray memberGroup(const chat_member_display& snapshot) {
    // Служебный ключ отличается по длине от любого 32-байтового devgroup.
    if (snapshot.flags & CHAT_MEMBER_FLAG_DELETED) return QByteArrayLiteral("deleted");
    return snapshot.devgroup_name[0] ? QByteArray(reinterpret_cast<const char*>(snapshot.devgroup), 32) : QByteArray();
}

QByteArray MemberListModel::groupKeyAt(int row) const {
    return row >= 0 && row < m_members.size() ? memberGroup(m_members[row].snapshot) : QByteArray();
}

bool MemberListModel::isOnlineAt(int row) const {
    return row >= 0 && row < m_members.size() ? m_members.at(row).snapshot.online : false;
}

std::optional<chat_member_display> MemberListModel::member(const QByteArray& ed) const {
    if (ed.size() == 32)
        for (const auto& item : m_members) if (!memcmp(item.snapshot.ed25519, ed.constData(), 32)) return item.snapshot;
    return std::nullopt;
}

/* Сравнение полей в формате без padding. События ядра уже в этом формате. */
static bool sameSnapshot(const chat_member_display& snapshot, const uint8_t* wire) {
    uint8_t previous[CHAT_MEMBER_DISPLAY_SIZE];
    chat_core_serialize_member(&snapshot, previous);
    return memcmp(previous, wire, sizeof(previous)) == 0;
}

/* Превью либо заглушка используют один снимок для флагов и статуса online. */
static void renderAvatar(MemberListItem& item, const QString& channel, int size) {
    if (applyPhoto(item, channel, size)) return;
    QColor c = item.snapshot.online ? QColor("#4CAF50") : QColor("#9E9E9E");
    QPixmap pm(size, size); pm.fill(Qt::transparent);
    QPainter p(&pm);
    p.setRenderHint(QPainter::Antialiasing);
    const bool supernode = item.snapshot.flags & CHAT_MEMBER_FLAG_SUPERNODE;
    const bool storage = item.snapshot.storage;
    if (supernode || storage) {
        if (supernode) FlagPainter::drawServer(&p, 0, 0, storage ? size * 4 / 5 : size);
        if (storage) {
            const int storageSize = supernode ? size * 2 / 3 : size;
            FlagPainter::drawStorage(&p, size - storageSize, size - storageSize, storageSize);
        }
    } else {
        const QRect circle = QRect(0, 0, size, size).adjusted(1, 1, -1, -1);
        QLinearGradient gradient(circle.topLeft(), circle.bottomRight());
        // Цвет сохраняется при переименовании и обновлении списка.
        static const QRgb colors[] = {0x336ac8, 0x9e54b2, 0x16877d, 0xbf546c, 0xc36625, 0x5764bb, 0x397e9c};
        const auto& key = item.snapshot.ed25519;
        const QColor base(colors[(key[0] ^ key[31]) % 7]);
        gradient.setColorAt(0, base.lighter(115)); gradient.setColorAt(1, base);
        p.setBrush(gradient);
        p.setPen(Qt::NoPen);
        p.drawEllipse(circle);
        p.setPen(Qt::white);
        QFont f; f.setBold(true); f.setPixelSize(circle.width() / 2);
        p.setFont(f);
        p.drawText(circle, Qt::AlignCenter, item.name.left(1));
    }
    if (size == MemberListModel::kAvatarSize) ChatStyle::drawPresence(p, pm.rect(), c, Qt::transparent);
    p.end();
    item.avatar = pm;
    item.hasAvatar = false;
}

void MemberListModel::onMemberList(const QString& chId, int count, const uint8_t* data, int dataLen) {
    if (chId != m_channelId) return;
    if (count < 0 || dataLen < 0 || count != dataLen / CHAT_MEMBER_DISPLAY_SIZE ||
        dataLen % CHAT_MEMBER_DISPLAY_SIZE || (count && !data)) {
        DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member list: invalid count=%d bytes=%d", count, dataLen); return;
    }

    QVector<MemberListItem> members;
    QVector<int> changed;
    QSet<QByteArray> keys;
    bool regroup = false;
    members.reserve(count);
    for (int i = 0; i < count; i++) {
        const auto* wire = data + i * CHAT_MEMBER_DISPLAY_SIZE;
        MemberListItem item;
        if (chat_core_deserialize_member(wire, &item.snapshot) < 0) return;
        const QByteArray key(reinterpret_cast<const char*>(item.snapshot.ed25519), 32);
        if (keys.contains(key)) {
            DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member list: duplicate key ch=%s peer=%s", qPrintable(chId), key.toHex().constData());
            return;
        }
        keys.insert(key);
        if ((item.snapshot.flags & CHAT_MEMBER_FLAG_DELETED) && !m_isOwner) continue;
        const int row = members.size();
        if (row < m_members.size()) {
            const auto& previous = m_members[row];
            if (sameSnapshot(previous.snapshot, wire)) { members.append(previous); continue; }
            if (!regroup && (bool(previous.snapshot.is_self) != bool(item.snapshot.is_self) ||
                memberGroup(previous.snapshot) != memberGroup(item.snapshot))) regroup = true;
        }
        changed.append(row);
        item.name = QString::fromUtf8(item.snapshot.name);
        renderAvatar(item, chId);
        members.append(item);
    }
    const bool sameRows = members.size() == m_members.size() && std::equal(members.cbegin(), members.cend(), m_members.cbegin(),
        [](const auto& a, const auto& b) { return memcmp(a.snapshot.ed25519, b.snapshot.ed25519, 32) == 0; });
    if (sameRows) {
        m_members = std::move(members);
        // При перегруппировке проекция должна увидеть все изменения структуры одним сигналом.
        if (regroup) emit dataChanged(index(0), index(rowCount() - 1));
        else for (int i = 0; i < changed.size();) {
            const int first = changed[i++];
            int last = first;
            while (i < changed.size() && changed[i] == last + 1) last = changed[i++];
            emit dataChanged(index(first), index(last));
        }
    } else {
        beginResetModel();
        m_members = std::move(members);
        endResetModel();
    }
    const int roleAvatars = std::count_if(m_members.begin(), m_members.end(), [](const MemberListItem& item) {
        return (item.snapshot.flags & CHAT_MEMBER_FLAG_SUPERNODE) || item.snapshot.storage;
    });
    DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "member list applied ch=%s count=%d visible=%d owner=%d role_avatars=%d reset=%d changed=%d regroup=%d",
                qPrintable(chId), count, int(m_members.size()), m_isOwner, roleAvatars, !sameRows, int(changed.size()), sameRows && regroup);
    emit snapshotChanged({});
}

void MemberListModel::onMemberUpdated(const QString& chId, const uint8_t* data) {
    if (chId != m_channelId) return;
    if (!data) { DEBUG_ERROR(DEBUG_CATEGORY_CHAT_SYNC, "member update: missing snapshot ch=%s", qPrintable(chId)); return; }

    /* Строка определяется публичным ключом. */
    int row = -1;
    for (int i = 0; i < m_members.size(); ++i) {
        if (!memcmp(m_members[i].snapshot.ed25519, data + CHAT_MEMBER_ED_OFF, 32)) { row = i; break; }
    }
    if (row >= 0 && sameSnapshot(m_members[row].snapshot, data)) {
        DEBUG_TRACE(DEBUG_CATEGORY_CHAT_SYNC, "member update: unchanged row skipped ch=%s row=%d", qPrintable(chId), row);
        // Маршрут в карточке мог измениться без изменений полей строки.
        emit snapshotChanged(memberKeyAt(row));
        return;
    }

    MemberListItem item;
    if (chat_core_deserialize_member(data, &item.snapshot) < 0) return;

    if ((item.snapshot.flags & CHAT_MEMBER_FLAG_DELETED) && !m_isOwner) {
        /* deleted member — remove from non-owner's list */
        onMemberRemoved(chId, QByteArray(reinterpret_cast<const char*>(item.snapshot.ed25519), 32));
        return;
    }
    item.name = QString::fromUtf8(item.snapshot.name);
    renderAvatar(item, chId);

    char peer[65];
    if (row < 0 || ((m_members[row].snapshot.flags ^ item.snapshot.flags) & CHAT_MEMBER_FLAG_SUPERNODE)
        || m_members[row].snapshot.storage != item.snapshot.storage)
        DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "member avatar updated ch=%s peer=%s supernode=%d storage=%u",
            qPrintable(chId), sc_public_key_hex(item.snapshot.ed25519, peer), bool(item.snapshot.flags & CHAT_MEMBER_FLAG_SUPERNODE),
            item.snapshot.storage);
    if (row >= 0) {
        const auto& previous = m_members[row].snapshot;
        if (previous.online != item.snapshot.online || previous.conn_up != item.snapshot.conn_up
            || previous.intermediaries != item.snapshot.intermediaries || previous.nat_type != item.snapshot.nat_type)
            DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member route updated ch=%s peer=%s online=%u up=%u intermediaries=%u nat=%u display=%s",
                qPrintable(chId), sc_public_key_hex(item.snapshot.ed25519, peer), item.snapshot.online, item.snapshot.conn_up,
                item.snapshot.intermediaries, item.snapshot.nat_type, qPrintable(routeText(item.snapshot, false)));
        m_members[row] = item;
        emit dataChanged(index(row), index(row));
    } else {
        /* new member — add at end */
        row = int(m_members.size());
        beginInsertRows(QModelIndex(), row, row);
        m_members.append(item);
        endInsertRows();
    }
    emit snapshotChanged(QByteArray(reinterpret_cast<const char*>(item.snapshot.ed25519), 32));
}

void MemberListModel::onMemberRemoved(const QString& chId, const QByteArray& ed) {
    if (chId != m_channelId || ed.size() != 32) return;
    for (int row = 0; row < m_members.size(); ++row) {
        if (!memcmp(m_members[row].snapshot.ed25519, ed.constData(), 32)) {
            m_radioTalkers.remove(ed);
            beginRemoveRows(QModelIndex(), row, row);
            m_members.removeAt(row);
            endRemoveRows();
            emit snapshotChanged(ed);
            return;
        }
    }
}

/* Состояние собственного TX берём из аудио-движка: оно включает PTT и VAD. */
void MemberListModel::setRadioState(const QString& groupId, bool active, bool transmitting) {
    active = active && !groupId.isEmpty() && groupId == m_channelId;
    transmitting = active && transmitting;
    if (m_radioActive == active && m_selfTransmitting == transmitting) return;
    DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "radio members: state ch=%s group=%s active=%d self_tx=%d talkers=%d",
                qPrintable(m_channelId), qPrintable(groupId), active, transmitting, int(m_radioTalkers.size()));
    const bool selfChanged = m_selfTransmitting != transmitting;
    const auto stopped = active ? QSet<QByteArray>() : std::exchange(m_radioTalkers, {});
    m_radioActive = active; m_selfTransmitting = transmitting;
    if (!selfChanged && stopped.isEmpty()) return;
    for (int row = 0; row < m_members.size(); ++row)
        if (m_members[row].snapshot.is_self ? selfChanged : (!stopped.isEmpty() && stopped.contains(memberKeyAt(row))))
            emit dataChanged(index(row), index(row), {RadioSpeakingRole});
}

/* START может прийти до списка участников; STOP снимает только указанный источник. */
void MemberListModel::onRadioTalk(const QString& groupId, const QByteArray& peer, bool on) {
    if (groupId.isEmpty() || peer.size() != 32 || peer == QByteArray(32, '\0')) {
        DEBUG_WARN(DEBUG_CATEGORY_RADIO, "radio members: invalid talk group=%016llx peer=%s on=%d",
                   qPrintable(groupId), peer.toHex().constData(), on);
        return;
    }
    if (groupId != m_channelId || (on && !m_radioActive)) {
        DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "radio members: ignored talk ch=%s group=%016llx peer=%s on=%d active=%d",
                    qPrintable(m_channelId), qPrintable(groupId), peer.toHex().constData(), on, m_radioActive);
        return;
    }
    if (m_radioTalkers.contains(peer) == on) return;
    if (on) m_radioTalkers.insert(peer);
    else m_radioTalkers.remove(peer);
    DEBUG_DEBUG(DEBUG_CATEGORY_RADIO, "radio members: talk ch=%s peer=%s on=%d talkers=%d",
                qPrintable(m_channelId), peer.toHex().constData(), on, int(m_radioTalkers.size()));
    for (int row = 0; row < m_members.size(); ++row) if (!memcmp(m_members[row].snapshot.ed25519, peer.constData(), 32)) {
        if (!m_members[row].snapshot.is_self) emit dataChanged(index(row), index(row), {RadioSpeakingRole});
        return;
    }
}

GroupedMemberModel::GroupedMemberModel(MemberListModel* source, QObject* parent) : QAbstractListModel(parent), m_source(source) {
    connect(source, &QAbstractItemModel::modelReset, this, [this] { rebuild(); });
    connect(source, &QAbstractItemModel::rowsInserted, this, [this] { rebuild(); });
    connect(source, &QAbstractItemModel::rowsRemoved, this, [this] { rebuild(); });
    connect(source, &QAbstractItemModel::dataChanged, this, &GroupedMemberModel::sourceDataChanged);
    rebuild();
}

/* Обновление значений не трогает порядок, пока не меняются ключ группы и признак self. */
void GroupedMemberModel::sourceDataChanged(const QModelIndex& first, const QModelIndex& last, const QVector<int>& roles) {
    const bool speech = roles.size() == 1 && roles.front() == MemberListModel::RadioSpeakingRole;
    const bool avatar = roles.size() == 2 && roles.contains(Qt::DecorationRole) && roles.contains(MemberListModel::HasAvatarRole);
    QVector<int> changed;
    for (int row = first.row(); row <= last.row(); ++row) {
        const auto& entry = m_sourceRows[row];
        if (!speech && !avatar && (entry.group != m_source->groupKeyAt(row) ||
            entry.self != m_source->index(row).data(Qt::UserRole + 2).toBool())) {
            DEBUG_DEBUG(DEBUG_CATEGORY_CHAT_SYNC, "member update: regrouping source_row=%d", row);
            rebuild(); return;
        }
        if (entry.device >= 0) changed.append(entry.device);
        // Речь и фото заголовок берёт только у устройства, выбранного для соответствующей роли.
        if (entry.header >= 0 && (!speech || actionSourceRow(entry.header) == row) && (!avatar || avatarSourceRow(entry.header) == row))
            changed.append(entry.header);
    }
    std::sort(changed.begin(), changed.end());
    changed.erase(std::unique(changed.begin(), changed.end()), changed.end());
    DEBUG_TRACE(DEBUG_CATEGORY_CHAT_SYNC, "member update: source_rows=%d..%d view_rows=%d roles=%d",
                first.row(), last.row(), int(changed.size()), int(roles.size()));
    const auto changedRoles = speech || avatar ? roles : QVector<int>{};
    for (int i = 0; i < changed.size();) {
        const int start = changed[i++];
        int end = start;
        while (i < changed.size() && changed[i] == end + 1) end = changed[i++];
        emit dataChanged(index(start), index(end), changedRoles);
    }
}

/* Перестроить порядок и обратное соответствие после перестановки, смены состава или раскрытия. */
void GroupedMemberModel::rebuild() {
    using Kind = MemberRowId::Kind;
    const auto deletedKey = QByteArrayLiteral("deleted");
    QVector<Row> rows;
    QHash<QByteArray, int> headers;
    QVector<SourceRow> sourceRows(m_source->rowCount());
    QVector<int> order; order.reserve(sourceRows.size());
    for (int i = 0; i < sourceRows.size(); ++i) {
        sourceRows[i].group = m_source->groupKeyAt(i);
        sourceRows[i].self = m_source->index(i).data(Qt::UserRole + 2).toBool();
        order.append(i);
    }
    std::stable_partition(order.begin(), order.end(), [&sourceRows](int row) { return sourceRows[row].self; });
    const auto deleted = std::stable_partition(order.begin(), order.end(), [&sourceRows, &deletedKey](int row) {
        return sourceRows[row].group != deletedKey;
    });
    auto appendDevice = [&](int row) {
        sourceRows[row].device = rows.size();
        rows.append(Row{{Kind::Member, m_source->memberKeyAt(row)}, row});
    };
    for (int i : order) {
        const auto& group = sourceRows[i].group;
        if (group.isEmpty()) { appendDevice(i); continue; }
        int headerRow = headers.value(group, -1);
        if (headerRow < 0) {
            headerRow = rows.size();
            headers.insert(group, headerRow);
            const MemberRowId header = group == deletedKey ? MemberRowId{Kind::Deleted, {}} : MemberRowId{Kind::DeviceGroup, group};
            rows.append(Row{header, i});
            if (m_expanded.contains(group)) for (int j : order)
                if (sourceRows[j].group == group) appendDevice(j);
        }
        if (group != deletedKey) { sourceRows[i].header = headerRow; ++rows[headerRow].devices; }
    }
    const bool sameRows = rows.size() == m_rows.size() && std::equal(rows.cbegin(), rows.cend(), m_rows.cbegin(),
        [](const Row& a, const Row& b) { return a.id == b.id; });
    if (!sameRows) {
        GUI_DEBUG("Member order: rows=%d first_peer=%s deleted=%d", int(rows.size()),
            m_source->memberKeyAt(order.value(0, -1)).toHex().constData(), int(order.end() - deleted));
        beginResetModel();
    }
    m_rows = std::move(rows);
    m_sourceRows = std::move(sourceRows);
    resolveTarget();
    if (!sameRows) endResetModel();
    else if (!m_rows.isEmpty()) emit dataChanged(index(0), index(rowCount() - 1));
}
int GroupedMemberModel::rowCount(const QModelIndex& parent) const { return parent.isValid() ? 0 : m_rows.size(); }
MemberRowId GroupedMemberModel::rowId(int row) const {
    return row >= 0 && row < m_rows.size() ? m_rows[row].id : MemberRowId{};
}
QModelIndex GroupedMemberModel::indexForId(const MemberRowId& id) const {
    for (int row = 0; row < m_rows.size(); ++row)
        if (m_rows[row].id == id) return index(row);
    return {};
}
int GroupedMemberModel::sourceRow(int row) const {
    return rowId(row).kind == MemberRowId::Kind::Member ? m_rows[row].sourceRow : -1;
}
bool GroupedMemberModel::toggle(int row) {
    const auto id = rowId(row);
    if (id.kind != MemberRowId::Kind::DeviceGroup && id.kind != MemberRowId::Kind::Deleted) return false;
    const auto group = id.kind == MemberRowId::Kind::Deleted ? QByteArrayLiteral("deleted") : id.key;
    if (!m_expanded.remove(group)) m_expanded.insert(group);
    GUI_DEBUG("Member group: toggled group=%s expanded=%d", group.toHex().constData(), m_expanded.contains(group));
    rebuild(); return true;
}
int GroupedMemberModel::avatarSourceRow(int row) const {
    if (row < 0 || row >= m_rows.size()) return -1;
    const auto& entry = m_rows[row];
    const int first = entry.sourceRow;
    if (row == m_targetHeader) return m_targetSource;
    if (entry.id.kind == MemberRowId::Kind::Member) return first;
    if (entry.id.kind == MemberRowId::Kind::Deleted) return -1;
    const auto& group = entry.id.key;
    auto hasAvatar = [this](int i) {
        const auto member = m_source->member(m_source->index(i, 0).data(MemberListModel::AvatarEdRole).toByteArray());
        return member && member->avatar_file[0];
    };
    if (hasAvatar(first)) return first;
    for (int i = 0; i < m_source->rowCount(); ++i)
        if (m_source->groupKeyAt(i) == group && hasAvatar(i)) return i;
    return first;
}
void GroupedMemberModel::resolveTarget() {
    m_targetHeader = m_targetSource = -1;
    if (m_deviceButtons || m_target.isEmpty()) return;
    const int source = sourceRow(indexForId({MemberRowId::Kind::Member, m_target}).row());
    if (source < 0 || m_sourceRows[source].header < 0) return;
    m_targetHeader = m_sourceRows[source].header;
    m_targetSource = source;
}

void GroupedMemberModel::setCallTarget(const QByteArray& ed, bool deviceButtons) {
    if (ed == m_target && deviceButtons == m_deviceButtons) return;
    const bool layoutChanged = deviceButtons != m_deviceButtons;
    const int previous = m_targetHeader;
    m_target = ed; m_deviceButtons = deviceButtons; resolveTarget();
    DEBUG_DEBUG(DEBUG_CATEGORY_CALL, "Device call selection: per_device=%d header=%d selected=%s",
                m_deviceButtons, m_targetHeader, m_target.toHex().constData());
    if (layoutChanged && rowCount()) emit dataChanged(index(0), index(rowCount() - 1));
    else {
        if (previous >= 0) emit dataChanged(index(previous), index(previous));
        if (m_targetHeader >= 0 && previous != m_targetHeader) emit dataChanged(index(m_targetHeader), index(m_targetHeader));
    }
}

int GroupedMemberModel::actionSourceRow(int row) const {
    if (row < 0 || row >= m_rows.size()) return -1;
    const auto& entry = m_rows[row];
    const int first = entry.sourceRow;
    if (row == m_targetHeader) return m_targetSource;
    if (entry.id.kind == MemberRowId::Kind::Member) return first;
    if (entry.id.kind == MemberRowId::Kind::Deleted) return -1;
    const auto& group = entry.id.key;
    if (m_source->isOnlineAt(first) && !(m_source->index(first).data(Qt::UserRole + 3).toInt() & MEMBER_FLAG_DELETED)) return first;
    for (int i = 0; i < m_source->rowCount(); ++i)
        if (m_source->groupKeyAt(i) == group && m_source->isOnlineAt(i) &&
            !(m_source->index(i).data(Qt::UserRole + 3).toInt() & MEMBER_FLAG_DELETED)) return i;
    return -1;
}
QVariant GroupedMemberModel::data(const QModelIndex& idx, int role) const {
    if (!idx.isValid() || idx.model() != this || idx.row() < 0 || idx.row() >= m_rows.size()) return {};
    const auto& entry = m_rows[idx.row()];
    const int row = entry.sourceRow;
    const bool header = entry.id.kind != MemberRowId::Kind::Member;
    const bool deletedHeader = entry.id.kind == MemberRowId::Kind::Deleted;
    const bool targeted = m_targetHeader == idx.row();
    if (role == TargetedRole) return targeted;
    if (role == DeviceButtonsRole) return m_deviceButtons;
    if (role == DeletedGroupRole) return deletedHeader;
    if (deletedHeader) {
        if (role == GroupHeaderRole) return true;
        if (role == GroupExpandedRole) return m_expanded.contains(QByteArrayLiteral("deleted"));
        if (role == Qt::DisplayRole) return QCoreApplication::translate("ChatGui", "Deleted accounts");
        return {};
    }
    if (role == GroupHeaderRole) return header;
    if (role == DeviceCountRole) return entry.devices;
    if (role == CallAvailableRole) {
        if (targeted) return m_source->isOnlineAt(m_targetSource) && !m_source->index(m_targetSource).data(Qt::UserRole + 2).toBool();
        if (!header) return m_source->isOnlineAt(row) && !m_source->index(row).data(Qt::UserRole + 2).toBool();
        const auto& group = entry.id.key;
        for (int i = 0; i < m_source->rowCount(); ++i)
            if (m_source->groupKeyAt(i) == group && m_source->isOnlineAt(i) &&
                !m_source->index(i).data(Qt::UserRole + 2).toBool() &&
                !(m_source->index(i).data(Qt::UserRole + 3).toInt() & MEMBER_FLAG_DELETED)) return true;
        return false;
    }
    if (role == GroupBranchRole) {
        const auto group = header ? QByteArray() : m_source->groupKeyAt(row);
        if (group.isEmpty()) return 0;
        const int next = sourceRow(idx.row() + 1);
        return next >= 0 && m_source->groupKeyAt(next) == group ? 1 : 2;
    }
    const int target = actionSourceRow(idx.row());
    if (role == ActionPeerRole) return m_source->index(target).data(MemberListModel::AvatarEdRole);
    if (role == MemberListModel::Ed25519Role) return m_source->index(target).data(role);
    if (!header) return m_source->data(m_source->index(row), role);
    const int avatar = avatarSourceRow(idx.row());
    const auto& group = entry.id.key;
    const auto member = m_source->member(m_source->memberKeyAt(row)); if (!member) return {};
    if (role == Qt::DecorationRole) DEBUG_TRACE(DEBUG_CATEGORY_CHAT_SYNC, "device group avatar: first=%s avatar=%s",
        m_source->memberKeyAt(row).toHex().constData(), m_source->memberKeyAt(avatar).toHex().constData());
    if (role == GroupExpandedRole) return m_expanded.contains(group);
    if (role == Qt::DisplayRole) return QString::fromUtf8(member->devgroup_name);
    if (role == Qt::DecorationRole || role == MemberListModel::HasAvatarRole || role == MemberListModel::AvatarEdRole)
        return m_source->data(m_source->index(avatar), role);
    if (role == MemberListModel::DevgroupRole) return QString::fromLatin1(group.toHex());
    if (role == MemberListModel::OnlineRole) return target >= 0 && m_source->isOnlineAt(target);
    if (targeted && role == Qt::UserRole + 3) return m_source->index(target).data(role);
    if (role == Qt::UserRole + 3) {
        const int shared = CHAT_MEMBER_FLAG_RADIO | CHAT_MEMBER_FLAG_PHONE_KNOWN | CHAT_MEMBER_FLAG_PHONE_BUSY;
        int flags = target < 0 ? 0 : m_source->index(target).data(role).toInt() & ~shared;
        for (int i = 0; i < m_source->rowCount(); ++i) if (m_source->groupKeyAt(i) == group) {
            const int deviceFlags = m_source->index(i).data(role).toInt();
            if (!(deviceFlags & MEMBER_FLAG_DELETED)) flags |= deviceFlags & shared;
        }
        return flags;
    }
    if (role == Qt::UserRole + 1) return target < 0 ? QCoreApplication::translate("ChatGui", "offline") :
        m_source->data(m_source->index(target), Qt::DisplayRole).toString() + " · " + m_source->data(m_source->index(target), role).toString();
    return target < 0 ? QVariant() : m_source->data(m_source->index(target), role);
}
