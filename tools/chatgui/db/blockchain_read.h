/* Снимки локальных журналов для окна диагностики. Читать через один READ на запрос. */
#pragma once

#include <QByteArray>
#include <QList>
#include <QMetaType>
#include <QString>

class DbReadView;

namespace Blockchain {
struct Target {
    QByteArray group, member; // Публичные Ed25519; пустой member означает главный журнал.
};

struct Head {
    QString groupName, memberName;
    qint64 seq = 0, invalidFrom = 0;
    QByteArray id, proofHashes;
    int proofKind = 0;
    bool chat = false;
};

struct Row {
    qint64 seq = 0, timeUs = 0;
    QString action, summary;
    bool invalid = false;
};

struct Page {
    Head head;
    QList<Row> rows; // От новых к старым, по seq.
    bool more = false, changed = false;
};

struct Detail {
    QString text;
    QByteArray member; // Ссылка на личный журнал адресата административной записи.
    bool changed = false;
};

/* nullptr head фиксирует новый снимок; from=0 начинает с головы, иначе seq включительно. */
int readPage(DbReadView& db, const Target& target, const Head* head, qint64 from, Page& page);

/* Читает одну запись из закреплённого снимка; changed означает устаревшую голову/доказательство. */
int readDetail(DbReadView& db, const Target& target, const Head& head, qint64 seq, Detail& detail);
QString proofName(int kind);
}

Q_DECLARE_METATYPE(Blockchain::Page)
Q_DECLARE_METATYPE(Blockchain::Detail)
