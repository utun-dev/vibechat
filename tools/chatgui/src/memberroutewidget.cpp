#include "memberroutewidget.h"
#include "chat_style.h"
#include "debug_ui.h"
#include "../../../src/chat/chat_member.h"
#include <QCoreApplication>
#include <QHelpEvent>
#include <QLocale>
#include <QToolTip>


namespace {
QString text(const char* key) { return QCoreApplication::translate("ChatGui", key); }

QString ms(int ticks) {
    return ticks == 65535 ? QStringLiteral("—") :
        QLocale().toString(ticks / 10., 'f', ticks % 10 ? 1 : 0) + " " + text("ms");
}

QRectF square(qreal x, qreal y, qreal size) {
    return {x - size / 2, y - size / 2, size, size};
}

struct NatInfo {
    enum Inbound { Open, Contact, Blocked, Untested, Local } inbound;
    const char* name;
    const char* description;
    bool uncertain = false;
};

NatInfo natInfo(int type) {
    switch (type) {
    case CHAT_NAT_STRICT: return {NatInfo::Blocked, "Strict NAT", "Only this node can initiate a direct connection."};
    case CHAT_NAT_EIM_PUNCH: return {NatInfo::Contact, "EIM punch", "Both nodes must send packets to each other first (hole punching)."};
    case CHAT_NAT_EIM_OPEN: return {NatInfo::Open, "Open EIM", "NAT accepts incoming packets without hole punching."};
    case CHAT_NAT_DIRECT: return {NatInfo::Open, "Direct IP", "The node accepts incoming connections on its own IP address without NAT."};
    case CHAT_NAT_DIRECT_FILTERED: return {NatInfo::Contact, "Direct IP", "No NAT. Incoming packets require prior contact."};
    case CHAT_NAT_EIM_UNTESTED: return {NatInfo::Untested, "EIM?", "EIM detected. Incoming connections have not been tested."};
    case CHAT_NAT_LOCAL: return {NatInfo::Local, "Local network", "Both IPs are local. The neighbor IP matches its advertised interface."};
    case CHAT_NAT_DIRECT_UNTESTED: return {NatInfo::Open, "Direct IP", "Direct IP. Incoming connections have not been tested.", true};
    case CHAT_NAT_UNKNOWN: return {NatInfo::Blocked, "Strict NAT", "NAT detected. Its type is unknown. Strict NAT is assumed.", true};
    default: return {NatInfo::Blocked, "Strict NAT", "Not enough data. Strict NAT is assumed.", true};
    }
}

bool directIp(int type) {
    return type == CHAT_NAT_DIRECT || type == CHAT_NAT_DIRECT_FILTERED || type == CHAT_NAT_DIRECT_UNTESTED;
}

QColor natColor(int type, const QPalette& pal) {
    const bool dark = pal.base().color().lightness() < 128;
    switch (natInfo(type).inbound) {
    case NatInfo::Local: return dark ? QColor("#88c4ff") : QColor("#1766bd");
    case NatInfo::Open: return ChatStyle::live(pal);
    case NatInfo::Contact: return QColor(dark ? "#ffbf61" : "#b55b00");
    case NatInfo::Blocked: return QColor(dark ? "#ff888d" : "#c72e40");
    default: return QColor(dark ? "#abbbce" : "#596b81");
    }
}

// Аватар всегда сверху. Слева — инициатива узла, справа — попытка войти извне.
// Пара стрелок остаётся на оси линии, глобус располагается со стороны подписи.
void drawNat(QPainter& p, QPointF center, qreal size, int type, const QPalette& pal, bool rightSide) {
    const auto info = natInfo(type);
    const auto inbound = info.inbound;
    const auto color = natColor(type, pal);
    p.save();
    p.translate(center);
    p.scale(size / 24., size / 24.);
    if (inbound == NatInfo::Untested || inbound == NatInfo::Local) {
        ChatStyle::drawIcon(p, square(0, 0, 22), inbound == NatInfo::Local ? ChatStyle::Network : ChatStyle::Unknown, color);
        p.restore();
        return;
    }
    constexpr int x = 6;
    if (directIp(type)) {
        const int globe = info.uncertain ? 28 : 22;
        ChatStyle::drawIcon(p, square(rightSide ? -globe : globe, 0, 17), ChatStyle::Globe, ChatStyle::live(pal));
    }
    if (info.uncertain) {
        p.translate(-6, 0);
        QPainterPath question;
        question.moveTo(14, -4);
        question.cubicTo(14, -9, 21, -9, 21, -4);
        question.cubicTo(21, -1, 17, -1, 17, 3);
        p.setPen(QPen(color, 2.4, Qt::SolidLine, Qt::RoundCap));
        p.setBrush(Qt::NoBrush);
        p.drawPath(question);
        p.drawPoint(17, 7);
    }
    auto line = [&](int x1, int y1, int x2, int y2) { p.drawLine(x1, y1, x2, y2); };
    p.setPen(QPen(ChatStyle::live(pal), 2.4, Qt::SolidLine, Qt::RoundCap));
    line(-x, -9, -x, 9);
    line(-x - 4, 5, -x, 9);
    line(-x + 4, 5, -x, 9);
    p.setPen(QPen(color, 2.4, Qt::SolidLine, Qt::RoundCap));
    if (inbound == NatInfo::Blocked) {
        line(x - 3, -9, x + 3, -3);
        line(x + 3, -9, x - 3, -3);
        line(x, 2, x, 9);
    } else {
        line(x - 4, -5, x, -9);
        line(x + 4, -5, x, -9);
        if (inbound == NatInfo::Contact) {
            line(x, -9, x, -5);
            line(x, 0, x, 2);
            line(x, 7, x, 9);
        } else line(x, -9, x, 9);
    }
    p.restore();
}

QString natTip(int type) {
    const auto info = natInfo(type);
    return text(info.name) + "\n" + text(info.description);
}

ChatStyle::Icon transportIcon(const QString& protocol) {
    if (protocol == "UDP") return ChatStyle::Zap;
    if (protocol == "TCP") return ChatStyle::Cable;
    if (protocol == "TCP+REALITY") return ChatStyle::Shield;
    if (protocol == "BLE") return ChatStyle::Bluetooth;
    return ChatStyle::Plug;
}
}

