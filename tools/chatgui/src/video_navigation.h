/* Навигация внутри одного окна плеера. Установить до первого playFile.
 * Окно владеет обработчиком. Список и БД необязательны, нужны только для оформления карточки. */
#pragma once
class DbManager;
class MessageList;
class VideoPlayerWindow;

void bindVideoNavigation(VideoPlayerWindow* window, MessageList* list, DbManager* db);
