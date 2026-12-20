#include "editor.h"
#include "counter_flash.h"
#include "delay_scale.h"

#include "vstgui/lib/cdrawcontext.h"
#include "vstgui/lib/cdrawmethods.h"
#include "vstgui/lib/cframe.h"
#include "vstgui/lib/cgradient.h"
#include "vstgui/lib/controls/cbuttons.h"
#include "vstgui/lib/controls/coptionmenu.h"
#include "vstgui/lib/controls/ctextedit.h"
#include "vstgui/lib/controls/icontrollistener.h"
#include "vstgui/lib/controls/itexteditlistener.h"
#include "vstgui/lib/cviewcontainer.h"
#include "vstgui/lib/cvstguitimer.h"
#include "vstgui/lib/events.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <functional>

namespace rtla {
namespace {

namespace vg = VSTGUI;
using vg::CColor;
using vg::CPoint;
using vg::CRect;
constexpr CColor background{22, 31, 43}, fieldBg{32, 44, 59}, ink{226, 236, 245}, dim{168, 186, 204};
constexpr CColor grid{52, 69, 88}, route{106, 132, 157}, cyan{121, 215, 234}, green{139, 226, 173};
constexpr CColor gold{255, 195, 115}, red{255, 142, 152};
constexpr CColor yellow{254, 221, 110};
constexpr int trackLeft = 160, trackRight = 394, railY = 255;
constexpr int rowsTop = 286, rowHeight = 39, visibleRows = 4, rowsBottom = rowsTop + visibleRows * rowHeight;
constexpr int trunkX = 561, listenY = 79;
constexpr int underrunX = 465, recoveredX = 500, lostX = 535;
constexpr int meterLeft = 72, meterRight = 150;

vg::SharedPointer<vg::CFontDesc> font(int size, bool mono = false) {
    return vg::owned(new vg::CFontDesc(mono ? "monospace" : "sans-serif", size));
}

void line(vg::CDrawContext* ctx, double x1, double y1, double x2, double y2, CColor c) {
    ctx->setFrameColor(c); ctx->setLineWidth(1); ctx->drawLine({x1, y1}, {x2, y2});
}

void rect(vg::CDrawContext* ctx, CRect r, CColor c) {
    ctx->setFillColor(c); ctx->drawRect(r, vg::kDrawFilled);
}

void arrow(vg::CDrawContext* ctx, double x1, double y, double x2, CColor c) {
    const int d = x2 > x1 ? 1 : -1;
    line(ctx, x1, y, x2, y, c);
    line(ctx, x2 - 4 * d, y - 4, x2, y, c);
    line(ctx, x2 - 4 * d, y + 4, x2, y, c);
}

void text(vg::CDrawContext* ctx, const char* s, CRect r, vg::CFontRef f, CColor c = ink, vg::CHoriTxtAlign a = vg::kLeftText) {
    ctx->setFont(f); ctx->setFontColor(c); ctx->drawString(s, r, a);
}

void shortName(vg::CDrawContext* ctx, const Name& name, CRect r, vg::CFontRef f, CColor c = ink) {
    const vg::UTF8String full{std::string(nameText(name))};
    const auto visible = vg::CDrawMethods::createTruncatedText(vg::CDrawMethods::kTextTruncateTail, full, f, r.getWidth());
    text(ctx, visible.getString().c_str(), r, f, c);
}

void counterHeading(vg::CDrawContext* ctx, const char* s, int x, vg::CFontRef f) {
    vg::CGraphicsTransform rotation;
    rotation.rotate(-90.).translate(x, rowsTop - 3.);
    const vg::CDrawContext::Transform scoped(*ctx, rotation);
    text(ctx, s, {0, -8, 74, 8}, f, dim);
}

void levelMeter(vg::CDrawContext* ctx, unsigned level, int y) {
    const auto at = [](double fraction) { return meterLeft + (meterRight - meterLeft) * fraction; };
    const auto dbAt = [](double db) { return 1. - db / meterFloorDbfs; };
    const auto top = double(y), bottom = top + 6;
    const auto right = at(std::min(level, 1000u) / 1000.);
    const auto hot = at(dbAt(-12.));
    rect(ctx, {meterLeft, top, meterRight, bottom}, grid);
    if (right > meterLeft) rect(ctx, {meterLeft, top, std::min(hot, right), bottom}, green);
    if (right > hot) rect(ctx, {hot, top, right, bottom}, gold);
    for (const int db : {-48, -36, -24, -12, -6}) {
        const auto x = at(dbAt(db));
        line(ctx, x, top, x, bottom, background);
    }
    if (level >= 1000) rect(ctx, {meterRight - 3., top, meterRight, bottom}, red);
}

double position(double ms) {
    return trackLeft + (trackRight - trackLeft) * delayPosition(ms);
}

unsigned delayAt(double px) {
    return delayAtPosition((px - trackLeft) / (trackRight - trackLeft));
}

class BufferView final : public vg::CView {
public:
    using Commit = std::function<void(unsigned, unsigned)>;
    explicit BufferView(Commit action) : CView({12, 201, 566, editorHeight - 4}), commit(std::move(action)) { setWantsFocus(true); }

