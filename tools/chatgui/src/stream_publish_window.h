/* GUI управления StreamPublishEngine: окно не владеет engine, он должен жить дольше окна (в MainWindow это отдельный объект).
 * Закрытие/Esc скрывает окно и сообщает closed, публикация продолжает работать. Повторное открытие MainWindow создаёт новое окно.
 * settings — компактный JSON пользовательского выбора; здесь нет БД, сохранение выполняет владелец по settingsChanged.
 * Пока engine активен, UI синхронизируется с wanted config; start/stop/reconfigure подтверждаются асинхронно.
 * Видимое окно включает локальное превью камеры/OBS; скрытие/уничтожение освобождает захват при отсутствии публикации.
 * Отсутствие HW encoder открывает немодальный диалог согласия на CPU для поколения запроса; отказ/удаление диалога отвечает false. */
#pragma once
#include <QWidget>
#include <QJsonObject>
#include <QPointer>
#include "stream_publish_engine.h"
class QLabel;
class QPushButton;
class QCheckBox;
class QMenu;
class QMenuBar;
class QToolButton;
class QAction;
class QCloseEvent;
class QDialog;
class StreamBufferIndicator;
class StreamEncodingLatencyIndicator;
class StreamMiniCounter;
class StreamVideoWarning;
class StreamRtlaWindow;
class CameraLatencyPanel;
class CameraControlsDialog;
class StreamPublishWindow : public QWidget {
    Q_OBJECT
public:
    // engine обязателен; group используется при start, действующий actor остаётся в своей группе. settings восстанавливаются только до start.
    // muteForRadio задаёт начальный mute новой трансляции, не сохраняя этот выбор в общих настройках.
    StreamPublishWindow(StreamPublishEngine* engine, const QString& group, QWidget* parent = nullptr, const QString& settings = {},
        bool muteForRadio = false);

