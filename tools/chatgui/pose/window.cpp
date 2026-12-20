#include "window.h"
#include "receiver.h"
#include "../db/db_manager.h"
#include "../src/camera_controls_dialog.h"
#include "../src/chat_icons.h"
#include "../src/stream_publish_engine.h"
#include "../src/stream_sources.h"
#include "../src/video_capture.h"
#include "../transport/stream_bridge.h"
#include <QComboBox>
#include <QCoreApplication>
#include <QFile>
#include <QFileDialog>
#include <QGridLayout>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QProcess>
#include <QPushButton>
#include <QSpinBox>
#include <QSplitter>
#include <QTimer>
#include <QToolButton>
#include <QWheelEvent>
#include <algorithm>
#include <climits>
#include <cmath>

using namespace Pose;
namespace {
QString text(const char* msg) { return QCoreApplication::translate("ChatGui",msg); }

class Canvas final : public QWidget {
    bool scene;
    double angle = .35, zoom = 1;
    QPoint last;
public:
    QImage image;
    QJsonArray people;
    explicit Canvas(bool scene) : scene(scene) {
        setMinimumSize(142,110);
        setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Expanding);
        if (scene) {
            setCursor(Qt::OpenHandCursor);
            setToolTip(text("Drag to rotate, scroll to zoom"));
        }
    }
    void mousePressEvent(QMouseEvent* e) override { last=e->pos(); }
    void mouseMoveEvent(QMouseEvent* e) override {
        if (!scene) return;
        angle += (e->pos().x()-last.x())*.01;
        last=e->pos();
        update();
    }
    void wheelEvent(QWheelEvent* e) override {
        if (!scene) { e->ignore(); return; }
        zoom=std::clamp(zoom*std::exp(e->angleDelta().y()*.001),.2,5.);
        update();
    }
    void paintEvent(QPaintEvent*) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing);
        p.fillRect(rect(), QColor("#101922"));
        const double scale = image.isNull() ? 1. : std::min(double(width())/image.width(),double(height())/image.height());
        const QPointF origin((width()-image.width()*scale)*.5,(height()-image.height()*scale)*.5);
        if (!image.isNull()) p.drawImage(QRectF(origin,QSizeF(image.size())*scale),image);
        const double unit = std::min(width()/3.2,height()/2.6)*zoom;
        double x0=0, y0=0, z0=0;
        int n=0;
        if (scene) for (auto v : people) {
            auto a=v.toArray();
            for (int j : {1,2,7,8}) {
                auto pt=a.at(j).toArray();
                if (pt.at(3).toInt()==0) continue;
                x0+=pt.at(0).toDouble(); y0+=pt.at(1).toDouble(); z0+=pt.at(2).toDouble(); ++n;
            }
        }
        if (n) { x0/=n; y0/=n; z0=z0/n-.18; }
        auto project = [&](double x,double y,double z) {
            return QPointF(width()*.5+unit*(x*std::cos(angle)-y*std::sin(angle)),
                           height()*.5-unit*(z+.23*(y*std::cos(angle)+x*std::sin(angle))));
        };
        if (scene) {
            p.setPen(QColor("#293b4b"));
            for (int i=-6; i<=6; ++i) {
                p.drawLine(project(-3,i*.5,-.87),project(3,i*.5,-.87));
                p.drawLine(project(i*.5,-3,-.87),project(i*.5,3,-.87));
            }
        }
        constexpr int edges[][2]={{0,1},{0,2},{1,2},{1,3},{3,5},{2,4},{4,6},{1,7},{2,8},{7,8},{7,9},{9,11},{8,10},{10,12}};
        for (int id=0; id<2; ++id) {
            auto joints=people.at(id).toArray();
            if (joints.size()!=13) continue;
            const QColor color(id ? "#ffb245" : "#51ead1");
            QPointF pts[13];
            int valid[13]{};
            for (int j=0; j<13; ++j) {
                const auto a=joints[j].toArray();
                double x=a.at(0).toDouble(), y=a.at(1).toDouble(), z=a.at(2).toDouble();
                valid[j] = scene ? a.at(3).toInt() : int(z>=.25);
                pts[j] = scene ? project(x-x0,y-y0,z-z0) : origin+QPointF(x,y)*scale;
            }
            p.setPen(QPen(color,scene ? 3 : 2,Qt::SolidLine,Qt::RoundCap));
            for (auto [a,b] : edges) if (valid[a] && valid[b]) p.drawLine(pts[a],pts[b]);
            for (int j=0; j<13; ++j) if (valid[j]) {
                p.setBrush(scene && valid[j]==1 ? QColor("#101922") : color);
                double r = j ? 2.5 : 5;
                p.drawEllipse(pts[j],r,r);
            }
            if (valid[0]) p.drawText(pts[0]+QPointF(8,-5),id ? "B" : "A");
        }
    }
};

