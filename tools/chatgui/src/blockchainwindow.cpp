#include "blockchainwindow.h"
#include "../db/db_manager.h"
#include "debug_ui.h"
#include "db_async.h"

#include <QAbstractTableModel>
#include <QCoreApplication>
#include <QDateTime>
#include <QFont>
#include <QHeaderView>
#include <QHBoxLayout>
#include <QItemSelectionModel>
#include <QLabel>
#include <QLineEdit>
#include <QLocale>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QRegularExpressionValidator>
#include <QScrollBar>
#include <QSplitter>
#include <QTableView>
#include <QVBoxLayout>

namespace {
QString text(const char* source) { return QCoreApplication::translate("BlockchainWindow", source); }
}

class BlockchainRowsModel final : public QAbstractTableModel {
public:
    using QAbstractTableModel::QAbstractTableModel;

    int rowCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : int(m_rows.size()); }
    int columnCount(const QModelIndex& parent = {}) const override { return parent.isValid() ? 0 : 4; }

    QVariant headerData(int section, Qt::Orientation orientation, int role) const override {
        if (orientation != Qt::Horizontal || role != Qt::DisplayRole) return {};
        switch (section) {
            case 0: return QStringLiteral("№");
            case 1: return text("Time");
            case 2: return text("Action");
            case 3: return text("Summary");
        }
        return {};
    }

    QVariant data(const QModelIndex& index, int role) const override {
        if (!index.isValid() || index.row() >= m_rows.size()) return {};
        const auto& row = m_rows.at(index.row());
        if (role == Qt::UserRole) return row.seq;
        if (role == Qt::ToolTipRole && row.invalid) return text("Outside valid prefix");
        if (role == Qt::FontRole && row.invalid) {
            QFont font;
            font.setBold(true);
            return font;
        }
        if (role != Qt::DisplayRole) return {};
        switch (index.column()) {
            case 0: return row.seq;
            case 1: return QLocale().toString(QDateTime::fromMSecsSinceEpoch(row.timeUs / 1000), QLocale::ShortFormat);
            case 2: return row.action;
            case 3: return row.invalid ? text("Outside valid prefix") + QStringLiteral(" · ") + row.summary : row.summary;
        }
        return {};
    }

    void clear() {
        beginResetModel();
        m_rows.clear();
        endResetModel();
    }

    void append(const QList<Blockchain::Row>& rows) {
        if (rows.isEmpty()) return;
        const int size = int(m_rows.size());
        beginInsertRows({}, size, size + int(rows.size()) - 1);
        m_rows.append(rows);
        endInsertRows();
    }

    qint64 oldest() const { return m_rows.isEmpty() ? 0 : m_rows.last().seq; }

private:
    QList<Blockchain::Row> m_rows;
};

void BlockchainWindow::open(DbManager* db, const QString& group, const QByteArray& member, QWidget* parent) {
    const QByteArray channel = group.toLatin1(), key = QByteArray::fromHex(channel);
    if (!db || !db->isOpen() || key.size() != 32 || key.toHex() != channel || (!member.isEmpty() && member.size() != 32)) {
        GUI_WARN("blockchain window unavailable group=%s member=%s db_open=%d",
            qPrintable(group), member.toHex().constData(), db && db->isOpen());
        return;
    }
    auto* window = new BlockchainWindow(db, {key, member}, parent);
    window->setAttribute(Qt::WA_DeleteOnClose);
    window->show();
    window->loadPage(0, true, true);
}

