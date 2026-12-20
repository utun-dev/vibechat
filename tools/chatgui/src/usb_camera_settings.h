/* Снимок ручных настроек Direct USB в отдельном INI каждой камеры.
 * Чтение при открытии ничего не записывает. После подтверждения правки вызывается saveSettings. */
#pragma once

#include "debug_config.h"
#include <QCryptographicHash>
#include <QMap>
#include <QSettings>
#include <QStandardPaths>

namespace UsbCamera {
// id содержит VID, PID, шину и путь по портам. Серийный номер заменяет только путь.
inline QString settingsFile(const QByteArray& id, const QByteArray& serial) {
    const auto key = serial.isEmpty() ? id : id.left(id.lastIndexOf(':')) + ":serial:" + serial;
    const auto name = QCryptographicHash::hash(key, QCryptographicHash::Sha256).toHex();
    return QStandardPaths::writableLocation(QStandardPaths::AppConfigLocation)
        + QStringLiteral("/cameras/") + QString::fromLatin1(name) + QStringLiteral(".ini");
}

using Settings = QMap<quint32, qint32>; // Селектор UVC с номером блока → значение в единицах камеры.

// Отсутствие профиля означает запуск с текущими настройками камеры.
inline Settings loadSettings(const QString& path) {
    QSettings file(path, QSettings::IniFormat);
    Settings values;
    for (const auto& key : file.childKeys()) {
        bool validKey, validValue;
        const auto id = key.toUInt(&validKey);
        const auto value = file.value(key).toInt(&validValue);
        if (validKey && id && validValue) values.insert(id, value);
        else DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB invalid camera setting key=%s file=%s", qUtf8Printable(key), qUtf8Printable(path));
    }
    if (file.status() != QSettings::NoError) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB camera settings read failed file=%s status=%d", qUtf8Printable(path), int(file.status()));
        return {};
    }
    return values;
}

// QSettings синхронизирует файл атомарно до ответа диалогу. false при ошибке сохранения.
inline bool saveSettings(const QString& path, const Settings& values) {
    QSettings file(path, QSettings::IniFormat);
    file.clear();
    for (auto it = values.cbegin(); it != values.cend(); ++it) file.setValue(QString::number(it.key()), it.value());
    file.sync();
    if (file.status() != QSettings::NoError) {
        DEBUG_WARN(DEBUG_CATEGORY_VIDEO, "USB camera settings write failed file=%s status=%d", qUtf8Printable(path), int(file.status()));
        return false;
    }
    DEBUG_INFO(DEBUG_CATEGORY_VIDEO, "USB camera settings saved count=%lld file=%s", (long long)values.size(), qUtf8Printable(path));
    return true;
}
}
