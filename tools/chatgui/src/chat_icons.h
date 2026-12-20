/* Векторные значки интерфейса VibeChat из Lucide 1.91.0. Лицензии в resources/icons/LUCIDE-LICENSE.txt.
 * Координаты 24×24 перенесены из SVG макета, дуги представлены кривыми Безье.
 * icon() создаёт варианты для HiDPI, drawIcon() рисует непосредственно в делегате без растрового кэша. */
#pragma once

#include "outline_icon.h"

namespace ChatStyle {
enum Icon {
    Profile, Colors, Adjust, Back, Search, Sound, Headset, Call, Radio, Video, Network, Bluetooth, Storage, Pulse, Database, Invite,
    Folder, Blocks, Leave, Keyboard, Message, Copy, Pen, Trash, Send, Format, Plus, Paste, Cpu, Chart, Login, Link, Settings, Poll, Music,
    More, Paperclip, Smile, Mic, Down, Next, ToggleOn, ToggleOff, Desktop, Mobile, Shield, Camera, Bell, VolumeOff, MutedSilent, Check, Close, Reply,
    Quote, LinkCopy, Erase, Save, Download, Mute, Plug, Clipboard, Files, Rename, Edit,
    Globe, Unknown, Zap, Cable, Wave, Loss, Info, BothWays, Wireless, EthernetPort, Tunnel, TimerDial,
};

// Геометрия знака без цвета и масштаба, как в исходном viewBox.
inline QPainterPath outline(Icon kind) {
    QPainterPath p;
    switch (kind) {
    case Wireless:
        p.moveTo(2, 8); p.quadTo(12, -1, 22, 8);
        p.moveTo(5, 12); p.quadTo(12, 5, 19, 12);
        p.moveTo(8.5, 16); p.quadTo(12, 12.5, 15.5, 16);
        p.moveTo(12, 20); p.lineTo(12, 20.2); break;
    case EthernetPort:
        p.moveTo(2, 5); p.lineTo(22, 5); p.lineTo(22, 16); p.lineTo(16, 16); p.lineTo(16, 19);
        p.lineTo(8, 19); p.lineTo(8, 16); p.lineTo(2, 16); p.closeSubpath();
        for (int x : {6, 10, 14, 18}) { p.moveTo(x, 9); p.lineTo(x, 11); }
        break;
    case Tunnel:
        p.addEllipse(QPointF(5, 18), 2.5, 2.5); p.addEllipse(QPointF(19, 6), 2.5, 2.5);
        p.moveTo(8, 18); p.lineTo(16, 18); p.cubicTo(20, 18, 20, 12, 16, 12);
        p.lineTo(8, 12); p.cubicTo(4, 12, 4, 6, 8, 6); p.lineTo(16, 6); break;
    case TimerDial:
        p.addEllipse(QPointF(12, 14), 8, 8);
        p.moveTo(10, 2); p.lineTo(14, 2); p.moveTo(12, 14); p.lineTo(15, 11); break;
    case Globe:
        p.addEllipse(QPointF(12, 12), 10, 10); p.addEllipse(QPointF(12, 12), 4, 10);
        p.moveTo(2, 12); p.lineTo(22, 12); break;
    case Unknown:
        p.addEllipse(QPointF(12, 12), 10, 10);
        p.moveTo(9, 9); p.cubicTo(10, 5, 15, 6, 15, 9); p.cubicTo(15, 12, 12, 11, 12, 14);
        p.moveTo(12, 17); p.lineTo(12, 17.1); break;
    case Zap:
        p.moveTo(14, 2); p.lineTo(2, 14); p.lineTo(11, 14); p.lineTo(10, 22); p.lineTo(22, 10);
        p.lineTo(13, 10); p.closeSubpath(); break;
    case Cable:
        p.addRoundedRect(QRectF(3, 5, 6, 5), 1, 1); p.addRoundedRect(QRectF(15, 14, 6, 5), 1, 1);
        p.moveTo(4, 2); p.lineTo(4, 5); p.moveTo(8, 2); p.lineTo(8, 5);
        p.moveTo(16, 19); p.lineTo(16, 22); p.moveTo(20, 19); p.lineTo(20, 22);
        p.moveTo(6, 10); p.lineTo(6, 17); p.cubicTo(6, 21, 12, 21, 12, 17); p.lineTo(12, 7);
        p.cubicTo(12, 3, 18, 3, 18, 7); p.lineTo(18, 14); break;
    case Wave:
        for (int x = 2; x <= 22; x += 4) {
            const int h = x == 6 ? 9 : x == 14 ? 7 : x == 18 ? 4 : 2;
            p.moveTo(x, 12 - h); p.lineTo(x, 12 + h);
        }
        break;
    case Loss:
        p.moveTo(21, 10); p.lineTo(21, 7); p.lineTo(12, 2); p.lineTo(3, 7); p.lineTo(3, 17); p.lineTo(12, 22);
        p.lineTo(12, 12); p.lineTo(21, 7); p.moveTo(12, 12); p.lineTo(3, 7);
        p.moveTo(16, 15); p.lineTo(22, 21); p.moveTo(16, 21); p.lineTo(22, 15); break;
    case Info:
        p.addEllipse(QPointF(12, 12), 10, 10);
        p.moveTo(12, 11); p.lineTo(12, 16); p.moveTo(12, 8); p.lineTo(12, 8.1); break;
    case BothWays:
        p.moveTo(3, 7); p.lineTo(21, 7); p.lineTo(17, 3);
        p.moveTo(21, 17); p.lineTo(3, 17); p.lineTo(7, 21); break;
    case Profile: // user-round
        p.addEllipse(QPointF(12, 8), 5, 5); p.moveTo(20, 21); p.cubicTo(20, 16.58, 16.42, 13, 12, 13);
        p.cubicTo(7.58, 13, 4, 16.58, 4, 21); break;
    case Colors: // palette
        p.moveTo(12, 22); p.cubicTo(6.48, 22, 2, 17.52, 2, 12); p.cubicTo(2, 6.48, 6.48, 2, 12, 2); p.cubicTo(17.52, 2, 22, 6.03, 22, 11);
        p.cubicTo(22, 13.76, 19.76, 16, 17, 16); p.lineTo(14.75, 16); p.cubicTo(14.09, 16, 13.48, 16.37, 13.18, 16.97);
        p.cubicTo(12.89, 17.56, 12.95, 18.27, 13.35, 18.8); p.lineTo(13.65, 19.2); p.cubicTo(14.05, 19.73, 14.11, 20.44, 13.82, 21.03);
        p.cubicTo(13.52, 21.63, 12.91, 22, 12.25, 22); p.lineTo(12, 22); p.closeSubpath(); p.addEllipse(QPointF(13.5, 6.5), .5, .5);
        p.addEllipse(QPointF(17.5, 10.5), .5, .5); p.addEllipse(QPointF(6.5, 12.5), .5, .5); p.addEllipse(QPointF(8.5, 7.5), .5, .5);
        break;
    case Adjust: // sliders-horizontal
        p.moveTo(10, 5); p.lineTo(3, 5); p.moveTo(12, 19); p.lineTo(3, 19); p.moveTo(14, 3); p.lineTo(14, 7); p.moveTo(16, 17);
        p.lineTo(16, 21); p.moveTo(21, 12); p.lineTo(12, 12); p.moveTo(21, 19); p.lineTo(16, 19); p.moveTo(21, 5); p.lineTo(14, 5);
        p.moveTo(8, 10); p.lineTo(8, 14); p.moveTo(8, 12); p.lineTo(3, 12); break;
    case Back: // arrow-left
        p.moveTo(12, 19); p.lineTo(5, 12); p.lineTo(12, 5); p.moveTo(19, 12); p.lineTo(5, 12); break;
    case Search: // search
        p.moveTo(21, 21); p.lineTo(16.66, 16.66); p.addEllipse(QPointF(11, 11), 8, 8); break;
    case Sound: // volume-2
        p.moveTo(11, 4.7); p.cubicTo(11, 4.42, 10.83, 4.16, 10.56, 4.05); p.cubicTo(10.3, 3.94, 10, 4, 9.8, 4.2); p.lineTo(6.41, 7.59);
        p.cubicTo(6.15, 7.85, 5.79, 8, 5.42, 8); p.lineTo(3, 8); p.cubicTo(2.45, 8, 2, 8.45, 2, 9); p.lineTo(2, 15);
        p.cubicTo(2, 15.55, 2.45, 16, 3, 16); p.lineTo(5.42, 16); p.cubicTo(5.79, 16, 6.15, 16.15, 6.41, 16.41); p.lineTo(9.8, 19.8);
        p.cubicTo(10, 20, 10.3, 20.06, 10.56, 19.95); p.cubicTo(10.83, 19.84, 11, 19.58, 11, 19.3); p.lineTo(11, 4.7); p.closeSubpath();
        p.moveTo(16, 9); p.cubicTo(17.33, 10.78, 17.33, 13.22, 16, 15); p.moveTo(19.36, 18.36);
        p.cubicTo(22.88, 14.85, 22.88, 9.15, 19.36, 5.64); break;
    case Headset: // headphones
        p.moveTo(3, 14); p.lineTo(6, 14); p.cubicTo(7.1, 14, 8, 14.9, 8, 16); p.lineTo(8, 19); p.cubicTo(8, 20.1, 7.1, 21, 6, 21);
        p.lineTo(5, 21); p.cubicTo(3.9, 21, 3, 20.1, 3, 19); p.lineTo(3, 12); p.cubicTo(3, 7.03, 7.03, 3, 12, 3);
        p.cubicTo(16.97, 3, 21, 7.03, 21, 12); p.lineTo(21, 19); p.cubicTo(21, 20.1, 20.1, 21, 19, 21); p.lineTo(18, 21);
        p.cubicTo(16.9, 21, 16, 20.1, 16, 19); p.lineTo(16, 16); p.cubicTo(16, 14.9, 16.9, 14, 18, 14); p.lineTo(21, 14); break;
    case Call: // phone
        p.moveTo(13.83, 16.57); p.cubicTo(14.26, 16.76, 14.76, 16.64, 15.05, 16.27); p.lineTo(15.4, 15.8);
        p.cubicTo(15.78, 15.3, 16.37, 15, 17, 15); p.lineTo(20, 15); p.cubicTo(21.1, 15, 22, 15.9, 22, 17); p.lineTo(22, 20);
        p.cubicTo(22, 21.1, 21.1, 22, 20, 22); p.cubicTo(10.06, 22, 2, 13.94, 2, 4); p.cubicTo(2, 2.9, 2.9, 2, 4, 2); p.lineTo(7, 2);
        p.cubicTo(8.1, 2, 9, 2.9, 9, 4); p.lineTo(9, 7); p.cubicTo(9, 7.63, 8.7, 8.22, 8.2, 8.6); p.lineTo(7.73, 8.95);
        p.cubicTo(7.35, 9.24, 7.23, 9.76, 7.44, 10.18); p.cubicTo(8.81, 12.96, 11.05, 15.2, 13.83, 16.57); break;
    case Radio: // radio
        p.moveTo(16.25, 7.76); p.cubicTo(18.59, 10.1, 18.59, 13.9, 16.25, 16.24); p.moveTo(19.07, 4.93);
        p.cubicTo(22.97, 8.84, 22.97, 15.16, 19.08, 19.07); p.moveTo(4.92, 19.07); p.cubicTo(1.03, 15.16, 1.03, 8.84, 4.92, 4.93);
        p.moveTo(7.75, 16.24); p.cubicTo(5.41, 13.9, 5.41, 10.1, 7.75, 7.76); p.addEllipse(QPointF(12, 12), 2, 2); break;
    case Video: // video
        p.moveTo(16, 13); p.lineTo(21.22, 16.48); p.cubicTo(21.38, 16.58, 21.57, 16.59, 21.74, 16.51);
        p.cubicTo(21.9, 16.42, 22, 16.25, 22, 16.07); p.lineTo(22, 7.87); p.cubicTo(22, 7.69, 21.9, 7.53, 21.75, 7.44);
        p.cubicTo(21.59, 7.35, 21.4, 7.35, 21.25, 7.44); p.lineTo(16, 10.5); p.addRoundedRect(QRectF(2, 6, 14, 12), 2, 2); break;
    case Network: // network
        p.addRoundedRect(QRectF(16, 16, 6, 6), 1, 1); p.addRoundedRect(QRectF(2, 16, 6, 6), 1, 1);
        p.addRoundedRect(QRectF(9, 2, 6, 6), 1, 1); p.moveTo(5, 16); p.lineTo(5, 13); p.cubicTo(5, 12.45, 5.45, 12, 6, 12);
        p.lineTo(18, 12); p.cubicTo(18.55, 12, 19, 12.45, 19, 13); p.lineTo(19, 16); p.moveTo(12, 12); p.lineTo(12, 8); break;
    case Bluetooth: // bluetooth
        p.moveTo(7, 7); p.lineTo(17, 17); p.lineTo(12, 22); p.lineTo(12, 2); p.lineTo(17, 7); p.lineTo(7, 17); break;
    case Storage: // hard-drive
        p.moveTo(10, 16); p.lineTo(10.01, 16); p.moveTo(2.21, 11.58); p.cubicTo(2.07, 11.86, 2, 12.16, 2, 12.47); p.lineTo(2, 18);
        p.cubicTo(2, 19.1, 2.9, 20, 4, 20); p.lineTo(20, 20); p.cubicTo(21.1, 20, 22, 19.1, 22, 18); p.lineTo(22, 12.47);
        p.cubicTo(22, 12.16, 21.93, 11.86, 21.79, 11.58); p.lineTo(18.55, 5.11); p.cubicTo(18.21, 4.43, 17.52, 4, 16.76, 4);
        p.lineTo(7.24, 4); p.cubicTo(6.48, 4, 5.79, 4.43, 5.45, 5.11); p.lineTo(2.21, 11.58); p.closeSubpath(); p.moveTo(21.95, 12.01);
        p.lineTo(2.05, 12.01); p.moveTo(6, 16); p.lineTo(6.01, 16); break;
    case Pulse: // activity
        p.moveTo(22, 12); p.lineTo(19.52, 12); p.cubicTo(18.62, 12, 17.83, 12.6, 17.59, 13.46); p.lineTo(15.24, 21.82);
        p.cubicTo(15.21, 21.93, 15.11, 22, 15, 22); p.cubicTo(14.89, 22, 14.79, 21.93, 14.76, 21.82); p.lineTo(9.24, 2.18);
        p.cubicTo(9.21, 2.07, 9.11, 2, 9, 2); p.cubicTo(8.89, 2, 8.79, 2.07, 8.76, 2.18); p.lineTo(6.41, 10.54);
        p.cubicTo(6.17, 11.4, 5.38, 12, 4.49, 12); p.lineTo(2, 12); break;
    case Database: // database
        p.addEllipse(QPointF(12, 5), 9, 3); p.moveTo(3, 5); p.lineTo(3, 19); p.cubicTo(3, 20.66, 7.03, 22, 12, 22);
        p.cubicTo(16.97, 22, 21, 20.66, 21, 19); p.lineTo(21, 5); p.moveTo(3, 12); p.cubicTo(3, 13.66, 7.03, 15, 12, 15);
        p.cubicTo(16.97, 15, 21, 13.66, 21, 12); break;
    case Invite: // user-round-plus
        p.moveTo(2, 21); p.cubicTo(2, 17.86, 3.84, 15, 6.71, 13.71); p.cubicTo(9.57, 12.41, 12.93, 12.92, 15.29, 15);
        p.addEllipse(QPointF(10, 8), 5, 5); p.moveTo(19, 16); p.lineTo(19, 22); p.moveTo(22, 19); p.lineTo(16, 19); break;
    case Folder: // folder-closed
        p.moveTo(20, 20); p.cubicTo(21.1, 20, 22, 19.1, 22, 18); p.lineTo(22, 8); p.cubicTo(22, 6.9, 21.1, 6, 20, 6); p.lineTo(12.1, 6);
        p.cubicTo(11.42, 6.01, 10.78, 5.67, 10.41, 5.1); p.lineTo(9.6, 3.9); p.cubicTo(9.23, 3.34, 8.6, 3, 7.93, 3); p.lineTo(4, 3);
        p.cubicTo(2.9, 3, 2, 3.9, 2, 5); p.lineTo(2, 18); p.cubicTo(2, 19.1, 2.9, 20, 4, 20); p.lineTo(20, 20); p.closeSubpath();
        p.moveTo(2, 10); p.lineTo(22, 10); break;
    case Blocks: // blocks
        p.moveTo(10, 22); p.lineTo(10, 7); p.cubicTo(10, 6.45, 9.55, 6, 9, 6); p.lineTo(4, 6); p.cubicTo(2.9, 6, 2, 6.9, 2, 8);
        p.lineTo(2, 20); p.cubicTo(2, 21.1, 2.9, 22, 4, 22); p.lineTo(16, 22); p.cubicTo(17.1, 22, 18, 21.1, 18, 20); p.lineTo(18, 15);
        p.cubicTo(18, 14.45, 17.55, 14, 17, 14); p.lineTo(2, 14); p.addRoundedRect(QRectF(14, 2, 8, 8), 1, 1); break;
    case Leave: // log-out
        p.moveTo(16, 17); p.lineTo(21, 12); p.lineTo(16, 7); p.moveTo(21, 12); p.lineTo(9, 12); p.moveTo(9, 21); p.lineTo(5, 21);
        p.cubicTo(3.9, 21, 3, 20.1, 3, 19); p.lineTo(3, 5); p.cubicTo(3, 3.9, 3.9, 3, 5, 3); p.lineTo(9, 3); break;
    case Keyboard: // keyboard
        p.moveTo(10, 8); p.lineTo(10.01, 8); p.moveTo(12, 12); p.lineTo(12.01, 12); p.moveTo(14, 8); p.lineTo(14.01, 8); p.moveTo(16, 12);
        p.lineTo(16.01, 12); p.moveTo(18, 8); p.lineTo(18.01, 8); p.moveTo(6, 8); p.lineTo(6.01, 8); p.moveTo(7, 16); p.lineTo(17, 16);
        p.moveTo(8, 12); p.lineTo(8.01, 12); p.addRoundedRect(QRectF(2, 4, 20, 16), 2, 2); break;
    case Message: // message-circle
        p.moveTo(2.99, 16.34); p.cubicTo(3.14, 16.71, 3.17, 17.12, 3.09, 17.51); p.lineTo(2.02, 20.8);
        p.cubicTo(1.95, 21.14, 2.06, 21.49, 2.31, 21.73); p.cubicTo(2.57, 21.97, 2.92, 22.06, 3.26, 21.97); p.lineTo(6.67, 20.97);
        p.cubicTo(7.04, 20.9, 7.42, 20.93, 7.77, 21.06); p.cubicTo(12.18, 23.12, 17.43, 21.71, 20.21, 17.71);
        p.cubicTo(22.99, 13.72, 22.49, 8.31, 19.03, 4.89); p.cubicTo(15.57, 1.47, 10.15, 1.04, 6.19, 3.86);
        p.cubicTo(2.23, 6.69, 0.88, 11.96, 2.99, 16.34); break;
    case Copy: // copy
        p.addRoundedRect(QRectF(8, 8, 14, 14), 2, 2); p.moveTo(4, 16); p.cubicTo(2.9, 16, 2, 15.1, 2, 14); p.lineTo(2, 4);
        p.cubicTo(2, 2.9, 2.9, 2, 4, 2); p.lineTo(14, 2); p.cubicTo(15.1, 2, 16, 2.9, 16, 4); break;
    case Pen: // pencil
        p.moveTo(21.17, 6.81); p.cubicTo(22.27, 5.71, 22.28, 3.93, 21.17, 2.83); p.cubicTo(20.07, 1.72, 18.29, 1.72, 17.19, 2.83);
        p.lineTo(3.84, 16.17); p.cubicTo(3.61, 16.41, 3.44, 16.69, 3.34, 17); p.lineTo(2.02, 21.36);
        p.cubicTo(1.97, 21.53, 2.02, 21.72, 2.15, 21.85); p.cubicTo(2.28, 21.98, 2.47, 22.03, 2.64, 21.98); p.lineTo(7, 20.66);
        p.cubicTo(7.31, 20.56, 7.6, 20.39, 7.83, 20.16); p.lineTo(21.17, 6.81); p.closeSubpath(); p.moveTo(15, 5); p.lineTo(19, 9); break;
    case Trash: // trash-2
        p.moveTo(10, 11); p.lineTo(10, 17); p.moveTo(14, 11); p.lineTo(14, 17); p.moveTo(19, 6); p.lineTo(19, 20);
        p.cubicTo(19, 21.1, 18.1, 22, 17, 22); p.lineTo(7, 22); p.cubicTo(5.9, 22, 5, 21.1, 5, 20); p.lineTo(5, 6); p.moveTo(3, 6);
        p.lineTo(21, 6); p.moveTo(8, 6); p.lineTo(8, 4); p.cubicTo(8, 2.9, 8.9, 2, 10, 2); p.lineTo(14, 2);
        p.cubicTo(15.1, 2, 16, 2.9, 16, 4); p.lineTo(16, 6); break;
    case Send: // send-horizontal
        p.moveTo(22, 12); p.lineTo(6, 12); p.moveTo(3.1, 5.43); p.cubicTo(2.93, 5.06, 3, 4.62, 3.28, 4.32);
        p.cubicTo(3.56, 4.02, 4, 3.93, 4.38, 4.08); p.lineTo(21.38, 11.08); p.cubicTo(21.75, 11.24, 21.99, 11.6, 21.99, 12);
        p.cubicTo(21.99, 12.4, 21.75, 12.76, 21.38, 12.92); p.lineTo(4.38, 19.92); p.cubicTo(4, 20.07, 3.56, 19.98, 3.28, 19.68);
        p.cubicTo(3, 19.38, 2.93, 18.94, 3.1, 18.57); p.lineTo(5.6, 13.29); p.cubicTo(5.99, 12.47, 5.99, 11.53, 5.6, 10.71);
        p.lineTo(3.1, 5.43); p.closeSubpath(); break;
    case Format: // type
        p.moveTo(12, 4); p.lineTo(12, 20); p.moveTo(4, 7); p.lineTo(4, 5); p.cubicTo(4, 4.45, 4.45, 4, 5, 4); p.lineTo(19, 4);
        p.cubicTo(19.55, 4, 20, 4.45, 20, 5); p.lineTo(20, 7); p.moveTo(9, 20); p.lineTo(15, 20); break;
    case Plus: // circle-plus
        p.addEllipse(QPointF(12, 12), 10, 10); p.moveTo(8, 12); p.lineTo(16, 12); p.moveTo(12, 8); p.lineTo(12, 16); break;
    case Paste: // clipboard-paste
        p.moveTo(12, 14); p.lineTo(20, 14); p.moveTo(16, 4); p.lineTo(18, 4); p.cubicTo(19.1, 4, 20, 4.9, 20, 6); p.lineTo(20, 8.37);
        p.moveTo(17, 17); p.lineTo(20, 14); p.lineTo(17, 11); p.moveTo(8, 4); p.lineTo(6, 4); p.cubicTo(4.9, 4, 4, 4.9, 4, 6);
        p.lineTo(4, 20); p.cubicTo(4, 21.1, 4.9, 22, 6, 22); p.lineTo(18, 22); p.cubicTo(19.1, 22, 20, 21.1, 20, 20); p.lineTo(20, 19.63);
        p.addRoundedRect(QRectF(8, 2, 8, 4), 1, 1); break;
    case Cpu: // cpu
        p.moveTo(12, 20); p.lineTo(12, 22); p.moveTo(12, 2); p.lineTo(12, 4); p.moveTo(17, 20); p.lineTo(17, 22); p.moveTo(17, 2);
        p.lineTo(17, 4); p.moveTo(2, 12); p.lineTo(4, 12); p.moveTo(2, 17); p.lineTo(4, 17); p.moveTo(2, 7); p.lineTo(4, 7);
        p.moveTo(20, 12); p.lineTo(22, 12); p.moveTo(20, 17); p.lineTo(22, 17); p.moveTo(20, 7); p.lineTo(22, 7); p.moveTo(7, 20);
        p.lineTo(7, 22); p.moveTo(7, 2); p.lineTo(7, 4); p.addRoundedRect(QRectF(4, 4, 16, 16), 2, 2);
        p.addRoundedRect(QRectF(8, 8, 8, 8), 1, 1); break;
    case Chart: // chart-no-axes-combined
        p.moveTo(12, 16); p.lineTo(12, 21); p.moveTo(16, 14.64); p.lineTo(16, 21); p.moveTo(20, 10.66); p.lineTo(20, 21); p.moveTo(22, 3);
        p.lineTo(13.35, 11.65); p.cubicTo(13.26, 11.74, 13.13, 11.79, 13, 11.79); p.cubicTo(12.87, 11.79, 12.74, 11.74, 12.65, 11.65);
        p.lineTo(9.35, 8.35); p.cubicTo(9.16, 8.16, 8.84, 8.16, 8.65, 8.35); p.lineTo(2, 15); p.moveTo(4, 18.46); p.lineTo(4, 21);
        p.moveTo(8, 14.66); p.lineTo(8, 21); break;
    case Login: // log-in
        p.moveTo(10, 17); p.lineTo(15, 12); p.lineTo(10, 7); p.moveTo(15, 12); p.lineTo(3, 12); p.moveTo(15, 3); p.lineTo(19, 3);
        p.cubicTo(20.1, 3, 21, 3.9, 21, 5); p.lineTo(21, 19); p.cubicTo(21, 20.1, 20.1, 21, 19, 21); p.lineTo(15, 21); break;
    case Link: // link
        p.moveTo(11, 6); p.lineTo(12.5, 4.5); p.cubicTo(13.94, 3.16, 16.03, 2.78, 17.84, 3.54);
        p.cubicTo(19.66, 4.29, 20.86, 6.04, 20.91, 8.01); p.cubicTo(20.92, 9.31, 20.41, 10.57, 19.5, 11.5); p.lineTo(18, 13);
        p.moveTo(13, 18); p.lineTo(11.5, 19.5); p.cubicTo(10.06, 20.84, 7.97, 21.22, 6.16, 20.46);
        p.cubicTo(4.34, 19.71, 3.14, 17.96, 3.09, 15.99); p.cubicTo(3.08, 14.69, 3.59, 13.43, 4.5, 12.5); p.lineTo(6, 11); p.moveTo(9, 15);
        p.lineTo(15, 9); break;
    case Settings: // settings
        p.moveTo(9.67, 4.14); p.cubicTo(9.79, 2.93, 10.79, 2.02, 12, 2.02); p.cubicTo(13.21, 2.02, 14.22, 2.93, 14.33, 4.14);
        p.cubicTo(14.4, 4.9, 14.83, 5.58, 15.49, 5.96); p.cubicTo(16.15, 6.34, 16.96, 6.37, 17.65, 6.05);
        p.cubicTo(18.75, 5.55, 20.04, 5.97, 20.64, 7.01); p.cubicTo(21.24, 8.05, 20.96, 9.38, 19.98, 10.08);
        p.cubicTo(19.35, 10.52, 18.98, 11.24, 18.98, 12); p.cubicTo(18.98, 12.76, 19.35, 13.48, 19.98, 13.91);
        p.cubicTo(20.96, 14.62, 21.24, 15.95, 20.64, 16.99); p.cubicTo(20.04, 18.03, 18.75, 18.45, 17.65, 17.95);
        p.cubicTo(16.96, 17.63, 16.15, 17.66, 15.49, 18.04); p.cubicTo(14.83, 18.42, 14.4, 19.1, 14.33, 19.86);
        p.cubicTo(14.22, 21.06, 13.21, 21.98, 12, 21.98); p.cubicTo(10.79, 21.98, 9.79, 21.06, 9.67, 19.86);
        p.cubicTo(9.6, 19.1, 9.17, 18.42, 8.51, 18.04); p.cubicTo(7.85, 17.66, 7.04, 17.63, 6.35, 17.95);
        p.cubicTo(5.25, 18.45, 3.96, 18.03, 3.36, 16.99); p.cubicTo(2.76, 15.95, 3.04, 14.62, 4.02, 13.91);
        p.cubicTo(4.65, 13.48, 5.02, 12.76, 5.02, 12); p.cubicTo(5.02, 11.24, 4.65, 10.52, 4.02, 10.08);
        p.cubicTo(3.04, 9.38, 2.76, 8.05, 3.36, 7.01); p.cubicTo(3.96, 5.97, 5.25, 5.56, 6.35, 6.05);
        p.cubicTo(7.04, 6.37, 7.85, 6.34, 8.51, 5.96); p.cubicTo(9.17, 5.58, 9.6, 4.9, 9.67, 4.14); p.addEllipse(QPointF(12, 12), 3, 3);
        break;
    case Poll: // list-checks
        p.moveTo(13, 5); p.lineTo(21, 5); p.moveTo(13, 12); p.lineTo(21, 12); p.moveTo(13, 19); p.lineTo(21, 19); p.moveTo(3, 17);
        p.lineTo(5, 19); p.lineTo(9, 15); p.moveTo(3, 7); p.lineTo(5, 9); p.lineTo(9, 5); break;
    case Music: // music-2
        p.moveTo(19, 6); p.lineTo(13.8, 2.1); p.cubicTo(13.65, 1.99, 13.45, 1.97, 13.28, 2.05); p.cubicTo(13.11, 2.14, 13, 2.31, 13, 2.5);
        p.lineTo(13, 18); p.addEllipse(QPointF(9, 18), 4, 4); break;
    case More: // ellipsis
        p.addEllipse(QPointF(12, 12), 1, 1); p.addEllipse(QPointF(19, 12), 1, 1); p.addEllipse(QPointF(5, 12), 1, 1); break;
    case Paperclip: // paperclip
        p.moveTo(16, 6); p.lineTo(7.59, 14.59); p.cubicTo(6.8, 15.37, 6.8, 16.63, 7.59, 17.41);
        p.cubicTo(8.37, 18.2, 9.63, 18.2, 10.41, 17.41); p.lineTo(18.83, 8.83); p.cubicTo(20.39, 7.27, 20.39, 4.73, 18.83, 3.17);
        p.cubicTo(17.27, 1.61, 14.73, 1.61, 13.17, 3.17); p.lineTo(4.79, 11.72); p.cubicTo(3.26, 13.23, 2.65, 15.45, 3.2, 17.54);
        p.cubicTo(3.75, 19.62, 5.38, 21.25, 7.46, 21.8); p.cubicTo(9.55, 22.35, 11.77, 21.74, 13.28, 20.21); p.lineTo(21.66, 11.66); break;
    case Smile: // smile
        p.moveTo(15, 10); p.lineTo(15, 9); p.moveTo(16.47, 15); p.cubicTo(15.33, 16.27, 13.71, 17, 12, 17);
        p.cubicTo(10.29, 17, 8.67, 16.27, 7.53, 15); p.moveTo(9, 10); p.lineTo(9, 9); p.addEllipse(QPointF(12, 12), 10, 10); break;
    case Mic: // mic
        p.moveTo(12, 19); p.lineTo(12, 22); p.moveTo(19, 10); p.lineTo(19, 12); p.cubicTo(19, 15.87, 15.87, 19, 12, 19);
        p.cubicTo(8.13, 19, 5, 15.87, 5, 12); p.lineTo(5, 10); p.addRoundedRect(QRectF(9, 2, 6, 13), 3, 3); break;
    case Down: // chevron-down
        p.moveTo(6, 9); p.lineTo(12, 15); p.lineTo(18, 9); break;
    case Next: // chevron-right
        p.moveTo(9, 18); p.lineTo(15, 12); p.lineTo(9, 6); break;
    case ToggleOn: // toggle-right
        p.addEllipse(QPointF(15, 12), 3, 3); p.addRoundedRect(QRectF(2, 5, 20, 14), 7, 7); break;
    case ToggleOff: // toggle-left
        p.addEllipse(QPointF(9, 12), 3, 3); p.addRoundedRect(QRectF(2, 5, 20, 14), 7, 7); break;
    case Desktop: // monitor
        p.addRoundedRect(QRectF(2, 3, 20, 14), 2, 2); p.moveTo(8, 21); p.lineTo(16, 21); p.moveTo(12, 17); p.lineTo(12, 21); break;
    case Mobile: // smartphone
        p.addRoundedRect(QRectF(6, 2, 12, 20), 2, 2); p.moveTo(12, 18); p.lineTo(12.01, 18); break;
    case Shield: // shield-check
        p.moveTo(20, 13); p.cubicTo(20, 18, 16.5, 20.5, 12.34, 21.95); p.cubicTo(12.12, 22.02, 11.89, 22.02, 11.67, 21.94);
        p.cubicTo(7.5, 20.5, 4, 18, 4, 13); p.lineTo(4, 6); p.cubicTo(4, 5.45, 4.45, 5, 5, 5); p.cubicTo(7, 5, 9.5, 3.8, 11.24, 2.28);
        p.cubicTo(11.68, 1.91, 12.32, 1.91, 12.76, 2.28); p.cubicTo(14.51, 3.81, 17, 5, 19, 5); p.cubicTo(19.55, 5, 20, 5.45, 20, 6);
        p.lineTo(20, 13); p.closeSubpath(); p.moveTo(9, 12); p.lineTo(11, 14); p.lineTo(15, 10); break;
    case Camera: // camera
        p.moveTo(14, 4); p.cubicTo(14.73, 4, 15.41, 4.4, 15.76, 5.05); p.lineTo(16.24, 5.95); p.cubicTo(16.59, 6.6, 17.27, 7, 18, 7);
        p.lineTo(20, 7); p.cubicTo(21.1, 7, 22, 7.9, 22, 9); p.lineTo(22, 18); p.cubicTo(22, 19.1, 21.1, 20, 20, 20); p.lineTo(4, 20);
        p.cubicTo(2.9, 20, 2, 19.1, 2, 18); p.lineTo(2, 9); p.cubicTo(2, 7.9, 2.9, 7, 4, 7); p.lineTo(6, 7);
        p.cubicTo(6.73, 7, 7.41, 6.6, 7.76, 5.95); p.lineTo(8.25, 5.05); p.cubicTo(8.59, 4.4, 9.27, 4, 10, 4); p.lineTo(14, 4);
        p.closeSubpath(); p.addEllipse(QPointF(12, 13), 3, 3); break;
    case Bell: // bell
        p.moveTo(10.27, 21); p.cubicTo(10.63, 21.62, 11.29, 22, 12, 22); p.cubicTo(12.71, 22, 13.37, 21.62, 13.73, 21);
        p.moveTo(3.26, 15.33); p.cubicTo(3, 15.62, 2.93, 16.04, 3.09, 16.4); p.cubicTo(3.25, 16.77, 3.6, 17, 4, 17); p.lineTo(20, 17);
        p.cubicTo(20.4, 17, 20.75, 16.77, 20.91, 16.4); p.cubicTo(21.08, 16.04, 21.01, 15.62, 20.74, 15.33);
        p.cubicTo(19.41, 13.96, 18, 12.5, 18, 8); p.cubicTo(18, 4.69, 15.31, 2, 12, 2); p.cubicTo(8.69, 2, 6, 4.69, 6, 8);
        p.cubicTo(6, 12.5, 4.59, 13.96, 3.26, 15.33); break;
    case VolumeOff: // volume-off
        p.moveTo(16, 9); p.cubicTo(16.5, 9.67, 16.83, 10.46, 16.95, 11.29); p.moveTo(19.36, 5.64);
        p.cubicTo(21.98, 8.25, 22.73, 12.2, 21.25, 15.6);
        [[fallthrough]];
    case MutedSilent: // Тот же перечёркнутый динамик без волн, когда участник молчит.
        p.moveTo(2, 2); p.lineTo(22, 22); p.moveTo(7, 7); p.lineTo(6.41, 7.59);
        p.cubicTo(6.15, 7.85, 5.79, 8, 5.42, 8); p.lineTo(3, 8); p.cubicTo(2.45, 8, 2, 8.45, 2, 9); p.lineTo(2, 15);
        p.cubicTo(2, 15.55, 2.45, 16, 3, 16); p.lineTo(5.42, 16); p.cubicTo(5.79, 16, 6.15, 16.15, 6.41, 16.41); p.lineTo(9.8, 19.8);
        p.cubicTo(10, 20, 10.3, 20.06, 10.56, 19.95); p.cubicTo(10.83, 19.84, 11, 19.58, 11, 19.3); p.lineTo(11, 11); p.moveTo(9.83, 4.17);
        p.cubicTo(10.02, 3.98, 10.32, 3.92, 10.58, 4.02); p.cubicTo(10.83, 4.13, 11, 4.38, 11, 4.66); p.lineTo(11, 5.34); break;
    case Check: // check-check
        p.moveTo(18, 6); p.lineTo(7, 17); p.lineTo(2, 12); p.moveTo(22, 10); p.lineTo(14.5, 17.5); p.lineTo(13, 16); break;
    case Close: // x
        p.moveTo(18, 6); p.lineTo(6, 18); p.moveTo(6, 6); p.lineTo(18, 18); break;
    case Reply: // reply
        p.moveTo(20, 18); p.lineTo(20, 16); p.cubicTo(20, 13.79, 18.21, 12, 16, 12); p.lineTo(4, 12); p.moveTo(9, 17); p.lineTo(4, 12);
        p.lineTo(9, 7); break;
    case Quote: // quote
        p.moveTo(16, 3); p.cubicTo(14.9, 3, 14, 3.9, 14, 5); p.lineTo(14, 11); p.cubicTo(14, 12.1, 14.9, 13, 16, 13);
        p.cubicTo(16.55, 13, 17, 13.45, 17, 14); p.lineTo(17, 15); p.cubicTo(17, 16.1, 16.1, 17, 15, 17);
        p.cubicTo(14.45, 17, 14, 17.45, 14, 18); p.lineTo(14, 20); p.cubicTo(14, 20.55, 14.45, 21, 15, 21);
        p.cubicTo(18.31, 21, 21, 18.31, 21, 15); p.lineTo(21, 5); p.cubicTo(21, 3.9, 20.1, 3, 19, 3); p.lineTo(16, 3); p.closeSubpath();
        p.moveTo(5, 3); p.cubicTo(3.9, 3, 3, 3.9, 3, 5); p.lineTo(3, 11); p.cubicTo(3, 12.1, 3.9, 13, 5, 13);
        p.cubicTo(5.55, 13, 6, 13.45, 6, 14); p.lineTo(6, 15); p.cubicTo(6, 16.1, 5.1, 17, 4, 17); p.cubicTo(3.45, 17, 3, 17.45, 3, 18);
        p.lineTo(3, 20); p.cubicTo(3, 20.55, 3.45, 21, 4, 21); p.cubicTo(7.31, 21, 10, 18.31, 10, 15); p.lineTo(10, 5);
        p.cubicTo(10, 3.9, 9.1, 3, 8, 3); p.lineTo(5, 3); p.closeSubpath(); break;
    case LinkCopy: // link-2
        p.moveTo(9, 17); p.lineTo(7, 17); p.cubicTo(4.24, 17, 2, 14.76, 2, 12); p.cubicTo(2, 9.24, 4.24, 7, 7, 7); p.lineTo(9, 7);
        p.moveTo(15, 7); p.lineTo(17, 7); p.cubicTo(19.76, 7, 22, 9.24, 22, 12); p.cubicTo(22, 14.76, 19.76, 17, 17, 17); p.lineTo(15, 17);
        p.moveTo(8, 12); p.lineTo(16, 12); break;
    case Erase: // eraser
        p.moveTo(21, 21); p.lineTo(8, 21); p.cubicTo(7.47, 21, 6.96, 20.79, 6.58, 20.41); p.lineTo(2.59, 16.41);
        p.cubicTo(1.81, 15.63, 1.81, 14.37, 2.59, 13.59); p.lineTo(12.59, 3.59); p.cubicTo(13.37, 2.8, 14.63, 2.8, 15.42, 3.59);
        p.lineTo(21.41, 9.59); p.cubicTo(22.19, 10.37, 22.19, 11.63, 21.41, 12.41); p.lineTo(12.83, 21); p.moveTo(5.08, 11.09);
        p.lineTo(13.91, 19.92); break;
    case Save: // save
        p.moveTo(15.2, 3); p.cubicTo(15.73, 3.01, 16.23, 3.22, 16.6, 3.6); p.lineTo(20.4, 7.4);
        p.cubicTo(20.78, 7.77, 20.99, 8.27, 21, 8.8); p.lineTo(21, 19); p.cubicTo(21, 20.1, 20.1, 21, 19, 21); p.lineTo(5, 21);
        p.cubicTo(3.9, 21, 3, 20.1, 3, 19); p.lineTo(3, 5); p.cubicTo(3, 3.9, 3.9, 3, 5, 3); p.lineTo(15.2, 3); p.closeSubpath();
        p.moveTo(17, 21); p.lineTo(17, 14); p.cubicTo(17, 13.45, 16.55, 13, 16, 13); p.lineTo(8, 13); p.cubicTo(7.45, 13, 7, 13.45, 7, 14);
        p.lineTo(7, 21); p.moveTo(7, 3); p.lineTo(7, 7); p.cubicTo(7, 7.55, 7.45, 8, 8, 8); p.lineTo(15, 8); break;
    case Download: // download
        p.moveTo(12, 15); p.lineTo(12, 3); p.moveTo(21, 15); p.lineTo(21, 19); p.cubicTo(21, 20.1, 20.1, 21, 19, 21); p.lineTo(5, 21);
        p.cubicTo(3.9, 21, 3, 20.1, 3, 19); p.lineTo(3, 15); p.moveTo(7, 10); p.lineTo(12, 15); p.lineTo(17, 10); break;
    case Mute: // volume-x
        p.moveTo(11, 4.7); p.cubicTo(11, 4.41, 10.83, 4.15, 10.57, 4.04); p.cubicTo(10.3, 3.93, 10, 4, 9.8, 4.2); p.lineTo(6.41, 7.59);
        p.cubicTo(6.15, 7.85, 5.79, 8, 5.42, 8); p.lineTo(3, 8); p.cubicTo(2.45, 8, 2, 8.45, 2, 9); p.lineTo(2, 15);
        p.cubicTo(2, 15.55, 2.45, 16, 3, 16); p.lineTo(5.42, 16); p.cubicTo(5.79, 16, 6.15, 16.15, 6.41, 16.41); p.lineTo(9.8, 19.8);
        p.cubicTo(10, 20, 10.3, 20.07, 10.57, 19.96); p.cubicTo(10.83, 19.85, 11.01, 19.59, 11, 19.3); p.lineTo(11, 4.7); p.closeSubpath();
        p.moveTo(16.5, 14.5); p.lineTo(21.5, 9.5); p.moveTo(16.5, 9.5); p.lineTo(21.5, 14.5); break;
    case Plug: // plug
        p.moveTo(12, 22); p.lineTo(12, 17); p.moveTo(15, 8); p.lineTo(15, 2); p.moveTo(17, 8); p.cubicTo(17.55, 8, 18, 8.45, 18, 9);
        p.lineTo(18, 13); p.cubicTo(18, 15.21, 16.21, 17, 14, 17); p.lineTo(10, 17); p.cubicTo(7.79, 17, 6, 15.21, 6, 13); p.lineTo(6, 9);
        p.cubicTo(6, 8.45, 6.45, 8, 7, 8); p.lineTo(17, 8); p.closeSubpath(); p.moveTo(9, 8); p.lineTo(9, 2); break;
    case Clipboard: // clipboard
        p.addRoundedRect(QRectF(8, 2, 8, 4), 1, 1); p.moveTo(16, 4); p.lineTo(18, 4); p.cubicTo(19.1, 4, 20, 4.9, 20, 6); p.lineTo(20, 20);
        p.cubicTo(20, 21.1, 19.1, 22, 18, 22); p.lineTo(6, 22); p.cubicTo(4.9, 22, 4, 21.1, 4, 20); p.lineTo(4, 6);
        p.cubicTo(4, 4.9, 4.9, 4, 6, 4); p.lineTo(8, 4); break;
    case Files: // folder-open
        p.moveTo(6, 14); p.lineTo(7.5, 11.1); p.cubicTo(7.83, 10.44, 8.5, 10.02, 9.24, 10); p.lineTo(20, 10);
        p.cubicTo(20.62, 10, 21.2, 10.28, 21.58, 10.77); p.cubicTo(21.96, 11.26, 22.09, 11.9, 21.94, 12.5); p.lineTo(20.4, 18.5);
        p.cubicTo(20.17, 19.39, 19.37, 20.01, 18.45, 20); p.lineTo(4, 20); p.cubicTo(2.9, 20, 2, 19.1, 2, 18); p.lineTo(2, 5);
        p.cubicTo(2, 3.9, 2.9, 3, 4, 3); p.lineTo(7.9, 3); p.cubicTo(8.58, 2.99, 9.22, 3.33, 9.59, 3.9); p.lineTo(10.4, 5.1);
        p.cubicTo(10.77, 5.66, 11.4, 6, 12.07, 6); p.lineTo(18, 6); p.cubicTo(19.1, 6, 20, 6.9, 20, 8); p.lineTo(20, 10); break;
    case Rename: // pen-line
        p.moveTo(13, 21); p.lineTo(21, 21); p.moveTo(21.17, 6.81); p.cubicTo(22.27, 5.71, 22.28, 3.93, 21.17, 2.83);
        p.cubicTo(20.07, 1.72, 18.29, 1.72, 17.19, 2.83); p.lineTo(3.84, 16.17); p.cubicTo(3.61, 16.41, 3.44, 16.69, 3.34, 17);
        p.lineTo(2.02, 21.36); p.cubicTo(1.97, 21.53, 2.02, 21.72, 2.15, 21.85); p.cubicTo(2.28, 21.98, 2.47, 22.03, 2.64, 21.98);
        p.lineTo(7, 20.66); p.cubicTo(7.31, 20.56, 7.6, 20.39, 7.83, 20.16); p.lineTo(21.17, 6.81); p.closeSubpath(); break;
    case Edit: // settings-2
        p.moveTo(14, 17); p.lineTo(5, 17); p.moveTo(19, 7); p.lineTo(10, 7); p.addEllipse(QPointF(17, 17), 3, 3);
        p.addEllipse(QPointF(7, 7), 3, 3); break;
    }
    return p;
}

// Возвращает значок kind с контуром color и размером size в логических пикселях.
inline QIcon icon(Icon kind, const QColor& color, int size = 18) {
    return outlineIcon(outline(kind), color, size);
}

// Вписывает значок kind в квадрат rect. Состояние переданного художника сохраняется.
inline void drawIcon(QPainter& painter, const QRectF& rect, Icon kind, const QColor& color) {
    painter.save();
    painter.setRenderHint(QPainter::Antialiasing);
    painter.translate(rect.topLeft());
    painter.scale(rect.width() / 24, rect.height() / 24);
    painter.setBrush(Qt::NoBrush);
    painter.setPen(QPen(color, 1.8, Qt::SolidLine, Qt::RoundCap, Qt::RoundJoin));
    painter.drawPath(outline(kind));
    painter.restore();
}
}