BlockchainWindow::BlockchainWindow(DbManager* db, Blockchain::Target target, QWidget* parent)
    : QDialog(parent), m_db(db), m_target(std::move(target)), m_model(new BlockchainRowsModel(this)),
      m_table(new QTableView(this)), m_title(new QLabel(this)), m_proof(new QLabel(this)), m_status(new QLabel(this)),
      m_detail(new QPlainTextEdit(this)), m_number(new QLineEdit(this)), m_jump(new QPushButton(text("Go to record"), this)),
      m_member(new QPushButton(text("Open member blockchain"), this)) {
    setObjectName(QStringLiteral("blockchainWindow"));
    setWindowTitle(m_target.member.isEmpty() ? text("Group blockchain") : text("Member blockchain"));
    resize(1120, 540);
    auto* layout = new QVBoxLayout(this);
    for (auto* label : {m_title, m_proof, m_status}) {
        label->setTextFormat(Qt::PlainText);
        label->setWordWrap(true);
        layout->addWidget(label);
    }
    m_title->setTextInteractionFlags(Qt::TextSelectableByMouse);
    QFont titleFont = m_title->font();
    titleFont.setBold(true);
    m_title->setFont(titleFont);
    m_proof->setObjectName(QStringLiteral("blockchainProof"));
    m_proof->setTextInteractionFlags(Qt::TextSelectableByMouse);
    m_proof->hide();
    m_status->setObjectName(QStringLiteral("blockchainStatus"));

    auto* actions = new QHBoxLayout;
    auto* refresh = new QPushButton(text("Refresh"), this);
    refresh->setObjectName(QStringLiteral("blockchainRefresh"));
    auto* recordLabel = new QLabel(text("Record number"), this);
    recordLabel->setBuddy(m_number);
    m_number->setObjectName(QStringLiteral("blockchainNumber"));
    m_number->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("[1-9][0-9]{0,18}")), m_number));
    m_number->setMaximumWidth(145);
    m_jump->setObjectName(QStringLiteral("blockchainJump"));
    actions->addWidget(refresh);
    actions->addStretch();
    actions->addWidget(recordLabel);
    actions->addWidget(m_number);
    actions->addWidget(m_jump);
    layout->addLayout(actions);
    for (auto* button : {refresh, m_jump, m_member}) button->setAutoDefault(false);

    auto* split = new QSplitter(Qt::Horizontal, this);
    m_table->setObjectName(QStringLiteral("blockchainRecords"));
    m_table->setModel(m_model);
    m_table->setSelectionMode(QAbstractItemView::SingleSelection);
    m_table->setSelectionBehavior(QAbstractItemView::SelectRows);
    m_table->setEditTriggers(QAbstractItemView::NoEditTriggers);
    m_table->setAlternatingRowColors(true);
    m_table->setWordWrap(false);
    m_table->verticalHeader()->hide();
    auto* header = m_table->horizontalHeader();
    header->setSectionResizeMode(QHeaderView::Interactive);
    header->setStretchLastSection(true);
    m_table->setColumnWidth(0, 64);
    m_table->setColumnWidth(1, 156);
    m_table->setColumnWidth(2, 194);
    split->addWidget(m_table);

    auto* details = new QWidget(split);
    auto* detailsLayout = new QVBoxLayout(details);
    detailsLayout->setContentsMargins(0, 0, 0, 0);
    m_detail->setObjectName(QStringLiteral("blockchainDetail"));
    m_detail->setReadOnly(true);
    m_detail->setPlaceholderText(text("Select a record to see its details."));
    detailsLayout->addWidget(m_detail, 1);
    m_member->setObjectName(QStringLiteral("blockchainOpenMember"));
    detailsLayout->addWidget(m_member, 0, Qt::AlignLeft);
    m_member->hide();
    split->addWidget(details);
    split->setSizes({650, 430});
    layout->addWidget(split, 1);

    connect(refresh, &QPushButton::clicked, this, [this] { loadPage(0, true, true); });
    connect(m_jump, &QPushButton::clicked, this, &BlockchainWindow::jump);
    connect(m_number, &QLineEdit::returnPressed, this, &BlockchainWindow::jump);
    connect(m_member, &QPushButton::clicked, this, [this] {
        if (!m_changed && !m_subject.isEmpty()) open(m_db, QString::fromLatin1(m_target.group.toHex()), m_subject, parentWidget());
    });
    connect(m_table->verticalScrollBar(), &QScrollBar::valueChanged, this, &BlockchainWindow::scrollChanged);
    connect(m_table->selectionModel(), &QItemSelectionModel::currentRowChanged, this, [this](const QModelIndex& index) {
        loadDetail(index.data(Qt::UserRole).toLongLong());
    });
    connect(db, &QObject::destroyed, this, &QWidget::close);
    connect(db, &DbManager::databaseChanged, this, &QWidget::close);
}

void BlockchainWindow::resetView() {
    ++m_view;
    ++m_detailRequest;
    m_more = false;
    m_subject.clear();
    m_member->hide();
    m_model->clear();
    m_detail->clear();
}

