/* Интерактивный выбор камеры, выдача текущего доступа, затем отдельное решение о правиле udev. */
#pragma once

#include <functional>
#include <iosfwd>
#include <string>
#include <vector>

namespace CameraAccess {
struct Actions {
    std::function<std::vector<std::string>()> scan; // Строки для меню в том порядке, в котором вызывать операции ниже.
    std::function<bool(size_t)> grant; // true: ACL применён и проверен, false: устройство сменилось, повторить выбор.
    std::function<void(size_t)> persist; // Сохранить правило после подтверждения. Ошибки операций — исключения.
};

// Синхронно выполняет диалог. 0 — успех или отмена, 1 — не найдено совместимых камер.
int chooseAndGrant(std::istream& input, std::ostream& output, const Actions& actions);
}
