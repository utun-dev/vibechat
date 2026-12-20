#include "video_navigation.h"
#include "messagelist.h"
#include "video_controls.h"
#include "videoplayer_engine.h"
#include "videoplayer_window.h"
#include "../db/db_manager.h"
#include "../transport/chat_media_bridge.h"
#include "debug_config.h"
#include <QCoreApplication>
#include <QDateTime>
#include <QQueue>
#include <utility>

namespace {
QString label(const char* text) { return QCoreApplication::translate("ChatGui", text); }

QString failure(chat_media_error error) {
    switch (error) {
    case CHAT_MEDIA_MISSING: return label("Message unavailable");
    case CHAT_MEDIA_ARCHIVED: return label("Chat archived");
    case CHAT_MEDIA_DENIED: return label("Access denied");
    case CHAT_MEDIA_DATABASE: return label("Cannot read history");
    case CHAT_MEDIA_TRANSFER: return label("Download failed");
    case CHAT_MEDIA_INVALID: return label("File verification failed");
    case CHAT_MEDIA_STOPPED: return label("Chat stopped");
    default: return label("Video unavailable");
    }
}

class VideoNavigation final : public QObject {
    VideoPlayerWindow* player;
    VideoControls* panel;
    QPointer<MessageList> messages;
    QPointer<DbManager> db;
    chat_media_ref current{};
    chat_media_snapshot target{};
    VideoOrigin card;
    QQueue<bool> steps;
    quint64 search = 0, watch = 0, pin = 0;
    bool forward = true, resume = false, waiting = false, searchFailed = false;