QStringList RouteLink::values() const {
    const QString percent = loss == 65535 ? QStringLiteral("—") :
        QLocale().toString(loss / 100., 'f', loss % 10 ? 2 : 1) + "%";
    return {rtt ? ms(rtt) : QStringLiteral("—"), ms(jitter), percent};
}

int RouteLink::choose(const QVector<RouteLink>& links, quint64 previous) {
    // Сравниваем только показатели, измеренные у всех кандидатов с актуальным RTT.
    bool jitterKnown = true, lossKnown = true;
    int first = -1;
    for (int i = 0; i < links.size(); ++i) {
        const auto& l = links[i];
        if (!l.up) continue;
        if (first < 0 || (previous && l.id == previous)) first = i;
        if (!l.rtt) continue;
        jitterKnown &= l.jitter != 65535;
        lossKnown &= l.loss != 65535;
    }
    int best = -1, score = 0, old = -1;
    for (int i = 0; i < links.size(); ++i) {
        const auto& l = links[i];
        if (!l.up || !l.rtt) continue;
        // В десятых мс: RTT + 2 × jitter + 10 мс за процент потерь.
        const int cost = l.rtt + (jitterKnown ? 2 * l.jitter : 0) + (lossKnown ? l.loss : 0);
        if (previous && l.id == previous) old = cost;
        if (best < 0 || cost < score) { best = i; score = cost; }
    }
    const int chosen = best < 0 || (old >= 0 && score * 10 >= old * 9) ? first : best;
    DEBUG_TRACE(DEBUG_CATEGORY_CONNECTION, "member route links=%d selected=%d cost=%d previous=%d jitter=%d loss=%d",
        int(links.size()), chosen, score, old, jitterKnown, lossKnown);
    return chosen;
}