    ~StreamPublishWindow() override; // Снимает запрос локального превью; активная публикация продолжает работать.
signals:
    void microphoneStarting(); // Владельцы локальных индикаторов могут освободить вход до Exclusive.
    void audioSettingsRequested(); // Показать общий тракт эфира в главном окне.
    void settingsChanged(const QString& settings); // Новый компактный JSON, только при изменении выбора; runtime handles не сохраняются.
    void microphoneChanged(const QString& id); // Новый общий выбор SoundManager; владелец сохраняет audio_input_id в ui_state.
    void closed(); // Принят closeEvent; MainWindow использует сигнал для возврата фокуса в grid, без остановки публикации.
protected:
    void closeEvent(QCloseEvent* event) override;
    void showEvent(QShowEvent* event) override;
    void hideEvent(QHideEvent* event) override;
    void changeEvent(QEvent* event) override;
private:
    StreamPublishEngine* m_engine; // Заимствован; QWidget-дерево владеет только дочерними controls.
    QString m_group; // Группа для следующего запуска из этого окна.
    QList<StreamVideoSource> m_sources; // Камеры и дисплеи текущего worker; data пунктов содержит индекс.
    QList<StreamVideoMode> m_modes; // Допустимые пары resolution/FPS выбранного источника.
    QMenuBar* m_menuBar; // Верхний ряд: Qt переключает раскрытые меню одним кликом, повторный клик закрывает меню.
    QMenu *m_source, *m_resolution, *m_fps, *m_codec, *m_bitrate, *m_rotation, *m_latency; // Выбор хранится в checked QAction/data.
    QMenu *m_rsK, *m_rsParity; // Общие для эфира лимиты UDP ETCP, не параметры кадров.
    QMenu *m_microphone, *m_maxQp; // Аудиоисточник (включая «Без звука») и шесть вариантов QP: auto/18/23/28/35/40.
    QAction* m_noAudio; // Нет микрофона; у остальных пунктов data — device id, пустой означает default.
    QToolButton* m_rtlaButton; // Всегда открывает панель, состояние микшера показывает значок.
    StreamRtlaWindow* m_rtlaWindow = nullptr; // Кешируется до закрытия окна источника, не владеет приёмником.
    QToolButton* m_sound; // Checked означает передачу звука; mute меняется без перезапуска активной трансляции.
    QCheckBox* m_cursor; // Cursor portal можно менять только до start.
    QCheckBox* m_usbFpsPriority; // Только Direct USB, разрешает ограничить выдержку.
    QCheckBox* m_adaptiveQp; // Доступен при явном maxQp; engine проверяет поддержку live QP у encoder.
    QLabel* m_usbJpegLabel; // Строка выбора декодера видна только для Direct USB с поддержкой GPU.
    class QComboBox* m_usbJpegDecoder; // Данные пункта — пробовать аппаратный JPEG во время трансляции.
    QComboBox* m_micVad = nullptr;
    class QSpinBox* m_micVadDb = nullptr;
    QSpinBox *m_micVadStart = nullptr, *m_micVadHold = nullptr;
    class QDoubleSpinBox* m_micLevelsReleaseHold = nullptr; // Секунды удержания после полного открытия By levels.
    QComboBox* m_micLevelsOpen = nullptr; // Допустимое время открытия By levels, данные пункта в мс.
    QComboBox* m_micLevelsPartialClose = nullptr; // Время спада при неполном открытии By levels, данные пункта в мс.
    void updateMicVadControls(); // Доступность настроек и индикаторов, когда выбран локальный микрофон.
    QWidget* m_micVadRecognition = nullptr; // Нижняя строка шкалы и подробностей Silero.
    QWidget* m_micVadLevels = nullptr; // Кружок и «По уровням» в строке статуса.
    QWidget* m_aecBandIndicator = nullptr; // История замеров микрофона до AEC и после RES рядом с L/R.
    QAction* m_resetQuiet = nullptr; // Сброс уровня тишины через меню настроек источника.
    QLabel *m_status, *m_stats = nullptr, *m_inputChannels; // Статус, компактная телеметрия и фактические входные каналы.
    StreamEncodingLatencyIndicator* m_cameraAssembly; // От начала кадра с камеры до готовности всех закодированных полос.
    StreamMiniCounter *m_usbLoss, *m_otherLoss, *m_retransmits; // Потери USB-захвата, прочие пропуски кадров, повторы ETCP.
    QLabel* m_previewSource = nullptr; // Имя выбранного источника в шапке; nullptr до построения layout.
    QLabel* m_liveBadge = nullptr; // Короткое состояние эфира в шапке.
    StreamVideoWarning* m_videoWarning; // В строке статуса, подробности в tooltip.
    QString m_streamError;
    bool m_sourceOverloaded = false;
    QToolButton* m_obsHelp; // Дополнительная диагностика OBS без отдельной строки текста.
    QDialog* m_obsGuide = nullptr; // Немодальная справка, не влияет на состояние трансляции.
    QPushButton* m_start; // Start/Stop; отключена во время завершения actor либо при отсутствии доступных source/mode/codec.
    StreamBufferIndicator* m_buffer; // Диапазоны получателей по истории source: oldest → live; tooltip содержит peer/subflows.
    CameraLatencyPanel* m_cameraPreview = nullptr; // Владеет штатным превью и временной оптической панелью.
    QToolButton* m_cameraTest = nullptr;
    QToolButton* m_close = nullptr; // Крестик вместо системной шапки; эфир продолжает работать при закрытии окна.
    QAction* m_cameraSettings = nullptr; // Общий диалог системной камеры и Direct USB.
    QPointer<CameraControlsDialog> m_cameraControls;
    bool m_updating = false; // Защита от применения/сохранения промежуточного состояния при перестроении controls.
    bool m_stripedCodecMenu = false; // Какой режим сейчас представлен в общем меню кодека.
    QList<int> m_codecOptions; // Чтобы не перестраивать QAction во время обработчика выбора.
    bool m_sourcesRefreshPending = false; // Пока открыто меню, обновление его пунктов ждёт завершения выбора.
    bool m_shown = false; // Первый опрос запускается в конструкторе, последующие при повторном показе.
    bool m_audioMuted = false; // Mute для следующего запуска; во время трансляции синхронизируется с engine.
    bool m_preferredMuted = false; // Общая настройка mute, обновляется при явном переключении кнопки.
    QJsonObject m_settings; // Последний выбор; source id в base64, режим/codec/audio/cursor/QP отдельно.
    StreamPublishConfig selection() const; // Снимок controls: auto bitrate рассчитан, screen nativeSize и допустимость QP учтены.
    StreamAudioInput selectedAudioInput() const;
    void selectAudioInput(StreamAudioInput input);
    void refreshSources(); // Применяет последний каталог после закрытия меню, сохраняя выбранный handle, если он доступен.

    // Режимы camera/screen; выбирает близкий previous либо native screen.
    void refreshModes(const StreamPublishConfig& previous, bool maximum = false);
    void refreshFps(int previous); // Перестроить меню для текущего размера. При прореживании показать частоту камеры.
    void updateMenuButtons(); // Обновляет иконки со значениями и подсказки верхнего ряда после выбора/синхронизации.
    void updatePreviewHeader(const StreamVideoSource& source); // Синхронизировать имя источника и индикатор эфира.
    void updateObsDiagnostics();
    void updateSignalWarning();
    void updateSignalCounters(const stream_publisher_status& status);
    void showObsGuide();
    void updateCodecOptions(bool striped, int activeCodec); // Отдельный выбор для normal и полос, ненулевой activeCodec берётся из engine.
    void refreshMicrophones(); // Перечитывает устройства и общий с рацией выбор; «Без звука» относится только к трансляции.
    void synchronize(bool preview = true); // Настраивает controls; preview=false оставляет текущий запрос камеры.
    void updateCameraTestButton(); // Проверяет источник, первый кадр и жизненный цикл публикации.
    void updateCameraSettings(); // Скрывает устаревшие настройки при смене источника/режима.
    void updatePreview(); // Передаёт видимость и выбор камеры/OBS; экран не захватывается до явного start.
    void apply(); // Для выбранного режима: reconfigure только active-engine, затем сохранение выбора; не во время m_updating.
    void restoreSettings(); // До start восстанавливает доступные значения JSON; некорректные/отсутствующие диагностируются и заменяются.
    void saveSettings(); // Сериализует пользовательские настройки без runtime handles/вычисленного auto bitrate и эмитит лишь изменение JSON.
};