    void update(const UiSnapshot& view, const Config& cfg) {
        count = 0;
        const auto now = CounterFlash::Clock::now();
        sources = view.source;
        for (unsigned i = 0; i < sources.size(); ++i) {
            const auto& s = sources[i];
            if (!s.peer.port) { flash[i] = {}; continue; }
            flash[i].update(s.session, view.counterReset, {s.underruns, s.recovered, s.lost}, now);
            order[unsigned(count++)] = i;
        }
        first = std::clamp(first, 0, lastPage());
        if (drag == none || drag == scroll) { low = cfg.minMs; high = cfg.maxMs; }
        invalid();
    }

    bool hasSources() const { return count != 0; }

    std::string sourceTooltip(unsigned row) const {
        if (first + int(row) >= count) return {};
        const auto& s = sources[order[unsigned(first) + row]];
        if (nameText(s.name).empty()) return {};
        return std::string(nameText(s.name)) + " (" + endpointText(s.peer.unpack()) + ')';
    }

    void draw(vg::CDrawContext* ctx) override {
        ctx->setDrawMode(vg::kAntiAliasing);
        line(ctx, 12, 202, 546, 202, grid);
        text(ctx, "Buffer depth (ms)", {trackLeft, railY - 49, trackRight, railY - 28}, normal, ink, vg::kCenterText);
        char name[96];
        text(ctx, "Source", {12, 250, 145, 277}, small, dim);
        text(ctx, "dBFS", {meterLeft, 250, meterRight, 277}, small, dim, vg::kCenterText);
        text(ctx, "Jit ms", {405, 250, 446, 277}, small, dim, vg::kRightText);
        counterHeading(ctx, "Underrun", underrunX, small);
        counterHeading(ctx, "Recovered", recoveredX, small);
        counterHeading(ctx, "Lost", lostX, small);

        const auto minX = position(low), maxX = position(high);
        line(ctx, trackLeft, railY, trackRight, railY, grid);
        line(ctx, minX, railY, maxX, railY, cyan);
        if (maxX - minX < 33.) {
            std::snprintf(name, sizeof(name), "%u–%u", low, high);
            text(ctx, name, {(minX + maxX) / 2 - 28, railY - 29., (minX + maxX) / 2 + 28, railY - 12.}, small, ink, vg::kCenterText);
        } else {
            std::snprintf(name, sizeof(name), "%u", low);
            text(ctx, name, {minX - 16, railY - 29., minX + 16, railY - 12.}, small, cyan, vg::kCenterText);
            std::snprintf(name, sizeof(name), "%u", high);
            text(ctx, name, {maxX - 16, railY - 29., maxX + 16, railY - 12.}, small, ink, vg::kCenterText);
        }
        for (const int ms : delayTicksMs) {
            const auto x = position(ms);
            line(ctx, x, railY + 1, x, railY + 6, route);
            std::snprintf(name, sizeof(name), "%d", ms);
            text(ctx, name, {x - 13, railY + 8, x + 13, railY + 23}, small, dim, vg::kCenterText);
        }
        ctx->setFillColor(cyan);
        ctx->drawPolygon({{minX - 7, railY - 10}, {minX + 7, railY - 10}, {minX, railY - 1}}, vg::kDrawFilled);
        ctx->setFillColor(ink);
        ctx->drawPolygon({{maxX - 7, railY + 8}, {maxX + 7, railY + 8}, {maxX, railY}}, vg::kDrawFilled);

        const int tip = rowsTop + (std::min(count - first, visibleRows) - 1) * rowHeight + rowHeight / 2;
        if (count) line(ctx, trunkX, getViewSize().top, trunkX, tip, cyan);
        const bool scrolling = lastPage() != 0;
        const auto now = CounterFlash::Clock::now();
        for (int i = 0; i < visibleRows; ++i) {
            const int y = rowsTop + i * rowHeight;
            line(ctx, 12, y, scrolling ? 546 : 552, y, grid);
            if (first + i >= count) continue;
            const auto index = order[unsigned(first + i)];
            const auto& s = sources[index];
            const auto peer = endpointText(s.peer.unpack());
            const auto marker = s.state == 2 ? gold : cyan;
            const CRect sourceText{12, double(y + 2), 156, double(y + 20)};
            if (nameText(s.name).empty()) text(ctx, peer.c_str(), sourceText, mono);
            else shortName(ctx, s.name, sourceText, small);
            text(ctx, s.state == 2 ? "Starved" : s.state == 1 ? "Playing" : "Buffering",
                {12, double(y + 19), 72, double(y + 35)}, small, s.state == 2 ? gold : dim);
            levelMeter(ctx, s.level, y + 24);
            line(ctx, trackLeft, y + 13, trackRight, y + 13, grid);
            line(ctx, minX, y + 9, minX, y + 17, grid);
            line(ctx, maxX, y + 9, maxX, y + 17, grid);
            auto light = marker; light.alpha = 120;
            const auto start = position(s.low / 1000.), end = position(s.high / 1000.);
            rect(ctx, {start, double(y + 11), std::max(start + 1., end), double(y + 15)}, light);
            const auto x = position(s.average / 1000.);
            ctx->setFillColor(marker); ctx->drawEllipse({x - 4, double(y + 9), x + 4, double(y + 17)}, vg::kDrawFilled);
            std::snprintf(name, sizeof(name), "%.1f–%.1f ms · %.1f avg", s.low / 1000., s.high / 1000., s.average / 1000.);
            text(ctx, name, {trackLeft, double(y + 18), trackRight, double(y + 35)}, small, dim);
            const auto counter = [&](int column, unsigned item, unsigned value, CColor highlight) {
                std::snprintf(name, sizeof(name), "%03u", value % 1000);
                const auto color = flash[index].lit(item, now) ? highlight : ink;
                text(ctx, name, {column - 12., double(y + 7), column + 12., double(y + 32)}, mono, color, vg::kCenterText);
            };
            std::snprintf(name, sizeof(name), "%.2f", s.jitter / 1000.);
            text(ctx, name, {405, double(y + 7), 446, double(y + 32)}, mono, ink, vg::kRightText);
            counter(underrunX, 0, s.underruns, red);
            counter(recoveredX, 1, s.recovered, yellow);
            counter(lostX, 2, s.lost, red);
            arrow(ctx, scrolling ? 552 : 549, y + rowHeight / 2, trunkX, route);
        }
        if (scrolling) {
            const auto y = rowsTop + first * double(rowHeight * visibleRows) / count;
            const auto h = double(rowHeight * visibleRows * visibleRows) / count;
            rect(ctx, {548, rowsTop + 1., 551, rowsBottom - 1.}, grid);
            rect(ctx, {548, y + 1, 551, y + h - 1}, route);
        }
        setDirty(false);
    }

