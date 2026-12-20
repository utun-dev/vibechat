/* Поверхность OpenGL файлового плеера. В основном окне видео и кнопки рисуются в одном проходе. Создаётся в GUI-потоке до показа окна.
 * При отсутствии аппаратного OpenGL тот же рисунок выполняет сам родитель через обычный QPainter. */
#pragma once

#include <functional>

class QWidget;
class QPainter;

// Создаёт native handle до показа и отключает системные эффекты поверх собственного движения плеера.
void prepareVideoWindow(QWidget* window);

// Возвращает дочерний слой или nullptr для программного режима. draw рисует кадр, swapped извещает об обмене буферов.
QWidget* createVideoSurface(QWidget* parent, std::function<void(QPainter&)> draw, std::function<void()> swapped);

// После первого показа проверяет, удалось ли получить контекст именно для этой поверхности.
bool videoSurfaceReady(QWidget* surface);
