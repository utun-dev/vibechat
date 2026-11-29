/* Немодальное окно диагностики. Один экземпляр закреплён за группой и, при наличии, участником. */
#pragma once

#include "../db/blockchain_read.h"

#include <QDialog>
#include <QPointer>

class DbManager;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QPushButton;
class QTableView;
class BlockchainRowsModel;

class BlockchainWindow : public QDialog {
public:
    /* group — 64-значный channel_id. member — 32 байта Ed25519 или пусто для главного журнала. */
    static void open(DbManager* db, const QString& group, const QByteArray& member, QWidget* parent);

private:
    BlockchainWindow(DbManager* db, Blockchain::Target target, QWidget* parent);
    void loadPage(qint64 from, bool replace, bool refresh);
    void loadDetail(qint64 seq);
    void resetView();
    void scrollChanged(int value);
    void jump();
    void showChanged();
    void readFailed();

    const QPointer<DbManager> m_db;
    const Blockchain::Target m_target;
    Blockchain::Head m_head;
    QByteArray m_subject;
    quint64 m_view = 0, m_detailRequest = 0; // Поздние ответы имеют прежнее поколение вида или выбора.
    bool m_loading = false, m_more = false, m_changed = false;
    BlockchainRowsModel* m_model;
    QTableView* m_table;
    QLabel *m_title, *m_proof, *m_status;
    QPlainTextEdit* m_detail;
    QLineEdit* m_number;
    QPushButton *m_jump, *m_member;
};