    void onMouseDownEvent(vg::MouseDownEvent& e) override {
        if (!e.buttonState.isLeft()) return;
        const auto p = e.mousePosition;
        if (p.y >= railY - 14 && p.y <= railY + 14 && p.x >= trackLeft - 10 && p.x <= trackRight + 10) {
            const auto dl = std::abs(p.x - position(low)), dh = std::abs(p.x - position(high));
            drag = std::abs(dl - dh) < 4 ? (p.y < railY ? minimum : maximum) : (dl < dh ? minimum : maximum);
        } else if (p.x >= 546 && p.y >= rowsTop && p.y <= rowsBottom && lastPage()) drag = scroll;
        else return;
        move(p); e.consumed = true;
    }

    void onMouseMoveEvent(vg::MouseMoveEvent& e) override {
        if (drag == none) return;
        move(e.mousePosition); e.consumed = true;
    }

    void onMouseUpEvent(vg::MouseUpEvent& e) override {
        if (drag == none) return;
        move(e.mousePosition);
        const bool delays = drag != scroll;
        drag = none; e.consumed = true;
        if (delays) commit(low, high);
    }

    void onMouseCancelEvent(vg::MouseCancelEvent&) override { drag = none; }

    void onMouseWheelEvent(vg::MouseWheelEvent& e) override {
        if (!lastPage() || !e.deltaY || e.mousePosition.y < rowsTop || e.mousePosition.y > rowsBottom) return;
        first = std::clamp(first + (e.deltaY < 0 ? 1 : -1), 0, lastPage());
        invalid(); e.consumed = true;
    }

