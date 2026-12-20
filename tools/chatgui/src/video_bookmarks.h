/* Локальные метки видео в БД профиля. Подключить к панели один раз до первого playFile().
 * Содержимое файла хешируется в фоне. GUI отправляет изменения через мост, SQL выполняет worker ядра. */
#pragma once

class DbManager;
class VideoControls;

// controls и db принадлежат вызывающему. Новое открытие отключает выдачу результата от прежнего файла.
void bindVideoBookmarks(VideoControls* controls, DbManager* db);
