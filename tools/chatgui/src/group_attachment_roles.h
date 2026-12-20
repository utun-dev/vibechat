/* Общие роли file/voice/image/video для MessageDelegate в чате и сообщениях карточки.
 * GUI-only: descriptor/localAttrs копируются в роли; db заимствован, нужен только кеш расшифрованных метаданных.
 * mediaDirBase — корень media, channel — группа; функция не запускает передач/декодеров/SQL. */
#pragma once
#include <QByteArray>
#include <QString>
#include <QVariant>
class QStandardItem;
class DbManager;
// Один символ описывает уровень 0..63. Возвращает нормализованные амплитуды для голосовых CHAT, DM и Kanban.
QVariantList voiceWaveformLevels(const QString& encoded);

void setGroupAttachmentRoles(QStandardItem* item, const QByteArray& descriptor, const QString& type,
    const QString& mediaDirBase, const QString& channel, const QByteArray& localAttrs, DbManager* db, const QByteArray& message);