    void onKeyboardEvent(vg::KeyboardEvent& e) override {
        if (e.type != vg::EventType::KeyDown) return;
        using Key = vg::VirtualKey;
        if (e.virt == Key::PageUp || e.virt == Key::PageDown)
            first = std::clamp(first + (e.virt == Key::PageUp ? -visibleRows : visibleRows), 0, lastPage());
        else if (e.virt == Key::Left || e.virt == Key::Right) {
            const int step = e.virt == Key::Left ? -1 : 1;
            if (e.modifiers.has(vg::ModifierKey::Shift)) high = unsigned(std::clamp(int(high) + step, int(low), int(maxDelayMs)));
            else low = unsigned(std::clamp(int(low) + step, 1, int(high)));
            commit(low, high);
        } else return;
        invalid(); e.consumed = true;
    }

private:
    enum Drag { none, minimum, maximum, scroll } drag = none;
    int lastPage() const { return std::max(0, count - visibleRows); }
    void move(CPoint pt) {
        if (drag == scroll) {
            const auto y = (pt.y - rowsTop) / (rowsBottom - rowsTop);
            first = std::clamp(int(std::lround(y * lastPage())), 0, lastPage());
        } else if (drag == minimum) low = std::min(high, delayAt(pt.x));
        else if (drag == maximum) high = std::max(low, delayAt(pt.x));
        invalid();
    }

    Commit commit;
    unsigned low = 10, high = 100;
    int count{}, first{};
    std::array<UiSource, maxSources> sources{};
    std::array<unsigned, maxSources> order{};
    std::array<CounterFlash, maxSources> flash{};
    vg::SharedPointer<vg::CFontDesc> normal = font(13), small = font(11), mono = font(11, true);
};

class PowerButton final : public vg::CTextButton {
public:
    using CTextButton::CTextButton;
    bool on{}, available{};
    void draw(vg::CDrawContext* ctx) override {
        CTextButton::draw(ctx);
        const auto p = getViewSize().getCenter();
        const auto color = on ? green : available ? dim : route;
        ctx->setDrawMode(vg::kAntiAliasing);
        ctx->setFrameColor(color); ctx->setLineWidth(1);
        ctx->drawEllipse({p.x - 5, p.y - 5, p.x + 5, p.y + 5}, vg::kDrawStroked);
        rect(ctx, {p.x - 2, p.y - 7, p.x + 2, p.y}, fieldBg);
        line(ctx, p.x, p.y - 6, p.x, p.y + 1, color);
    }
};

class FoundButton final : public vg::CTextButton {
public:
    using CTextButton::CTextButton;
    void show(const NamedListener& listener, bool add) {
        name = listener.name; canAdd = add;
        address = endpointText(listener.endpoint);
        const auto label = nameText(name);
        setTitle(label.empty() ? (address + (add ? "  +" : "")).c_str() : "");
        const auto tip = label.empty() ? address : std::string(label) + " (" + address + ')';
        setTooltipText(tip.c_str());
    }
    void draw(vg::CDrawContext* ctx) override {
        CTextButton::draw(ctx);
        if (nameText(name).empty()) return;
        const auto r = getViewSize();
        const auto color = canAdd ? ink : dim;
        shortName(ctx, name, {r.left + 5, r.top, r.right - 19, r.top + 13}, getFont(), color);
        text(ctx, address.c_str(), {r.left + 5, r.top + 12, r.right - 19, r.bottom}, secondary, dim);
        if (canAdd) text(ctx, "+", {r.right - 17, r.top, r.right - 4, r.bottom}, getFont(), cyan, vg::kCenterText);
    }
private:
    Name name{};
    bool canAdd{};
    std::string address;
    vg::SharedPointer<vg::CFontDesc> secondary = rtla::font(10);
};

class SourceHover final : public vg::CView {
public:
    SourceHover(CRect r, BufferView& buffer) : CView(r), graph(buffer) {}
    void onMouseWheelEvent(vg::MouseWheelEvent& event) override { graph.onMouseWheelEvent(event); }
private:
    BufferView& graph;
};

class PacketMenu final : public vg::COptionMenu {
public:
    using COptionMenu::COptionMenu;
    void draw(vg::CDrawContext* ctx) override {
        COptionMenu::draw(ctx);
        const auto p = getViewSize().getCenter();
        const auto x = getViewSize().right - 8;
        line(ctx, x - 3, p.y - 1, x, p.y + 2, dim);
        line(ctx, x, p.y + 2, x + 3, p.y - 1, dim);
    }

