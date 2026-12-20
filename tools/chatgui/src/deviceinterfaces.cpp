#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h> // MinGW объявляет MIB_IF_ROW2 и GetIfEntry2 только после определения типов IP.
#include <iphlpapi.h>
#endif
#include "deviceinterfaces.h"
#include "chat_style.h"
#include "debug_ui.h"
#include <QAbstractButton>
#include <QCoreApplication>
#include <QFile>
#include <QFocusEvent>
#include <QLabel>
#include <QSet>
#include <QTextDocument>
#include <QNetworkInterface>
#include <QRegularExpression>
#include <QScrollBar>
#include <QToolTip>
#include <QVBoxLayout>
#include <algorithm>

namespace {
using namespace ChatStyle;
QString message(const char* key) { return QCoreApplication::translate("ChatGui", key); }

struct Adapter {
    QString name, label, kind;
    quint32 index = 0;
    Icon icon = Network;
    QStringList addresses, ports;
    QString protocols;
    int families[3] = {}; // UDP, TCP, REALITY. Биты 1/2 означают IPv4/IPv6.
    bool localOnly = true;
};

void identify(Adapter& a, const QNetworkInterface& iface) {
    QString hint = a.name.toLower();
    a.label = a.name;
#ifdef Q_OS_WIN
    a.label = DeviceInterfaces::shortWindowsName(a.name);
    MIB_IF_ROW2 row{};
    row.InterfaceIndex = a.index;
    if (a.index) {
        const auto error = GetIfEntry2(&row);
        if (!error) hint += ' ' + QString::fromWCharArray(row.Description).toLower();
        else DEBUG_WARN(DEBUG_CATEGORY_CONNECTION, "device interface description index=%u error=%lu", a.index, (unsigned long)error);
    }
#endif
    int tun = 0;
#ifdef Q_OS_LINUX
    if (iface.isValid()) {
        QFile flags("/sys/class/net/" + iface.name() + "/tun_flags");
        if (flags.exists()) {
            bool ok = false;
            if (flags.open(QIODevice::ReadOnly)) tun = flags.readAll().trimmed().toInt(&ok, 0) & 3;
            if (!ok) DEBUG_WARN(DEBUG_CATEGORY_CONNECTION, "device interface %s: cannot read tun_flags", qPrintable(a.name));
        }
    }
#endif
    static const QRegularExpression isTun(QStringLiteral(R"((?:^|\s)(?:wintun|tun|utun)[0-9]*(?:\b|_))"));
    static const QRegularExpression isTap(QStringLiteral(R"((?:^|\s)tap[0-9]*(?:\b|_))"));
    if (tun == 1 || (!tun && isTun.match(hint).hasMatch())) {
        a.kind = "TUN"; a.icon = Tunnel;
    } else if (tun == 2 || isTap.match(hint).hasMatch()) {
        a.kind = "TAP"; a.icon = Network;
    } else if (hint.startsWith("bnep") || hint.contains("bluetooth")) {
        a.kind = "Bluetooth"; a.icon = Bluetooth;
    } else if (iface.type() == QNetworkInterface::Wifi || hint.startsWith("wl") || a.label.startsWith("Wi-Fi")) {
        a.kind = "Wi-Fi"; a.icon = Wireless;
    } else if (iface.type() == QNetworkInterface::Ethernet || hint.startsWith("eth") || hint.startsWith("en")) {
        a.kind = "Ethernet"; a.icon = EthernetPort;
    }
}

QString proto(QChar code) { return code == 'U' ? "UDP" : code == 'T' ? "TCP" : "REA"; }

struct Paint {
    QPainter p;
    QColor ink, sub, blue, purple, green, tint, paper, line;
    explicit Paint(QWidget* w) : p(w) {
        const auto pal = w->palette();
        const bool dark = pal.base().color().lightness() < 128;
        ink = pal.text().color();
        sub = dark ? "#adbed2" : "#53677e";
        blue = dark ? "#88c4ff" : "#1766bd";
        purple = dark ? "#c5a5ff" : "#7041b8";
        green = live(pal);
        paper = pal.window().color();
        tint = dark ? pal.alternateBase().color() : QColor("#f2f7fd");
        line = dark ? "#344153" : "#dee7f1";
        p.setRenderHint(QPainter::Antialiasing);
    }
    void box(QRect r, QColor color, int radius) {
        p.setBrush(color); p.setPen(Qt::NoPen); p.drawRoundedRect(r, radius, radius);
    }
    void label(QRect r, const QString& text, QColor color, int px, bool bold = false, int align = Qt::AlignLeft) {
        if (r.width() < 1) return;
        auto f = p.font(); f.setPixelSize(px); f.setWeight(bold ? QFont::DemiBold : QFont::Normal);
        p.setFont(f); p.setPen(color);
        p.drawText(r, align | Qt::AlignVCenter, p.fontMetrics().elidedText(text, Qt::ElideRight, r.width()));
    }
    void chip(int x, int y, QChar code, bool policy = false) {
        const auto color = code == 'U' ? blue : code == 'T' ? green : purple;
        QColor fill = policy ? paper : color;
        if (!policy) fill.setAlpha(25);
        const int h = policy ? 26 : 20;
        box({x, y, 52, h}, fill, 5);
        drawIcon(p, {qreal(x+4), qreal(y+h/2-7), 14, 14}, code == 'U' ? Zap : code == 'T' ? Cable : Shield, color);
        label({x+20, y, 31, h}, proto(code), color, 11, true);
    }
    void version(int x, int y, bool six, bool limited) {
        const QRect badge(x, y, 22, 16);
        if (limited) {
            p.setPen(QPen(sub, 1, Qt::DashLine)); p.setBrush(Qt::NoBrush);
            p.drawRoundedRect(QRectF(badge).adjusted(.5,.5,-.5,-.5), 4, 4);
        } else {
            QColor fill = blue; fill.setAlpha(24);
            box(badge, fill, 4);
        }
        label(badge, six ? "v6" : "v4", limited ? sub : blue, 11, true, Qt::AlignCenter);
    }
};

class OrderHeader final : public QWidget {
    QString order, mode;
    int count;
    bool parallel;
public:
    OrderHeader(const QString& policy, int interfaces) : count(interfaces), parallel(false) {
        int n = 0;
        while (n < policy.size() && policy[n].isLetter()) n++;
        order = policy.left(n);
        const auto action = policy.mid(n, 1);
        parallel = action == "3";
        if (action == "2") mode = message("Step %1 s").arg(policy.mid(n + 2));
        else if (!action.isEmpty()) mode = message(parallel ? "All at once" : "First compatible");
        setAccessibleName(message("Connection order") + " " + policy + " " + mode);
        setToolTip(accessibleName());
        setFixedHeight(order.isEmpty() ? 54 : 105);
    }
    void paintEvent(QPaintEvent*) override {
        Paint d(this);
        const int w = width();
        if (order.isEmpty()) d.label({10, 0, w-20, 26}, message("Connection order") + " —", d.sub, 12);
        else {
            d.box({6, 2, w-12, 72}, d.tint, 11);
            auto f = font(); f.setPixelSize(11);
            const int mw = QFontMetrics(f).horizontalAdvance(mode) + 2;
            const int timer = mode.isEmpty() || w < 246 ? 0 : 17;
            const int mx = w-15-mw;
            const int titleWidth = mx - 19 - timer;
            f.setPixelSize(12); f.setWeight(QFont::DemiBold);
            const auto title = message("Connection order");
            const bool shorten = QFontMetrics(f).horizontalAdvance(title) > titleWidth;
            d.label({15, 7, titleWidth, 19}, shorten ? message("Order") : title, d.ink, 12, true);
            if (timer) drawIcon(d.p, {qreal(mx-17), 9, 14, 14}, TimerDial, d.sub);
            d.label({mx, 7, mw, 19}, mode, d.sub, 11);
            const int margin = w < 225 ? 9 : 15;
            const int step = order.size() > 1 ? (w-52-2*margin)/(order.size()-1) : 0;
            for (int i = 0; i < order.size(); ++i) {
                const int x = order.size() == 1 ? (w-52)/2 : margin+i*step;
                if (i && step >= 61) {
                    if (parallel) d.label({x-step+52, 36, step-52, 26}, "+", d.blue, 14, true, Qt::AlignCenter);
                    else {
                        d.p.setPen(QPen(d.blue, 1)); d.p.drawLine(x-step+55, 49, x-6, 49);
                        drawIcon(d.p, {qreal(x-15), 42, 14, 14}, Next, d.blue);
                    }
                }
                d.chip(x, 36, order[i], true);
            }
        }
        auto f = font(); f.setPixelSize(12); f.setWeight(QFont::DemiBold);
        const int tw = QFontMetrics(f).horizontalAdvance(message("Interfaces")) + 3;
        d.label({12, height()-29, tw, 28}, message("Interfaces"), d.sub, 12, true);
        const QRect badge(16+tw, height()-24, count > 99 ? 32 : 24, 18);
        d.box(badge, d.tint, 5);
        d.label(badge, QString::number(count), d.blue, 11, false, Qt::AlignCenter);
    }
};

class InterfaceRow final : public QAbstractButton {
    Adapter a;
    int ipWidth = 0, nameWidth = 0;
    bool showIp = false, column = false;
    int indexSize = 24;
    int left() const { return 16 + indexSize; }
    int stack() const { return width() - (width() < 245 ? 127 : 140); }
    bool compact() const { return width() < 245; }
    bool virtualType() const { return a.kind == "TUN" || a.kind == "TAP"; }
    QString caption() const { return virtualType() ? a.kind + " " + a.label : a.label; }
public:
    explicit InterfaceRow(const Adapter& item) : a(item) {
        setObjectName("deviceInterface");
        setCheckable(true); setFocusPolicy(Qt::StrongFocus); setCursor(Qt::PointingHandCursor);
        setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        auto f = font(); f.setPixelSize(12); f.setWeight(QFont::DemiBold);
        nameWidth = QFontMetrics(f).horizontalAdvance(caption()) + 23;
        f.setWeight(QFont::Normal);
        for (const auto& ip : a.addresses) ipWidth = qMax(ipWidth, QFontMetrics(f).horizontalAdvance(ip) + 32);
        indexSize = qMax(24, QFontMetrics(f).horizontalAdvance(QString::number(a.index)) + 8);
        const auto title = a.name + (a.kind.isEmpty() ? QString() : " · " + a.kind);
        QStringList info{title};
        for (const auto& ip : a.addresses) info << (ip.contains(':') ? "IPv6  " : "IPv4  ") + ip;
        if (a.localOnly) info << message("IPv6 is link-local only. Available on this network segment.");
        setToolTip(Qt::convertFromPlainText(info.join('\n')));
        setAccessibleName(title + " · " + QString::number(a.index));
        setAccessibleDescription(info.join(" · ") + " · " + a.ports.join(" · "));
        setFixedHeight(24 * int(a.protocols.size()) + 14);
    }
    void resizeEvent(QResizeEvent* e) override {
        QAbstractButton::resizeEvent(e);
        const int room = stack() - left() - 6;
        showIp = width() >= 300 && room >= ipWidth;
        column = showIp && room >= nameWidth + ipWidth + 12;
        const int textHeight = compact() ? indexSize+22 : (showIp ? int(a.addresses.size()) * 20 : 0) + (column ? 0 : 21);
        const int h = qMax(24 * int(a.protocols.size()), qMax(textHeight, indexSize)) + 20;
        if (height() != h) setFixedHeight(h);
    }
    void focusInEvent(QFocusEvent* e) override {
        QAbstractButton::focusInEvent(e);
        if (!showIp && (e->reason() == Qt::TabFocusReason || e->reason() == Qt::BacktabFocusReason))
            QToolTip::showText(mapToGlobal(rect().bottomLeft()), toolTip(), this);
    }
    void paintEvent(QPaintEvent*) override {
        Paint d(this);
        const int mid = height()/2, x = left(), right = stack();
        if (underMouse() || hasFocus() || isChecked()) d.box(rect().adjusted(5,1,-5,0), d.tint, 6);
        d.p.setPen(d.line); d.p.drawLine(9, 0, width()-9, 0);
        const QRect circle(10, mid-indexSize/2-(compact() ? 10 : 0), indexSize, indexSize);
        QColor edge = d.blue; edge.setAlpha(105);
        d.p.setBrush(d.tint); d.p.setPen(edge); d.p.drawEllipse(circle);
        d.label(circle, a.index ? QString::number(a.index) : "—", d.blue, 11, true, Qt::AlignCenter);
        const int ipHeight = showIp ? int(a.addresses.size()) * 20 : 0;
        const int nameY = mid - (column ? 0 : ipHeight/2);
        int nameRoom = right - x - 6 - (column ? ipWidth + 8 : 0);
        const bool split = compact() || (virtualType() && nameRoom < nameWidth);
        const int iconY = nameY - (split ? 9 : 0);
        drawIcon(d.p, {qreal(x), qreal(iconY-8), 16, 16}, a.icon, virtualType() ? d.purple : d.blue);
        if (split && virtualType() && nameRoom >= 45) d.label({x+20,iconY-9,nameRoom-20,18}, a.kind, d.sub, 11, true);
        const int dx = compact() ? 10-x : split ? 0 : 20;
        const int offset = compact() ? indexSize/2+2 : split ? 9 : 0;
        d.label({x+dx, nameY-10+offset, nameRoom-dx, 20}, split ? a.label : caption(), d.ink, 12, true);
        if (showIp) {
            const int ix = column ? right-qMax(ipWidth, qMin(151, right-x-nameWidth-14))-6 : x;
            int y = mid - ipHeight/2 + (column ? 0 : 11);
            for (const auto& ip : a.addresses) {
                const bool six = ip.contains(':');
                d.version(ix, y+1, six, six && a.localOnly);
                d.label({ix+28, y, ipWidth-28, 18}, ip, d.ink, 12);
                y += 20;
            }
        }
        int y = mid - 12 * int(a.protocols.size());
        for (const auto code : a.protocols) {
            const auto mask = a.families[QStringLiteral("UTR").indexOf(code)];
            d.chip(right, y+2, code);
            if (mask & 1) d.version(right+58, y+4, false, false);
            if (mask & 2) d.version(right+84, y+4, true, a.localOnly);
            y += 24;
        }
        drawIcon(d.p, {qreal(width()-18), qreal(mid-7), 14, 14}, isChecked() ? Down : Next, d.sub);
    }
};
}