QPixmap MemberRouteWidget::natSymbol(int type, const QPalette& palette, qreal dpr) {
    QPixmap pixmap(QSize(60, 26) * dpr);
    pixmap.setDevicePixelRatio(dpr);
    pixmap.fill(Qt::transparent);
    QPainter painter(&pixmap);
    painter.setRenderHint(QPainter::Antialiasing);
    drawNat(painter, {20, 13}, 26, type, palette, false);
    return pixmap;
}

QString MemberRouteWidget::natText(int type) {
    const auto info = natInfo(type);
    return ::text(info.name) + (info.uncertain ? QStringLiteral("?") : QString());
}

QString MemberRouteWidget::natDescription(int type) {
    return ::text(natInfo(type).description);
}

MemberRouteWidget::MemberRouteWidget(QWidget* parent) : QAbstractButton(parent) {
    setObjectName("memberRoute");
    setFocusPolicy(Qt::StrongFocus);
    setCursor(Qt::PointingHandCursor);
    setMinimumSize(0, 60);
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
}

void MemberRouteWidget::setRoute(const MemberRoute& route) {
    m_route = route;
    QStringList names{route.peer.name};
    for (const auto& via : route.via) names.append(via.name);
    names.append(route.self.name);
    setAccessibleName(route.status.isEmpty() ? names.join(" → ") + " · RTT " + ms(route.rtt) : route.status);
    update();
}

QVector<int> MemberRouteWidget::slotsFor(int count, int capacity) {
    QVector<int> result;
    if (capacity <= 0 || count <= 0) return result;
    const int visible = count <= capacity ? count : capacity - 1;
    for (int i = 0; i < visible / 2; ++i) result.append(i);
    if (visible < count) result.append(-1);
    for (int i = count - (visible + 1) / 2; i < count; ++i) result.append(i);
    return result;
}

bool MemberRouteWidget::event(QEvent* e) {
    if (e->type() != QEvent::ToolTip) return QAbstractButton::event(e);
    auto* help = static_cast<QHelpEvent*>(e);
    for (const auto& tip : m_tips) {
        if (!tip.first.contains(help->pos())) continue;
        QToolTip::showText(help->globalPos(), Qt::convertFromPlainText(tip.second), this);
        return true;
    }
    QToolTip::hideText();
    return true;
}