    void showChoice(uint16_t value) {
        const auto i = std::find(packetChoices.begin(), packetChoices.end(), value);
        const int standard = int(packetChoices.size());
        if (getNbEntries() > standard) removeEntry(standard);
        if (i == packetChoices.end()) { // Уже сохранённый нестандартный размер не включаем в список новых вариантов.
            addEntry(std::to_string(value).c_str())->setEnabled(false);
            setCurrent(standard);
        } else setCurrent(int(i - packetChoices.begin()));
        invalid();
    }
};

class Panel final : public vg::CViewContainer, public vg::IControlListener, public vg::TextEditListenerAdapter {
public:
    explicit Panel(EditorModel& m) : CViewContainer({0, 0, editorWidth, editorHeight}), model(m) {
        setBackgroundColor(background);
        label({12, 8, 77, 36}, "RTLA", 20, ink);
        label({72, 10, 196, 36}, "Realtime LAN Audio", 11, dim);
        header = label({200, 10, 556, 36}, "", 12, dim);
        label({12, 42, 226, 65}, "Send destinations", 13, ink);
        label({342, 42, 418, 65}, "Listen", 13, ink);
        nameField = edit({412, 42, 546, 64}, "Name");
        nameField->setFont(font(12));
        for (unsigned i = 0; i < 3; ++i) {
            const int y = 68 + 27 * int(i);
            auto* p = new PowerButton({12, double(y), 33, double(y + 22)}, this, powerTag + int(i), "");
            styleButton(*p); addView(p); power[i] = p;
            label({37, double(y), 45, double(y + 22)}, std::to_string(i + 1).c_str(), 11, dim);
            addresses[i] = addressFields(48, y);
        }
        addresses[3] = addressFields(368, 68);
        passthru = button({246, 68, 315, 90}, "Passthru", passthruTag);
        localAudio = label({233, 89, 328, 108}, "Local audio", 11, dim, vg::kCenterText);
        label({342, 97, 382, 119}, "Found", 11, dim);
        for (unsigned i = 0; i < found.size(); ++i) {
            const auto y = 96. + 25 * i;
            auto* b = new FoundButton({382, y, 544, y + 24}, this, foundTag + int(i), "");
            styleButton(*b); addView(b); found[i] = b;
        }
        more = button({546, 123, 560, 145}, "›", moreTag);
        emptyFound = label({385, 97, 548, 119}, "", 11, dim);

        label({12, 155, 84, 177}, "smp/packet", 11, ink);
        packets = new PacketMenu({82, 155, 139, 177}, this, packetsTag);
        packets->setFont(font(11, true)); packets->setFontColor(ink);
        packets->setBackColor(fieldBg); packets->setFrameColor(grid);
        packets->setHoriAlign(vg::kLeftText); packets->setTextInset({4, 0});
        for (auto v : packetChoices) packets->addEntry(v ? std::to_string(v).c_str() : "Auto");
        addView(packets);
        format = checkbox(146, 87, "Float32", formatTag);
        redundant = checkbox(232, 123, "Redundant", redundantTag);
        message = label({12, 179, 546, 199}, "", 11, gold);
        graph = new BufferView([this](unsigned low, unsigned high) {
            auto cfg = model.editorConfig(); cfg.minMs = uint16_t(low); cfg.maxMs = uint16_t(high); submit(cfg);
        });
        addView(graph);
        for (unsigned i = 0; i < sourceHover.size(); ++i) {
            const auto y = double(rowsTop + rowHeight * i);
            sourceHover[i] = new SourceHover({12, y, 156, y + 20}, *graph);
            addView(sourceHover[i]);
        }
        button({453, 206, 546, 226}, "Clear counters", clearCountersTag);
        synchronize(model.editorConfig(), true);
    }

    ~Panel() override {
        nameField->unregisterTextEditListener(this);
        for (auto& pair : addresses) { pair.ip->unregisterTextEditListener(this); pair.port->unregisterTextEditListener(this); }
    }

    bool attached(vg::CView* parent) override {
        if (!CViewContainer::attached(parent)) return false;
        if (auto* frame = getFrame()) frame->enableTooltips(true);
        timer = vg::owned(new vg::CVSTGUITimer([this](auto*) { refresh(); }, 100));
        refresh(); return true;
    }

    bool removed(vg::CView* parent) override {
        if (timer) { timer->stop(); timer = nullptr; }
        return CViewContainer::removed(parent);
    }

