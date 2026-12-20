/* Настоящие MainWindow/uasync/SQLite: контекстное меню, composer и обновление существующей строки/цитаты. */
#include "../src/mainwindow.h"
#include "../src/video_navigation.h"
#include "../src/video_remote.h"
#include "../src/videoplayer_window.h"
#include "../src/videoplayer_engine.h"
#include "../src/video_controls.h"
#include "attachments/manifest.h"
#include <QProcess>
#include "../src/kanbanview.h"
#include "../src/kanban_card_list.h"
#include "../src/messagelist.h"
#include "../src/accountlist.h"
#include "../src/blockchainwindow.h"
#include "../src/messagedelegate.h"
#include "../src/chatview.h"
#include "../src/inputbar.h"
#include "../src/soundsettingspage.h"
#include "../src/channelsettingsdialog.h"
#include "../src/animtimer.h"
#include "../src/channellist.h"
#include "../src/creategroupdialog.h"
#include "../src/channeldelegate.h"
#include "../src/joindialog.h"
#include "../db/db_manager.h"
#include "../transport/utun_node.h"
#include "../transport/gui_bridge.h"
#include "clipboard_fixture.h"
#include <QtTest>
#include <QElapsedTimer>
#include <QTemporaryDir>
#include <QFile>
#include <QTextEdit>
#include <QPlainTextEdit>
#include <QTableView>
#include <QContextMenuEvent>
#include <QMenu>
#include <QSlider>
#include <QCheckBox>
#include <QComboBox>
#include <QScopeGuard>
#include <QPointer>
#include <QClipboard>
#include <QImage>
#include <QPainter>
#include <QLabel>
#include <QScrollBar>
#include <QJsonArray>
#include <QJsonDocument>
#include <QDir>
#include <QRadioButton>
#include <QPushButton>
#include <QToolButton>
#include <QScrollArea>
#include <QWheelEvent>
#include <QDialog>
#include <QDialogButtonBox>
#include <QListWidget>
#include <QLineEdit>
#include <QEnterEvent>
#include <QWindow>
#include <future>
#include <memory>
#include <atomic>
extern "C" {
#include "utun_instance.h"
#include "chat/chat_core.h"
#include "chat/chat_channel.h"
#include "chat/chat_join.h"
#include "chat/chat_log_priv.h"
#include "chat/invite_link.h"
#include "chat/chat_poll.h"
#include "chat/group_policy.h"
#include "group/admin_state.h"
#include "group/member_log.h"
#include "routing_layer/topo_node_sqlite.h"
#include "kanban/kanban.h"
#include "chat/chat_event.h"
#include "dm/dm_core.h"
#include "dm/dm_crypto.h"
#include "transport_layer/etcp_connections.h"
#include "socket_compat.h"
#include "debug_config.h"
#include "mem.h"
}

static QPointer<MessageList> sendHistory;
#ifdef Q_OS_LINUX
static std::atomic<int> sendAllocationFailure{0}; // 1=text request, 2=запись очереди моста.
extern "C" void* __real_u_malloc_impl(uint32_t, const char*);
extern "C" void* __real_u_calloc_impl(uint32_t, uint32_t, const char*);
extern "C" void* __wrap_u_malloc_impl(uint32_t bytes, const char* where) {
    int expected = 1;
    if (strstr(where, "/messagelist.cpp:") && sendAllocationFailure.compare_exchange_strong(expected, 0)) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "[INJECT] text request allocation failure"); return nullptr;
    }
    return __real_u_malloc_impl(bytes, where);
}
extern "C" void* __wrap_u_calloc_impl(uint32_t count, uint32_t bytes, const char* where) {
    int expected = 2;
    if (strstr(where, "/gui_bridge_impl.cpp:") && sendAllocationFailure.compare_exchange_strong(expected, 0)) {
        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "[INJECT] submission queue allocation failure"); return nullptr;
    }
    return __real_u_calloc_impl(count, bytes, where);
}
#endif

/* Детерминированный owner uasync: ядро выполняется только при pump, реальные виджеты получают события через мост. */
struct SendCore {
    QTemporaryDir databaseDirectory;
    UASYNC* ua = uasync_create();
    UTUN_INSTANCE* instance = nullptr;
    DbManager db;
    QPointer<MessageList> history;
    QString channel;
    QByteArray original;
    ~SendCore() {
#ifdef Q_OS_LINUX
        sendAllocationFailure = 0;
#endif
        delete history.data(); sendHistory.clear(); gui_bridge_set_inst(nullptr); gui_bridge_set_uasync(nullptr);
        gui_bridge_set_msg_submitted_cb(nullptr); db.setDb(nullptr);
        if (ua) uasync_mark_stopped(ua);
        if (instance) utun_instance_destroy(instance);
        if (ua) uasync_destroy(ua, 0);
        QCoreApplication::processEvents(); AnimTimer::shutdown(); MessageList::cleanupAnimations();
    }
    void attach() { uasync_mark_running(ua); gui_bridge_set_uasync(ua); gui_bridge_set_inst(instance); }
    void pump() { uasync_poll(ua, 0); QCoreApplication::processEvents(); }
    InputBar* input() const { return history->findChild<InputBar*>(); }
    QTextEdit* editor() const { return input()->findChild<QTextEdit*>(); }
    bool send() { return QMetaObject::invokeMethod(input(), "onSendClicked", Qt::DirectConnection); }
    void openHistory() {
        history = new MessageList(&db); sendHistory = history; history->loadChannel(channel);
    }
    bool start(bool reply = false, const QString& dbPath = {}, bool durable = false, bool asyncReads = true) {
        debug_config_init(); debug_set_level(DEBUG_LEVEL_WARN);
        debug_set_category_level(DEBUG_CATEGORY_CHAT, DEBUG_LEVEL_DEBUG);
        debug_set_category_level(DEBUG_CATEGORY_GENERAL, DEBUG_LEVEL_DEBUG); gui_bridge_init();
        if (durable && !databaseDirectory.isValid()) return false;
        const QString path = durable && dbPath.isEmpty() ? databaseDirectory.path() : dbPath;
        const QByteArray config = "[global]\ndb_path=" + path.toUtf8() +
            "\nmy_private_key=704f2e012c8fa8768130cb0f988a997dccb628372bc5ceccacc78dcbfec5916f\n"
            "my_public_key=7c3bfd8ea1410a9b3d979f56743ca8cd7f52a6e33c7bdcd3cd56163e11b6274f\n"
            "tun_enabled=no\n[chatserver]\ngroup_autoconnect=0\nstorage_autoload=0\nmember_files_enabled=0\n"
            "local_invites_enabled=0\nlocal_broadcasts_enabled=0\n[ntp]\nenabled=no\n";
        instance = ua ? utun_instance_create_from_str(ua, config.constData()) : nullptr;
        if (!instance || utun_core_start(instance) || chat_service_start(instance)) return false;
        const auto id = chat_core_create_channel_auto(instance, "Send tests"); if (!id) return false;
        channel = QString::fromLatin1(topo_groups_channel(instance->topo_groups, id)); db.setDb(instance->topo_sqlite_db); db.setDbPath(path);
        if (reply) {
            chat_msg_submit request{}; request.inst = instance; strcpy(request.content_type, "text/plain");
            snprintf(request.channel_id, sizeof(request.channel_id), "%s", qPrintable(channel));
            request.data = (uint8_t*)"Original"; request.data_len = 8;
            if (chat_core_submit_message(instance, &request)) return false;
            original = QByteArray((const char*)request.message_id, 32);
        }
        chat_event_set_handler(instance, [](UTUN_INSTANCE*, int type, const uint8_t* data, int len) { gui_bridge_post(type, data, len); });
        gui_bridge_set_msg_submitted_cb([](const uint8_t* data, int len) { if (sendHistory) sendHistory->onMessageSubmitted(data, len); });
        attach();
        if (durable && asyncReads) db.setAsyncReader(gui_bridge_db_read);
        openHistory();
        QElapsedTimer deadline; deadline.start();
        while (!editor()->isEnabled() && deadline.elapsed() < 3000) { pump(); QTest::qWait(1); }
        if (!editor()->isEnabled()) return false;
        pump();
        if (reply) input()->setReply(original, "Member", "Original");
        return true;
    }
};

static int newMessages;
static int inCore(std::function<int(UTUN_INSTANCE*)> operation) {
    auto* task = new std::packaged_task<int()>([operation] { return operation(gui_bridge_get_inst()); });
    auto result = task->get_future();
    gui_bridge_post_uasync_fn([](void* arg) {
        std::unique_ptr<std::packaged_task<int()>> work(static_cast<std::packaged_task<int()>*>(arg)); (*work)();
    }, task);
    if (result.wait_for(std::chrono::seconds(5)) != std::future_status::ready) qFatal("Edit test: core task timed out");
    return result.get();
}

template<class Result>
static Result inCoreAsync(std::function<void(UTUN_INSTANCE*, void (*)(void*, const Result*), void*)> operation) {
    std::promise<Result> completion;
    auto result = completion.get_future();
    inCore([&](UTUN_INSTANCE* inst) {
        operation(inst, [](void* arg, const Result* outcome) { static_cast<std::promise<Result>*>(arg)->set_value(*outcome); }, &completion);
        return 0;
    });
    if (result.wait_for(std::chrono::seconds(5)) != std::future_status::ready) qFatal("Edit test: database task timed out");
    return result.get();
}

class GroupEditTest : public QObject {
    Q_OBJECT
private slots:
    void videoHistoryNavigation() {
        if (QStandardPaths::findExecutable("ffmpeg").isEmpty()) QSKIP("Video fixture requires ffmpeg");
        SendCore core;
        QVERIFY(core.start(true, {}, true, false));
        const auto dir = core.databaseDirectory.filePath("media/" + core.channel);
        QVERIFY(QDir().mkpath(dir));
        const auto clip = dir + "/1.mp4";
        QCOMPARE(QProcess::execute("ffmpeg", {"-loglevel","error","-f","lavfi","-i","testsrc2=size=160x90:rate=25:duration=8",
                                               "-c:v","libx264","-preset","ultrafast",clip}), 0);
        sqlite3* db = core.instance->topo_sqlite_db;
        uint8_t ids[16]{1}, sigs[64]{2};
        media_index_result file{};
        file.num_blocks = 1; file.block_ids = ids; file.block_sigs = sigs;
        file.file_size = file.block_size = QFileInfo(clip).size();
        for (int n = 1; n <= 4; ++n) {
            const auto name = QString::number(n) + ".mp4";
            if (n > 1 && n != 3) QVERIFY(QFile::copy(clip, dir + "/" + name));
            file.media_id[0] = n;
            auto* manifest = attachment_manifest_format(qPrintable(name), name.size(), &file, 8000, 160, 90);
            QVERIFY(manifest);
            const auto sql = QStringLiteral(
                "INSERT INTO chat_messages SELECT group_id,x'%1',author_ed,created_at+%2,edited_at,author_seq,revision,"
                "json_object('ct','video/mp4','d','%3'),0 FROM chat_messages WHERE message_id=x'%4';"
                "INSERT INTO chat_message_local(group_id,message_id,local_attrs) VALUES(x'%5',x'%1',json_object('st','fl','fp','%6'))")
                .arg(QString::fromLatin1(QByteArray(32, char(n)).toHex())).arg(n).arg(QString::fromLatin1(manifest),
                    QString::fromLatin1(core.original.toHex()), core.channel, name);
            u_free(manifest);
            QCOMPARE(sqlite3_exec(db, qPrintable(sql), nullptr, nullptr, nullptr), SQLITE_OK);
        }
        VideoPlayerWindow player;
        VideoRemoteController remote(&player);
        bindVideoNavigation(&player, nullptr, &core.db); // История за пределами модели.
        auto* panel = player.controls();
        auto* engine = panel->engine();
        auto origin = std::make_shared<VideoSource>();
        origin->chat = origin->group = core.channel; origin->messageKey = QString::fromLatin1(QByteArray(32, 1).toHex());
        QSignalSpy opened(&player, &VideoPlayerWindow::fileOpened);
        QTimer pump;
        connect(&pump, &QTimer::timeout, &player, [&] { core.pump(); });
        pump.start(5);
        player.resize(760, 500);
        player.playFile(clip, origin);
        QTRY_COMPARE(opened.size(), 1);
        QTRY_VERIFY(!engine->currentFrame().isNull());
        auto* next = panel->findChild<QPushButton*>("next");
        auto* previous = panel->findChild<QPushButton*>("previous");
        auto* retry = panel->findChild<QPushButton*>("retryVideo");
        auto* skip = panel->findChild<QPushButton*>("skipVideo");
        QVERIFY(next && previous && retry && skip);
        QTRY_VERIFY(next->isVisible());
        const auto group = QByteArray::fromHex(core.channel.toLatin1());
        int seq = 0;
        auto command = [&](const QString& op, const QString& session = {}, int direction = 0) {
            const QJsonObject req{{"v", 1}, {"seq", ++seq}, {"session", session}, {"op", op}, {"value", direction}};
            const auto payload = QJsonDocument(req).toJson(QJsonDocument::Compact);
            return QJsonDocument::fromJson(remote.reply(group, QByteArray(32, 'p'), payload)).object();
        };
        auto session = command("state")["session"].toString();
        QVERIFY(command("adjacent", session, 1)["ok"].toBool());
        QTRY_COMPARE(opened.size(), 2);
        QCOMPARE(engine->filePath(), dir + "/2.mp4");
        QTRY_VERIFY(!engine->currentFrame().isNull());
        next->click(); // Нет локальной копии и источника в тестовом каталоге.
        QTRY_VERIFY(retry->isVisible() && skip->isVisible());
        QCOMPARE(opened.size(), 2); QVERIFY(!engine->currentFrame().isNull());
        QVERIFY(!engine->playRequested());
        retry->click();
        QVERIFY(!retry->isVisible());
        QTRY_VERIFY(retry->isVisible() && skip->isVisible());
        QCOMPARE(opened.size(), 2);
        skip->click();
        QTRY_COMPARE(opened.size(), 3);
        QCOMPARE(engine->filePath(), dir + "/4.mp4");
        session = command("state")["session"].toString();
        QVERIFY(command("adjacent", session, -1)["ok"].toBool());
        QVERIFY(command("adjacent", session, -1)["ok"].toBool()); // Шаг от ожидаемого 3.mp4.
        QTRY_COMPARE(opened.size(), 4);
        QCOMPARE(engine->filePath(), dir + "/2.mp4");
        next->click();
        player.requestClose();
        QTRY_VERIFY(!player.isVisible());
        QCOMPARE(opened.size(), 4);
    }