    void clear() {
        ChatMedia::cancel(std::exchange(search, 0));
        ChatMedia::cancel(std::exchange(watch, 0));
        steps.clear();
        target = {};
        card.reset();
        waiting = searchFailed = false;
    }
    void reset() {
        clear();
        ChatMedia::cancel(std::exchange(pin, 0));
        current = {};
    }
    void opened() {
        const auto origin = player->source();
        if (!origin || origin->messageKey.isEmpty()) return;
        current = ChatMedia::reference(origin->chat, origin->messageKey, origin->dmGeneration);
        if (!current.space[0]) return;
        if (current.generation) ChatMedia::opened(current);
        else pin = ChatMedia::request(this, current, ChatMedia::Request::Watch, [](const auto&) {}, CHAT_MEDIA_PIN);
    }
    VideoOrigin source(bool bind) const {
        const auto& ref = target.ref;
        const QString group = ref.generation ? QString() : QString::fromLatin1(ref.space);
        const auto chat = ref.generation ? "dm:" + QString::fromLatin1(ref.space) : group;
        const auto key = ChatMedia::messageKey(ref);
        auto origin = messages ? messages->videoCard(chat, key, bind) : nullptr;
        if (!origin) origin = std::make_shared<VideoSource>();
        origin->chat = chat; origin->group = group; origin->messageKey = key; origin->dmGeneration = ref.generation;
        const QByteArray author(reinterpret_cast<const char*>(target.author), 32);
        if (origin->author.isEmpty() && db) origin->author = db->getDisplayName(author, group);
        if (origin->author.isEmpty()) origin->author = QString::fromLatin1(author.toHex().left(10));
        origin->date = QDateTime::fromMSecsSinceEpoch(target.timestamp).toString("dd.MM.yyyy, HH:mm");
        origin->duration = target.info.duration_ms;
        origin->name = QString::fromUtf8(target.info.name);
        return origin;
    }
    void error(chat_media_error reason) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "Video navigation: reason=%s next=%d search=%d", chat_media_error_name(reason), forward, searchFailed);
        panel->navigationStatus(failure(reason), true, card, -1, true);
    }
    void display() {
        if (search || !steps.isEmpty() || searchFailed) return;
        if (target.state == CHAT_MEDIA_READY) {
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "Video navigation: opening space=%.12s file=%s", target.ref.space, target.info.name);
            auto origin = source(true);
            const auto path = QString::fromUtf8(target.path);
            if (origin == player->source()) {
                clear(); panel->navigationStatus({}, false);
                if (resume) panel->engine()->play();
            } else player->playFile(path, origin);
            return;
        }
        if (target.error) { error(target.error); return; }
        const int percent = target.total ? qBound(0, int(100. * target.received / target.total), 100) : -1;
        QString status;
        switch (target.state) {
        case CHAT_MEDIA_WAIT_KEY: status = label("Waiting for key…"); break;
        case CHAT_MEDIA_WAIT_SOURCE: status = label("Waiting for source…"); break;
        case CHAT_MEDIA_DECRYPTING: status = label("Decrypting file…"); break;
        case CHAT_MEDIA_VERIFYING: status = label("Verifying file…"); break;
        default: status = percent < 0 ? label("Downloading video…") : label("Downloading video · %1%").arg(percent); break;
        }
        panel->navigationStatus(status, true, card, percent);
    }
    void fetch() {
        ChatMedia::cancel(std::exchange(watch, 0));
        panel->navigationStatus(label("Downloading video…"), true, card);
        watch = ChatMedia::request(this, target.ref, ChatMedia::Request::Watch, [this](const chat_media_snapshot& value) {
            target = value;
            display();
        }, CHAT_MEDIA_FETCH | CHAT_MEDIA_PIN);
        if (!watch) error(CHAT_MEDIA_STOPPED);
    }
    void advance() {
        if (search || steps.isEmpty()) return;
        forward = steps.dequeue();
        searchFailed = false;
        const auto& cursor = card ? target.ref : current;
        const auto op = forward ? ChatMedia::Request::NextVideo : ChatMedia::Request::PreviousVideo;
        panel->navigationStatus(label("Searching for video…"), true, card);
        search = ChatMedia::request(this, cursor, op, [this](const chat_media_snapshot& s) {
            search = 0;
            if (s.error == CHAT_MEDIA_END) {
                if (!steps.isEmpty()) { advance(); return; }
                if (card && !target.error) {
                    if (watch) display();
                    else fetch();
                    return;
                }
                clear();
                panel->navigationStatus(label(forward ? "No next video" : "No previous video"), false);
                if (resume) panel->engine()->play();
                return;
            }
            if (!s.timestamp) {
                steps.clear(); searchFailed = true; error(s.error); return;
            }
            ChatMedia::cancel(std::exchange(watch, 0));
            target = s;
            card = source(false);
            DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO, "Video navigation: selected key=%.16s queued=%d state=%s",
                        qPrintable(card->messageKey), int(steps.size()), chat_media_state_name(s.state));
            if (!steps.isEmpty()) advance();
            else if (target.state == CHAT_MEDIA_READY) display();
            else fetch();
        });
        if (!search) { searchFailed = true; error(CHAT_MEDIA_STOPPED); }
    }
    void step(bool next) {
        if (!current.space[0]) return;
        if (!waiting) { resume = panel->engine()->playRequested(); waiting = true; }
        steps.enqueue(next);
        advance();
    }
public:
    VideoNavigation(VideoPlayerWindow* window, MessageList* list, DbManager* manager)
        : QObject(window), player(window), panel(window->controls()), messages(list), db(manager) {
        connect(panel, &VideoControls::adjacentRequested, this, &VideoNavigation::step);
        connect(panel, &VideoControls::retryRequested, this, [this] {
            if (searchFailed) step(forward);
            else if (card) fetch();
        });
        connect(panel, &VideoControls::skipRequested, this, [this] { step(forward); });
        connect(panel, &VideoControls::bookmarkFile, this, &VideoNavigation::reset);
        connect(player, &VideoPlayerWindow::fileOpened, this, &VideoNavigation::opened);
        connect(player, &VideoPlayerWindow::closing, this, &VideoNavigation::reset);
        connect(player, &VideoPlayerWindow::closed, this, &VideoNavigation::reset);
        connect(panel->engine(), &VideoPlayerEngine::stateChanged, this, [this](int state) {
            if (waiting && state == VideoPlayerEngine::Playing) { clear(); panel->navigationStatus({}, false); }
        });
    }
};
}

void bindVideoNavigation(VideoPlayerWindow* window, MessageList* list, DbManager* db) {
    new VideoNavigation(window, list, db);
}