    void drawBackgroundRect(vg::CDrawContext* ctx, const CRect& update) override {
        CViewContainer::drawBackgroundRect(ctx, update);
        ctx->setDrawMode(vg::kAntiAliasing);
        if (displayed.passthru) {
            line(ctx, 227, listenY, 245, listenY, route);
            arrow(ctx, 315, listenY, 340, route);
        } else {
            line(ctx, 227, listenY, 240, listenY, grid);
            line(ctx, 321, listenY, 340, listenY, grid);
        }
        if (listenState == ListenState::open) {
            line(ctx, 351, 79, 354, 82, green); line(ctx, 354, 82, 361, 75, green);
        } else if (listenState == ListenState::failed) {
            line(ctx, 351, 75, 358, 82, red); line(ctx, 358, 75, 351, 82, red);
        } else {
            line(ctx, 352, 79, 359, 79, dim);
        }
        if (graph->hasSources()) {
            line(ctx, trunkX, listenY, trunkX, graph->getViewSize().top, cyan);
            arrow(ctx, trunkX, listenY, 549, cyan);
        }
    }

    void valueChanged(vg::CControl* control) override {
        auto cfg = model.editorConfig();
        const int tag = control->getTag();
        if (tag == formatTag) cfg.float32 = control->getValue() != 0.;
        else if (tag == redundantTag) cfg.redundant = control->getValue() != 0.;
        else if (tag == packetsTag) {
            const auto index = unsigned(packets->getCurrentIndex());
            if (index >= packetChoices.size() || packetChoices[index] > packetLimit(cfg, model.editorSnapshot())) {
                packets->showChoice(cfg.frames); return;
            }
            cfg.frames = packetChoices[index];
        }
        else {
            if (control->getValue() != control->getMax()) return;
            if (tag == passthruTag) cfg.passthru = !cfg.passthru;
            else if (tag == clearCountersTag) { model.clearCounters(); refresh(); return; }
            else if (tag >= powerTag && tag < powerTag + 3) {
                const auto i = unsigned(tag - powerTag);
                if (!cfg.to[i].port) return;
                cfg.sendMuted ^= uint8_t(1u << i);
            } else if (tag >= foundTag && tag < foundTag + 2) {
                addFound(cfg, foundPeer[unsigned(tag - foundTag)]); return;
            } else if (tag == moreTag) {
                foundOffset += unsigned(found.size()); refresh(); return;
            } else return;
        }
        submit(cfg);
    }

    void onTextEditPlatformControlLostFocus(vg::CTextEdit* f) override {
        auto cfg = model.editorConfig();
        if (f == nameField) {
            const auto raw = f->getText().getString();
            if (!parseName(raw, cfg.name)) { invalidField(f, "Name must be single-line UTF-8 (up to 32 bytes)"); return; }
            f->setFrameColor(grid);
            submit(cfg);
            return;
        }
        for (unsigned i = 0; i < addresses.size(); ++i) {
            auto& box = addresses[i];
            if (box.ip != f && box.port != f) continue;
            const auto ip = trimmed(box.ip), port = trimmed(box.port);
            Endpoint ep;
            const auto entered = trimmed(f);
            const bool pasted = entered.find(':') != std::string::npos;
            const bool empty = ip.empty() && port.empty();
            if (!empty && !parseEndpoint(pasted ? entered : ip + ':' + port, ep)) {
                invalidField(f, "Enter IPv4 and port (1–65535)"); return;
            }
            const auto previous = i == 3 ? cfg.listen : cfg.to[i];
            if (i == 3) cfg.listen = ep;
            else {
                cfg.to[i] = ep;
                if (!previous.port || !ep.port) cfg.sendMuted |= uint8_t(1u << i);
            }
            box.ip->setFrameColor(grid); box.port->setFrameColor(grid);
            submit(cfg);
            const auto accepted = model.editorConfig();
            if ((i == 3 ? accepted.listen : accepted.to[i]) == ep) showAddress(box, ep);
            return;
        }
    }

private:
    struct AddressFields { vg::CTextEdit *ip, *port; };
    static constexpr int passthruTag = 10, formatTag = 11, redundantTag = 12, moreTag = 13, packetsTag = 14, clearCountersTag = 15;
    static constexpr int powerTag = 20, foundTag = 30;
    EditorModel& model;
    Config displayed;
    ListenState listenState = ListenState::pending;
    std::array<AddressFields, 4> addresses{};
    std::array<PowerButton*, 3> power{};
    std::array<FoundButton*, 2> found{};
    std::array<SourceHover*, visibleRows> sourceHover{};
    vg::CTextEdit* nameField{};
    std::array<Endpoint, 2> foundPeer{};
    unsigned foundOffset{};
    int displayedPacket = -1;
    PacketMenu* packets{};
    vg::CTextButton *passthru{}, *more{};
    vg::CCheckBox *format{}, *redundant{};
    vg::CTextLabel *header{}, *message{}, *localAudio{}, *emptyFound{};
    BufferView* graph{};
    std::string editError;
    vg::SharedPointer<vg::CVSTGUITimer> timer;