    void newGroupUsesSelectedInitialPolicy() {
        SendCore core;
        QVERIFY(core.start(false, {}, true));
        const auto current = QByteArray::fromHex(core.channel.toLatin1());
        unsigned flags = 0;
        QCOMPARE(admin_state_policy(core.db.m_db, reinterpret_cast<const uint8_t*>(current.constData()), &flags), SQLITE_OK);
        QCOMPARE(flags, unsigned(ADMIN_POLICY_VERIFIED_WRITE | ADMIN_POLICY_EDIT_OWN | ADMIN_POLICY_DELETE_OWN));

        CreateGroupDialog dialog;
        dialog.show();
        auto* type = dialog.findChild<QComboBox*>("newGroupType");
        auto* writers = dialog.findChild<QComboBox*>("newGroupWriters");
        auto* inviters = dialog.findChild<QComboBox*>("newGroupInviters");
        QVERIFY(type && writers && inviters && writers->isVisible() && inviters->isVisible());
        QCOMPARE(dialog.initialPolicy().allow_unverified_write, 0);
        QCOMPARE(dialog.initialPolicy().allow_verified_invite, 0);
        writers->setCurrentIndex(1);
        inviters->setCurrentIndex(1);
        type->setCurrentIndex(1);
        QVERIFY(!writers->isVisible() && !inviters->isVisible());
        QCOMPARE(dialog.initialPolicy().allow_unverified_write, 0);
        QCOMPARE(dialog.initialPolicy().allow_verified_invite, 0);
        type->setCurrentIndex(0);
        QVERIFY(writers->isVisible() && inviters->isVisible());
        QCOMPARE(dialog.initialPolicy().allow_unverified_write, 1);
        QCOMPARE(dialog.initialPolicy().allow_verified_invite, 1);

        chat_channel_result created{};
        chat_channel_create_auto_with_policy_submit(core.instance, "Selected permissions", "chat", dialog.initialPolicy(),
            [](void* value, const chat_channel_result* result) { *static_cast<chat_channel_result*>(value) = *result; }, &created);
        core.pump();
        QVERIFY(!created.status && created.committed);
        const auto group = QByteArray::fromHex(created.channel);
        QCOMPARE(admin_state_policy(core.db.m_db, reinterpret_cast<const uint8_t*>(group.constData()), &flags), SQLITE_OK);
        QCOMPARE(flags, unsigned(ADMIN_POLICY_VERIFIED_INVITE | ADMIN_POLICY_EDIT_OWN | ADMIN_POLICY_DELETE_OWN));
    }

