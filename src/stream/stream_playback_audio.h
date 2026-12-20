/* Stereo Opus/SoundTouch и ограниченный SPSC-запас готового PCM.
 * feed/prepare/set_tempo/finish — один producer; pull/silence — один consumer.
 * position/pending_gain сериализуют с consumer короткой внешней блокировкой; pending_gain вызывает producer.
 * Producer не держит эту блокировку при feed/prepare/finish: callback не ждёт Opus/SoundTouch.
 * feed прогревает Opus перед start_pts, затем подаёт PCM с темпом 1.0..1.6 без изменения высоты звука.
 * pull записывает соответствие кадров устройства исходному PTS; silence продлевает hardware time, но не media time.
 * position/pending_gain используют реально проигранный frame counter, поэтому уже поставленный PCM сохраняет свой темп.
 * При старте/нехватке consumer ждёт buffer_ms готового PCM, сохраняя PTS и decoder; backend вставляет silence.
 * Последний Opus-пакет/EOF не теряется: finish выталкивает остаток SoundTouch и снимает ожидание порога. */
#ifndef STREAM_PLAYBACK_AUDIO_H
#define STREAM_PLAYBACK_AUDIO_H

#include <stddef.h>
#include <stdint.h>
#include "stream_latency.h"

#ifdef __cplusplus
extern "C" {
#endif

struct stream_playback_audio;
/* Вместимость прямого PCM в кадрах 48 кГц, округляется вверх до целого пакета при создании. */
#define STREAM_PLAYBACK_DIRECT_FRAMES (1200u * 48u)
/* buffer_ms (1..1000) — порог пополнения, старта и возобновления готового PCM.
 * Считается только готовый PCM: аппаратная очередь и закодированные пакеты в него не входят.
 * start_pts_us >= 0; возвращает объект либо NULL при ошибке. Создание/уничтожение — без параллельных обращений. */
struct stream_playback_audio *stream_playback_audio_create(int64_t start_pts_us, unsigned buffer_ms);

/* Короткие кадры декодируются прямо в PCM без SoundTouch. decode получает NULL/0 для PLC и отдаёт samples
 * стереосэмплов на канал; state переходит плееру при успехе. Аргументы и ошибки как у create. */
struct stream_playback_audio *stream_playback_audio_create_direct(int64_t start_pts_us, unsigned buffer_ms, unsigned samples,
    void *state, int (*decode)(void *, const uint8_t *, size_t, int16_t *), void (*destroy)(void *));

/* До первого render сдвинуть начало прямого PCM вперёд до pts_us, оставив прогретый декодер
 * и свежую часть очереди. При переходе за конец PCM можно пропустить старые пакеты до прогрева.
 * Только producer при остановленном consumer, без push и изменения темпа.
 * 0 — успех, -1 — неверная позиция или состояние. */
int stream_playback_audio_advance_start(struct stream_playback_audio *audio, int64_t pts_us);

/* Producer под внешней блокировкой consumer: изменить порог 1..1000 мс без сброса PCM/PTS.
 * Повышение включает накопление, понижение освобождает готовый запас; ошибка -1, успех 0. */
int stream_playback_audio_set_buffer_ms(struct stream_playback_audio *audio, unsigned buffer_ms);

/* Обновить цель PCM и порог будущего старта/восстановления, не прерывая текущий звук. 0 — успех. */
int stream_playback_audio_set_target_frames(struct stream_playback_audio *audio, unsigned frames);
struct stream_audio_meter;
/* До запуска consumer передать плееру свою ссылку на счётчик reader. NULL допустим. Destroy освобождает ссылку. */
void stream_playback_audio_set_meter(struct stream_playback_audio *audio, struct stream_audio_meter *meter);

/* После остановки producer/consumer освободить DSP, Opus и PCM; NULL допустим. */
void stream_playback_audio_destroy(struct stream_playback_audio *audio);

/* Producer: один кадр кодека, 1..1275 байтов, PTS >= 0; выход всегда stereo 48 кГц.
 * PTS нормализуется к длительности кадра с допуском половины кадра; пропуски до 100 мс заполняются PLC.
 * Возврат 0 — принят, 1 — старый пакет пропущен, -2 — длительный разрыв, нужен новый playback,
 * -1 — аргументы/декодирование/DSP. После finish ввод запрещён; перед новым вводом проверяют needs_input. */
int stream_playback_audio_feed(struct stream_playback_audio *audio, int64_t pts_us, const uint8_t *packet, size_t length);

/* Обычный producer с необязательной меткой исходного PCM. При bounded_gap PLC выдаётся по одному
 * пакету с RETRY_PACKET, чтобы длинный разрыв не переполнял малый PCM-буфер. vad_active относится только к принятому кадру. */
int stream_playback_audio_feed_timed(struct stream_playback_audio *audio, int64_t pts_us, const uint8_t *packet,
                                     size_t length, const struct stream_latency_sample *timing, int bounded_gap, int vad_active);
/* Прямой producer с бюджетом одного кадра. RETRY_PACKET означает, что добавлен один кадр PLC,
 * а тот же пакет надо подать после следующей проверки запаса. Остальные результаты как у feed. */
enum { STREAM_PLAYBACK_AUDIO_RETRY_PACKET = 2 };
int stream_playback_audio_feed_push(struct stream_playback_audio *audio, int64_t pts_us, const uint8_t *packet, size_t length);

/* Как feed_push. Метка необязательна, копируется только для принятого закодированного кадра. */
int stream_playback_audio_feed_push_timed(struct stream_playback_audio *audio, int64_t pts_us, const uint8_t *packet,
                                         size_t length, const struct stream_latency_sample *timing, int vad_active);
/* Producer: конец последнего принятого кадра (включая PLC) на нормализованной шкале.
 * Возвращает -1 до первого кадра или при сдвиге старта за конец подготовленного звука. */
int64_t stream_playback_audio_next_pts(const struct stream_playback_audio *audio);

/* Producer: обновить VAD по реально сыгранному PTS, -1 при неактивном выходе. now_us — stream_latency_now(). */
void stream_playback_audio_observe_vad(struct stream_playback_audio *audio, int64_t played_pts_us, uint64_t now_us);

/* Речь одного источника в монотонной шкале stream_latency_now(). */
struct stream_speech_activity {
    uint64_t last_us;       /* Конец последнего речевого участка, 0 до первой речи. */
    uint64_t duration_us;   /* Сумма сыгранной речи за последние пять секунд. */
    int active;             /* На текущей позиции звучит речь, обновление выхода свежее. */
};
/* Потокобезопасный снимок одного живого декодера. NULL даёт пустой снимок. */
struct stream_speech_activity stream_playback_audio_speech(struct stream_playback_audio *audio, uint64_t now_us);

/* Локальный источник: публиковать прямой VAD на каждом аудиокадре эфира, сбросить на mute/stop. now_us — stream_latency_now(). */
void stream_playback_audio_source_vad(int active, uint64_t now_us);

/* Для локального MP3: 1 пока активен VAD локального источника/зрителя или не истёк hold_ms после последней активности. */
int stream_playback_audio_vad_duck(uint64_t now_us, unsigned hold_ms);

/* Producer: перенести готовый выход DSP в SPSC; вызывать после освобождения PCM, в том числе после finish.
 * 0 — успех (также при полном SPSC), -1 — ошибка состояния/DSP. */
int stream_playback_audio_prepare(struct stream_playback_audio *audio);
/* Политика принадлежит владельцу плейаута. Вызывается и в realtime: только вычисления, без I/O и блокировок. */
struct stream_playback_catchup_command {
    int stretch_milli, fallback_milli; // 1000 выключает соответствующий режим, максимум 1600/1020.
    unsigned ramp_frames;             // Плавный разгон fallback в выходных кадрах, 0 — сразу заданный темп.
};
typedef struct stream_playback_catchup_command (*stream_playback_catchup_policy)(int64_t excess_us);

struct stream_playback_audio_push_state {
    int64_t live_pts_us, played_pts_us; /* Граница входа аудио и позиция устройства. -1, если неизвестна. */
    unsigned device_frames; /* Кадры в очереди подачи устройства. */
    unsigned unplayed_frames; /* Все переданные, но ещё не проигранные кадры для учёта уже заказанного догона. */
    unsigned input_limit_frames; /* Требуемый готовый PCM вместе с device_frames. */
    unsigned target_us; /* Фиксированный запас трека, защищённый от догона. */
    int catchup; /* 0 при старте, подкачке, выпадении, неизвестных часах или EOF. */
    int64_t floor_age_us; /* Возраст последнего замера на цели или ниже, -1 без такого замера. */
    unsigned prime_ready_frames; /* Минимум готового PCM для ожидания окна DSP. */
    int have_pending_gain;       /* Снимок точного сокращения в SPSC и устройстве. */
    int64_t pending_gain_us;
    int realtime; /* Сырой PCM публикуется для realtime-выбора, SoundTouch работает асинхронно. */
    stream_playback_catchup_policy policy; /* Устанавливается первым prepare_push. NULL — без ускорения. */
};
/* Producer: обновить независимый снимок аудиочасов и подготовить PCM. Вызвать до первого feed_push.
 * 0 — успех, -1 — ошибка. Снимок копируется и используется до следующего вызова. */
int stream_playback_audio_prepare_push(struct stream_playback_audio *audio, const struct stream_playback_audio_push_state *state);

/* Producer: нужен следующий пакет с учётом готового PCM и входного окна SoundTouch. */
int stream_playback_audio_push_needs_input(const struct stream_playback_audio *audio);

/* Consumer: перед выдачей передать позицию устройства и допустимое сокращение по истории PCM у курсора записи (кадры).
 * hold_us — добавка только к порогу догона. Она не продлевает срок уже опоздавшего PCM.
 * Уже заказанный, но ещё не записанный выигрыш входит в этот предел. Возвращает число удалённых просроченных кадров. */
unsigned stream_playback_audio_live_control(struct stream_playback_audio *audio, int64_t edge_pts, uint64_t played,
                                            int64_t target_us, int enabled, unsigned history_frames, int64_t hold_us);

/* Consumer: учесть пропущенный вывод, просроченный PCM снимается лишь сверх защищённой цели. */
void stream_playback_audio_live_discontinuity(struct stream_playback_audio *audio, unsigned missed);

/* Поток микшера: удалить до frames уже просроченных исходных кадров после аппаратного разрыва.
 * Возвращает число удалённых кадров. Остаток ждёт будущего PCM у вызывающего. */
unsigned stream_playback_audio_skip_expired(struct stream_playback_audio *audio, uint64_t frames);

/* Потокобезопасный снимок готового PCM, в stereo frames (48000 frames/s). */
unsigned stream_playback_audio_buffered(const struct stream_playback_audio *audio);

/* Потокобезопасно: consumer накапливает PCM перед стартом/возобновлением; после finish всегда 0.
 * При этом уже поставленный устройству звук продолжает идти по прежней шкале PTS. */
int stream_playback_audio_buffering(const struct stream_playback_audio *audio);

/* Producer: внутренний lookahead DSP при текущем темпе; добавляется к guard устройства, без PCM target. */
int64_t stream_playback_audio_latency_us(struct stream_playback_audio *audio);

/* Producer: установить темп 1000..1600, сохранив PTS уже подготовленного PCM; неверный аргумент только логируется. */
void stream_playback_audio_set_tempo(struct stream_playback_audio *audio, int tempo_milli);

/* Применённый темп обычного producer, потокобезопасный снимок для статистики. */
int stream_playback_audio_tempo(const struct stream_playback_audio *audio);

/* Диагностика Low Latency на потоке вывода после выдачи кванта. Счётчики накопительные, в кадрах 48 кГц. */
struct stream_playback_live_stats {
    int requested_milli;     /* Целевой темп для SoundTouch, 1000 — обычное воспроизведение. */
    unsigned window_frames;  /* Минимум PCM для новой задачи с учётом отступа от позиции чтения. */
    uint64_t stretch_frames; /* Выдано SoundTouch. */
    uint64_t slow_frames;    /* Выдано ресемплером в квантах с фактическим выигрышем. */
    uint64_t gain_frames;    /* Выигрыш обоих способов ускорения, без сбросов. */
    uint64_t late;           /* Опоздавшие результаты фоновой обработки. */
};
/* Возвращает нули для неактивного тракта. Не блокирует вывод. */
struct stream_playback_live_stats stream_playback_audio_live_stats(const struct stream_playback_audio *audio);

/* 1 — ввод ещё открыт и готового PCM меньше buffer_ms; 0 — порог достигнут, finish/failed либо audio=NULL.
 * Producer ограничивает этим ввод, иначе скрытый выход DSP может накапливаться сверх SPSC. */
int stream_playback_audio_needs_input(const struct stream_playback_audio *audio);

/* frames <=8192; limit_pts_us ограничивает исходный PTS, INT64_MAX разрешает весь подготовленный звук.
 * Возвращает число stereo frames, -1 при ошибке; при накоплении порога — 0. После finish порог не применяется.
 * Оставшиеся места backend заполняет тишиной и вызывает silence; ограничение PTS не запускает новое накопление. */
int stream_playback_audio_pull(struct stream_playback_audio *audio, int16_t *pcm, unsigned frames, int64_t limit_pts_us);
struct stream_playback_audio_render {
    unsigned media, lead, tail; /* Порядок: lead, media, tail, затем нули до конца блока. */
    int underrun; /* Новое опустошение медиа, но не стартовое накопление. */
    struct stream_latency_sample timing; /* Метка одного исходного сэмпла, проверяется stream_latency_sample_present(). */
    unsigned timing_offset; /* Смещение метки от начала всего render-блока, включая lead. */
};
/* Mixed consumer: выдать и учесть весь блок. allow_gap=0 отменяет маскировку (например, на EOF).
 * pcm вмещает frames * 2 сэмплов; вернуть 0 при успехе, -1 при ошибке. */
int stream_playback_audio_render_block(struct stream_playback_audio *audio, int16_t *pcm, unsigned frames, int allow_gap,
                                      struct stream_playback_audio_render *result);

/* Микшер заполняет пропуски самостоятельно. Записывает только result.media настоящих кадров в pcm,
 * учитывает все frames в карте выдачи. underrun — реальная нехватка в этом блоке при expect_media.
 * Порог старта и политика обычного накопления сохранены. 0 — успех, -1 — ошибка. */
int stream_playback_audio_render_mixer(struct stream_playback_audio *audio, int16_t *pcm, unsigned frames, int expect_media,
                                       struct stream_playback_audio_render *result);

/* Push: учесть принятые кадры локальной подмены без продвижения PTS. first — первый блок провала. */
int stream_playback_audio_commit_local(struct stream_playback_audio *audio, unsigned frames, int first);

/* Граница последнего медиа на шкале устройства, включая случай EOF после локального заполнения. */
uint64_t stream_playback_audio_last_media_frame(const struct stream_playback_audio *audio);

/* Кадры локального заполнения в диапазоне [first, written), для расчёта реального запаса. */
unsigned stream_playback_audio_local_after(const struct stream_playback_audio *audio, uint64_t first);

/* Push-выход: скопировать до frames стереокадров из SPSC без потребления. */
unsigned stream_playback_audio_peek(const struct stream_playback_audio *audio, int16_t *pcm, unsigned frames);

/* Push consumer: монотонное время публикации ближайшего PCM, 0 для пустого кольца. */
int64_t stream_playback_audio_ready_since(const struct stream_playback_audio *audio);
/* Push consumer: снимок хвоста готового PCM. Все времена в мкс, frames — стереокадры при 48 кГц. */
struct stream_playback_audio_tail {
    int64_t ready_us, end_pts_us, packet_us;
    unsigned frames;
};
/* 1 — снимок получен, 0 — кольцо пусто или нет прямого декодера. */
int stream_playback_audio_get_tail(const struct stream_playback_audio *audio, struct stream_playback_audio_tail *tail);

/* Учесть фактическое выпадение push-выхода без изменения счётчика переданных устройству кадров. */
void stream_playback_audio_report_hole(struct stream_playback_audio *audio, unsigned frames);

/* Push-выход: отметить accepted кадров переданными устройству. 0 — успех, -1 — ошибка. */
int stream_playback_audio_commit(struct stream_playback_audio *audio, unsigned accepted);
struct stream_playback_audio_marker {
    struct stream_latency_sample timing;
    uint64_t frame; /* Индекс сэмпла в шкале written. */
};
/* Как commit, дополнительно возвращает метку принятого PCM, если она попала в эту запись. */
int stream_playback_audio_commit_timed(struct stream_playback_audio *audio, unsigned accepted, struct stream_playback_audio_marker *marker);

/* Opus без SoundTouch для push-выхода; buffer_ms ограничивает demand, а не выдачу PCM. */
struct stream_playback_audio *stream_playback_audio_create_opus_direct(int64_t start_pts_us, unsigned buffer_ms);

/* Consumer: учесть frames тишины, реально поставленные после PCM; PTS остаётся последним, written растёт. */
void stream_playback_audio_silence(struct stream_playback_audio *audio, unsigned frames);

/* Consumer либо под его внешней блокировкой: PTS по аппаратному счётчику played_frames с той же нулевой точкой,
 * что written. Значение выше written ограничивается; до PCM возвращает start_pts, для NULL -1. */
int64_t stream_playback_audio_position(struct stream_playback_audio *audio, uint64_t played_frames);

/* Producer под блокировкой consumer: ещё не проигранное сокращение длительности в DSP/SPSC/устройстве, мкс.
 * Учитывает прежние темпы поставленного PCM; NULL/полностью проигранный EOF дают 0. */
int64_t stream_playback_audio_pending_gain(struct stream_playback_audio *audio, uint64_t played_frames);

/* Consumer либо под его блокировкой: 1 — аппаратная позиция попала в тишину/за written, 0 — PCM/finish/NULL. */
int stream_playback_audio_starved(const struct stream_playback_audio *audio, uint64_t played_frames);

/* Consumer либо под его блокировкой: всего поставлено устройству stereo frames, включая silence; NULL даёт 0. */
uint64_t stream_playback_audio_written(const struct stream_playback_audio *audio);

/* Consumer: PTS конца переданного PCM, до первой записи — точка старта. Не изменяет карту PTS. */
int64_t stream_playback_audio_written_pts(const struct stream_playback_audio *audio);

/* Producer: однократно flush DSP и запретить feed; остаток далее переносится prepare. NULL/повтор допустимы. */
void stream_playback_audio_finish(struct stream_playback_audio *audio);

/* Потокобезопасно: DSP полностью подготовлен и SPSC разобран consumer; аппаратная очередь ещё может играть.
 * Возвращает 1 также для NULL, 0 — пока есть остаток или ввод не завершён. */
int stream_playback_audio_empty(const struct stream_playback_audio *audio);

#ifdef __cplusplus
}
#endif
#endif