struct Source {
    QString label, key, group;
    QByteArray device;
    quint64 epoch=0;
    bool shared=false;
    VideoCaptureConfig config;
    QList<StreamVideoMode> modes;

    StreamVideoMode mode() const { return {QSize(config.width,config.height),config.fps}; }
    void setMode(StreamVideoMode mode) {
        config.width=mode.size.width(); config.height=mode.size.height(); config.fps=mode.fps;
    }
};

struct Tile {
    Canvas* canvas=nullptr;
    QLabel *name=nullptr, *status=nullptr;
    QSpinBox* delay=nullptr;
    QToolButton* options=nullptr;
    QPointer<CameraControlsDialog> controls;
    bool saveMode=false; // Запоминаем выбор после первого успешно полученного кадра.
    Source source;
    std::unique_ptr<VideoCapture> camera;
    std::unique_ptr<Receiver> viewer;
    LiveVideoRgbConverter converter;
    QString error;
    bool excluded=false;
    std::deque<qint64> completed; // Монотонные времена готовности для FPS, в том числе ниже 1 Гц.
    double fps=0;
    qint64 delivery=-1;
    bool estimated=false;
};
}

struct MotionWindow::State {
    MotionWindow* window;
    StreamPublishEngine* publisher;
    const uint64_t owner=gui_stream_next_id();
    QComboBox *group=new QComboBox, *source=new QComboBox, *reference=new QComboBox;
    QLabel *status=new QLabel, *mode=new QLabel;
    QSpinBox *spread=new QSpinBox, *height[2]{new QSpinBox,new QSpinBox};
    QPushButton *start=new QPushButton, *load=new QPushButton;
    Canvas* scene=new Canvas(true);
    std::array<Tile,Views> tiles;
    QList<Source> catalog;
    QList<LiveStreamSource> broadcasts;
    Sync sync;
    Bundle running;
    QProcess worker;
    QTimer tick;
    QJsonObject settings;
    QJsonArray rig;
    bool ready=false, busy=false, enabled=false, reset=true, cpu=false, stopping=false;
    int generation=0, sent=0;
    qint64 sampled=0, deadline=0, nextLog=0, submitted=0;

