/* Источник видео в истории чата. Окно удерживает снимок до закрытия, делегат хранит слабую ссылку.
 * GUI-поток. Положение читается заново после прокрутки, сброса модели и изменения размера окна. */
#pragma once

#include <QImage>
#include <QPixmap>
#include <QPointer>
#include <QWidget>
#include <functional>
#include <memory>

struct VideoSource {
    QString group; // Канал исходного сообщения, пусто вне CHAT.
    QString chat, messageKey; // Исходный CHAT или dm:<id> и постоянный ключ сообщения. Пусто вне истории.
    quint64 dmGeneration = 0; // Защита от повторного создания личной беседы.
    QString author, date, name; // Подпись в шапке и предлагаемое имя файла.
    QPixmap avatar; // Фото либо инициалы.
    QImage poster; // Тот же кадр, что в сообщении.
    qint64 duration = 0; // Длительность в мс для метки на постере.
    QPointer<QWidget> viewport; // Родитель списка может исчезнуть раньше плеера.
    std::function<QRect()> bounds; // Экранные координаты видимой карточки либо пустой прямоугольник.
    std::function<bool(const QModelIndex&)> matches; // Учитывает канал, сообщение и конкретное вложение.
    bool active = false; // Карточку заменяем рамкой только при фактическом открытии.
    qreal badgeOpacity = 1; // Текущая фаза появления Play и длительности при раннем клике.
    qreal progress = 0; // Доля раскрытия от 0 до 1 для подсветки рамки.
};

using VideoOrigin = std::shared_ptr<VideoSource>;
