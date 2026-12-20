#include "workflow.h"

#include <charconv>
#include <istream>
#include <ostream>
#include <string_view>

namespace CameraAccess {
namespace {
std::string_view trim(std::string_view value) {
    const auto first = value.find_first_not_of(" \t\r");
    if (first == std::string_view::npos) return {};
    return value.substr(first, value.find_last_not_of(" \t\r") - first + 1);
}

bool confirm(std::istream& input, std::ostream& output) {
    std::string line;
    for (;;) {
        output << "Создать или обновить правило udev для автодоступа? [д/Н] " << std::flush;
        if (!std::getline(input, line)) return false;
        const auto answer = trim(line);
        if (answer == "д" || answer == "Д" || answer == "да" || answer == "Да" || answer == "y" || answer == "Y" || answer == "yes") return true;
        if (answer.empty() || answer == "н" || answer == "Н" || answer == "нет" || answer == "Нет" || answer == "n" || answer == "N" ||
            answer == "no") return false;
        output << "Введите «да» или «нет».\n";
    }
}
}

int chooseAndGrant(std::istream& input, std::ostream& output, const Actions& actions) {
    for (;;) {
        const auto choices = actions.scan();
        if (choices.empty()) {
            output << "Подключённых камер с поддержкой USB (direct) не найдено.\n";
            return 1;
        }
        output << "Камеры USB (direct):\n";
        for (size_t i = 0; i < choices.size(); ++i) output << "  " << i + 1 << ". " << choices[i] << '\n';
        size_t selected = 0;
        for (;;) {
            output << "Номер камеры (0 — выход): " << std::flush;
            std::string line;
            if (!std::getline(input, line)) return 0;
            const auto answer = trim(line);
            if (!answer.empty()) {
                const auto end = answer.data() + answer.size();
                const auto parsed = std::from_chars(answer.data(), end, selected);
                if (parsed.ec == std::errc{} && parsed.ptr == end && selected <= choices.size()) break;
            }
            output << "Нет такой камеры. Введите номер из списка.\n";
        }
        if (!selected) return 0;
        if (!actions.grant(selected - 1)) {
            output << "Выбранный узел камеры исчез или изменился. Обновляю список.\n";
            continue;
        }
        if (confirm(input, output)) actions.persist(selected - 1);
        else output << "Правила udev не изменены. Текущий доступ остаётся до переподключения камеры.\n";
        return 0;
    }
}
}