void BlockchainWindow::loadPage(qint64 from, bool replace, bool refresh) {
    if ((m_loading && !replace) || (m_changed && !refresh)) return;
    if (replace) resetView();
    if (refresh) {
        m_head = {};
        m_changed = false;
        m_proof->hide();
    }
    m_loading = true;
    m_jump->setEnabled(false);
    m_status->setText(text("Loading records…"));
    const auto view = m_view;
    const bool accepted = m_db && m_db->readAsync(this, [target = m_target, head = m_head, from, refresh](DbReadView& db, QVariant* value) {
        Blockchain::Page page;
        const int rc = Blockchain::readPage(db, target, refresh ? nullptr : &head, from, page);
        if (!rc) *value = QVariant::fromValue(std::move(page));
        return rc;
    }, [this, view, replace](const db_async_result& result, const QVariant& value) {
        if (view != m_view) return;
        m_loading = false;
        if (m_changed) return;
        if (result.status || !value.canConvert<Blockchain::Page>()) { readFailed(); return; }
        const auto page = value.value<Blockchain::Page>();
        if (page.changed) { showChanged(); return; }
        m_head = page.head;
        GUI_DEBUG("blockchain page loaded group=%s member=%s head=%lld rows=%d more=%d",
            m_target.group.toHex().constData(), m_target.member.toHex().constData(), static_cast<long long>(m_head.seq),
            int(page.rows.size()), page.more);
        if (replace) {
            m_title->setText(m_target.member.isEmpty() ? m_head.groupName
                : QStringLiteral("%1  /  %2").arg(m_head.groupName, m_head.memberName));
            if (m_head.invalidFrom) {
                m_proof->setText(text("%1 · first invalid record #%2").arg(Blockchain::proofName(m_head.proofKind)).arg(m_head.invalidFrom));
                m_proof->setToolTip(m_head.proofHashes.isEmpty() ? QString()
                    : QStringLiteral("%1\n%2").arg(QString::fromLatin1(m_head.proofHashes.left(32).toHex()),
                                                  QString::fromLatin1(m_head.proofHashes.mid(32).toHex())));
                m_proof->show();
            }
        }
        m_more = false;
        m_model->append(page.rows);
        m_more = page.more;
        m_status->setText(m_head.seq ? text("Showing local history through #%1").arg(m_head.seq) : text("No records saved locally."));
        m_jump->setEnabled(m_head.seq > 0);
        if (replace && !page.rows.isEmpty()) {
            m_table->setCurrentIndex(m_model->index(0, 0));
            m_table->scrollToTop();
        }
    });
    if (!accepted) {
        m_loading = false;
        readFailed();
    }
}

void BlockchainWindow::loadDetail(qint64 seq) {
    const auto request = ++m_detailRequest;
    m_subject.clear();
    m_member->hide();
    m_detail->clear();
    if (!seq || m_changed) return;
    m_detail->setPlaceholderText(text("Loading record…"));
    const bool accepted = m_db && m_db->readAsync(this, [target = m_target, head = m_head, seq](DbReadView& db, QVariant* value) {
        Blockchain::Detail detail;
        const int rc = Blockchain::readDetail(db, target, head, seq, detail);
        if (!rc) *value = QVariant::fromValue(std::move(detail));
        return rc;
    }, [this, request](const db_async_result& result, const QVariant& value) {
        if (request != m_detailRequest || m_changed) return;
        if (result.status || !value.canConvert<Blockchain::Detail>()) {
            m_detail->setPlaceholderText(text("Could not read the record."));
            return;
        }
        const auto detail = value.value<Blockchain::Detail>();
        if (detail.changed) { showChanged(); return; }
        m_detail->setPlainText(detail.text);
        m_subject = detail.member;
        m_member->setVisible(!m_subject.isEmpty());
    });
    if (!accepted) m_detail->setPlaceholderText(text("Could not read the record."));
}

void BlockchainWindow::scrollChanged(int value) {
    if (m_more && !m_loading && !m_changed && value >= m_table->verticalScrollBar()->maximum() - 8)
        loadPage(m_model->oldest() - 1, false, false);
}

void BlockchainWindow::jump() {
    if (!m_jump->isEnabled()) return;
    bool ok = false;
    const qint64 seq = m_number->text().toLongLong(&ok);
    if (!ok || seq < 1 || seq > m_head.seq) {
        m_status->setText(text("Enter a record number from 1 to %1.").arg(m_head.seq));
        return;
    }
    loadPage(seq, true, false);
}

void BlockchainWindow::showChanged() {
    m_changed = true;
    m_more = false;
    m_member->hide();
    m_jump->setEnabled(false);
    m_detail->clear();
    m_detail->setPlaceholderText(text("Refresh to continue."));
    m_status->setText(text("Blockchain changed. Refresh to continue."));
    GUI_DEBUG("blockchain pinned view changed group=%s member=%s",
        m_target.group.toHex().constData(), m_target.member.toHex().constData());
}

void BlockchainWindow::readFailed() {
    m_more = false;
    m_jump->setEnabled(m_head.seq > 0 && !m_changed);
    m_status->setText(text("Could not read the blockchain."));
}