    State(MotionWindow* window, const QList<ChannelRow>& channels, const QString& saved, StreamPublishEngine* publisher)
        : window(window), publisher(publisher) {
        settings=QJsonDocument::fromJson(saved.toUtf8()).object();
        auto* layout=new QVBoxLayout(window);
        auto* picker=new QHBoxLayout;
        layout->addLayout(picker);
        group->addItem(text("Local cameras"),QString());
        for (const auto& ch : channels)
            if (ch.groupType!="kanban") group->addItem(ch.name,ch.channelId);
        auto* add=new QPushButton(text("Add camera"));
        auto* refresh=new QPushButton(text("Refresh"));
        add->setObjectName("poseAdd");
        group->setObjectName("poseChannel");
        source->setObjectName("poseSource");
        start->setObjectName("poseStart");
        spread->setObjectName("poseSpread");
        mode->setObjectName("poseMode");
        status->setObjectName("poseStatus");
        picker->addWidget(group,1); picker->addWidget(source,2); picker->addWidget(refresh); picker->addWidget(add);
        picker->addSpacing(12);
        picker->addWidget(new QLabel(text("Max lag vs fastest")));
        spread->setRange(0,MaxDelayMs); spread->setSuffix(text(" ms"));
        spread->setValue(settings.value("spread").toInt(300));
        sync.spreadMs=spread->value();
        picker->addWidget(spread);
        auto* split=new QSplitter;
        layout->addWidget(split,1);
        auto* cameras=new QWidget;
        auto* grid=new QGridLayout(cameras);
        grid->setContentsMargins(0,0,6,0);
        split->addWidget(cameras);
        auto* panel=new QWidget;
        auto* column=new QVBoxLayout(panel);
        column->setContentsMargins(6,0,0,0);
        split->addWidget(panel);
        split->setStretchFactor(0,2);
        split->setStretchFactor(1,1);
        split->setSizes({740,360});
        for (int i=0; i<Views; ++i) {
            auto& t=tiles[i];
            auto* section=new QVBoxLayout;
            grid->addLayout(section,i/2,i%2);
            auto* line=new QHBoxLayout;
            section->addLayout(line);
            t.name=new QLabel(QString::number(i+1));
            t.name->setTextFormat(Qt::PlainText);
            t.name->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
            line->addWidget(t.name,1);
            line->addWidget(new QLabel(text("Delay")));
            t.delay=new QSpinBox;
            t.delay->setObjectName(QStringLiteral("poseDelay%1").arg(i+1));
            t.delay->setRange(0,MaxDelayMs); t.delay->setSuffix(text(" ms")); t.delay->setEnabled(false);
            t.delay->setToolTip(text("Extra hold time after automatic network compensation"));
            line->addWidget(t.delay);
            t.options=new QToolButton;
            t.options->setObjectName(QStringLiteral("poseCameraSettings%1").arg(i+1));
            t.options->setIcon(ChatStyle::icon(ChatStyle::Settings,window->palette().color(QPalette::ButtonText)));
            t.options->setToolTip(text("Camera settings"));
            t.options->setAccessibleName(text("Camera %1").arg(i+1)+" · "+text("Camera settings"));
            t.options->hide();
            line->addWidget(t.options);
            auto* remove=new QPushButton(QStringLiteral("×"));
            remove->setObjectName(QStringLiteral("poseRemove%1").arg(i+1));
            remove->setToolTip(text("Remove camera")); remove->setFixedWidth(30);
            line->addWidget(remove);
            section->addWidget(t.canvas=new Canvas(false),1);
            t.canvas->setObjectName(QStringLiteral("poseView%1").arg(i+1));
            section->addWidget(t.status=new QLabel);
            t.status->setTextFormat(Qt::PlainText);
            t.status->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Preferred);
            reference->addItem(text("Camera %1").arg(i+1));
            connect(t.options,&QToolButton::clicked,window,[this,i]{ showSettings(i); });
            connect(remove,&QPushButton::clicked,window,[this,i]{ clear(i); });
            connect(t.delay,&QSpinBox::valueChanged,window,[this,i](int ms){
                sync.inputs[i].delayMs=ms;
                if (tiles[i].source.key.isEmpty()) return;
                settings.insert(tiles[i].source.key,ms);
                changed();
            });
        }
        auto* top=new QHBoxLayout;
        top->addWidget(new QLabel(text("3D view"))); top->addWidget(reference,1);
        load->setText(text("Load rig…"));
        top->addWidget(load); column->addLayout(top);
        column->addWidget(scene,1);
        mode->setWordWrap(true);
        mode->setText(text("Approximate 3D from one camera"));
        column->addWidget(mode);
        auto* sizes=new QHBoxLayout;
        for (int i=0; i<2; ++i) {
            auto* label=new QLabel(i ? "B" : "A");
            label->setStyleSheet(i ? "color:#dc9218;font-weight:bold" : "color:#13aa98;font-weight:bold");
            sizes->addWidget(label);
            height[i]->setRange(60,250);
            height[i]->setSuffix(text(" cm"));
            height[i]->setValue(settings.value(i?"b":"a").toInt(170));
            sizes->addWidget(height[i]);
            connect(height[i],&QSpinBox::valueChanged,window,[this]{ changed(); });
        }
        column->addLayout(sizes);
        auto* footer=new QHBoxLayout;
        status->setTextFormat(Qt::PlainText);
        status->setText(text("Select up to four cameras or broadcasts"));
        status->setWordWrap(true);
        start->setText(text("Start estimation"));
        footer->addWidget(status,1); footer->addWidget(start);
        layout->addLayout(footer);
        connect(spread,&QSpinBox::valueChanged,window,[this](int ms){
            sync.spreadMs=ms; sync.update(); changed();
        });
        connect(reference,&QComboBox::currentIndexChanged,window,[this]{ changed(); });
        connect(load,&QPushButton::clicked,window,[this]{ selectRig(); });
        connect(start,&QPushButton::clicked,window,[this]{ if (enabled) stop(); else launch(false); });
        connect(group,&QComboBox::currentIndexChanged,window,[this]{ broadcasts.clear(); refreshCatalog(); });
        connect(refresh,&QPushButton::clicked,window,[this]{ refreshCatalog(); });
        connect(add,&QPushButton::clicked,window,[this]{ addCamera(); });
        connect(publisher,&StreamPublishEngine::sourcesChanged,window,[this]{ populate(); });
        connect(publisher,&StreamPublishEngine::cameraControlsAvailabilityChanged,window,[this]{ updateSharedCamera(); });
        connect(publisher,&StreamPublishEngine::stateChanged,window,[this]{ updateSharedCamera(); });
        connect(publisher,&StreamPublishEngine::previewVideoChanged,window,[this](const QVariant& data,qint64 pts) {
            if (data.isNull()) return;
            for (int i=0; i<Views; ++i) {
                const auto& s=tiles[i].source;
                if (!s.shared) continue;
                if (s.group.isEmpty()) {
                    if (s.device!=this->publisher->cameraDevice() || pts<=0) continue;
                } else if (s.group!=this->publisher->group() || s.epoch!=this->publisher->epoch()) continue;
                const auto image=data.value<QImage>();
                if (!image.isNull()) localFrame(i,image,pts>0 ? pts : qint64(stream_latency_now()));
            }
        });
        connect(&tick,&QTimer::timeout,window,[this]{ update(); });
        connect(&worker,&QProcess::readyReadStandardOutput,window,[this]{ read(); });
        connect(&worker,&QProcess::readyReadStandardError,window,[this]{
            const auto logs=worker.readAllStandardError();
            if (logs.contains("Pose failed:")) DEBUG_ERROR(DEBUG_CATEGORY_VIDEO,"pose engine: %s",logs.right(1024).constData());
            else if (!logs.isEmpty()) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,"pose engine: %s",logs.constData());
        });
        connect(&worker,&QProcess::errorOccurred,window,[this](QProcess::ProcessError error){
            if (stopping) return;
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO,"pose worker error=%d %s",int(error),qPrintable(worker.errorString()));
            if (error==QProcess::FailedToStart) failed();
        });
        connect(&worker,&QProcess::finished,window,[this](int code){
            if (stopping || !enabled) return;
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO,"pose worker exited code=%d cpu=%d",code,cpu);
            if (!cpu) launch(true); else failed();
        });
        sampled=stream_latency_now();
        tick.start(15);
        refreshCatalog();
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose window opened channels=%d spread=%d ms",group->count()-1,sync.spreadMs);
    }
    ~State() {
        tick.stop();
        publisher->disconnect(window);
        publisher->setAnalysisPreview(false);
        gui_stream_watch({},owner);
        stop();
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose window closed");
    }

    void changed() {
        settings["a"]=height[0]->value(); settings["b"]=height[1]->value(); settings["spread"]=sync.spreadMs;
        emit window->settingsChanged(QString::fromUtf8(QJsonDocument(settings).toJson(QJsonDocument::Compact)));
        invalidate();
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose settings spread=%d height_cm=%d,%d reference=%d",sync.spreadMs,
                   height[0]->value(),height[1]->value(),reference->currentIndex()+1);
    }
    void invalidate() {
        ++generation; reset=true;
        scene->people={}; scene->update();
        for (auto& t : tiles) {
            t.completed.clear(); t.fps=0;
            t.canvas->people={}; t.canvas->update();
        }
    }
    void selectRig() {
        if (!rig.isEmpty()) {
            rig={}; invalidate(); load->setText(text("Load rig…")); mode->setText(text("Approximate 3D from one camera"));
            return;
        }
        const auto path=QFileDialog::getOpenFileName(window,text("Camera geometry in slot order"),{},QStringLiteral("JSON (*.json)"));
        if (path.isEmpty()) return;
        QFile file(path);
        if (file.open(QIODevice::ReadOnly) && file.size()<=65536) rig=QJsonDocument::fromJson(file.readAll()).object()["cameras"].toArray();
        auto valid=[](const QJsonValue& value) {
            const auto cam=value.toObject();
            if (cam["size"].toArray().size()!=2 || cam["center"].toArray().size()!=3) return false;
            for (const auto& key : {"K","R"}) {
                const auto matrix=cam[key].toArray();
                if (matrix.size()!=3) return false;
                for (const auto& row : matrix) if (row.toArray().size()!=3) return false;
            }
            return true;
        };
        if (rig.size()<2 || rig.size()>Views || !std::all_of(rig.cbegin(),rig.cend(),valid)) {
            rig={}; mode->setText(text("Invalid camera geometry"));
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO,"pose invalid rig file=%s",qPrintable(path));
            return;
        }
        invalidate(); load->setText(text("Clear rig"));
        mode->setText(text("Camera geometry loaded in slot order"));
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose external geometry cameras=%d",int(rig.size()));
    }
    void refreshCatalog() {
        const auto id=group->currentData().toString();
        if (!gui_stream_watch(id,owner) && !id.isEmpty()) {
            status->setText(text("Channel unavailable"));
            DEBUG_WARN(DEBUG_CATEGORY_STREAM,"pose watch failed group=%s",qPrintable(id));
        }
        if (id.isEmpty()) publisher->refreshSources();
        populate();
    }
    void populate() {
        const auto selected=source->currentData().toString();
        source->clear(); catalog.clear();
        const auto id=group->currentData().toString();
        if (id.isEmpty()) {
            for (const auto& camera : publisher->sources()) {
                if (camera.kind!=StreamVideoSource::Camera) continue;
                Source s;
                s.key="local/"+QString::fromLatin1(camera.id.toHex());
                s.label=camera.name; s.device=camera.id;
                s.config.device=camera.id; s.config.enabled=true;
                s.modes=camera.modes;
                catalog.append(s);
            }
        } else for (const auto& item : broadcasts) {
            Source s;
            s.label=group->currentText()+" · "+item.name;
            s.key=id+"/"+QString::fromLatin1(item.id.toHex());
            s.group=id; s.epoch=item.epoch; s.device=item.id; s.shared=item.self;
            catalog.append(s);
        }
        for (const auto& s : catalog) source->addItem(s.label,s.key);
        if (int i=source->findData(selected); i>=0) source->setCurrentIndex(i);
        source->setPlaceholderText(text("No active sources"));
    }
    void updateSharedCamera() {
        for (auto& t : tiles) {
            const auto& s=t.source;
            if (!s.shared || !s.group.isEmpty()) continue;
            const bool available=publisher->cameraControlsAvailable(s.device);
            t.options->setEnabled(available);
            t.options->setToolTip(text(available ? "Camera settings" : "Camera settings are available once the camera is ready."));
            if (!available && t.controls) { t.controls->close(); t.controls.clear(); }
        }
    }

    void applyMode(int i,StreamVideoMode mode) {
        auto& t=tiles[i];
        auto& s=t.source;
        if (!t.camera || !s.modes.contains(mode)) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO,"pose slot=%d unavailable camera mode %dx%d@%d",i+1,mode.size.width(),mode.size.height(),mode.fps);
            return;
        }
        if (s.mode()==mode && t.error.isEmpty()) return;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose slot=%d switching camera from %dx%d@%d to %dx%d@%d",
                   i+1,s.config.width,s.config.height,s.config.fps,mode.size.width(),mode.size.height(),mode.fps);
        s.setMode(mode);
        t.error.clear(); t.saveMode=true;
        sync.inputs[i]={};
        sync.inputs[i].delayMs=t.delay->value();
        t.canvas->image={}; t.converter.reset();
        invalidate();
        t.camera->configure(s.config);
    }

    QWidget* modePicker(int i) {
        auto& t=tiles[i];
        const auto& s=t.source;
        if (s.shared) {
            const auto mode=publisher->cameraMode();
            auto* note=new QLabel(text("%1 × %2 at %3 FPS. Change the mode in the broadcast window.")
                                  .arg(mode.size.width()).arg(mode.size.height()).arg(mode.fps));
            note->setWordWrap(true);
            return note;
        }
        if (s.modes.isEmpty()) {
            DEBUG_WARN(DEBUG_CATEGORY_VIDEO,"pose slot=%d camera reported no modes",i+1);
            return new QLabel(text("No capture modes reported by the camera."));
        }
        auto* panel=new QWidget;
        auto* row=new QGridLayout(panel);
        row->setContentsMargins(0,0,0,0);
        auto *size=new QComboBox, *fps=new QComboBox;
        size->setObjectName("poseResolution"); fps->setObjectName("poseFps");
        auto* apply=new QPushButton(text("Apply"));
        apply->setObjectName("poseApplyMode");
        auto* resolution=new QLabel(text("Video resolution"));
        auto* rate=new QLabel(text("Frame rate"));
        resolution->setBuddy(size); rate->setBuddy(fps);
        row->addWidget(resolution,0,0); row->addWidget(rate,0,1);
        row->addWidget(size,1,0); row->addWidget(fps,1,1); row->addWidget(apply,1,2);
        auto* limit=new QLabel(text("Preview is limited to %1 FPS.").arg(VideoCaptureRate::Standard));
        row->addWidget(limit,2,0,1,3);
        row->setColumnStretch(0,2); row->setColumnStretch(1,1);
        for (const auto& m : s.modes) {
            if (size->findData(m.size)<0) size->addItem(QStringLiteral("%1 × %2").arg(m.size.width()).arg(m.size.height()),m.size);
        }
        size->setCurrentIndex(size->findData(s.mode().size));
        auto reload=[this,i,size,fps] {
            const auto& s=tiles[i].source;
            const int target=fps->currentData().isValid() ? fps->currentData().toInt() : s.config.fps;
            fps->clear();
            int best=-1, distance=INT_MAX;
            for (const auto& m : s.modes) {
                if (m.size!=size->currentData().toSize()) continue;
                const int delta=std::abs(m.fps-target);
                if (delta<distance) { best=fps->count(); distance=delta; }
                fps->addItem(QString::number(m.fps)+" FPS",m.fps);
            }
            fps->setCurrentIndex(best);
        };
        auto selected=[size,fps] { return StreamVideoMode{size->currentData().toSize(),fps->currentData().toInt()}; };
        auto update=[this,i,selected,apply,limit] {
            const auto& t=tiles[i];
            const auto mode=selected();
            limit->setVisible(mode.fps>VideoCaptureRate::Standard);
            apply->setEnabled(t.source.modes.contains(mode) && (mode!=t.source.mode() || !t.error.isEmpty()));
        };
        connect(size,&QComboBox::currentIndexChanged,panel,reload);
        connect(fps,&QComboBox::currentIndexChanged,panel,update);
        connect(t.camera.get(),&VideoCapture::failed,panel,update);
        connect(apply,&QPushButton::clicked,panel,[this,i,selected,update]{ applyMode(i,selected()); update(); });
        reload(); update();
        return panel;
    }

    void showSettings(int i) {
        auto& t=tiles[i];
        const auto& s=t.source;
        if (s.key.isEmpty() || !s.group.isEmpty() || (!t.camera && !publisher->cameraControlsAvailable(s.device))) return;
        if (!t.controls || !t.controls->isVisible()) {
            auto* mode=modePicker(i);
            t.controls=t.camera ? new CameraControlsDialog(*t.camera,s.device,t.name->text(),window,mode)
                                : new CameraControlsDialog(*publisher,s.device,t.name->text(),window,mode);
            t.controls->setObjectName(QStringLiteral("poseCameraDialog%1").arg(i+1));
            DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose camera settings slot=%d shared=%d modes=%d",i+1,s.shared,int(s.modes.size()));
        }
        t.controls->show(); t.controls->raise(); t.controls->activateWindow();
    }

    void clear(int i) {
        auto& t=tiles[i];
        if (t.source.key.isEmpty()) return;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose removed slot=%d dropped=%u",i+1,sync.inputs[i].dropped);
        if (t.controls) { t.controls->close(); t.controls.clear(); }
        t.options->hide(); t.saveMode=false;
        t.options->setToolTip(text("Camera settings"));
        t.viewer.reset(); t.camera.reset(); t.converter.reset(); t.source={}; t.error.clear();
        t.canvas->image={}; t.name->setText(QString::number(i+1)); t.name->setToolTip({});
        t.status->clear(); t.delay->setValue(0); t.delay->setEnabled(false);
        t.completed.clear(); t.fps=0; t.excluded=false; t.delivery=-1; t.estimated=false;
        sync.inputs[i]={};
        invalidate();
        publisher->setAnalysisPreview(std::any_of(tiles.begin(),tiles.end(),[](auto& t){ return t.source.shared; }));
    }
    void addCamera() {
        int selected=source->currentIndex();
        if (selected<0 || selected>=catalog.size()) return;
        auto s=catalog[selected];
        if (s.group.isEmpty()) s.shared=publisher->cameraDevice()==s.device;
        int i=-1;
        for (int k=0; k<Views; ++k) {
            auto& t=tiles[k];
            if (t.source.key==s.key || (t.source.shared && s.shared)) {
                status->setText(text("Camera already added"));
                return;
            }
            if (t.source.key.isEmpty() && i<0) i=k;
        }
        if (i<0) { status->setText(text("All four cameras are in use")); return; }
        auto& t=tiles[i];
        if (s.group.isEmpty() && !s.shared) {
            const auto saved=settings.value("mode/"+s.key).toArray();
            const StreamVideoMode preferred{{saved.at(0).toInt(),saved.at(1).toInt()},saved.at(2).toInt()};
            if (s.modes.contains(preferred)) s.setMode(preferred);
            else {
                if (!saved.isEmpty()) DEBUG_WARN(DEBUG_CATEGORY_VIDEO,"pose slot=%d saved camera mode unavailable, selecting default",i+1);
                double best=1e9;
                for (const auto& m : s.modes) {
                    const double cost=std::abs(m.size.height()-720)+std::abs(m.size.width()-1280)*.5+std::abs(m.fps-30)*12;
                    if (cost>=best) continue;
                    best=cost; s.setMode(m);
                }
            }
        }
        t.source=s;
        t.name->setText(QString::number(i+1)+"  "+s.label);
        t.name->setToolTip(s.label);
        t.delay->setEnabled(true); t.delay->setValue(settings.value(s.key).toInt());
        t.options->setVisible(s.group.isEmpty());
        t.options->setEnabled(true);
        if (s.shared && s.group.isEmpty()) updateSharedCamera();
        if (s.shared) publisher->setAnalysisPreview(true);
        else if (!s.group.isEmpty()) t.viewer=std::make_unique<Receiver>(s.group,s.device,s.epoch);
        else {
            t.camera=std::make_unique<VideoCapture>(nullptr,VideoCapture::Usage::Stream);
            connect(t.camera.get(),&VideoCapture::frameReady,window,[this,i](const QImage& frame,qint64 pts){ localFrame(i,frame,pts); });
            connect(t.camera.get(),&VideoCapture::failed,window,[this,i](const QString& error){
                tiles[i].error=error;
                tiles[i].saveMode=false;
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO,"pose local camera %d failed: %s",i+1,qPrintable(error));
            });
            t.camera->configure(s.config);
        }
        invalidate();
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose added slot=%d source=%s shared=%d delay=%d",i+1,qPrintable(s.label),s.shared,t.delay->value());
    }
    void localFrame(int i,const QImage& image,qint64 pts) {
        Frame f; f.time=pts;
        if (pts<=0 || !pack(f,image)) return;
        sync.push(i,std::move(f));
        auto& t=tiles[i];
        if (!t.saveMode) return;
        t.saveMode=false;
        const auto& c=t.source.config;
        settings["mode/"+t.source.key]=QJsonArray{c.width,c.height,c.fps};
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose slot=%d mode active requested=%dx%d@%d first_frame=%dx%d",
                   i+1,c.width,c.height,c.fps,image.width(),image.height());
        emit window->settingsChanged(QString::fromUtf8(QJsonDocument(settings).toJson(QJsonDocument::Compact)));
    }
    void launch(bool forceCpu) {
        enabled=true; busy=false; ready=false; reset=true; cpu=forceCpu;
        auto program=QCoreApplication::applicationDirPath()+"/vibechat-pose";
#ifdef _WIN32
        program+=".exe";
#endif
        start->setText(text("Stop estimation"));
        status->setText(cpu ? text("Retrying on CPU…") : text("Loading models…"));
        deadline=stream_latency_now()+90000000;
        DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose launching %s cpu=%d",qPrintable(program),cpu);
        worker.start(program,cpu ? QStringList{"--cpu"} : QStringList{});
    }
    void stop() {
        stopping=true;
        enabled=false; ready=false; busy=false;
        if (worker.state()!=QProcess::NotRunning) {
            worker.kill();
            if (!worker.waitForFinished(1500)) DEBUG_WARN(DEBUG_CATEGORY_VIDEO,"pose worker stop timeout");
        }
        stopping=false;
        running={};
        invalidate();
        status->setText(text("Estimation stopped"));
        start->setText(text("Start estimation"));
    }
    void failed() {
        stop();
        status->setText(text("Estimation failed. Check the video log."));
    }
    void read() {
        while (!stopping && worker.canReadLine()) {
            const auto response=QJsonDocument::fromJson(worker.readLine()).object();
            if (response.contains("backend")) {
                ready=true;
                cpu=response["backend"].toString()=="CPU";
                deadline=0;
                status->setText(response["profile"].toString()+"  ·  "+response["backend"].toString());
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose ready %s",qPrintable(status->text()));
                continue;
            }
            const auto views=response["views"].toArray();
            if (!busy || views.size()!=Views) {
                DEBUG_ERROR(DEBUG_CATEGORY_VIDEO,"pose invalid worker reply busy=%d views=%d",busy,int(views.size()));
                worker.kill();
                return;
            }
            busy=false; deadline=0;
            if (sent!=generation) { running={}; continue; }
            for (int i=0; i<Views; ++i) {
                if (running[i].pixels.isEmpty()) continue;
                auto& t=tiles[i];
                t.completed.push_back(stream_latency_now());
                if (sync.inputs[i].excluded) continue;
                t.canvas->image=preview(running[i],t.converter); t.canvas->people=views[i].toArray();
                t.canvas->update();
            }
            running={};
            scene->people=response["people"].toArray();
            scene->update();
            const int count=response["triangulated"].toInt(), ref=response["ref"].toInt()+1;
            if (!rig.isEmpty() && !response["calibrated"].toInt()) mode->setText(text("Invalid camera geometry"));
            else if (count) mode->setText(text("3D · %1 triangulated joints · hollow points estimated").arg(count));
            else mode->setText(text("Approximate 3D · camera %1").arg(ref));
            DEBUG_TRACE(DEBUG_CATEGORY_VIDEO,"pose result reference=%d triangulated=%d calibrated=%d elapsed_us=%lld",ref,count,
                        response["calibrated"].toInt(),(long long)(stream_latency_now()-submitted));
        }
    }
    void update() {
        const qint64 now=stream_latency_now();
        if (deadline && enabled && now>deadline) {
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO,"pose worker timeout ready=%d busy=%d cpu=%d",ready,busy,cpu);
            deadline=0;
            worker.kill();
        }
        for (int i=0; i<Views; ++i) {
            auto& t=tiles[i];
            if (!t.viewer) continue;
            for (auto& f : t.viewer->drain()) sync.push(i,std::move(f));
            if (t.viewer->isFinished()) t.error=text("Broadcast ended");
        }
        sync.update();
        const double seconds=(now-sampled)*1e-6;
        for (int i=0; i<Views; ++i) {
            auto& t=tiles[i];
            if (t.source.key.isEmpty()) continue;
            auto& in=sync.inputs[i];
            if (in.excluded!=t.excluded) {
                t.excluded=in.excluded;
                DEBUG_INFO(DEBUG_CATEGORY_VIDEO,"pose slot=%d excluded=%d lag_ms=%lld limit_ms=%d",i+1,in.excluded,
                           (long long)(in.lag/1000),sync.spreadMs);
                t.canvas->people={}; t.canvas->update();
            }
            if (!in.history.empty()) {
                const auto& f=in.history.back();
                t.delivery=f.delivery; t.estimated=f.estimated;
                if ((!ready || t.excluded || t.canvas->image.isNull()) && t.canvas->property("stamp").toLongLong()!=f.time) {
                    t.canvas->setProperty("stamp",f.time);
                    t.canvas->image=preview(f,t.converter); t.canvas->update();
                }
            }
            if (seconds>=1) {
                auto& times=t.completed;
                while (times.size()>2 && times[1]<now-3000000) times.pop_front();
                t.fps=0;
                if (times.size()>=2 && !t.excluded) {
                    const auto interval=std::max<qint64>(1,times.back()-times.front());
                    const auto period=interval/qint64(times.size()-1);
                    if (now-times.back()<=std::max<qint64>(2000000,period*2)) t.fps=(times.size()-1)*1e6/interval;
                }
            }
            QString label;
            if (!t.error.isEmpty()) label=t.error;
            else if (in.newest<0) label=text("Waiting for frames…");
            else {
                if (t.excluded) label=text("Excluded")+" · ";
                else if (now-in.newest>1000000) label=text("No recent frames")+" · ";
                label+=QString::number(t.fps,'f',1)+" FPS · Δ "+QString::number(in.lag/1000)+text(" ms");
                if (t.viewer) label+=" · "+text("Network")+" "+(t.estimated ? "~" : "")+
                    (t.delivery<0 ? "?" : QString::number(t.delivery/1000)+text(" ms"));
            }
            if (label!=t.status->text()) { t.status->setText(label); t.status->setToolTip(label); }
            if (now>=nextLog) DEBUG_DEBUG(DEBUG_CATEGORY_VIDEO,
                "pose slot=%d fps=%.2f lag_ms=%lld network_us=%lld estimated=%d dropped=%u queued=%d excluded=%d",
                i+1,t.fps,(long long)(in.lag/1000),(long long)t.delivery,t.estimated,in.dropped,int(in.history.size()),in.excluded);
        }
        if (seconds>=1) sampled=now;
        if (now>=nextLog) nextLog=now+5000000;
        if (!enabled || !ready || busy || !sync.take(now,running)) return;
        QJsonArray sizes;
        for (const auto& f : running) sizes.append(f.pixels.isEmpty() ? QJsonArray{} : QJsonArray{f.size.width(),f.size.height()});
        QJsonObject request{{"sizes",sizes},{"ref",reference->currentIndex()},{"heights",QJsonArray{height[0]->value(),height[1]->value()}},
                            {"time",sync.position},{"reset",reset},{"rig",rig}};
        submitted=now; sent=generation; busy=true; reset=false; deadline=now+(cpu ? 180000000 : 60000000);
        auto send=[this](const QByteArray& data) {
            if (worker.write(data)==data.size()) return true;
            DEBUG_ERROR(DEBUG_CATEGORY_VIDEO,"pose IPC write failed %s",qPrintable(worker.errorString()));
            worker.kill();
            return false;
        };
        if (!send(QJsonDocument(request).toJson(QJsonDocument::Compact)+'\n')) return;
        for (const auto& f : running) if (!f.pixels.isEmpty() && !send(f.pixels)) return;
    }
};

MotionWindow::MotionWindow(const QList<ChannelRow>& channels,const QString& saved,StreamPublishEngine* publisher,QWidget* parent)
    : QWidget(parent,Qt::Window), state(std::make_unique<State>(this,channels,saved,publisher)) {
    setAttribute(Qt::WA_DeleteOnClose);
    setWindowTitle("Motion Estimation");
    resize(1160,740);
}
MotionWindow::~MotionWindow() = default;

void MotionWindow::onSources(const uint8_t* data,int length) {
    StreamSourceSnapshot snapshot;
    if (!parseStreamSources(data,length,snapshot) || !snapshot.valid || snapshot.group!=state->group->currentData().toString()) return;
    state->broadcasts=std::move(snapshot.sources);
    state->populate();
}