void MemberRouteWidget::paintEvent(QPaintEvent*) {
    using namespace ChatStyle;
    m_tips.clear();
    const auto& r = m_route;
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing);
    p.setRenderHint(QPainter::SmoothPixmapTransform);
    const auto pal = palette();
    const bool dark = pal.base().color().lightness() < 128;
    const QColor paper = pal.base().color(), ink = pal.text().color();
    const QColor muted(dark ? "#abbbce" : "#596b81"), blue(dark ? "#88c4ff" : "#1766bd");
    const QColor wire(dark ? "#5288bd" : "#76ace6"), purple = pal.linkVisited().color();
    const QColor tint = dark ? pal.alternateBase().color() : QColor("#f2f7fd");
    const QRectF box = QRectF(rect()).adjusted(5, 3, -5, -3);
    const qreal w = box.width(), h = box.height(), mid = box.center().x();
    const bool full = w >= 390 && h >= 232;
    const bool tight = w < 310 || h < 190;
    const int gap = full ? 12 : 7;
    const int end = full ? 48 : tight ? 32 : 40;
    const int hop = full ? 36 : tight ? 24 : 30;
    const qreal left = box.left() + gap + end / 2, right = box.right() - gap - end / 2;
    const qreal top = box.top() + gap + end / 2;
    const auto fontFor = [this](int pixels, bool bold = false) {
        QFont f = font(); f.setPixelSize(pixels); f.setWeight(bold ? QFont::DemiBold : QFont::Normal); return f;
    };
    const auto label = [&](QRectF area, const QString& value, QColor color, int size, bool bold = false, int align = Qt::AlignCenter) {
        if (area.width() <= 0) return;
        p.setFont(fontFor(size, bold)); p.setPen(color);
        p.drawText(area, align | Qt::AlignVCenter, p.fontMetrics().elidedText(value, Qt::ElideRight, int(area.width())));
    };
    const auto fill = [&](QRectF area, QColor color, qreal radius) {
        p.setPen(Qt::NoPen); p.setBrush(color); p.drawRoundedRect(area, radius, radius);
    };
    const auto avatar = [&](const RouteNode& node, qreal x, qreal y, int d, bool endpoint) {
        const QRectF area = square(x, y, d);
        p.setPen(endpoint ? QPen(wire, 1) : QPen(Qt::NoPen)); p.setBrush(paper);
        p.drawEllipse(area.adjusted(-2.5, -2.5, 2.5, 2.5));
        if (node.avatar.isNull()) {
            p.setBrush(blue); p.setPen(Qt::NoPen); p.drawEllipse(area);
            label(area, node.name.left(1).toUpper(), paper, d / 2, true);
        } else {
            const auto pix = node.avatar.pixmap(QSize(d, d) * devicePixelRatioF());
            p.drawPixmap(area, pix, QRectF(pix.rect()));
        }
        m_tips.append({area, node.name});
    };
    fill(box, tint, full ? 14 : 10);
    if (hasFocus()) {
        p.setBrush(Qt::NoBrush); p.setPen(QPen(blue, 1)); p.drawRoundedRect(box, 10, 10);
    }
    if (!r.status.isEmpty()) {
        avatar(r.peer, left, box.center().y(), end, true);
        label(box.adjusted(end + gap * 2, 0, -gap, 0), r.status, muted, 13, true);
        return;
    }
    const bool tiny = h < 127 || w < 190;
    const bool names = h >= 160 && w >= 253;
    const qreal bottom = box.bottom() - gap - hop / 2 - (names ? 20 : 0);
    const int count = r.via.size();
    // Вместимость растёт монотонно даже на границе смены размеров аватарок.
    const int capacity = tiny ? 1 : 1 + int(qMin(w - 46, 200.) / 50) + int(qMax(0., w - 246) / 80);
    const qreal pitch = qMin(80., (right - left) / qMax(1, capacity - 1));
    const auto shown = slotsFor(count, capacity);
    if (capacity != m_lastCapacity) {
        DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "member route layout %dx%d capacity=%d hops=%d", width(), height(), capacity, count);
        m_lastCapacity = capacity;
    }
    const qreal span = right - left;
    const auto arrow = [&](qreal x, qreal y, int angle) {
        p.save(); p.translate(x, y); p.rotate(angle);
        fill(square(0, 0, 14), tint, 4); drawIcon(p, square(0, 0, 14), Next, blue); p.restore();
    };
    // У прямого пути и единственного посредника сохраняем плавные повороты внизу.
    if (!tiny) {
        const qreal radius = shown.size() < 2 ? 14 : 0;
        QPainterPath line;
        line.moveTo(left, top); line.lineTo(left, bottom - radius);
        line.quadTo(left, bottom, left + radius, bottom);
        if (shown.size() < 2) line.lineTo(right - radius, bottom);
        else line.moveTo(right, bottom);
        line.quadTo(right, bottom, right, bottom - radius); line.lineTo(right, top);
        p.setBrush(Qt::NoBrush); p.setPen(QPen(wire, full ? 2 : 1.5)); p.drawPath(line);
        const qreal step = span / qMax(1, int(shown.size()) - 1);
        for (int i = 1; i < shown.size(); ++i) {
            const qreal x = left + i * step;
            const bool skip = shown[i - 1] < 0 || shown[i] < 0;
            p.setPen(QPen(wire, full ? 2 : 1.5, skip ? Qt::DashLine : Qt::SolidLine));
            p.drawLine(QPointF(x - step, bottom), QPointF(x, bottom));
            if (!skip) arrow(x - step / 2, bottom, 0);
        }
        for (int i = 0; i < shown.size(); ++i) {
            const qreal x = shown.size() == 1 ? mid : left + step * i;
            const auto area = QRectF(x - pitch / 2, bottom + hop / 2 + 3, pitch, 17).intersected(box);
            if (shown[i] < 0) {
                const int hidden = count - shown.size() + 1;
                QRectF pill = square(x, bottom, hop).adjusted(-5, 0, 5, 0);
                p.setPen(QPen(blue, 1, Qt::DashLine)); p.setBrush(paper); p.drawRoundedRect(pill, hop / 2, hop / 2);
                label(pill, "+" + QString::number(hidden), blue, tight ? 11 : 14, true);
                m_tips.append({pill, ::text("Show full route")});
            } else {
                const auto& node = r.via[shown[i]];
                avatar(node, x, bottom, hop, false);
                if (names) label(area, node.name, ink, tight ? 11 : 12, true);
            }
        }
        if (!count) arrow(mid, bottom, 0);
    }
    const int pulse = full ? 36 : w >= 253 ? 22 : 0;
    const int valueSize = full ? 20 : 15;
    const int valueWidth = qMax(60, QFontMetrics(fontFor(valueSize, true)).horizontalAdvance(ms(r.rtt)) + 4);
    // «Вы» короче имени. В узком блоке отдаём свободное место слева имени участника.
    const int shift = w >= 235 && w < 300 ? 10 : 0;
    const qreal start = mid + shift - (pulse + valueWidth) / 2.;
    if (pulse) {
        fill(square(start + pulse / 2, top, pulse), paper, pulse / 2);
        drawIcon(p, square(start + pulse / 2, top, pulse * .68), Pulse, blue);
    }
    if (full) label({start + pulse, top - 20, qreal(valueWidth), 15}, ::text("Route RTT"), muted, 11);
    label({start + pulse, top - (full ? 6 : 12), qreal(valueWidth), 25}, ms(r.rtt), blue, valueSize, true);
    for (int side : {0, 1}) {
        const auto& node = side ? r.self : r.peer;
        const qreal x = side ? right : left;
        avatar(node, x, top, end, true);
        const qreal space = start - left - end / 2 - 10 - (side ? 2 * shift : 0);
        if (space >= (side ? 18 : 25)) label({side ? right - end / 2 - 9 - space : left + end / 2 + 9, top - 12, space, 24},
            node.name, ink, full ? 15 : 12, true, side ? Qt::AlignRight : Qt::AlignLeft);
    }
    if (tiny) {
        if (h >= 78) {
            const QString summary = count ? ::text("Via nodes: %1").arg(count) : ::text("Direct connection");
            const int inset = directIp(r.peer.nat) || directIp(r.self.nat) ? 56 : 42;
            label(box.adjusted(inset, end + gap, -inset, 0), summary, blue, 12);
            const qreal y = box.center().y() + (end + gap) / 2;
            for (int side : {0, 1}) {
                const int nat = side ? r.self.nat : r.peer.nat;
                const qreal x = side ? right : left;
                const int extra = directIp(nat) ? 14 : 0;
                const int pad = natInfo(nat).uncertain ? 5 : 0;
                const auto area = square(x, y, 20).adjusted(-pad - (side ? extra : 0), 0, pad + (side ? 0 : extra), 0);
                drawNat(p, {x, y}, 18, nat, pal, side);
                m_tips.append({area, natTip(nat)});
            }
        }
        return;
    }
    const int badge = full ? 32 : 22;
    const qreal natY = top + end / 2 + (full ? 16 : 7) + badge / 2;
    const qreal centerY = (natY + badge / 2 + bottom - hop / 2) / 2;
    for (int side : {0, 1}) {
        const int nat = side ? r.self.nat : r.peer.nat;
        const qreal x = side ? right : left;
        QColor bg = natColor(nat, pal);
        bg.setAlpha(dark ? 45 : 24);
        const int extra = directIp(nat) ? (full ? 21 : 17) : 0;
        const int pad = natInfo(nat).uncertain ? (full ? 7 : 5) : 0;
        const auto area = square(x, natY, badge).adjusted(-pad - (side ? extra : 0), 0, pad + (side ? 0 : extra), 0);
        fill(area, paper, 7);
        fill(area, bg, 7);
        drawNat(p, {x, natY}, full ? 26 : 20, nat, pal, side);
        const qreal room = span / 2 - badge / 2 - extra - pad - 10;
        const auto name = nat == CHAT_NAT_LOCAL && room < 110 ? QStringLiteral("LAN") : ::text(natInfo(nat).name);
        const QRectF title(side ? mid + 4 : area.right() + 6, natY - 9, room, 18);
        const int size = QFontMetrics(fontFor(12)).horizontalAdvance(name) <= room ? 12 : 11;
        const bool fits = QFontMetrics(fontFor(size)).horizontalAdvance(name) <= room;
        if (fits) label(title, name, ink, size, false, side ? Qt::AlignRight : Qt::AlignLeft);
        m_tips.append({fits ? area.united(title) : area, natTip(nat)});
    }
    if (!r.link.up) return;
    const auto values = r.link.values();
    const auto protocol = r.link.protocol;
    const auto color = protocol.startsWith("TCP") ? purple : blue;
    const QStringList keys{"RTT", ::text("Jitter"), ::text("Loss")};
    const qreal available = bottom - hop / 2 - natY - badge / 2 - 8;
    const QString info = protocol + " " + r.link.socket + "\nRTT " + values[0]
        + " · " + keys[1] + " " + values[1] + " · " + keys[2] + " " + values[2];
    if (available >= 80 && span >= 200) {
        const qreal x = right - 154;
        const QRectF card(x, centerY - 40, 138, 80);
        fill(card, paper, 10);
        drawIcon(p, square(x + 15, card.top() + 12, 16), transportIcon(protocol), color);
        label(card.adjusted(26, 3, -7, -59), protocol, color, 12, true, Qt::AlignLeft);
        const int protocolWidth = QFontMetrics(fontFor(12, true)).horizontalAdvance(protocol);
        if (!r.link.socket.isEmpty() && protocolWidth < 65)
            label(card.adjusted(34 + protocolWidth, 3, -7, -59), r.link.socket, live(pal), 11, true, Qt::AlignRight);
        for (int i = 0; i < 3; ++i) {
            const QRectF row(x + 8, card.top() + 22 + i * 18, 122, 18);
            label(row.adjusted(0, 0, -69, 0), keys[i], muted, 12, false, Qt::AlignLeft);
            label(row.adjusted(54, 0, 0, 0), values[i], ink, 12, true, Qt::AlignRight);
        }
        m_tips.append({card, info});
    } else {
        const Icon icons[] = {transportIcon(protocol), Wave, Loss};
        const bool row = available < 48;
        const int lines = row && span < 178 ? 1 : 3;
        const qreal extent = row ? (span - 22) / lines : qMin(143., span - 25);
        for (int i = 0; i < lines; ++i) {
            const qreal x = right - 12 - (row ? lines - i : 1) * extent;
            const qreal y = centerY + (row ? 0 : (i - 1) * 16);
            drawIcon(p, square(x + 8, y, 14), icons[i], i ? muted : color);
            const auto prefix = i ? keys[i] : protocol;
            const int numbers = QFontMetrics(fontFor(11, true)).horizontalAdvance(values[i]) + 3;
            if (!row) label({x + 18, y - 8, extent - 21 - numbers, 16}, prefix, i ? muted : color, 11, true, Qt::AlignLeft);
            label({x + 17, y - 8, extent - 17, 16}, values[i], ink, 11, true, row ? Qt::AlignLeft : Qt::AlignRight);
        }
        m_tips.append({QRectF(left, centerY - 22, span, 44), info});
    }
}