    vg::CTextLabel* label(CRect r, const char* title, int size, CColor color, vg::CHoriTxtAlign align = vg::kLeftText) {
        auto* v = new vg::CTextLabel(r, title);
        v->setFont(font(size)); v->setFontColor(color); v->setHoriAlign(align);
        v->setStyle(vg::CParamDisplay::kNoFrame); v->setBackColor({0, 0, 0, 0}); v->setMouseEnabled(false);
        addView(v); return v;
    }

    static void styleButton(vg::CTextButton& v) {
        v.setFont(font(11)); v.setRoundRadius(4); v.setFrameColor(grid); v.setFrameColorHighlighted(route);
        v.setTextColor(ink); v.setTextColorHighlighted(cyan);
        v.setGradient(vg::owned(vg::CGradient::create(0., 1., fieldBg, fieldBg)));
        v.setGradientHighlighted(vg::owned(vg::CGradient::create(0., 1., grid, grid)));
    }

    vg::CTextButton* button(CRect r, const char* title, int tag) {
        auto* v = new vg::CTextButton(r, this, tag, title);
        styleButton(*v); addView(v); return v;
    }

    vg::CCheckBox* checkbox(int x, int w, const char* name, int tag) {
        auto* v = new vg::CCheckBox({double(x), 155, double(x + w), 177}, this, tag, name);
        v->setFont(font(11)); v->setFontColor(ink); v->setBoxFrameColor(route); v->setBoxFillColor(fieldBg); v->setCheckMarkColor(cyan);
        addView(v); return v;
    }

    vg::CTextEdit* edit(CRect r, const char* hint) {
        auto* v = new vg::CTextEdit(r, nullptr, -1);
        v->setFont(font(12, true)); v->setPlaceholderString(hint); v->setImmediateTextChange(false);
        v->setBackColor(fieldBg); v->setFontColor(ink); v->setFrameColor(grid);
        v->setHoriAlign(vg::kLeftText); v->setTextInset({4, 0});
        v->registerTextEditListener(this);
        addView(v); return v;
    }

    AddressFields addressFields(int x, int y) {
        label({double(x + 121), double(y), double(x + 131), double(y + 22)}, ":", 11, dim, vg::kCenterText);
        return {edit({double(x), double(y), double(x + 120), double(y + 22)}, "ip"),
            edit({double(x + 132), double(y), double(x + 178), double(y + 22)}, "port")};
    }

    static std::string trimmed(vg::CTextEdit* v) {
        const std::string& raw = v->getText().getString();
        const auto start = raw.find_first_not_of(" \r\n\t");
        return start == raw.npos ? std::string{} : raw.substr(start, raw.find_last_not_of(" \r\n\t") - start + 1);
    }

    void showAddress(const AddressFields& box, const Endpoint& e) {
        if (box.ip->getPlatformTextEdit() || box.port->getPlatformTextEdit()) return;
        box.ip->setText(e.port ? ipText(e).c_str() : "");
        box.port->setText(e.port ? std::to_string(e.port).c_str() : "");
    }

    void invalidField(vg::CTextEdit* v, const char* why) {
        v->setFrameColor(red); v->invalid(); editError = why;
        log("WARN", "RTLA editor: %s", why); message->setText(why);
    }

    void synchronize(const Config& cfg, bool init = false) {
        if ((init || displayed.name != cfg.name) && !nameField->getPlatformTextEdit())
            nameField->setText(std::string(nameText(cfg.name)).c_str());
        for (unsigned i = 0; i < power.size(); ++i) {
            if (init || displayed.to[i] != cfg.to[i]) showAddress(addresses[i], cfg.to[i]);
            power[i]->on = cfg.sending(i); power[i]->available = cfg.to[i].port != 0;
            power[i]->setMouseEnabled(power[i]->available); power[i]->invalid();
        }
        if (init || displayed.listen != cfg.listen) showAddress(addresses[3], cfg.listen);
        if (init || displayed.frames != cfg.frames || packets->getCurrentIndex() != displayedPacket) {
            packets->showChoice(cfg.frames); displayedPacket = packets->getCurrentIndex();
        }
        passthru->setTextColor(cfg.passthru ? ink : dim); passthru->invalid();
        localAudio->setText(cfg.passthru ? "Local audio" : "Local audio off");
        format->setValue(cfg.float32 ? 1.f : 0.f); format->invalid();
        redundant->setValue(cfg.redundant ? 1.f : 0.f); redundant->invalid();
        displayed = cfg;
    }