DeviceInterfaces::DeviceInterfaces(QWidget* parent) : QScrollArea(parent) {
    setObjectName("deviceInterfaces");
    setWidgetResizable(true);
    setFrameShape(QFrame::NoFrame);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
    setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Expanding);
    setMinimumHeight(60);
}

QString DeviceInterfaces::shortWindowsName(const QString& name) {
    static const QRegularExpression names[] = {
        QRegularExpression(R"(^(?:Беспроводная сеть|Беспроводное сетевое соединение|Wireless Network Connection)( \d+)?$)"),
        QRegularExpression(R"(^(?:Подключение по локальной сети|Local Area Connection)( \d+)?$)"),
        QRegularExpression(R"(^(?:Сетевое подключение Bluetooth|Bluetooth Network Connection)( \d+)?$)")
    };
    static const QString labels[] = {"Wi-Fi", "Ethernet", "Bluetooth"};
    for (int i = 0; i < 3; ++i) {
        const auto match = names[i].match(name);
        if (match.hasMatch()) return labels[i] + match.captured(1);
    }
    return name;
}

void DeviceInterfaces::setSnapshot(QVector<MemberSockSnap>& sockets, const QString& order) {
    auto raw = sockets;
    for (auto& s : raw) s.linksUp = s.linksDown = 0;
    const bool refresh = !widget() || raw != m_raw || m_age.hasExpired(10000);
    QVector<MemberSockSnap> resolved = refresh ? raw : m_resolved;
    QMap<quint32, QNetworkInterface> interfaces;
    if (refresh || order != m_order) {
        for (const auto& iface : QNetworkInterface::allInterfaces()) interfaces.insert(iface.index(), iface);
        m_raw = raw;
        m_age.start();
        for (auto& s : resolved) {
            if (!s.index) {
                QSet<quint32> matches;
                for (const auto& iface : interfaces) {
                    for (const auto& entry : iface.addressEntries()) {
                        auto ip = entry.ip();
                        ip.setScopeId({});
                        if (ip == s.address) matches.insert(iface.index());
                    }
                }
                if (matches.size() == 1) s.index = *matches.begin();
                if (matches.size() > 1) DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "Ambiguous interface for socket %d", s.sockId);
            }
            const auto iface = interfaces.value(s.index);
            if (!iface.isValid()) continue;
#ifdef Q_OS_WIN
            s.ifname = iface.humanReadableName();
#else
            s.ifname = iface.name();
#endif
        }
    }
    for (int i = 0; i < sockets.size(); ++i) {
        sockets[i].ifname = resolved[i].ifname;
        sockets[i].index = resolved[i].index;
    }
    if (widget() && resolved == m_resolved && order == m_order) return;
    m_resolved = resolved;
    m_order = order;
    QMap<QString, Adapter> adapters;
    for (const auto& s : resolved) {
        const auto ip = s.address.toString();
        const auto key = s.index ? QString("%1").arg(s.index, 10, 10, QChar('0')) : "?" + (s.ifname.isEmpty() ? ip : s.ifname);
        auto& a = adapters[key];
        if (a.name.isEmpty()) {
            a.name = s.ifname.isEmpty() ? (s.index ? "#" + QString::number(s.index) : ip) : s.ifname;
            a.index = s.index;
            identify(a, interfaces.value(s.index));
        }
        const bool v6 = s.address.protocol() == QAbstractSocket::IPv6Protocol;
        const int n = (s.protocol & 4) ? 2 : (s.protocol & 2) ? 1 : 0;
        a.families[n] |= v6 ? 2 : 1;
        if (v6 && !s.address.isLinkLocal()) a.localOnly = false;
        if (!a.addresses.contains(ip)) a.addresses.append(ip);
        const auto endpoint = v6 ? "[" + ip + "]" : ip;
        a.ports.append(proto(QStringLiteral("UTR")[n]) + "  " + endpoint + ":" + QString::number(s.port));
    }

    QSet<QString> opened;
    const int scroll = verticalScrollBar()->value();
    if (widget()) for (auto* row : widget()->findChildren<QAbstractButton*>())
        if (row->isChecked()) opened.insert(row->property("adapterKey").toString());
    auto* content = new QWidget;
    content->setBackgroundRole(QPalette::Window);
    auto* layout = new QVBoxLayout(content);
    layout->setContentsMargins(0,0,0,0);
    layout->setSpacing(0);
    layout->setSizeConstraint(QLayout::SetMinimumSize);
    layout->addWidget(new OrderHeader(order, adapters.size()));
    if (adapters.isEmpty()) layout->addWidget(new QLabel(message("No listening sockets")), 0, Qt::AlignCenter);
    for (auto it = adapters.begin(); it != adapters.end(); ++it) {
        auto& a = it.value();
        for (int i = 0; i < 3; ++i) if (a.families[i]) a.protocols += QStringLiteral("UTR")[i];
        a.localOnly &= ((a.families[0] | a.families[1] | a.families[2]) & 2) != 0;
        std::stable_partition(a.addresses.begin(), a.addresses.end(), [](const QString& ip) { return !ip.contains(':'); });
        DEBUG_DEBUG(DEBUG_CATEGORY_CONNECTION, "Local interface #%u %s type=%s protocols=%s sockets=%d IPv6-link-local-only=%d",
            a.index, qPrintable(a.name), qPrintable(a.kind), qPrintable(a.protocols), int(a.ports.size()), a.localOnly);
        auto* row = new InterfaceRow(a);
        row->setProperty("adapterKey", it.key());
        layout->addWidget(row);
        auto* details = new QLabel;
        details->setTextFormat(Qt::PlainText);
        details->setTextInteractionFlags(Qt::TextSelectableByMouse | Qt::TextSelectableByKeyboard);
        details->setWordWrap(true);
        details->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
        details->setContentsMargins(12, 4, 8, 8);
        details->setText(a.name + "\n" + a.ports.join('\n'));
        layout->addWidget(details);
        row->setChecked(opened.contains(it.key()));
        details->setVisible(row->isChecked());
        connect(row, &QAbstractButton::toggled, details, &QLabel::setVisible);
    }
    layout->addStretch();
    setWidget(content);
    verticalScrollBar()->setValue(scroll);
}