    void verifiedOwnerCanCreatePollThroughDesktop() {
        SendCore core;
        QVERIFY(core.start(false, {}, true));
        core.history->show();
        auto* create = core.history->findChild<QPushButton*>("createPollButton");
        QVERIFY(create && create->isVisible());
        QTimer::singleShot(0, [] {
            auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget());
            if (!dialog) qFatal("Create poll dialog missing");
            const auto text = dialog->findChildren<QPlainTextEdit*>();
            if (text.size() != 2) qFatal("Create poll fields missing");
            text[0]->setPlainText("Question from the desktop");
            text[1]->setPlainText(QStringLiteral("Yes\nNo"));
            dialog->findChild<QDialogButtonBox*>()->button(QDialogButtonBox::Ok)->click();
        });
        create->click();
        core.pump();
        const auto messages = core.db.getMessages(core.channel);
        QCOMPARE(messages.size(), 1);
        QCOMPARE(messages.first().contentType, QString("poll"));
    }

    void composerShowsPostDenialAndRestoresDraftAfterVerification() {
        SendCore core;
        QVERIFY(core.start(true, {}, true));
        debug_set_category_level(DEBUG_CATEGORY_SYS, DEBUG_LEVEL_ERROR);
        gui_bridge_set_post_access_cb([](const char* channel, int size) {
            if (sendHistory) sendHistory->refreshPostAccess(QString::fromLatin1(channel, size));
        });
        const auto resetCallback = qScopeGuard([] { gui_bridge_set_post_access_cb(nullptr); });
        QTimer pump;
        connect(&pump, &QTimer::timeout, &pump, [&] { uasync_poll(core.ua, 0); });
        pump.start(1);
        core.history->show();
        QTRY_VERIFY_WITH_TIMEOUT(core.editor()->isEnabled(), 3000);
        core.editor()->setPlainText("Unsent draft");

        const QByteArray channel = core.channel.toLatin1(), groupId = QByteArray::fromHex(channel);
        const auto* group = reinterpret_cast<const uint8_t*>(groupId.constData());
        auto* db = core.instance->topo_sqlite_db;
        uint8_t seed[32];
        QCOMPARE(topo_node_sqlite_channel_get_priv(db, channel.constData(), seed), 0);
        const auto changeVerification = [&](int verified) {
            int changed = 0;
            QCOMPARE(sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
            QCOMPARE(admin_state_chat_member_flags_write(db, group, group, seed, core.instance->my_ed25519_pubkey,
                10, verified, -1, -1, &changed), SQLITE_OK);
            QVERIFY(changed);
            QCOMPARE(sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK);
            QCOMPARE(group_policy_refresh(core.instance, channel.constData()), 0);
        };

        changeVerification(0);
        auto* reason = core.input()->findChild<QLabel*>("composerWriteReason");
        QVERIFY(reason);
        QTRY_VERIFY_WITH_TIMEOUT(reason->isVisible() && !core.editor()->isEnabled(), 3000);
        QCOMPARE(reason->text(), QString("Only verified members can post."));
        QCOMPARE(core.editor()->toPlainText(), QString("Unsent draft"));
        QSignalSpy sends(core.input(), &InputBar::sendMessage);
        QVERIFY(core.send());
        QCOMPARE(sends.size(), 0);

        const auto original = core.db.getMessageByKey(core.channel, core.original);
        core.input()->editMessage(original.messageId, original.version, "Editable existing message");
        QVERIFY(core.editor()->isEnabled() && !reason->isVisible());
        core.input()->cancelEdit();
        QVERIFY(!core.editor()->isEnabled() && reason->isVisible());
        changeVerification(1);
        QTRY_VERIFY_WITH_TIMEOUT(core.editor()->isEnabled() && !reason->isVisible(), 3000);
        QCOMPARE(core.editor()->toPlainText(), QString("Unsent draft"));
    }

    void blockchainDiagnostics() {
        SendCore core;
        QVERIFY(core.start(true, {}, true));
        auto* inst = core.instance;
        auto* handle = inst->topo_sqlite_db;
        const auto channel = core.channel.toLatin1();
        const auto groupId = QByteArray::fromHex(channel);
        const auto* group = reinterpret_cast<const uint8_t*>(groupId.constData());
        const auto* member = inst->my_ed25519_pubkey;
        const QByteArray memberId(reinterpret_cast<const char*>(member), 32);
        unsigned char seed[32];
        QCOMPARE(topo_node_sqlite_channel_get_priv(handle, channel.constData(), seed), 0);
        unsigned flags = 0;
        QCOMPARE(admin_state_policy(handle, group, &flags), SQLITE_OK);
        QCOMPARE(sqlite3_exec(handle, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
        for (int i = 0; i < 69; ++i) {
            int changed = 0;
            flags ^= ADMIN_POLICY_VERIFIED_INVITE;
            QCOMPARE(admin_state_policy_write(handle, group, seed, uint64_t(100 - i / 2), flags, &changed), SQLITE_OK);
            QVERIFY(changed);
        }
        QCOMPARE(sqlite3_exec(handle, "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK);

        QWidget owner;
        QTimer timer;
        connect(&timer, &QTimer::timeout, &timer, [&] { uasync_poll(core.ua, 0); });
        timer.start(1);
        const auto choose = [](const QString& name) {
            QTimer::singleShot(0, [name] {
                auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                if (!menu) qFatal("Diagnostics context menu missing");
                auto* action = menu->findChild<QAction*>(name);
                if (!action) qFatal("Diagnostics action missing: %s", qPrintable(name));
                menu->setActiveAction(action);
                QTest::keyClick(menu, Qt::Key_Return);
            });
        };
        connect(core.history.data(), &MessageList::groupBlockchainRequested, &owner, [&](const QString& ch) {
            BlockchainWindow::open(&core.db, ch, {}, &owner);
        });
        core.history->resize(820, 550);
        core.history->show();
        auto* menuButton = core.history->findChild<QPushButton*>("groupMenuButton");
        QVERIFY(menuButton && menuButton->isVisible());
        choose(QStringLiteral("groupBlockchainAction"));
        menuButton->click();
        auto windows = owner.findChildren<QDialog*>("blockchainWindow");
        QCOMPARE(windows.size(), 1);
        auto* groupWindow = windows.first();
        auto* table = groupWindow->findChild<QTableView*>("blockchainRecords");
        auto* details = groupWindow->findChild<QPlainTextEdit*>("blockchainDetail");
        QVERIFY(table && details);
        QTRY_COMPARE(table->model()->rowCount(), 64);
        QCOMPARE(table->model()->index(0, 0).data().toLongLong(), 70);

        ChannelList channels(&core.db);
        channels.resize(360, 440);
        channels.show();
        channels.loadChannels();
        auto* groupList = channels.findChild<QListView*>();
        QVERIFY(groupList);
        QTRY_COMPARE(groupList->model()->rowCount(), 1);
        QSignalSpy groupContext(&channels, &ChannelList::groupBlockchainRequested);
        choose(QStringLiteral("groupBlockchainAction"));
        const QPoint groupRow = groupList->visualRect(groupList->model()->index(0, 0)).center();
        QVERIFY(QMetaObject::invokeMethod(groupList, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, groupRow)));
        QCOMPARE(groupContext.size(), 1);
        QCOMPARE(groupContext.first().first().toString(), core.channel);

        table->verticalScrollBar()->setValue(table->verticalScrollBar()->maximum());
        QTRY_COMPARE(table->model()->rowCount(), 70);
        groupWindow->findChild<QLineEdit*>("blockchainNumber")->setText("1");
        groupWindow->findChild<QPushButton*>("blockchainJump")->click();
        QTRY_COMPARE(table->model()->rowCount(), 1);
        QCOMPARE(table->model()->index(0, 0).data().toLongLong(), 1);
        QTRY_VERIFY(details->toPlainText().contains("Signed JSON"));
        auto* memberLink = groupWindow->findChild<QPushButton*>("blockchainOpenMember");
        QVERIFY(memberLink->isVisible());
        memberLink->click();
        QCOMPARE(owner.findChildren<QDialog*>("blockchainWindow").size(), 2);

        AccountList accounts(&core.db);
        connect(&accounts, &AccountList::memberBlockchainRequested, &owner, [&](const QString& ch, const QByteArray& ed) {
            QCOMPARE(ed, memberId);
            BlockchainWindow::open(&core.db, ch, ed, &owner);
        });
        accounts.setChannel(core.channel);
        uint8_t* members = nullptr;
        int count = 0;
        QCOMPARE(chat_core_get_member_list(inst, channel.constData(), &members, &count), 0);
        QVERIFY(count > 0);
        accounts.onMemberList(core.channel, count, members, count * CHAT_MEMBER_DISPLAY_SIZE);
        u_free(members);
        accounts.resize(400, 500);
        accounts.show();
        auto* list = accounts.findChild<QListView*>("memberItems");
        QVERIFY(list && list->model()->rowCount() == 1);
        list->setCurrentIndex(list->model()->index(0, 0));
        choose(QStringLiteral("memberBlockchainAction"));
        QContextMenuEvent menuEvent(QContextMenuEvent::Keyboard, QPoint(20, 20), list->viewport()->mapToGlobal(QPoint(20, 20)));
        QApplication::sendEvent(list->viewport(), &menuEvent);
        QCOMPARE(owner.findChildren<QDialog*>("blockchainWindow").size(), 3);
        auto* memberWindow = owner.findChildren<QDialog*>("blockchainWindow").last();
        auto* memberDetails = memberWindow->findChild<QPlainTextEdit*>("blockchainDetail");
        QTRY_VERIFY(memberDetails->toPlainText().contains("Original"));
        QTRY_VERIFY(memberDetails->toPlainText().contains("Block hash"));

        Blockchain::Page groupPage;
        QCOMPARE(Blockchain::readPage(core.db, {groupId, {}}, nullptr, 0, groupPage), SQLITE_OK);
        QByteArray oldWire(ADMIN_LOG_FRAME_MAX, '\0'), newWire(ADMIN_LOG_FRAME_MAX, '\0');
        size_t oldSize = size_t(oldWire.size()), newSize = 0;
        QCOMPARE(admin_log_get(handle, group, groupPage.head.seq, reinterpret_cast<uint8_t*>(oldWire.data()), &oldSize), SQLITE_OK);
        admin_log_frame oldFrame{reinterpret_cast<const uint8_t*>(oldWire.constData()), oldSize};
        admin_log_record record{};
        QCOMPARE(admin_log_decode(&oldFrame, group, &record), SQLITE_OK);
        auto* signedWire = reinterpret_cast<uint8_t*>(newWire.data());
        bool wins = false;
        for (unsigned stamp = 1; stamp < 10000 && !wins; ++stamp) {
            newSize = size_t(newWire.size());
            record.timestamp = stamp;
            QCOMPARE(admin_log_sign(&record, seed, signedWire, &newSize), SQLITE_OK);
            wins = memcmp(signedWire + newSize - 64, record.signature, 64) < 0;
        }
        QVERIFY(wins);
        int changed = 0;
        admin_log_frame replacement{signedWire, newSize};
        QCOMPARE(sqlite3_exec(handle, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
        QCOMPARE(admin_state_update(handle, group, groupPage.head.seq - 1, &replacement, 1, &changed), SQLITE_OK);
        QVERIFY(changed);
        QCOMPARE(sqlite3_exec(handle, "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK);
        Blockchain::Page older;
        QCOMPARE(Blockchain::readPage(core.db, {groupId, {}}, &groupPage.head, 6, older), SQLITE_OK);
        QVERIFY(older.changed);
        QVERIFY(older.rows.isEmpty());
        table->clearSelection();
        table->setCurrentIndex({});
        table->setCurrentIndex(table->model()->index(0, 0));
        QTRY_VERIFY(groupWindow->findChild<QLabel*>("blockchainStatus")->text().contains("Blockchain changed"));

        uint8_t guestX[32], guestXPrivate[32], guest[32], guestSeed[32];
        QCOMPARE(sc_identity_generate(guestX, guestXPrivate, guest, guestSeed), SC_OK);
        admin_join_consent consent{1, {}};
        QCOMPARE(admin_join_consent_sign(group, group, guest, guestSeed, &consent), SQLITE_OK);
        struct admin_log_head join{};
        struct member_log_head cutoff{};
        QCOMPARE(sqlite3_exec(handle, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
        QCOMPARE(admin_state_join_write(handle, group, group, seed, guest, &consent, 200, &join, &changed), SQLITE_OK);
        QCOMPARE(admin_state_exclude_write(handle, group, group, seed, guest, 200, join.signature, &cutoff, &changed), SQLITE_OK);
        QCOMPARE(sqlite3_exec(handle, "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK);
        groupWindow->findChild<QPushButton*>("blockchainRefresh")->click();
        QTRY_COMPARE(table->model()->index(0, 2).data().toString(), QString("Member removed"));
        QTRY_VERIFY(memberLink->isVisible());
        memberLink->click();
        QCOMPARE(owner.findChildren<QDialog*>("blockchainWindow").size(), 4);
        auto* formerMember = owner.findChildren<QDialog*>("blockchainWindow").last();
        QTRY_VERIFY(formerMember->findChild<QLabel*>("blockchainStatus")->text().contains("No records"));
        QVERIFY(formerMember->findChild<QLabel*>("blockchainStatus")->isVisible());

        BlockchainWindow::open(&core.db, core.channel, QByteArray(32, '\x7f'), &owner);
        auto* empty = owner.findChildren<QDialog*>("blockchainWindow").last();
        QTRY_VERIFY(empty->findChild<QLabel*>("blockchainStatus")->text().contains("No records"));
        empty->findChild<QPushButton*>("blockchainRefresh")->click();
        QPointer<QDialog> closed = empty;
        empty->close();
        QTRY_VERIFY(closed.isNull());
    }

    void blockchainEvidence_data() {
        QTest::addColumn<bool>("timeViolation");
        QTest::newRow("fork") << false;
        QTest::newRow("timestamp") << true;
    }

    void blockchainEvidence() {
        QFETCH(bool, timeViolation);
        SendCore core;
        QVERIFY(core.start(true, {}, true));
        auto* inst = core.instance;
        auto* db = inst->topo_sqlite_db;
        const auto channel = core.channel.toLatin1();
        const auto* author = inst->my_ed25519_pubkey;
        const auto* seed = inst->my_ed25519_privkey;
        const Blockchain::Target member{QByteArray::fromHex(channel), QByteArray(reinterpret_cast<const char*>(author), 32)};
        Blockchain::Page before;
        QCOMPARE(Blockchain::readPage(core.db, member, nullptr, 0, before), SQLITE_OK);
        struct member_log_head parent{};
        QCOMPARE(member_log_head(db, channel.constData(), author, &parent), 0);
        QVERIFY(parent.seq > 0);
        uint8_t first[MEMBER_LOG_WIRE_MAX], second[MEMBER_LOG_WIRE_MAX];
        size_t firstSize = sizeof(first), secondSize = sizeof(second);
        uint8_t body[] = {CL_FEEDBACK, CHAT_FEEDBACK_REACTION}; // Пустое состояние реакции.
        const auto* scope = reinterpret_cast<const uint8_t*>(core.original.constData());
        member_log_record a{}, b{};
        QCOMPARE(sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr), SQLITE_OK);
        QCOMPARE(member_log_make(db, channel.constData(), author, parent.time_us + 1, scope, scope, body, sizeof(body), seed, &a), 0);
        QCOMPARE(member_log_make(db, channel.constData(), author, parent.time_us + 2, scope, scope, body, sizeof(body), seed, &b), 0);
        QCOMPARE(member_log_accept(db, &a, author, [](void*, const member_log_record*) { return 0; }, nullptr), 1);
        if (timeViolation) {
            QCOMPARE(member_log_get(db, channel.constData(), author, parent.seq, first, &firstSize), 1);
            b.time_us = parent.time_us;
        } else {
            QCOMPARE(member_log_encode(&a, first, &firstSize), 0);
        }
        QCOMPARE(member_log_encode(&b, second, &secondSize), 0);
        if (timeViolation) {
            uint8_t hash[32];
            QCOMPARE(EVP_Digest(second, secondSize - 64, hash, nullptr, EVP_sha256(), nullptr), 1);
            QCOMPARE(sc_ed25519_sign(seed, hash, sizeof(hash), second + secondSize - 64), SC_OK);
        }
        QCOMPARE(member_log_prove(db, channel.constData(), author, first, firstSize, second, secondSize), 1);
        QCOMPARE(sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr), SQLITE_OK);
        Blockchain::Page after;
        QCOMPARE(Blockchain::readPage(core.db, member, &before.head, 1, after), SQLITE_OK);
        QVERIFY(after.changed);
        QCOMPARE(Blockchain::readPage(core.db, member, nullptr, 0, after), SQLITE_OK);
        QCOMPARE(after.head.invalidFrom, qint64(parent.seq + 1));
        QCOMPARE(after.head.proofKind, int(timeViolation ? ADMIN_LOG_PROOF_TIME : ADMIN_LOG_PROOF_FORK));
        QVERIFY(after.rows.first().invalid);
        QVERIFY(!after.rows.at(1).invalid);
        QCOMPARE(after.rows.first().action, QString("Reaction removed"));
    }

    void kanbanVideoButtonPinsSelectedCard() {
        SendCore core; QVERIFY(core.start()); QVERIFY(!kanban_service_start(core.instance));
        debug_set_category_level(DEBUG_CATEGORY_KANBAN, DEBUG_LEVEL_INFO);
        quint64 id = group_core_create_auto(core.instance, "Video board", "kanban"); QVERIFY(id);
        QString group = QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id)); char* result = nullptr;
        QVERIFY(!kanban_snapshot(core.instance,qPrintable(group),&result));
        auto columns = QJsonDocument::fromJson(result).object()["columns"].toArray(); u_free(result); QVERIFY(!columns.isEmpty());
        QStringList cards;
        for (const QString& title : {QStringLiteral("Original card"),QStringLiteral("Other card")}) {
            auto command = QJsonDocument(QJsonObject{{"action","card_create"},{"column",columns[0].toObject()["id"]},{"text",title}})
                .toJson(QJsonDocument::Compact);
            QVERIFY(!kanban_command(core.instance,qPrintable(group),command.constData(),&result));
            cards.append(QJsonDocument::fromJson(result).object()["id"].toString()); u_free(result);
        }
        KanbanView view(nullptr,&core.db); view.resize(1100,600); view.show(); view.setGroup(group); view.setVideoRecordingEnabled(true);
        auto pump = [&] { for (int i = 0; i < 12; ++i) core.pump(); }; pump();
        QListWidget* list = nullptr;
        for (auto* candidate : view.findChildren<QListWidget*>()) if (candidate->count() == 2) list = candidate;
        QVERIFY(list);
        auto selectCard = [&](const QString& card) {
            for (int i = 0; i < list->count(); ++i) if (list->item(i)->data(Qt::UserRole).toString() == card) list->setCurrentItem(list->item(i));
            pump();
        };
        selectCard(cards[0]);
        auto* composer = view.detailsPanel()->findChild<InputBar*>("kanbanComposer"); QVERIFY(composer);
        auto* button = composer->findChild<QPushButton*>("recordVideoButton"); QVERIFY(button && button->isEnabled());
        QSignalSpy requested(&view,&KanbanView::videoRecordingRequested); button->click(); QCOMPARE(requested.size(),1);
        QCOMPARE(requested[0][0].toString(),group); QCOMPARE(requested[0][1].toString(),cards[0]);
        QCOMPARE(requested[0][2].toString(),QString("Original card"));
        selectCard(cards[1]); QCOMPARE(requested[0][1].toString(),cards[0]);
        button->click(); QCOMPARE(requested.size(),2); QCOMPARE(requested[1][1].toString(),cards[1]);
        view.setVideoRecordingEnabled(false); QVERIFY(!button->isEnabled());
    }
    void kanbanPaletteKeepsCursorWithWindowMouseEvents() {
        SendCore core; QVERIFY(core.start()); QVERIFY(!kanban_service_start(core.instance));
        debug_set_category_level(DEBUG_CATEGORY_KANBAN, DEBUG_LEVEL_DEBUG);
        quint64 id = group_core_create_auto(core.instance, "Palette focus", "kanban"); QVERIFY(id);
        KanbanView view; view.resize(1100, 600); view.show(); view.setGroup(QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id)));
        QVERIFY(QTest::qWaitForWindowExposed(&view));
        view.windowHandle()->requestActivate(); QVERIFY(QTest::qWaitForWindowActive(&view));
        auto pump = [&] { for (int i = 0; i < 12; i++) core.pump(); }; pump();
        auto* list = dynamic_cast<CardList*>(view.findChildren<QListWidget*>().first()); QVERIFY(list);
        QTest::mouseClick(view.windowHandle(), Qt::LeftButton, Qt::NoModifier, list->viewport()->mapTo(&view, list->newCardRect().center()));
        pump(); auto* text = view.findChild<QTextEdit*>("kanbanInlineText"); QVERIFY(text && text->hasFocus());
        text->setPlainText("Keep editing"); QTextCursor cursor = text->textCursor(); cursor.setPosition(4); text->setTextCursor(cursor);
        auto* inlineCard = view.findChild<QWidget*>("kanbanInlineEditor"); auto* bubble = inlineCard->findChild<QWidget*>("kanbanEditBubble");
        auto* blue = view.findChild<QPushButton*>("kanbanColor_8"); QVERIFY(blue && blue->isVisible());
        QRect blueRect(blue->mapTo(inlineCard, QPoint()), blue->size());
        QVERIFY(blueRect.top() > kanbanBubble(bubble->geometry()).bottom());
        QVERIFY(kanbanSelection(kanbanBubble(inlineCard->rect())).contains(blueRect));
        QPointer<QTextEdit> retained(text);
        QTest::mousePress(view.windowHandle(), Qt::LeftButton, Qt::NoModifier, blue->mapTo(&view, blue->rect().center()));
        pump(); QVERIFY(retained && retained->isVisible()); QVERIFY(!retained->isReadOnly());
        QTest::mouseRelease(view.windowHandle(), Qt::LeftButton, Qt::NoModifier, blue->mapTo(&view, blue->rect().center()));
        pump(); QVERIFY(retained && retained->isVisible()); QVERIFY(blue->isChecked()); QVERIFY(retained->hasFocus());
        QCOMPARE(retained->textCursor().position(), 4);
        for (int position : {1, 8, 3}) {
            QPoint point = retained->viewport()->mapTo(&view, QPoint(retained->fontMetrics().horizontalAdvance(retained->toPlainText().left(position)),
                retained->fontMetrics().height() / 2));
            QTest::mousePress(view.windowHandle(), Qt::LeftButton, Qt::NoModifier, point); pump();
            QVERIFY(retained && retained->isVisible() && !retained->isReadOnly());
            QTest::mouseRelease(view.windowHandle(), Qt::LeftButton, Qt::NoModifier, point); pump();
            QVERIFY(retained && retained->isVisible() && retained->hasFocus()); QCOMPARE(retained->textCursor().position(), position);
        }
        QTest::keyClicks(retained, "!"); QCOMPARE(retained->toPlainText(), QStringLiteral("Kee!p editing"));
        char* board = nullptr; QVERIFY(!kanban_snapshot(core.instance, qPrintable(QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id))), &board));
        QCOMPARE(QJsonDocument::fromJson(board).object()["cards"].toArray().size(), 0); u_free(board);
        if (qEnvironmentVariableIsSet("UTUN_KANBAN_PREVIEW")) QVERIFY(view.grab().save(qEnvironmentVariable("UTUN_KANBAN_PREVIEW") + ".palette.png"));
        QTest::mouseClick(view.windowHandle(), Qt::LeftButton, Qt::NoModifier, QPoint(view.width() - 20, view.height() - 20)); pump();
        QVERIFY(!retained || !retained->isVisible());
        QVERIFY(!kanban_snapshot(core.instance, qPrintable(QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id))), &board));
        auto cards = QJsonDocument::fromJson(board).object()["cards"].toArray(); u_free(board); QCOMPARE(cards.size(), 1);
        QCOMPARE(cards[0].toObject()["color"].toString(), QStringLiteral("#547ddb"));
        QCOMPARE(cards[0].toObject()["text"].toString(), QStringLiteral("Kee!p editing"));
    }
    void kanbanInlineSavesOnFocusLossAndKeepsDraftOnFailure() {
        SendCore core; QVERIFY(core.start()); QVERIFY(!kanban_service_start(core.instance));
        quint64 id = group_core_create_auto(core.instance, "Board", "kanban"); QVERIFY(id);
        KanbanView view; view.resize(1100, 600); view.show(); view.setGroup(QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id)));
        auto pump = [&] { for (int i = 0; i < 12; i++) core.pump(); };
        auto textEditor = [&]() -> QTextEdit* {
            for (auto* text : view.findChildren<QTextEdit*>("kanbanInlineText")) if (text->isVisible()) return text;
            return nullptr;
        };
        auto count = [&]() {
            sqlite3_stmt* st = nullptr;
            if (sqlite3_prepare_v2(core.instance->topo_sqlite_db, "SELECT count(*) FROM kanban_ops WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1)", -1, &st, nullptr) != SQLITE_OK) return -1;
            sqlite3_bind_text(st, 1, qPrintable(QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id))), -1, SQLITE_TRANSIENT);
            int rows = sqlite3_step(st) == SQLITE_ROW ? sqlite3_column_int(st, 0) : -1; sqlite3_finalize(st); return rows;
        };
        pump(); QCOMPARE(view.findChildren<QListWidget*>().size(), 3);
        auto* list = dynamic_cast<CardList*>(view.findChildren<QListWidget*>().first()); QVERIFY(list);
        QPoint cue = list->newCardRect().center(); QTest::mouseMove(list->viewport(), cue); QTest::mouseClick(list->viewport(), Qt::LeftButton, Qt::NoModifier, cue);
        pump(); auto* text = textEditor(); QVERIFY(text && text->hasFocus()); QCOMPARE(count(), 0);
        text->setPlainText("0123456789"); pump(); QCOMPARE(count(), 0);
        auto* inlineCard = view.findChild<QWidget*>("kanbanInlineEditor"); auto* palette = inlineCard->findChild<QWidget*>("kanbanPalette"); QVERIFY(palette);
        QCOMPARE(palette->findChildren<QPushButton*>().size(), 12);
        auto* blue = palette->findChild<QPushButton*>("kanbanColor_8"); QVERIFY(blue); QTest::mouseClick(blue, Qt::LeftButton); pump();
        QVERIFY(blue->isChecked()); QCOMPARE(count(), 0); QVERIFY(textEditor() == text);
        if (qEnvironmentVariableIsSet("UTUN_KANBAN_PREVIEW")) QVERIFY(view.grab().save(qEnvironmentVariable("UTUN_KANBAN_PREVIEW") + ".editing.png"));
        view.setFocus(); pump(); QVERIFY(!textEditor()); QCOMPARE(count(), 1);
        list = dynamic_cast<CardList*>(view.findChildren<QListWidget*>().first()); QVERIFY(list && list->count() == 1);
        int normalHeight = list->visualItemRect(list->item(0)).height();
        QPoint point = list->visualItemRect(list->item(0)).topLeft() + QPoint(16 + list->fontMetrics().horizontalAdvance("01234") + 1, 13 + list->fontMetrics().height() / 2);
        QTest::mouseClick(list->viewport(), Qt::LeftButton, Qt::NoModifier, point); pump(); text = textEditor(); QVERIFY(text);
        QCOMPARE(text->textCursor().position(), 5); QVERIFY(list->visualItemRect(list->item(0)).height() > normalHeight);
        text->setPlainText("Edited draft"); inlineCard = view.findChild<QWidget*>("kanbanInlineEditor"); palette = inlineCard->findChild<QWidget*>("kanbanPalette");
        blue = palette->findChild<QPushButton*>("kanbanColor_8"); QVERIFY(blue && blue->isChecked());
        QVERIFY(sqlite3_exec(core.instance->topo_sqlite_db, "CREATE TEMP TRIGGER reject_board_edit BEFORE INSERT ON kanban_ops"
            " WHEN NEW.action=2 BEGIN SELECT RAISE(ABORT,'injected editor failure'); END", nullptr, nullptr, nullptr) == SQLITE_OK);
        view.setFocus(); pump(); QVERIFY(textEditor() == text); QVERIFY(!text->isReadOnly()); QCOMPARE(text->toPlainText(), QStringLiteral("Edited draft"));
        QVERIFY(blue->isChecked() && blue->isEnabled()); auto* error = inlineCard->findChild<QLabel*>("kanbanEditError"); QVERIFY(error && !error->text().isEmpty());
        QCOMPARE(count(), 1); QVERIFY(sqlite3_exec(core.instance->topo_sqlite_db, "DROP TRIGGER reject_board_edit", nullptr, nullptr, nullptr) == SQLITE_OK);
        text->setFocus(); view.setFocus(); pump(); QVERIFY(!textEditor()); QCOMPARE(count(), 2);
        char* board = nullptr; QVERIFY(!kanban_snapshot(core.instance, qPrintable(QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id))), &board));
        QVERIFY(board && strstr(board, "Edited draft") && strstr(board, "\"color\":\"#547ddb\"")); u_free(board);
        list = dynamic_cast<CardList*>(view.findChildren<QListWidget*>().first());
        QTest::mouseClick(list->viewport(), Qt::LeftButton, Qt::NoModifier, list->newCardRect().center()); pump(); QVERIFY(textEditor());
        view.setFocus(); pump(); QCOMPARE(count(), 2); QVERIFY(!textEditor());
        list = dynamic_cast<CardList*>(view.findChildren<QListWidget*>().first());
        QTest::mouseClick(list->viewport(), Qt::LeftButton, Qt::NoModifier, list->visualItemRect(list->item(0)).center()); pump();
        text = textEditor(); QVERIFY(text); text->setPlainText("Saved before shutdown");
        view.finishEditing(); pump(); QCOMPARE(count(), 3); QVERIFY(!textEditor());
        if (qEnvironmentVariableIsSet("UTUN_KANBAN_PREVIEW")) QVERIFY(view.grab().save(qEnvironmentVariable("UTUN_KANBAN_PREVIEW")));
    }
    void kanbanInlineSwitchesCardsAfterPressWhileSaveIsPending() {
        SendCore core; QVERIFY(core.start()); QVERIFY(!kanban_service_start(core.instance));
        quint64 id = group_core_create_auto(core.instance, "Switch editors", "kanban"); QVERIFY(id);
        KanbanView view; view.resize(1100, 600); view.show(); view.setGroup(QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id)));
        auto pump = [&] { for (int i = 0; i < 12; i++) core.pump(); }; pump();
        auto lists = view.findChildren<QListWidget*>(); auto* first = dynamic_cast<CardList*>(lists[0]); auto* second = dynamic_cast<CardList*>(lists[1]);
        QVERIFY(first && second); QTest::mouseClick(first->viewport(), Qt::LeftButton, Qt::NoModifier, first->newCardRect().center()); pump();
        QTextEdit* text = nullptr; for (auto* edit : view.findChildren<QTextEdit*>("kanbanInlineText")) if (edit->isVisible()) text = edit;
        QVERIFY(text); text->setPlainText("First card");
        second = dynamic_cast<CardList*>(view.findChildren<QListWidget*>()[1]); QPointer<CardList> retained(second); QPoint target = second->newCardRect().center();
        QTest::mousePress(second->viewport(), Qt::LeftButton, Qt::NoModifier, target); pump(); QVERIFY(retained);
        QTest::mouseRelease(second->viewport(), Qt::LeftButton, Qt::NoModifier, target); pump();
        text = nullptr; for (auto* edit : view.findChildren<QTextEdit*>("kanbanInlineText")) if (edit->isVisible()) text = edit;
        QVERIFY(text); text->setPlainText("Second card"); view.setFocus(); pump();
        char* board = nullptr; QVERIFY(!kanban_snapshot(core.instance, qPrintable(QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id))), &board));
        QVERIFY(board && strstr(board, "First card") && strstr(board, "Second card")); u_free(board);
    }
    void kanbanColumnWidthsAreLocalAndPersistent() {
        SendCore core; QVERIFY(core.start()); QVERIFY(!kanban_service_start(core.instance));
        quint64 id = group_core_create_auto(core.instance, "Widths", "kanban"); QVERIFY(id);
        auto view = std::make_unique<KanbanView>(nullptr, &core.db); view->resize(1100, 600); view->show(); view->setGroup(QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id)));
        auto pump = [&] { for (int i = 0; i < 12; i++) core.pump(); }; pump();
        auto* grip = view->findChild<QWidget*>("kanbanColumnGrip"); QVERIFY(grip);
        QList<QWidget*> panes;
        for (auto* widget : view->findChildren<QWidget*>()) if (widget->objectName().startsWith("kanbanColumn_")) panes.append(widget);
        QCOMPARE(panes.size(), 3); QWidget* pane = panes.front(); int initial = pane->width(); QString name = pane->objectName();
        auto point = grip->rect().center(); QTest::mousePress(grip, Qt::LeftButton, Qt::NoModifier, point);
        QTest::mouseMove(grip, point + QPoint(80, 0)); QTest::mouseRelease(grip, Qt::LeftButton, Qt::NoModifier, point); pump();
        QCOMPARE(pane->width(), initial + 80);
        view.reset(); view = std::make_unique<KanbanView>(nullptr, &core.db); view->setGroup(QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id))); pump();
        auto* restored = view->findChild<QWidget*>(name); QVERIFY(restored); QCOMPARE(restored->width(), initial + 80);
        sqlite3_stmt* st = nullptr;
        QCOMPARE(sqlite3_prepare_v2(core.instance->topo_sqlite_db, "SELECT count(*) FROM kanban_ops WHERE group_id=(SELECT ed25519_pubkey FROM channels WHERE channel_id=?1)", -1, &st, nullptr), SQLITE_OK);
        QCOMPARE(sqlite3_bind_text(st, 1, qPrintable(QString::fromLatin1(topo_groups_channel(core.instance->topo_groups, id))), -1, SQLITE_TRANSIENT), SQLITE_OK);
        QCOMPARE(sqlite3_step(st), SQLITE_ROW); QCOMPARE(sqlite3_column_int(st, 0), 0); QCOMPARE(sqlite3_finalize(st), SQLITE_OK);
        grip = view->findChild<QWidget*>("kanbanColumnGrip"); QVERIFY(grip);
        QTest::mousePress(grip, Qt::LeftButton, Qt::NoModifier, grip->rect().center()); view.reset(); pump();
    }
    void streamButtonExplicitListAndClickOpensAll() {
        SendCore core; QVERIFY(core.start()); auto* history = core.history.data();
        debug_set_category_level(DEBUG_CATEGORY_STREAM, DEBUG_LEVEL_DEBUG);
        history->resize(800, 420); history->show(); QApplication::processEvents();
        auto* button = history->findChild<QPushButton*>("streamButton");
        auto* listen = history->findChild<QPushButton*>("mp3ListenerButton");
        auto* separator = history->findChild<QWidget*>("optionalActionsSeparator");
        auto* camera = history->findChild<QPushButton*>("streamPublishButton");
        QVERIFY(listen && separator && camera && listen->isHidden() && separator->isHidden());
        const QRect cameraPosition = camera->geometry();
        history->setMp3ListenersAvailable(true); QApplication::processEvents();
        QVERIFY(listen->isVisible() && separator->isVisible());
        QCOMPARE(separator->size(), QSize(1, 21));
        QVERIFY(listen->geometry().right() < separator->x() && separator->geometry().right() < camera->x());
        QCOMPARE(camera->geometry(), cameraPosition);
        auto* menu = history->findChild<QMenu*>("streamSourceMenu"); QVERIFY(button && menu && button->isHidden());
        auto snapshot = [&](const QJsonArray& sources) {
            QByteArray event = QByteArray::fromHex(core.channel.toLatin1()); event.append(char(1));
            event.append(QJsonDocument(sources).toJson(QJsonDocument::Compact));
            history->onStreamSources(reinterpret_cast<const uint8_t*>(event.constData()), event.size());
        };
        const QByteArray aliceKey(32, '\x11'), bobKey(32, '\x12'), selfKey(32, '\x13');
        const QJsonArray sources{
            QJsonObject{{"id", QString::fromLatin1(aliceKey.toHex())}, {"epoch", "a1"}, {"name", "Alice"}},
            QJsonObject{{"id", QString::fromLatin1(bobKey.toHex())}, {"epoch", "b2"}, {"name", "Bob"}},
            QJsonObject{{"id", QString::fromLatin1(selfKey.toHex())}, {"epoch", "c3"}, {"name", "Self"}, {"self", 1}}};
        snapshot(sources); QApplication::processEvents(); QVERIFY(button->isVisible());
        QVERIFY(listen->geometry().right() < button->x() && button->geometry().right() < separator->x());
        QCOMPARE(camera->geometry(), cameraPosition);
        history->setMp3ListenersAvailable(false); QApplication::processEvents();
        QVERIFY(listen->isHidden() && separator->isVisible());
        QCOMPARE(camera->geometry(), cameraPosition);
        QSignalSpy all(history, &MessageList::allStreamsRequested), one(history, &MessageList::streamRequested);
        const QPoint point = button->rect().center();
        QEnterEvent enter(point, button->mapTo(history->window(), point), button->mapToGlobal(point));
        QApplication::sendEvent(button, &enter); QTest::qWait(550);
        QVERIFY(!menu->isVisible()); QCOMPARE(all.size(), 0); QCOMPARE(one.size(), 0);
        auto openList = [&] { QTest::mouseClick(button, Qt::RightButton); };
        openList(); QTRY_VERIFY(menu->isVisible()); QCOMPARE(menu->actions().size(), 2);
        QCOMPARE(all.size(), 0); QCOMPARE(one.size(), 0);
        QVERIFY(menu->pos().y() >= button->mapToGlobal(QPoint(0, button->height())).y());
        auto* alice = menu->actions().front(); QVERIFY(alice->text().contains("Alice"));
        QTest::mouseClick(menu, Qt::LeftButton, Qt::NoModifier, menu->actionGeometry(alice).center());
        QCOMPARE(one.size(), 1); QCOMPARE(one.last()[0].toString(), core.channel);
        QCOMPARE(one.last()[1].toByteArray(), aliceKey); QCOMPARE(one.last()[2].toULongLong(), quint64(0xa1));
        QCOMPARE(all.size(), 0); QVERIFY(!menu->isVisible());
        openList(); QTRY_VERIFY(menu->isVisible());
        // Открытое меню удерживает мышь: нажатие над самой кнопкой всё равно открывает все, ровно один раз.
        QTest::mouseClick(menu, Qt::LeftButton, Qt::NoModifier, menu->mapFromGlobal(button->mapToGlobal(button->rect().center())));
        QCOMPARE(all.size(), 1); QCOMPARE(all.last()[0].toString(), core.channel);
        QCOMPARE(one.size(), 1); QVERIFY(!menu->isVisible());
        QTest::mouseClick(button, Qt::LeftButton); QCOMPARE(all.size(), 2);
        QTest::mouseClick(button, Qt::RightButton); QTRY_VERIFY(menu->isVisible()); QCOMPARE(all.size(), 2);
        const QPoint anchor = menu->mapFromGlobal(button->mapToGlobal(button->rect().center()));
        QTest::mouseClick(menu, Qt::RightButton, Qt::NoModifier, anchor); QVERIFY(menu->isVisible()); QCOMPARE(all.size(), 2);
        QTest::keyClick(menu, Qt::Key_Escape);
        // Сенсорное удержание: первое отпускание не выбирает пункт и не открывает всё.
        QTest::mousePress(button, Qt::LeftButton); QTest::qWait(550); QTRY_VERIFY(menu->isVisible());
        QTest::mouseRelease(menu, Qt::LeftButton, Qt::NoModifier, anchor);
        QCOMPARE(all.size(), 2); QCOMPARE(one.size(), 1); QVERIFY(menu->isVisible() && !button->isDown());
        // То же удержание, когда список уже открыт и мышью владеет popup.
        QTest::mousePress(menu, Qt::LeftButton, Qt::NoModifier, anchor); QTest::qWait(550);
        QTest::mouseRelease(menu, Qt::LeftButton, Qt::NoModifier, anchor);
        QCOMPARE(all.size(), 2); QVERIFY(menu->isVisible());
        QTest::keyClick(menu, Qt::Key_Escape);
        QTest::keyClick(button, Qt::Key_Down); QTRY_VERIFY(menu->isVisible());
        QTest::keyClick(menu, Qt::Key_Escape); QVERIFY(!menu->isVisible());
        openList(); QTRY_VERIFY(menu->isVisible()); snapshot(sources); QVERIFY(menu->isVisible());
        auto* oldSelection = menu->actions().front();
        snapshot(QJsonArray{sources[1]}); QVERIFY(!menu->isVisible());
        oldSelection->trigger(); QCOMPARE(one.size(), 1); // Источник, исчезнувший из свежего снимка, не открывается.
        openList(); QTRY_VERIFY(menu->isVisible()); QCOMPARE(menu->actions().size(), 1);
        oldSelection = menu->actions().front(); history->loadChannel(QString());
        QVERIFY(!menu->isVisible() && button->isHidden() && separator->isHidden()); oldSelection->trigger(); QCOMPARE(one.size(), 1);
    }
    void headerActionsStartManagePollAndOpenOwnFiles() {
        SendCore core; QVERIFY(core.start()); auto* history = core.history.data();
        history->resize(700, 420); history->show(); QApplication::processEvents();
        auto* publish = history->findChild<QPushButton*>("streamPublishButton");
        auto* radio = history->findChild<QPushButton*>("radioButton");
        auto* separator = history->findChild<QWidget*>("radioSeparator");
        auto* poll = history->findChild<QPushButton*>("createPollButton");
        auto* ownFiles = history->findChild<QPushButton*>("ownFilesButton");
        QVERIFY(publish && radio && poll && ownFiles);
        for (auto* button : {publish, radio, poll, ownFiles}) { QVERIFY(button->isVisible()); QVERIFY(!button->icon().isNull()); }
        QVERIFY(radio->text().isEmpty() && !radio->accessibleName().isEmpty() && !radio->toolTip().isEmpty());
        QCOMPARE(radio->width(),poll->width());
        QCOMPARE(radio->geometry().center().y(),poll->geometry().center().y());
        QCOMPARE(radio->parentWidget()->height(),72);
        QVERIFY(radio->isCheckable());
        const auto radioOff = radio->icon().pixmap(radio->iconSize(),QIcon::Normal,QIcon::Off);
        const auto radioOn = radio->icon().pixmap(radio->iconSize(),QIcon::Normal,QIcon::On);
        QVERIFY(radioOff.toImage() != radioOn.toImage());
        const auto preview = qEnvironmentVariable("UTUN_TEST_RADIO_HEADER");
        if (!preview.isEmpty()) {
            QVERIFY(radio->parentWidget()->grab().save(preview + ".png"));
            QSignalBlocker block(radio);
            radio->setChecked(true);
            QVERIFY(radio->parentWidget()->grab().save(preview + "-active.png"));
            radio->setChecked(false);
        }
        QVERIFY(publish->geometry().right() < radio->geometry().left());
        QVERIFY(separator && separator->isVisible());
        QCOMPARE(separator->size(), QSize(1, 21));
        QVERIFY(radio->geometry().right() < separator->geometry().left());
        QVERIFY(separator->geometry().right() < poll->geometry().left());
        QVERIFY(qAbs(separator->geometry().center().y() - radio->geometry().center().y()) <= 1);
        QVERIFY(poll->geometry().right() < ownFiles->geometry().left());
        QSignalSpy streams(history, &MessageList::streamPublishRequested), files(history, &MessageList::ownFilesRequested);
        const auto normal = publish->icon().pixmap(24).toImage();
        QTest::mouseClick(publish, Qt::LeftButton); QCOMPARE(streams.size(), 1);
        QCOMPARE(streams.last()[0].toString(), core.channel);
        // Своя трансляция может идти в другом канале: кнопка открывает именно её управление.
        const QString activeGroup(64, 'd'); history->setStreamPublisherGroup(activeGroup);
        const auto active = publish->icon().pixmap(24).toImage(); QVERIFY(active != normal);
        auto* viewers = publish->findChild<QLabel*>("streamViewerBadge"); QVERIFY(viewers); QVERIFY(viewers->isHidden());
        history->setStreamPublisherViewers(activeGroup, 1); QVERIFY(viewers->isVisible()); QCOMPARE(viewers->text(), QStringLiteral("1"));
        const int oneDigitWidth = viewers->width();
        history->setStreamPublisherViewers(activeGroup, 123); QCOMPARE(viewers->text(), QStringLiteral("123"));
        QVERIFY(viewers->width() > oneDigitWidth); QVERIFY(publish->rect().contains(viewers->geometry()));
        history->setStreamPublisherGroup(activeGroup); QCOMPARE(viewers->text(), QStringLiteral("123"));
        history->setStreamPublisherViewers(core.channel, 5); QCOMPARE(viewers->text(), QStringLiteral("123"));
        const QString screenshot = qEnvironmentVariable("UTUN_TEST_STREAM_VIEWERS_SCREENSHOT");
        if (!screenshot.isEmpty()) QVERIFY(publish->grab().save(screenshot));
        QTest::mouseClick(publish, Qt::LeftButton); QCOMPARE(streams.size(), 2);
        QCOMPARE(streams.last()[0].toString(), activeGroup);
        QTest::mouseClick(publish, Qt::LeftButton, Qt::NoModifier, viewers->geometry().center()); QCOMPARE(streams.size(), 3);
        history->setStreamPublisherViewers(activeGroup, 0); QVERIFY(viewers->isHidden());
        history->setStreamPublisherViewers(activeGroup, 5); QVERIFY(viewers->isVisible());
        QPalette palette = history->palette(); palette.setColor(QPalette::ButtonText, QColor("#abcdef")); history->setPalette(palette);
        QCOMPARE(publish->icon().pixmap(24).toImage(), active);
        history->setStreamPublisherGroup({}); QVERIFY(publish->isVisible()); QVERIFY(publish->icon().pixmap(24).toImage() != active);
        QVERIFY(viewers->isHidden());
        QTest::mouseClick(ownFiles, Qt::LeftButton); QCOMPARE(files.size(), 1); QCOMPARE(files.last()[0].toString(), core.channel);
        bool pollOpened = false;
        QTimer::singleShot(0, history, [&] {
            if (auto* dialog = qobject_cast<QDialog*>(QApplication::activeModalWidget())) {
                pollOpened = dialog->windowTitle() == QCoreApplication::translate("ChatGui", "Create poll"); dialog->reject();
            }
        });
        QTest::mouseClick(poll, Qt::LeftButton); QVERIFY(pollOpened);
        auto* keys = history->findChild<QPushButton*>("attachmentKeyRequestsButton");
        auto* optional = history->findChild<QWidget*>("optionalActionsSeparator");
        QVERIFY(keys && keys->isHidden() && optional && optional->isHidden());
        const auto request = "INSERT INTO attachment_key_requests(channel,message_id,peer,incoming,state,created_at) VALUES('" +
            core.channel.toUtf8() + "',randomblob(32),randomblob(32),1,0,1)";
        QCOMPARE(sqlite3_exec(core.instance->topo_sqlite_db, request.constData(), nullptr, nullptr, nullptr), SQLITE_OK);
        history->loadChannel(core.channel); QApplication::processEvents();
        QVERIFY(keys->isVisible() && !keys->icon().isNull() && optional->isVisible());
        QCOMPARE(keys->text(), QStringLiteral("1"));
        QVERIFY(keys->geometry().right() < optional->x() && optional->geometry().right() < publish->x());
        history->loadChannel(QString());
        QVERIFY(keys->isHidden() && optional->isHidden());
        for (auto* button : {publish, radio, poll, ownFiles}) QVERIFY(button->isHidden());
        QVERIFY(separator->isHidden());
    }
    void newMessageScroll_data() {
        QTest::addColumn<bool>("dm"); QTest::addColumn<QString>("scenario");
        for (bool dm : {false, true}) for (const QString& scenario : {"bottom", "near", "boundary", "outside", "far", "own", "unchanged"})
            QTest::newRow(qPrintable(QString("%1-%2").arg(dm ? "pm" : "group", scenario))) << dm << scenario;
    }
    void newMessageScroll() {
        QFETCH(bool, dm); QFETCH(QString, scenario);
        SendCore core; QVERIFY(core.start(false, {}, !dm));
        auto* history = core.history.data(); history->resize(500, 420); history->show();
        auto* view = history->findChild<ChatView*>(); QVERIFY(view);
        auto* model = qobject_cast<QStandardItemModel*>(view->model()); QVERIFY(model);
        QJsonArray messages; QString conversation; quint64 generation = 0;
        if (dm) {
            SC_MYKEYS peer{}; uint8_t ed[32], seed[32]; QCOMPARE(sc_identity_generate(peer.public_key, peer.private_key, ed, seed), 0);
            QCOMPARE(dm_start(core.instance, sc_derive_node_id_from_pubkey(peer.public_key), peer.public_key, ed,
                "Scroll peer", nullptr, DM_MODE_DEVICE, nullptr), 0);
            const auto conversations = core.db.getDmConversations(); QCOMPARE(conversations.size(), 1);
            conversation = conversations.first().convId; generation = conversations.first().generation;
            history->loadChannel("dm:" + conversation);
        }
        const auto append = [&](int seq, const QString& text, bool outgoing = false) {
            if (dm) {
                messages.append(QJsonObject{{"seq", seq}, {"ts", seq * 1000}, {"dir", outgoing ? 1 : 0},
                    {"author", QString::fromLatin1(QByteArray((const char*)core.instance->my_ed25519_pubkey, 32).toHex())}, {"data", text}, {"content_type", "text/plain"}});
                return true;
            }
            const auto bytes = text.toUtf8(); chat_msg_submit request{};
            snprintf(request.channel_id, sizeof(request.channel_id), "%s", qPrintable(core.channel));
            strcpy(request.content_type, "text/plain"); request.data = (uint8_t*)bytes.constData(); request.data_len = bytes.size();
            request.timestamp = 1000000 + seq * 1000;
            return chat_core_submit_message(core.instance, &request) == 0;
        };
        const auto snapshot = [&] {
            QByteArray packet; packet.append(char(conversation.toUtf8().size())); packet.append(conversation.toUtf8());
            packet.append(reinterpret_cast<const char*>(&generation), sizeof(generation));
            packet.append(QJsonDocument(messages).toJson(QJsonDocument::Compact)); history->onDmMessages((const uint8_t*)packet.constData(), packet.size());
        };
        for (int i = 1; i <= 60; ++i) QVERIFY(append(i, QString("message %1\nsecond line").arg(i)));
        if (dm) snapshot(); else history->loadChannel(core.channel);
        QTest::qWait(30); view->doItemsLayout(); view->scrollToBottom();
        auto* scrollbar = view->verticalScrollBar(); const int line = view->fontMetrics().lineSpacing();
        QVERIFY(scrollbar->maximum() > 30 * line);
        if (!dm && scenario == "own") {
            QScopedValueRollback<debug_level_t> logging(g_debug_config.category_levels[DEBUG_CATEGORY_GENERAL], DEBUG_LEVEL_DEBUG);
        auto* delegate = qobject_cast<MessageDelegate*>(view->itemDelegate()); QVERIFY(delegate);
            delegate->replyRequested(model->index(0, 0).data(MsgMessageKeyRole).toString());
            QCoreApplication::processEvents();
        }
        const int distance = scenario == "bottom" ? 0 : scenario == "boundary" ? 10 * line : scenario == "outside" ? 10 * line + 1 :
            scenario == "far" || scenario == "own" ? 30 * line : 5 * line;
        scrollbar->setValue(scrollbar->maximum() - distance); const int previous = scrollbar->value();
        const QString text = "```cpp\n" + QString("int value = 1;\n").repeated(30) + "```";
        if (scenario != "unchanged") {
            if (!dm && scenario == "own") {
                core.editor()->setPlainText(text); QVERIFY(core.send()); core.pump();
                QCOMPARE(scrollbar->value(), scrollbar->maximum());
            } else QVERIFY(append(61, text, scenario == "own"));
        }
        if (dm) snapshot(); else history->refresh();
        QCoreApplication::processEvents(); view->doItemsLayout();
        const bool follow = scenario != "outside" && scenario != "far" && scenario != "unchanged";
        if (follow) QCOMPARE(scrollbar->value(), scrollbar->maximum());
        else QCOMPARE(scrollbar->value(), previous);
        DEBUG_DEBUG(DEBUG_CATEGORY_CHAT, "scroll verified: dm=%d scenario=%s previous=%d current=%d maximum=%d", dm, qPrintable(scenario), previous,
                  scrollbar->value(), scrollbar->maximum());
        // Отложенная прокрутка предыдущего канала не должна сдвинуть новую историю.
        if (scenario == "near") {
            if (dm) { QVERIFY(append(62, "next")); snapshot(); }
            else { QVERIFY(append(62, "next")); history->refresh(); }
            history->loadChannel(QString());
            QCoreApplication::processEvents(); QCOMPARE(model->rowCount(), 0);
        }
    }

    void clipboardImageCommitsThroughCore_data() {
        QTest::addColumn<bool>("dm"); QTest::addColumn<bool>("jpeg"); QTest::addColumn<bool>("manual");
        QTest::newRow("png-group-reply") << false << false << false;
        QTest::newRow("png-pm") << true << false << false;
        QTest::newRow("jpeg-group-reply") << false << true << false;
        QTest::newRow("jpeg-pm") << true << true << false;
        QTest::newRow("manual-jpeg-group") << false << true << true;
        QTest::newRow("manual-png-pm") << true << false << true;
    }
    void clipboardImageCommitsThroughCore() {
        QFETCH(bool, dm); QFETCH(bool, jpeg); QFETCH(bool, manual);
        QTemporaryDir directory; QVERIFY(directory.isValid()); SendCore core;
        QVERIFY(core.start(!dm, directory.path())); QString conversation;
        if (dm) {
            SC_MYKEYS peer{}; uint8_t ed[32], seed[32]; QCOMPARE(sc_identity_generate(peer.public_key, peer.private_key, ed, seed), 0);
            const auto peerId = sc_derive_node_id_from_pubkey(peer.public_key);
            QCOMPARE(dm_start(core.instance, peerId, peer.public_key, ed, "Clipboard peer", nullptr, DM_MODE_DEVICE, nullptr), 0);
            conversation = QString::number(dm_derive_conv_id(core.instance->my_ed25519_pubkey, ed));
            core.history->loadChannel("dm:" + conversation);
        }
        core.history->show();
        auto* thumbnail = core.input()->findChild<QLabel*>("clipboardImageThumbnail"); QVERIFY(thumbnail);
        QSignalSpy errors(core.input(), &InputBar::attachmentRejected);
        const QStringList patterns{"vibechat-clipboard-*.png", "vibechat-clipboard-*.jpg"};
        const auto before = QDir(QDir::tempPath()).entryList(patterns, QDir::Files);
        const auto clear = qScopeGuard([] { QApplication::clipboard()->clear(); });
        const QImage image = clipboardCodecFixture(jpeg != manual ? 64 : 0);
        QApplication::clipboard()->setImage(image); core.editor()->paste(); QTRY_VERIFY(!thumbnail->isHidden());
        auto* choice = core.input()->findChild<QRadioButton*>(jpeg ? "clipboardJpegChoice" : "clipboardPngChoice"); QVERIFY(choice);
        if (manual) QTest::mouseClick(choice, Qt::LeftButton);
        QVERIFY(choice->isChecked());
        gui_bridge_set_inst(nullptr); QVERIFY(core.send()); QCOMPARE(errors.size(), 1); QVERIFY(!thumbnail->isHidden());
        core.attach(); QVERIFY(core.send());
        QTRY_VERIFY_WITH_TIMEOUT((core.pump(), thumbnail->isHidden()), 5000);
        QCOMPARE(errors.size(), 1);
        QCOMPARE(QDir(QDir::tempPath()).entryList(patterns, QDir::Files), before);
        if (dm) {
            char json[8192]; size_t length = 0;
            QCOMPARE(dm_list_messages_json(core.instance, qPrintable(conversation), 20, 0, json, sizeof(json), &length), 0);
            const QByteArray messages(json, int(length));
            QVERIFY(messages.contains(jpeg ? "\"content_type\":\"image/jpeg\"" : "\"content_type\":\"image/png\""));
            QVERIFY(messages.contains("\"width\":320,\"height\":240")); QVERIFY(messages.contains("clipboard-"));
            QVERIFY(messages.contains(jpeg ? ".jpg" : ".png"));
        } else {
            const auto messages = core.db.getMessages(core.channel, 10); QCOMPARE(messages.size(), 2);
            bool found = false;
            for (const auto& message : messages) if (message.contentType == (jpeg ? "image/jpeg" : "image/png")) {
                found = true; QCOMPARE(message.replyTo, core.original);
                const int separator = message.data.indexOf('|'); QVERIFY(separator > 1); QVERIFY(message.data.startsWith('*'));
                const auto name = QByteArray::fromBase64(message.data.mid(1, separator - 1)); QVERIFY(name.startsWith("clipboard-"));
                QVERIFY(name.endsWith(jpeg ? ".jpg" : ".png")); QVERIFY(message.data.endsWith("|w=320|h=240"));
            }
            QVERIFY(found);
            const QDir media(directory.filePath("media/" + core.channel));
            const auto files = media.entryList({jpeg ? "*.jpg" : "*.png"}, QDir::Files); QCOMPARE(files.size(), 1);
            const QImage decoded(media.filePath(files.front()));
            QCOMPARE(decoded.size(), image.size());
            if (!jpeg) QCOMPARE(decoded.pixelColor(0, 0), image.pixelColor(0, 0));
        }
    }

    void channelSend_data() {
        QTest::addColumn<bool>("reply"); QTest::addColumn<QString>("failure");
        QStringList failures{"none", "unavailable", "stopped", "cancelled", "sql"};
#ifdef Q_OS_LINUX
        failures << "text-allocation" << "queue-allocation";
#endif
        for (bool reply : {false, true}) for (const auto& failure : failures)
            QTest::newRow(qPrintable(QString("%1-%2").arg(reply ? "reply" : "ordinary", failure))) << reply << failure;
    }
    void channelSend() {
        QFETCH(bool, reply); QFETCH(QString, failure); const auto baseline = u_get_allocated_count();
        {
            // В тестах отмены учитываются аллокации одной команды, без фоновых запросов к БД.
            SendCore core; QVERIFY(core.start(reply, {}, true, false)); QSignalSpy errors(core.input(), &InputBar::attachmentRejected);
            QSignalSpy sends(core.input(), &InputBar::sendMessage), accepted(core.input(), &InputBar::messageAccepted);
            const auto before = u_get_allocated_count();
            if (failure == "unavailable") gui_bridge_set_inst(nullptr);
            if (failure == "stopped") uasync_mark_stopped(core.ua);
            QByteArray table = "chat_messages";
            const auto clearAuthorizer = qScopeGuard([&] { sqlite3_set_authorizer(core.db.m_db, nullptr, nullptr); });
            if (failure == "sql") QCOMPARE(sqlite3_set_authorizer(core.db.m_db,
                [](void* arg, int action, const char* table, const char*, const char*, const char*) {
                    if (action == SQLITE_INSERT && table && !strcmp(table, static_cast<const char*>(arg))) {
                        DEBUG_WARN(DEBUG_CATEGORY_CHAT_SYNC, "[INJECT] message INSERT refused"); return SQLITE_DENY;
                    }
                    return SQLITE_OK;
                }, table.data()), SQLITE_OK);
#ifdef Q_OS_LINUX
            if (failure == "text-allocation") sendAllocationFailure = 1;
            if (failure == "queue-allocation") sendAllocationFailure = 2;
#endif
            const QString text = QString::fromUtf8("Канальный текст 👍"); core.editor()->setPlainText(text);
            QVERIFY(core.send()); QCOMPARE(sends.size(), 1); QVERIFY(sends[0][2].toULongLong());
            QCOMPARE(core.editor()->toPlainText(), text); // До pump сохранение ещё не подтверждено.
            if (failure == "cancelled") {
                gui_bridge_set_inst(nullptr); QCOMPARE(u_get_allocated_count(), before); QCoreApplication::processEvents();
            } else if (failure != "unavailable" && failure != "stopped") core.pump();
            const bool success = failure == "none";
            QCOMPARE(accepted.size(), success ? 1 : 0);
            QCOMPARE(errors.size(), success ? 0 : 1);
            QCOMPARE(core.editor()->toPlainText(), success ? QString() : text);
            QCOMPARE(core.db.getMessages(core.channel, 200).size(), int(reply) + int(success));
            QCOMPARE(sqlite3_set_authorizer(core.db.m_db, nullptr, nullptr), SQLITE_OK);
            if (!success) {
#ifdef Q_OS_LINUX
                QCOMPARE(sendAllocationFailure.load(), 0);
#endif
                core.attach(); QVERIFY(core.send()); QCOMPARE(sends.size(), 2);
                QVERIFY(sends[0][2] != sends[1][2]); core.pump(); QVERIFY(core.editor()->toPlainText().isEmpty());
                QCOMPARE(accepted.size(), 1);
                QCOMPARE(core.db.getMessages(core.channel, 200).size(), int(reply) + 1);
            }
        }
        QCOMPARE(u_get_allocated_count(), baseline);
    }

    void reconciledHistoryUpdatesExistingRows() {
        QTemporaryDir directory; QVERIFY(directory.isValid()); SendCore core;
        QVERIFY(core.start(true, directory.path()));
        auto* view = core.history->findChild<ChatView*>(); QVERIFY(view);
        QCOMPARE(view->model()->rowCount(), 1);
        const QPersistentModelIndex row(view->model()->index(0, 0));
        const auto original = core.db.getMessageByKey(core.channel, core.original);
        QCOMPARE(chat_core_edit_message(core.instance, qPrintable(core.channel), reinterpret_cast<const uint8_t*>(core.original.constData()),
            original.version, "Synced edit", 11), 0);
        core.history->refresh(false, true);
        QCOMPARE(row.data(MsgTextRole).toString(), QString("Synced edit"));
        chat_msg_submit remove{};
        snprintf(remove.channel_id, sizeof(remove.channel_id), "%s", qPrintable(core.channel));
        memcpy(remove.message_id, core.original.constData(), 32);
        remove.expected_ver = core.db.getMessageByKey(core.channel, core.original).version;
        remove.delete_message = 1;
        QCOMPARE(chat_core_submit_message(core.instance, &remove), 0);
        core.history->refresh(false, true);
        QCOMPARE(view->model()->rowCount(), 0);
        QVERIFY(!row.isValid());
    }

    void quoteSelectionThroughMenu() {
        QTemporaryDir directory; QVERIFY(directory.isValid()); SendCore core; QVERIFY(core.start(true, directory.path()));
        const QByteArray source = "Original https://example.org/quote-test suffix";
        const auto original = core.db.getMessageByKey(core.channel, core.original);
        QCOMPARE(chat_core_edit_message(core.instance, qPrintable(core.channel), (const uint8_t*)core.original.constData(),
            original.version, source.constData(), size_t(source.size())), 0);
        core.history->resize(700, 600); core.history->show(); core.history->loadChannel(core.channel); core.pump();
        auto* view = core.history->findChild<ChatView*>(); QVERIFY(view);
        const auto index = view->model()->index(0, 0); auto* delegate = qobject_cast<MessageDelegate*>(view->itemDelegate()); QVERIFY(delegate);
        QCOMPARE(index.data(MsgTextRole).toString(), QString::fromUtf8(source));
        QStyleOptionViewItem option; option.initFrom(view); option.widget = view; option.rect = view->visualRect(index);
        QPoint first;
        for (int y = option.rect.top(); y < option.rect.bottom() && first.isNull(); y += 3)
            for (int x = 20; x < view->viewport()->width() - 50; x += 3)
                if (!delegate->linkAt(option, index, QPoint(x, y)).isEmpty()) { first = QPoint(x, y); break; }
        QVERIFY(!first.isNull()); const QPoint last = first + QPoint(28, 0);
        view->viewport()->setUpdatesEnabled(false);
        QTest::mousePress(view->viewport(), Qt::LeftButton, Qt::NoModifier, first);
        QMouseEvent drag(QEvent::MouseMove, last, view->viewport()->mapToGlobal(last), Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
        QApplication::sendEvent(view->viewport(), &drag);
        QTest::mouseRelease(view->viewport(), Qt::LeftButton, Qt::NoModifier, last);
        const QString fragment = view->selectedText(index); QVERIFY(!fragment.isEmpty());
        QVERIFY(QString::fromUtf8(source).contains(fragment)); // Нет зависимости от paint и раскрытия ссылки.
        view->viewport()->setUpdatesEnabled(true); core.editor()->setPlainText("Unsent draft");
        bool chosen = false;
        QTimer::singleShot(0, [&] {
            auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget()); if (!menu) return;
            for (auto* action : menu->actions()) if (action->text() == "Quote selection") {
                chosen = true; action->trigger(); menu->close(); return;
            }
            menu->close();
        });
        QVERIFY(QMetaObject::invokeMethod(view, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, last)));
        QVERIFY(chosen); QCOMPARE(core.editor()->toPlainText(), QString("Unsent draft"));
        core.editor()->setPlainText("Menu reply"); QVERIFY(core.send()); core.pump();
        const auto reply = core.db.getMessages(core.channel, 200).last();
        QCOMPARE(reply.replyTo, core.original); QCOMPARE(reply.replyQuote, fragment);
    }

    void quoteSnapshotAndSizeFailure() {
        QTemporaryDir directory; QVERIFY(directory.isValid());
        SendCore core; QVERIFY(core.start(true, directory.path()));
        core.history->resize(700, 700); core.history->show(); core.pump();
        const QString quote = QString::fromUtf8("  Выделено 😀\nстрока с **буквальными** маркерами\n") + QString("long ").repeated(50);
        core.input()->setReply(core.original, "Member", "Original", quote);
        core.editor()->setPlainText("Quoted reply"); QVERIFY(core.send()); core.pump();
        const auto rows = core.db.getMessages(core.channel, 200); QCOMPARE(rows.size(), 2);
        const auto reply = rows.last(); QCOMPARE(reply.replyTo, core.original); QCOMPARE(reply.replyQuote, quote);
        core.history->refresh(true);
        auto* view = core.history->findChild<ChatView*>(); QVERIFY(view);
        const auto index = view->model()->index(1, 0);
        QCOMPARE(index.data(MsgReplyQuoteRole).toString(), quote); QCOMPARE(index.data(MsgQuoteTextRole).toString(), quote);
        auto* delegate = qobject_cast<MessageDelegate*>(view->itemDelegate()); QVERIFY(delegate);
        QStyleOptionViewItem option; option.initFrom(view); option.rect = QRect(0, 0, view->viewport()->width(), 2000); option.widget = view;
        const int fullHeight = delegate->sizeHint(option, index).height();
        option.rect.setHeight(fullHeight);
        QImage preview(option.rect.size(), QImage::Format_ARGB32); preview.fill(Qt::white);
        { QPainter painter(&preview); delegate->paint(&painter, option, index); }
        QVERIFY(preview.save(QDir::tempPath() + "/utun-quote-preview.png"));
        view->model()->setData(index, QString(), MsgReplyQuoteRole);
        QVERIFY(fullHeight > delegate->sizeHint(option, index).height() + 3 * QFontMetrics(view->font()).height());
        view->model()->setData(index, quote, MsgReplyQuoteRole);
        const auto original = core.db.getMessageByKey(core.channel, core.original);
        QCOMPARE(chat_core_edit_message(core.instance, qPrintable(core.channel), (const uint8_t*)core.original.constData(),
            original.version, "Changed", 7), 0);
        core.history->refresh();
        QCOMPARE(index.data(MsgQuoteTextRole).toString(), quote); // Снимок не заменяется новым содержимым оригинала.
        QSignalSpy errors(core.input(), &InputBar::attachmentRejected);
        const QString large(3900, 'q'); core.input()->setReply(core.original, "Member", {}, large);
        core.editor()->setPlainText("This reply makes the signed JSON exceed the limit"); QVERIFY(core.send()); core.pump();
        QCOMPARE(errors.size(), 1); QVERIFY(errors.last()[0].toString().contains("4000"));
        QCOMPARE(core.editor()->toPlainText(), QString("This reply makes the signed JSON exceed the limit"));
        QCOMPARE(core.db.getMessages(core.channel, 200).size(), 2);
        core.editor()->setPlainText("retry"); core.input()->setReply(core.original, "Member", {}, quote);
        QVERIFY(core.send()); core.pump(); QCOMPARE(core.db.getMessages(core.channel, 200).last().replyQuote, quote);
    }

    void lateSendResultsKeepNewDraft() {
        SendCore core; QVERIFY(core.start(false, {}, true)); QSignalSpy sends(core.input(), &InputBar::sendMessage);
        core.editor()->setPlainText("first"); QVERIFY(core.send()); QVERIFY(core.send()); QCOMPARE(sends.size(), 1);
        core.editor()->setPlainText("next draft"); core.pump(); QCOMPARE(core.editor()->toPlainText(), QString("next draft"));
        QCOMPARE(core.db.getMessages(core.channel, 200).size(), 1);
    }

    void lateResultCannotAcknowledgeNewComposer() {
        SendCore core; QVERIFY(core.start(false, {}, true)); core.editor()->setPlainText("old composer"); QVERIFY(core.send());
        uasync_poll(core.ua, 0); // Старый success уже в Qt-очереди, новый запрос ещё не выполнялся.
        delete core.history.data();
        core.db.setAsyncReader({}); core.openHistory(); core.db.setAsyncReader(gui_bridge_db_read);
        core.editor()->setPlainText("new composer"); QVERIFY(core.send());
        QCoreApplication::processEvents(); QCOMPARE(core.editor()->toPlainText(), QString("new composer"));
        core.pump(); QVERIFY(core.editor()->toPlainText().isEmpty()); QCOMPARE(core.db.getMessages(core.channel, 200).size(), 2);
    }

    void joinSelectsGroup_data() {
        QTest::addColumn<bool>("joinButton"); QTest::addColumn<bool>("validKey");
        QTest::newRow("join-button") << true << true;
        QTest::newRow("open-link") << false << true;
        QTest::newRow("rejected") << true << false;
    }

    void joinSelectsGroup() {
        QFETCH(bool, joinButton); QFETCH(bool, validKey);
        debug_config_init(); gui_bridge_init();
        QTemporaryDir directory; QVERIFY(directory.isValid());
        const auto log = directory.filePath("join.log");
        auto diagnostics = qScopeGuard([&] {
            if (QTest::currentTestFailed()) {
                directory.setAutoRemove(false);
                qWarning("JOIN test diagnostics: %s", qPrintable(log));
            }
        });
        const QByteArray services = "auto_sockets=no\ntun_enabled=no\n"
            "[server: loop]\naddr=127.0.0.1:0\ntype=public\n[allowed_keys]\nallow_all=1\n"
            "[chatserver]\ngroup_autoconnect=0\nstorage_autoload=0\nmember_files_enabled=0\n"
            "local_invites_enabled=0\nlocal_broadcasts_enabled=0\n[ntp]\nenabled=no\n";
        const QByteArray config = "[global]\n"
            "my_private_key=704f2e012c8fa8768130cb0f988a997dccb628372bc5ceccacc78dcbfec5916f\n"
            "my_public_key=7c3bfd8ea1410a9b3d979f56743ca8cd7f52a6e33c7bdcd3cd56163e11b6274f\n" + services;
        const auto path = directory.filePath("node.cfg"); QFile file(path);
        QVERIFY(file.open(QIODevice::WriteOnly)); QCOMPARE(file.write(config), config.size()); file.close();

        UASYNC* loop = uasync_create(); QVERIFY(loop);
        auto releaseLoop = qScopeGuard([&] { uasync_destroy(loop, 0); });
        UTUN_INSTANCE* inviter = utun_instance_create_from_str(loop, ("[global]\n" + services).constData()); QVERIFY(inviter);
        auto releaseInviter = qScopeGuard([&] { utun_instance_destroy(inviter); });
        QCOMPARE(utun_core_start(inviter), 0); QCOMPARE(chat_service_start(inviter), 0);
        const auto group = chat_core_create_channel_auto(inviter, "Joined group"); QVERIFY(group);
        const QString target = QString::fromLatin1(topo_groups_channel(inviter->topo_groups, group));
        QVERIFY(!target.isEmpty());
        struct InviteData invite{};
        QCOMPARE(chat_join_store_local_key(inviter, group, 123), 0);
        invite.join_key = validKey ? 123 : 124; invite.addrCount = 1;
        memcpy(invite.pubkey, inviter->my_keys.public_key, 32); memcpy(invite.inviter_pubkey, inviter->my_ed25519_pubkey, 32);
        auto* socket = inviter->etcp_sockets; QVERIFY(socket);
        invite.addrs[0].family = 4; invite.addrs[0].proto = INVITE_PROTO_UDP; invite.addrs[0].port = ss_get_port(&socket->local_addr);
        invite.addrs[0].address[0] = 127; invite.addrs[0].address[3] = 1;
        char encoded[INVITE_LINK_MAX]; QVERIFY(invite_link_encode(&invite, encoded, sizeof(encoded)) > 0);
        const QString link = QString::fromLatin1(encoded);
        QTimer poll; connect(&poll, &QTimer::timeout, &poll, [=] { uasync_poll(loop, 0); }); poll.start(1);

        DbManager db; db.setAsyncReader(gui_bridge_db_read);
        MainWindow window(nullptr, &db, path, directory.filePath("db"), log, "warn", "general=info,chat_sync=info,member_sync=info");
        window.show(); QVERIFY2(window.utunNode()->isRunning(), qPrintable(window.utunNode()->startupError()));
        QTRY_VERIFY(db.isOpen());
        const auto existing = inCoreAsync<chat_channel_result>([](auto* inst, auto done, void* arg) {
            chat_channel_create_auto_submit(inst, "Current group", "chat", done, arg);
        });
        QCOMPARE(existing.status, 0);
        auto* list = window.findChild<ChannelList*>(); QVERIFY(list);
        auto* view = list->findChild<QListView*>(); QVERIFY(view);
        const auto selected = [&] { return view->currentIndex().data(ChannelChannelIdRole).toString(); };
        const QString current = QString::fromLatin1(existing.channel);
        QTRY_COMPARE(selected(), current); QCOMPARE(view->model()->rowCount(), 1);

        int dialogResult = -1;
        bool rejectionShown = false;
        QTimer::singleShot(0, &window, [&] {
            auto* dialog = window.findChild<JoinDialog*>(); QVERIFY(dialog);
            connect(dialog, &QDialog::finished, &window, [&](int result) { dialogResult = result; });
            QTimer::singleShot(8000, dialog, &QDialog::reject);
            if (validKey) return;
            auto* status = dialog->findChild<QLabel*>("joinStatus"); QVERIFY(status);
            auto* observe = new QTimer(dialog);
            const auto rejected = QCoreApplication::translate("ChatGui", "Connection failed: %1").arg(QString());
            connect(observe, &QTimer::timeout, dialog, [&, dialog, status, rejected] {
                if (!status->text().startsWith(rejected)) return;
                rejectionShown = true; dialog->reject();
            });
            observe->start(10);
        });
        if (joinButton) {
            auto* button = list->findChild<QPushButton*>("joinGroupButton"); QVERIFY(button);
            auto* clipboard = QApplication::clipboard(); const auto saved = clipboard->text();
            auto restore = qScopeGuard([&] { clipboard->setText(saved); });
            clipboard->setText(link); button->click();
        } else window.onMessageLinkActivated(link);

        if (validKey) {
            QCOMPARE(dialogResult, int(QDialog::Accepted));
            QTRY_COMPARE(selected(), target); QCOMPARE(view->model()->rowCount(), 2);
            QVERIFY(db.getMessages(target, 1).isEmpty());
        } else {
            QVERIFY(rejectionShown); QCOMPARE(dialogResult, int(QDialog::Rejected));
            QCOMPARE(selected(), current); QCOMPARE(view->model()->rowCount(), 1);
        }
    }

    void channelSettingsCanLoseMainWindow() {
        debug_config_init(); gui_bridge_init(); QTemporaryDir directory; QVERIFY(directory.isValid());
        directory.setAutoRemove(false);
        auto diagnostics = qScopeGuard([&] { directory.setAutoRemove(!QTest::currentTestFailed()); });
        const QString path = directory.filePath("node.cfg"); QFile file(path); QVERIFY(file.open(QIODevice::WriteOnly));
        const QByteArray config = "[global]\n"
            "my_private_key=704f2e012c8fa8768130cb0f988a997dccb628372bc5ceccacc78dcbfec5916f\n"
            "my_public_key=7c3bfd8ea1410a9b3d979f56743ca8cd7f52a6e33c7bdcd3cd56163e11b6274f\n"
            "tun_enabled=no\n[server:local]\naddr=127.0.0.1:0\ntype=private\n"
            "[chatserver]\ngroup_autoconnect=0\nstorage_autoload=0\nlocal_invites_enabled=0\nlocal_broadcasts_enabled=0\n"
            "[ntp]\nenabled=no\n";
        QCOMPARE(file.write(config), config.size()); file.close(); DbManager db;
        QPointer<MainWindow> window = new MainWindow(nullptr, &db, path, directory.filePath("db"), directory.filePath("dialog.log"), "warn");
        auto release = qScopeGuard([&] { delete window.data(); });
        QVERIFY2(window->utunNode()->isRunning(), qPrintable(window->utunNode()->startupError()));
        QTRY_VERIFY_WITH_TIMEOUT(db.isOpen(), 3000);
        QPointer<ChannelSettingsDialog> settings; bool observed = false;
        QTimer::singleShot(0, [&] {
            settings = qobject_cast<ChannelSettingsDialog*>(QApplication::activeModalWidget()); observed = bool(settings);
            delete window.data();
        });
        QVERIFY(QMetaObject::invokeMethod(window.data(), "showChannelSettings", Qt::DirectConnection, Q_ARG(QString, QString("1"))));
        QVERIFY(observed); QVERIFY(!window); QVERIFY(!settings);
    }

    void editThroughMenuAndCore() {
        debug_config_init(); gui_bridge_init(); QTemporaryDir directory; QVERIFY(directory.isValid());
        directory.setAutoRemove(false);
        auto diagnostics = qScopeGuard([&] { directory.setAutoRemove(!QTest::currentTestFailed()); });
        const auto configPath = directory.filePath("node.cfg"); QFile config(configPath); QVERIFY(config.open(QIODevice::WriteOnly));
        const QByteArray settings = "[global]\n"
            "my_private_key=704f2e012c8fa8768130cb0f988a997dccb628372bc5ceccacc78dcbfec5916f\n"
            "my_public_key=7c3bfd8ea1410a9b3d979f56743ca8cd7f52a6e33c7bdcd3cd56163e11b6274f\n"
            "tun_enabled=no\n[server:local]\naddr=127.0.0.1:0\ntype=private\n"
            "[chatserver]\ngroup_autoconnect=0\nstorage_autoload=0\nlocal_invites_enabled=0\nlocal_broadcasts_enabled=0\n"
            "[ntp]\nenabled=no\n";
        QCOMPARE(config.write(settings), settings.size()); config.close(); DbManager db;
        db.setAsyncReader(gui_bridge_db_read);
        MainWindow window(nullptr, &db, configPath, directory.filePath("db"), directory.filePath("edit.log"), "warn", "chat_sync=debug");
        window.show(); QFile log(directory.filePath("edit.log"));
        const QByteArray startupLog = log.open(QIODevice::ReadOnly) ? log.readAll() : QByteArray("log unavailable");
        QVERIFY2(window.utunNode()->isRunning(), qPrintable(window.utunNode()->startupError() + "\n" + startupLog));
        QTRY_VERIFY_WITH_TIMEOUT(db.isOpen(), 3000);
        QCOMPARE(inCoreAsync<chat_channel_result>([](auto* inst, auto done, void* arg) {
            chat_channel_create_auto_submit(inst, "Editable", "chat", done, arg);
        }).status, 0);
        QTRY_COMPARE(db.getChannels().size(), 1); const auto channel = db.getChannels().first().channelId;
        chat_msg_submit req{}; strcpy(req.content_type, "text/plain");
        snprintf(req.channel_id, sizeof(req.channel_id), "%s", qPrintable(channel));
        auto submit = [&](auto* inst, auto done, void* arg) { chat_core_submit_message_async(inst, &req, done, arg); };
        req.data = (uint8_t*)"Original"; req.data_len = 8;
        const auto original = inCoreAsync<chat_message_result>(submit); QCOMPARE(original.status, 0);
        const QByteArray id((const char*)original.message_id, 32);
        memcpy(req.reply_to, original.message_id, 32); req.data = (uint8_t*)"Reply"; req.data_len = 5;
        const auto reply = inCoreAsync<chat_message_result>(submit); QCOMPARE(reply.status, 0);
        const QByteArray replyId((const char*)reply.message_id, 32);
        auto* history = window.findChild<MessageList*>(); QVERIFY(history); history->loadChannel(channel);
        auto* view = history->findChild<ChatView*>(); auto* input = history->findChild<InputBar*>(); QVERIFY(view && input);
        auto* editor = input->findChild<QTextEdit*>(); QVERIFY(editor);
        QTRY_COMPARE(view->model()->rowCount(), 2);
        auto indexFor = [&](const QByteArray& key) {
            for (int row = 0; row < view->model()->rowCount(); row++) {
                const auto index = view->model()->index(row, 0);
                if (index.data(MsgMessageKeyRole).toString() == QString::fromLatin1(key.toHex())) return index;
            }
            return QModelIndex();
        };
        QCOMPARE(indexFor(id).data(MsgTextRole).toString(), QString("Original"));
        auto* delegate = qobject_cast<MessageDelegate*>(view->itemDelegate()); QVERIFY(delegate);
        auto openClickMenu = [&]() -> QMenu* {
            const auto index = indexFor(id);
            delegate->messageMenuRequested(index, view->viewport()->mapToGlobal(view->visualRect(index).center()));
            return history->findChild<QMenu*>("messageClickMenu");
        };
        QPointer<QMenu> clickMenu = openClickMenu(); QVERIFY(clickMenu && clickMenu->isVisible());
        auto* commands = clickMenu->findChild<QMenu*>("messageCommands"); QVERIFY(commands);
        auto* reactions = clickMenu->findChild<QScrollArea*>("reactionStrip"); QVERIFY(reactions);
        QCOMPARE(commands->actions().size(), 2);
        QCOMPARE(commands->actions()[0]->text(), QString("Copy")); QCOMPARE(commands->actions()[1]->text(), QString("Reply"));
        QVERIFY(commands->width() < reactions->width());
        QVERIFY(commands->mapTo(clickMenu, QPoint()).y() >= reactions->mapTo(clickMenu, QPoint(0, reactions->height())).y() + 6);
        auto* bar = reactions->horizontalScrollBar(); QVERIFY(bar->maximum() > 0); QVERIFY(bar->height() <= 4);
        const auto buttons = reactions->findChildren<QToolButton*>(); QVERIFY(!buttons.isEmpty());
        auto* emojiButton = buttons.first(); const QPointF wheelPoint = emojiButton->rect().center();
        auto wheel = [&](const QPoint& pixels, const QPoint& angle) {
            QWheelEvent event(wheelPoint, emojiButton->mapToGlobal(wheelPoint.toPoint()), pixels, angle,
                Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
            QApplication::sendEvent(emojiButton, &event);
        };
        wheel({}, QPoint(0, -120)); QVERIFY(bar->value() > 0);
        wheel({}, QPoint(0, 120)); QCOMPARE(bar->value(), 0);
        wheel(QPoint(-12, 0), {}); QCOMPARE(bar->value(), 12);
        QVERIFY(clickMenu->grab().save("/tmp/chatgui-message-menu-preview.png"));
        QCOMPARE(clickMenu->findChildren<QToolButton*>().size(), CHAT_REACTION_COUNT);
        QTest::mouseClick(commands, Qt::LeftButton, Qt::NoModifier, commands->actionGeometry(commands->actions()[0]).center());
        QCOMPARE(QApplication::clipboard()->text(), QString("Original")); QVERIFY(!clickMenu || !clickMenu->isVisible());
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        clickMenu = openClickMenu(); QVERIFY(clickMenu);
        commands = clickMenu->findChild<QMenu*>("messageCommands"); QVERIFY(commands);
        QTest::mouseClick(commands, Qt::LeftButton, Qt::NoModifier, commands->actionGeometry(commands->actions()[1]).center());
        bool replyVisible = false;
        for (auto* label : input->findChildren<QLabel*>()) if (label->isVisible() && label->text().contains("Original")) replyVisible = true;
        QVERIFY(replyVisible); input->clearReply();
        QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
        clickMenu = openClickMenu(); QVERIFY(clickMenu && clickMenu->isVisible());
        history->loadChannel(channel); QVERIFY(!clickMenu || !clickMenu->isVisible());
        editor->setPlainText("Unsent draft");
        auto openEditor = [&] {
            QCoreApplication::processEvents(); const auto original = indexFor(id); QVERIFY(original.isValid());
            view->scrollTo(original);
            const auto pos = view->visualRect(original).center();
            QCOMPARE(view->indexAt(pos), original);
            QTimer::singleShot(0, [] {
                auto* menu = qobject_cast<QMenu*>(QApplication::activePopupWidget());
                if (!menu) qFatal("Edit menu missing");
                for (auto* action : menu->actions()) QVERIFY(action->text() != "React");
                for (auto* action : menu->actions()) if (action->text() == "Edit message") { action->trigger(); menu->close(); return; }
                qFatal("Edit action missing");
            });
            QMetaObject::invokeMethod(view, "customContextMenuRequested", Qt::DirectConnection, Q_ARG(QPoint, pos));
        };
        openEditor(); QCOMPARE(editor->toPlainText(), QString("Original"));
        gui_bridge_set_msg_received_cb([](const char*, int, const uint8_t*, int) { ++newMessages; }); newMessages = 0;
        editor->setPlainText(QString::fromUtf8("Изменено 👍")); QTest::keyClick(editor, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(indexFor(id).data(MsgTextRole).toString(), QString::fromUtf8("Изменено 👍"), 3000);
        QCOMPARE(view->model()->rowCount(), 2);
        const auto editedVersion = indexFor(id).data(MsgVersionRole).toULongLong(); QVERIFY(editedVersion > original.ver);
        QVERIFY(indexFor(id).data(MsgTimeRole).toString().contains("edited "));
        QCOMPARE(indexFor(replyId).data(MsgQuoteTextRole).toString(), QString::fromUtf8("Изменено 👍"));
        QTRY_COMPARE(editor->toPlainText(), QString("Unsent draft")); QCOMPARE(newMessages, 0);
        openEditor(); editor->setPlainText("Stale editor draft");
        req.expected_ver = editedVersion; memcpy(req.message_id, id.constData(), 32);
        req.data = (uint8_t*)"Remote edit"; req.data_len = 11;
        const auto remoteEdit = inCoreAsync<chat_message_result>(submit); QCOMPARE(remoteEdit.status, 0);
        QTRY_COMPARE(indexFor(id).data(MsgVersionRole).toULongLong(), quint64(remoteEdit.ver));
        QCOMPARE(editor->toPlainText(), QString("Stale editor draft"));
        QSignalSpy failures(input, &InputBar::attachmentRejected); QTest::keyClick(editor, Qt::Key_Return);
        QTRY_COMPARE(failures.size(), 1); QCOMPARE(editor->toPlainText(), QString("Stale editor draft"));
        QCOMPARE(indexFor(id).data(MsgTextRole).toString(), QString("Remote edit")); QCOMPARE(newMessages, 0);
        QTest::keyClick(editor, Qt::Key_Escape); QCOMPARE(editor->toPlainText(), QString("Unsent draft"));
        SoundSettingsPage sounds(&db); sounds.loadFromDb();
        const auto checks = sounds.findChildren<QCheckBox*>(); const auto sliders = sounds.findChildren<QSlider*>();
        QCOMPARE(checks.size(), 9); QCOMPARE(sliders.size(), 9);
        for (int i = 0; i < 9; i++) { checks[i]->setChecked(i % 2 == 0); sliders[i]->setValue(20 + i); }
        checks[0]->setChecked(false); sounds.applyAndSave();
        QTRY_COMPARE(db.getUiStateInt("sound_enabled", -1), 0); QTRY_COMPARE(db.getUiStateInt("sound_volume", -1), 20);
        const char* events[] = {"msg_incoming", "msg_outgoing", "connect", "disconnect", "call_incoming", "call_connecting", "call_ringing", "radio_incoming"};
        for (int i = 0; i < 8; i++) {
            QCOMPARE(db.getUiStateInt(QString("sound_%1_on").arg(events[i]), -1), (i + 1) % 2 == 0 ? 1 : 0);
            QCOMPARE(db.getUiStateInt(QString("sound_%1_vol").arg(events[i]), -1), 21 + i);
        }
        gui_bridge_set_msg_received_cb(nullptr);
    }
};
QTEST_MAIN(GroupEditTest)
#include "test_group_edits.moc"
