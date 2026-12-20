/* Предпросмотр параметров чата без записи на диск. Один экземпляр на диалог в GUI.
 * uasync запоминает фактическое исходное значение каждого ключа до первой правки.
 * При отмене вызвать restore(), при сохранении достаточно отпустить снимок. */
#pragma once
#include <memory>

class ChatSettingPreview {
public:
    // Копирует ключ и значение для текущего ядра. false при отказе моста.
    bool apply(const char* key, const char* value);
    // Восстановить изменённые ключи после всех предыдущих apply, даже если окно уже уничтожено.
    void restore();
private:
    struct Snapshot;
    std::shared_ptr<Snapshot> m_snapshot; // Содержимое читает и меняет только поток ядра.
    bool post(const char* key, const char* value); // Пустой key ставит команду восстановления.
};
