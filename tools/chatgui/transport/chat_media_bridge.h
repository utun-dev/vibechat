/* Асинхронный адаптер истории. Вызывать в GUI. Владельцем запроса является context.
 * cancel и удаление context снимают ожидание, включая уже поставленные в Qt ответы. */
#pragma once
#include <QObject>
#include <functional>
#include "chat/chat_media.h"

namespace ChatMedia {
using Callback = std::function<void(const chat_media_snapshot&)>;
enum class Request { Get, PreviousVideo, NextVideo, Watch, Download };
// Преобразовать ключ MessageList в постоянную ссылку ядра и обратно. Нулевой результат означает неверные данные.
chat_media_ref reference(const QString& chat, const QString& key, quint64 generation);
QString messageKey(const chat_media_ref& ref);
// Возвращает ненулевой ID или 0 при отказе. flags только для Watch, остальные запросы одноразовые.
quint64 request(QObject* context, const chat_media_ref& ref, Request operation, Callback callback, unsigned flags = 0);
void cancel(quint64 id); // Неизвестный и нулевой ID допустимы.
void opened(const chat_media_ref& ref); // Файл действительно открыт просмотрщиком.
}
