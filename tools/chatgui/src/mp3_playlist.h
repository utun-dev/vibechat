/* Локальный MP3-плейлист группы. Манифест читает и сохраняет GUI, копирование и проверка идут на worker.
 * Файлы принадлежат плееру и лежат отдельно от кеша вложений, который обслуживает ядро. */
#pragma once

#include <QByteArray>
#include <QHash>
#include <QStringList>
#include <QVector>
#include <atomic>
#include <memory>
#include <optional>

struct Mp3Track {
    QString id; // UUID копии без расширения.
    QString title; // Базовое имя оригинала, только для отображения.
    qint64 frames = 0; // Длина в PCM-фреймах на канал в исходном формате.
    int rate = 0; // Частота исходных PCM-фреймов в Гц.
    QByteArray sha256; // 32 байта хеша копии. Пусто у старой записи манифеста до досчёта.
};
using Mp3Tracks = QVector<Mp3Track>;

enum class Mp3PlaybackMode { Single = 0, RepeatTrack, RepeatList, ShuffleList }; // Значения хранятся на диске и передаются пульту.
constexpr bool isMp3PlaybackMode(int value) {
    return value >= int(Mp3PlaybackMode::Single) && value <= int(Mp3PlaybackMode::ShuffleList);
}

struct Mp3Resume {
    QString trackId; // ID последнего трека. Пустой — продолжать нечего.
    qint64 frame = 0; // Позиция в исходных PCM-фреймах трека.
    bool operator==(const Mp3Resume&) const = default;
};

struct Mp3PlayerState {
    Mp3Resume resume; // Закладка не означает запущенный декодер.
    Mp3PlaybackMode mode = Mp3PlaybackMode::Single; // Выбранный режим, в том числе при пустом плейлисте.
};

// Стабильный перенос выбранных ID перед исходным индексом before (size() означает конец).
Mp3Tracks moveMp3Tracks(const Mp3Tracks& tracks, const QStringList& ids, int before);

class Mp3PlaylistStore {
public:
    // base — фактический db_path профиля. Невалидная группа оставляет directory() пустым.
    Mp3PlaylistStore(const QString& base, const QString& group);

    QString directory() const { return m_directory; }

    QString path(const Mp3Track& track) const; // Путь для UUID из прочитанного списка или импорта.

    // Нет манифеста — пустой список. Ошибка чтения/формата — nullopt и причина, файл не изменяется.
    std::optional<Mp3Tracks> load(QString& error) const;
    bool save(const Mp3Tracks& tracks, QString& error) const; // Атомарно заменить список; при отказе сохраняет прежний.
    Mp3PlayerState loadState(QString& error) const; // Состояние группы. Нет файла — значения по умолчанию без ошибки.
    bool saveState(const Mp3PlayerState& state, QString& error) const; // Атомарно сохранить режим и закладку.
    bool removeCopy(const Mp3Track& track, QString& error) const; // После сохранения списка; отсутствие копии допустимо.

    struct ImportBatch {
        explicit ImportBatch(const QString& directory) : directory(directory) {}

        ~ImportBatch(); // Убирает неподтверждённые копии, включая отмену/закрытие GUI до обработки результата.
        const QString directory; // Каталог исходного запроса.
        Mp3Tracks tracks; // Готовые проверенные копии в порядке выбора.
        QHash<QString, QByteArray> upgradedHashes; // Хеши старых копий по UUID для актуального манифеста.
        QStringList errors; // Причины непринятых файлов для UI.
        int duplicates = 0; // Уже известное содержимое, не опубликованное в кеше.
        QString loadError; // Если исходный манифест не прочитан, импорт не начинался.
        bool saved = false; // GUI устанавливает только после успешной записи списка.
    };

    // Worker: развернуть каталоги, досчитать отсутствующие хеши, скопировать и проверить уникальные MP3.
    // cancel принадлежит вызывающему до возврата. Манифест сохраняет вызывающий после слияния результата.
    std::shared_ptr<ImportBatch> import(const QStringList& paths, const std::atomic_bool& cancel) const;

private:
    QString m_directory; // Абсолютный каталог одной допустимой группы.
};