    void submit(const Config& cfg) {
        editError.clear(); model.submit(cfg);
        synchronize(model.editorConfig());
        refresh();
    }

    static unsigned packetLimit(const Config& cfg, const UiSnapshot& view) {
        return frameLimit(view.channels ? view.channels : 2, cfg.float32, cfg.redundant);
    }

    static bool alreadySet(const Config& cfg, Endpoint e) {
        return std::find(cfg.to.begin(), cfg.to.end(), e) != cfg.to.end();
    }

    void addFound(Config& cfg, Endpoint e) {
        if (!e.port || alreadySet(cfg, e)) return;
        for (unsigned i = 0; i < cfg.to.size(); ++i) if (!cfg.to[i].port &&
                trimmed(addresses[i].ip).empty() && trimmed(addresses[i].port).empty()) {
            cfg.to[i] = e; cfg.sendMuted |= uint8_t(1u << i);
            submit(cfg); return;
        }
    }

    void showFound(const UiSnapshot& view, const Config& cfg) {
        std::array<NamedListener, maxListeners> peers{};
        unsigned count = 0;
        for (const auto& entry : view.found) if (entry.address.port) peers[count++] = {entry.address.unpack(), entry.name};
        if (foundOffset >= count) foundOffset = 0;
        const bool vacant = std::any_of(cfg.to.begin(), cfg.to.end(), [](const Endpoint& e) { return !e.port; });
        for (unsigned i = 0; i < found.size(); ++i) {
            auto* b = found[i];
            if (b->isEditing()) continue;
            const auto peer = foundOffset + i < count ? peers[foundOffset + i] : NamedListener{};
            const auto e = peer.endpoint;
            foundPeer[i] = e;
            const bool add = e.port && vacant && !alreadySet(cfg, e);
            b->setVisible(e.port != 0); b->setMouseEnabled(e.port != 0);
            if (e.port) b->show(peer, add);
            b->setTextColor(add ? ink : dim); b->invalid();
        }
        more->setVisible(count > found.size()); more->setMouseEnabled(count > found.size());
        emptyFound->setText(count ? "" : view.discoveryError ? "Discovery unavailable" : "—");
    }

    void refresh() {
        model.pollEditor();
        const auto cfg = model.editorConfig();
        const auto view = model.editorSnapshot();
        if (saveConfig(cfg) != saveConfig(displayed) || packets->getCurrentIndex() != displayedPacket) synchronize(cfg);
        const auto limit = packetLimit(cfg, view);
        for (unsigned i = 0; i < packetChoices.size(); ++i) packets->getEntry(int(i))->setEnabled(packetChoices[i] <= limit);
        listenState = !cfg.listen.port ? ListenState::off : view.listen.unpack() != cfg.listen ? ListenState::pending :
            ListenState(std::min(view.listenState, uint32_t(ListenState::failed)));
        showFound(view, cfg);
        graph->update(view, cfg);
        for (unsigned i = 0; i < sourceHover.size(); ++i) {
            const auto tip = graph->sourceTooltip(i);
            sourceHover[i]->setMouseEnabled(!tip.empty());
            sourceHover[i]->setTooltipText(tip.empty() ? nullptr : tip.c_str());
        }
        char s[120];
        if (view.block && view.packet && view.rate)
            std::snprintf(s, sizeof(s), "DAW %u smp   UDP %u smp %gkHz (%.1fms)",
                view.block, view.packet, view.rate / 1000., 1000. * view.packet / view.rate);
        else if (view.block && view.rate)
            std::snprintf(s, sizeof(s), "DAW %u smp %gkHz (%.1fms)", view.block, view.rate / 1000., 1000. * view.block / view.rate);
        else std::snprintf(s, sizeof(s), "Waiting for DAW");
        header->setText(s);
        const auto error = model.editorError();
        if (!editError.empty()) message->setText(editError.c_str());
        else if (!error.empty()) message->setText(error.c_str());
        else if (listenState == ListenState::failed) {
            std::snprintf(s, sizeof(s), "Listen: bind failed (OS %u)", view.listenError); message->setText(s);
        } else if (view.maxBelowBlock) message->setText("Max delay is shorter than the DAW block");
        else if (view.discoveryError) {
            std::snprintf(s, sizeof(s), "Discovery: UDP %u unavailable (OS %u)", discoveryPort, view.discoveryError); message->setText(s);
        } else message->setText("");
        invalid();
    }
};

} // namespace

vg::CView* makePanel(EditorModel& model) { return new Panel(model); }

} // namespace rtla
