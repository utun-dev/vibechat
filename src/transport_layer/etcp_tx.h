/* etcp_tx — учёт физических попыток DATA и ACK одного канала.
 * Логический seq/очереди доставки принадлежат ETCP_CONN, попытка — ETCP_LINK.
 * prepare резервирует окно; complete фиксирует принятую транспортом отправку либо откатывает резерв.
 * ACK возвращается своим путём, обновляет только его модель и отдельно подтверждает логический seq.
 * Все вызовы выполняются в uasync-потоке; DATA/ACK этого формата требуют согласованной сессии. */
#ifndef ETCP_TX_H
#define ETCP_TX_H

#include <stdint.h>
#include "../lib/ll_queue.h"

struct ETCP_CONN;
struct ETCP_LINK;
struct ETCP_DGRAM;
struct INFLIGHT_PACKET;
struct ETCP_ACK_TIMING;
struct ETCP_LOSS_SAMPLE;
struct strbuf;

#define ETCP_BBR_METRICS_TEXT_SIZE 2048

/* В uasync STREAM передаёт объём всех готовых выдач соседу до входа в ETCP при изменении очереди.
 * Ноль при опустошении. Вне Low Latency состояние сбрасывается, обычное управление транспортом сохраняется. */
void etcp_tx_set_stream_queue(struct ETCP_CONN* conn, uint64_t bytes);

/* Снимки BBR, только чтение в uasync. out вмещает ETCP_BBR_METRICS_TEXT_SIZE байт.
 * now_tb — монотонные такты 100 мкс, separator разделяет группы полей. Возврат — длина текста без NUL
 * или -1 с логом. Вторая функция возвращает 0 и пустую строку, если событий ещё нет. */
int etcp_bbr_format_metrics(const struct ETCP_LINK* link, uint64_t now_tb, const char* separator, char* out);
int etcp_bbr_format_last_event(const struct ETCP_LINK* link, char* out);

/* Добавить к тексту монитора измерения входящего UDP и решения исходящего BBR в потоке ядра.
 * now_us — локальное монотонное время снимка. Возвращает 0 (в том числе для TCP), при ошибке -1. */
int etcp_udp_append_monitor(struct strbuf* text, const struct ETCP_LINK* link, uint64_t now_us);

/* Сводка TX и BBR активного пути для etcp=debug. now_us — локальное время, elapsed_us — длительность
 * интервала, acked — подтверждённые за него байты попыток. Полный срез доступен в trace и мониторе. */
void etcp_bbr_log_metrics(const struct ETCP_LINK* link, uint64_t now_us, uint64_t elapsed_us, uint64_t acked);

#define ETCP_BOOTSTRAP_TRAIN_GAP_US 10000u // Отличаем короткую серию от следующего рейса окна.

/* Изменение задержки между двумя попытками одного пути/эпохи, без синхронизации часов. */
struct ETCP_ACK_TREND {
    uint32_t interval_us;          // Максимальный из четырёх интервалов; 0 — нет пригодной пары.
    uint32_t clock_error_us;       // Граница ошибки каждой дельты от заданного дрейфа и округления часов.
    int64_t forward_delta_us;      // Изменение DATA-задержки; не абсолютная задержка/длина очереди.
    int64_t backward_delta_us;     // Изменение ACK-задержки, отдельно от ожидания сборки ACK.
};

/* Сравнить previous/current одного пути и эпохи: разность интервалов убирает постоянное смещение.
 * max_interval_us ограничивает возраст базы; drift_ppm — граница относительного дрейфа часов узлов.
 * 1 — trend заполнен; 0 — очищен (первый sample, reorder, повтор или слишком старая база).
 * Меньшее clock_error_us изменение неотличимо от дрейфа. Не суммировать дельты без накопления ошибки;
 * скачок часов/смена пути требуют сброса базы вызывающим. BBR/RTO эта функция не изменяет. */
int etcp_ack_timing_trend(const struct ETCP_ACK_TIMING* previous, const struct ETCP_ACK_TIMING* current,
    uint32_t max_interval_us, uint32_t drift_ppm, struct ETCP_ACK_TREND* trend);

#define ETCP_TX_STALL_THRESHOLD 3 // три RTO ещё не подтверждённых логически DATA без ACK-прогресса

/* Внутренний ключ пары seq/номер без padding. Номер 1..65535; wire содержит seq:u32 и номер:u16 отдельно. */
static inline uint64_t etcp_tx_attempt_id(uint32_t seq, uint16_t number) {
    return ((uint64_t)seq << 16) | number;
}

/* Запись из attempt_pool соединения; индекс очереди линка — составной attempt_id, payload здесь не хранится. */
struct ETCP_TX_ATTEMPT {
    struct ll_entry ll;             // len — DATA-байты, dgram=NULL; одна очередь, владелец — линк
    uint64_t attempt_id;            // (seq<<16)|номер; пара не повторяется в одной эпохе, младшие 16 бит ненулевые
    uint64_t link_serial;           // Физический номер на линке; расходуется при принятии транспортом.
    uint32_t seq;                   // логический фрагмент; может быть уже освобождён после доставки
    uint64_t sent_at_us;            // 0 до принятия. Для адаптивного UDP метка начала send, иначе момент подтверждения отправки.
    uint32_t paced_bytes;           // Стоимость попытки для оценки скорости, на UDP в байтах линии.
    uint64_t delivered_at_send;     // доставленные DATA-байты этого канала на момент отправки
    uint64_t delivered_time_us;     // начало ACK-интервала оценки скорости
    uint64_t first_tx_us;           // начало интервала отправки
    uint64_t peer_rx_bytes_at_send; // Счётчик принятых пиром байтов линии, известный при отправке этой попытки.
    uint64_t peer_rx_time_at_send;  // время этой точки на часах получателя; 0 — новая/неизвестная база
    uint32_t inflight_at_send;      // занятые байты пути, включая эту попытку
    uint8_t is_app_limited;         // источник не имел ожидающих данных либо идёт PROBE_RTT
    uint8_t is_retry;               // До этой принятой отправки seq уже отправлялся; не зависит от отказавших prepare/send.
};

/* Инициализировать очереди attempts/ACK линка. 0 — успех, -1 — OOM (с логом); при ошибке очереди очищены. */
int etcp_tx_link_init(struct ETCP_LINK* link);

/* Задать окно и pacing нового или сброшенного линка с инициализированным BBR.
 * Для родного UDP запускается адаптивный регулятор. На остальных транспортах сохраняется bbr_main. */
void etcp_tx_link_start_bbr(struct ETCP_LINK* link);

// Применить решение BBR к линку, опубликовать новое событие и обновить срок отката UDP.
// cwnd в байтах, pacing в Б/с, previous_seq — номер события до вызова регулятора.
void etcp_tx_apply_bbr_step(struct ETCP_LINK* link, uint32_t cwnd, uint32_t pacing, uint64_t previous_seq);

/* Снять попытки/таймер/ACK/флаг застревания линка перед reset или free. retry=1 возвращает недоставленные DATA на отправку.
 * reset заново запускает BBR, не меняя физический UP; destroy освобождает очереди без запуска BBR. */
void etcp_tx_link_reset(struct ETCP_LINK* link, int retry);
void etcp_tx_link_destroy(struct ETCP_LINK* link);

/* Перенести неподтверждённое DATA с выводимого из работы линка без сигнала потерь BBR. */
void etcp_tx_link_requeue(struct ETCP_LINK* link);

/* Сменить согласованный удалённый ID; при смене сбросить приёмную историю линка. */
void etcp_rx_set_remote_link_id(struct ETCP_LINK* link, uint8_t id);

/* Учесть проверенный физический номер DATA до логической сборки, поставить GAP и собрать статистику потерь.
 * При редких обгонах на ровном пути один пропуск может подождать измеренное время обгона плюс 1 мс,
 * если запрос ещё успеет до RTO. Приход оригинала или восстановление через RS отменяет запрос.
 * now_us — локальное монотонное время приёма DATA ядром, не метка пира. */
void etcp_rx_note_data_at(struct ETCP_LINK* link, uint64_t serial, uint64_t now_us);

/* Истина для линка на UDP-сокете ETCP. STCP и внешние транспорты исключены. */
int etcp_forward_udp(const struct ETCP_LINK* link);

/* Принять FORWARD_REF (поколение и опорный RTT) в момент now_us. Старые поколения пропускаются. */
void etcp_forward_ref(struct ETCP_LINK* link, uint32_t reference, uint64_t now_us);

/* Обновить минимум задержки по возрастающим физическим номерам DATA.
 * stamp — циклическая метка TX в тактах 100 мкс, received_us — ранняя локальная метка RX. */
void etcp_forward_data(struct ETCP_LINK* link, uint64_t serial, uint16_t stamp, uint64_t received_us);

/* Получить маску BBR_FWD_* для ACK без сброса. После двух периодов остаются только QUEUE и LOSS.
 * Без опоры или через 3 с после её обновления возвращает 0. now_us — локальное время. */
unsigned etcp_forward_marks(const struct ETCP_LINK* link, uint64_t now_us);

/* Обновить историю и профиль джиттера UDP до etcp_forward_data и etcp_rx_note_data_at.
 * Учитываются и переставленные DATA. serial — проверенный физический номер, stamp — время отправки
 * в тактах 100 мкс, received_us — ранняя метка сокета (0 — пропустить). */
void etcp_rx_data_history(struct ETCP_LINK* link, uint64_t serial, uint16_t stamp, uint64_t received_us);

/* Вернуть 1, если профиль входящих DATA текущего пути свежий и подтверждает низкий джиттер.
 * now_us — локальное время в мкс. При недостатке приходов, смене поколения или паузе вернуть 0. */
int etcp_rx_low_jitter(const struct ETCP_LINK* link, uint64_t now_us);

/* Как etcp_rx_note_data_at, с текущим временем. */
void etcp_rx_note_data(struct ETCP_LINK* link, uint64_t serial);

/* Учесть успешное восстановление DATA на приёмнике в монотонной шкале now_us. */
void etcp_rx_note_rs_repair(struct ETCP_LINK* link, uint64_t serial, uint64_t now_us);

/* Закрыть созревшие интервалы классификации для снимка GUI, в том числе если DATA больше не приходят. */
void etcp_rx_loss_stats_flush(struct ETCP_LINK* link, uint64_t now_us);

/* Временная выборка для исходящего ACK, index от головы. NULL, если такой готовой выборки нет. */
const struct ETCP_LOSS_SAMPLE* etcp_rx_loss_peek(const struct ETCP_LINK* link, unsigned index);

/* Принять выборку для статистики отправителя, проверив её диапазон и поколение. 1 — записана, 0 — проигнорирована. */
int etcp_tx_loss_record(struct ETCP_LINK* link, uint64_t end_serial, unsigned lost, unsigned max_run, const uint8_t* mask);

/* Убрать GAP уже восстановленного номера без изменения учёта физических приходов. */
void etcp_rx_cancel_gap(struct ETCP_LINK* link, uint64_t serial);

/* Снять снимок ожидающих запросов в bitmap (буфер ETCP_GAP_BITMAP_SIZE), вернуть длину bitmap и первый ID.
 * Вызывать при pending > 0; состояние расходует etcp_tx_complete после успешного send. */
unsigned etcp_rx_gap_snapshot(const struct ETCP_LINK* link, uint8_t* bitmap, uint64_t* first);

/* Собрать актуальные биты двух последних GAP в bitmap размером до max_bytes, начиная со свежего запроса.
 * bitmap вмещает ETCP_GAP_BITMAP_SIZE, first задаёт нулевой бит, slots — маска включённых записей.
 * Возврат — длина bitmap, 0 при отсутствии повторов. Учёт передач выполняет etcp_tx_complete. */
unsigned etcp_rx_gap_repeat_snapshot(const struct ETCP_LINK* link, int max_bytes, uint8_t* bitmap, uint64_t* first, uint8_t* slots);

/* Применить GAP после проверки длины секции и обработки положительного ACK текущей датаграммы. */
void etcp_tx_gap(struct ETCP_LINK* link, uint64_t first, const uint8_t* bitmap, unsigned bytes);

/* Базовый RTO = max(ceil(RTT + max(0.2*RTT, 2*hold) + 1.5*jitter + 3000), 10000), в мкс, насыщение UINT32_MAX.
 * hold — измеренное удержание ACK прошлого раунда adaptive UDP, до 1/8 RTT и 20 мс. Без группировки действует запас 20%.
 * Две группы дают шанс получить повторный список при потере первой. Явный GAP по-прежнему разрешает повтор сразу.
 * RTT=max(DATA EWMA, последний RTT timestamp/keepalive) своего линка; jitter — только DATA, без RTT — 1с.
 * Timestamp-RTT задаёт нижнюю границу, чтобы рост задержки не удалял все попытки до их ACK и не замораживал DATA-измерения.
 * Для нативного UDP учитываем пик полного времени до ACK первичной отправки плюс 2 мс.
 * Предел этой поправки равен двум DATA RTT в диапазоне 20..100 мс. При первом замере DATA RTT > 10 мс
 * резервируем весь предел. Запас убывает на 1 мс за 100 мс и не меняет измеренный RTT.
 * Этот срок используем для оценки своевременности ACK, бюджета RS и запроса окна приёмника. */
uint32_t etcp_tx_base_rto_us(const struct ETCP_LINK* link);

/* Срок повторной передачи DATA в мкс до учёта минимума единственного пути.
 * После трёх RTO без подтверждений adaptive UDP увеличивает срок вчетверо один раз для всех уже отправленных DATA.
 * Дополнительный минимум ограничен 3 с. Первый ответ на проверку или ACK действующей попытки снимает его,
 * даже если доставка свежей DATA ещё не доказана. Обычный RTO и проверка связи рассчитываются независимо. */
uint32_t etcp_tx_rto_us(const struct ETCP_LINK* link);

/* Пересчитать ближайший срок RTO или допуска повтора. Единственный UP-путь с single_path_rto_min_us ждёт не меньше
 * этого значения, повторная принятая отправка — вдвое дольше. Без обоих сроков снимает таймер, при закрытии действий нет.
 * В Low Latency при молчании пути без признаков обгона три близких срока исходных DATA проверяем вместе.
 * Первый ждёт не более 1/8 RTO и не более 20 мс. ACK и запрос пропуска GAP продолжают действовать сразу.
 * Одиночная DATA, повторы и отдельный минимум RTO единственного пути сохраняют обычные сроки.
 * Более раннюю проверку можно сохранить, сокращённый срок назначается сразу. При OOM закрывает conn с ERROR.
 * Timestamp handler вызывает после обновления метрик; отправка/ACK/RTO вызывают после изменения attempts. */
void etcp_tx_update_rto(struct ETCP_LINK* link);

/* Есть ли другой рабочий путь, вмещающий DATA из len байт после освобождения окна. */
int etcp_tx_path_backup(const struct ETCP_LINK* link, unsigned len);

/* Перед выбором DATA учесть появление второго пути после DOWN. len — размер ожидающей DATA.
 * На единственном линке сохраняется штатный алгоритм. При общей паузе разрешена одна DATA в полёте на путь. */
void etcp_tx_prepare_check(struct ETCP_LINK* link, unsigned len);

/* Разрешить одну DATA по ещё действительному эху данного пути. Старые номера игнорируются. */
void etcp_tx_path_echo(struct ETCP_LINK* link, uint64_t id);

/* Аннулировать допуск и непереданное эхо при потере пути. */
void etcp_tx_cancel_check(struct ETCP_LINK* link);

/* Придержать повторы на link до абсолютного срока get_time_us(), если есть очередь повторов этого пути.
 * Срок можно только приблизить. 0 или прошедший срок снимает ожидание. Другим путям, новым DATA и ACK не мешает. */
void etcp_tx_defer_retries(struct ETCP_LINK* link, uint64_t until_us);

/* Снять packet из input_send_q при доставке или принятой отправке до изменения last_link.
 * Последний ушедший повтор отменяет ожидание своего пути. Владение packet остаётся у вызывающего. */
void etcp_tx_remove_ready(struct ETCP_CONN* conn, struct INFLIGHT_PACKET* packet);

/* После изменения состава согласованных UP-путей пересчитать таймеры линков с особой политикой, без внешних callbacks. */
void etcp_tx_conn_update_rto(struct ETCP_CONN* conn);

/* Резервировать окно для packet; NULL — отказ с логом. OOM/бюджет сохраняют packet в очереди,
 * исчерпание номера меняет эпоху и удаляет прежний поток, включая packet.
 * Физические записи ограничены MAX_INFLIGHT_SIZE на линк и 2*MAX_INFLIGHT_SIZE на соединение.
 * Исчерпание бюджета блокирует выбор DATA до ACK/RTO/закрытия; ACK-очередь линка ограничена MAX_INFLIGHT_SIZE.
 * Номер общий для всех линков одного seq; выданный номер не возвращается при отказе send.
 * После номера 65535 новый prepare сбрасывает поток со сменой эпохи, не оборачивает счётчик. */
struct ETCP_TX_ATTEMPT* etcp_tx_prepare(struct ETCP_LINK* link, struct INFLIGHT_PACKET* packet);

/* Завершить синхронный send: success=1 принят транспортом, 0 — снять резерв без сетевой потери.
 * Принятие DATA фиксирует историю каналов и RR; повторно использованный слот начинает новый обход.
 * После потребления ACK пересчитывает ближайший срок оставшихся очередей; успешный пакет снимает pending till/urgent этого пути.
 * Вызвать ровно один раз до освобождения dgram и до следующего poll; dgram->attempt обнуляется. */
void etcp_tx_complete(struct ETCP_DGRAM* dgram, int success);

/* Локальная ошибка уже принятой попытки: ускорить повтор без BBR/RTO-потери; старый ID игнорируется. Только uasync. */
void etcp_tx_failed(struct ETCP_LINK* link, uint64_t attempt_id, int error);

/* Принятый ACK: seq подтверждает логическую доставку; внутренний attempt_id=(seq<<16)|номер обновляет только свой линк.
 * Неизвестный старый ID не создаёт измерение и не вычитает окно. UINT32_MAX delay — RTT недостоверен.
 * До застревания действующий ACK сбрасывает серию RTO; после — только ACK отправки после установки флага сбрасывает серию/флаг.
 * peer_rx_bytes/time_us — байты линии, включая отдельные ACK, до последнего DATA или parity и время его приёма. 0/0 — точки нет.
 * При достоверных положительных дельтах interval=max(send_us,ceil(delivered*delta_rx_us/delta_rx_bytes));
 * дельты от снимка при отправке. Темп приёма заменяет ACK clock, исключая и сжатие, и растяжение обратной очередью.
 * send-интервал сохраняет защиту от сжатия RX clock. Без приёмной базы/прогресса используется max(send_us,ack_us).
 * RTT, min_rtt, логическая доставка и счётчики подтверждённых байтов от выбора часов BW не зависят.
 * Используется неубывающая точка пути; старый/чужой attempt не меняет её, перестановка ACK не откатывает.
 * Непредставимый интервал не создаёт оценку BW. Пустой flight заново начинает приёмную базу, исключая простой. */
void etcp_tx_ack(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id, uint32_t receiver_delay_us,
                 uint64_t peer_rx_bytes, uint64_t peer_rx_time_us);

/* Тот же ACK с общей меткой сборки на часах пира и локальным временем обработки; processed_us=0 — текущий вызов.
 * Некорректные метки сетевого ACK исключают замер RTT и relTT, доставка подтверждается.
 * Валидный ACK действующей попытки сохраняет четыре времени в link->ack_timing.
 * forward — отчёт UDP либо NULL. Для свежего отчёта data_to_ack_us включает удержание ACK.
 * Окно занято до обработки ACK ядром, включая время в очередях транспортных workers. */
struct bbr_forward_sample;
void etcp_tx_ack_at(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id, uint32_t receiver_delay_us,
    uint64_t peer_rx_bytes, uint64_t peer_rx_time_us, uint64_t peer_ack_us, uint64_t processed_us, const struct bbr_forward_sample* forward);

// Входная датаграмма делит одну точку RX между всеми записями. Начинать с нулевой группы,
// после ACK_TILL и остальных секций один раз вызвать etcp_tx_ack_finish. Остальные параметры как у etcp_tx_ack_at.
struct adaptive_group;
void etcp_tx_ack_entry(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id, uint32_t receiver_delay_us,
    uint64_t peer_rx_bytes, uint64_t peer_rx_time_us, uint64_t peer_ack_us, uint64_t processed_us,
    const struct bbr_forward_sample* forward, struct adaptive_group* group);

// Ответ завершает молчание даже без точных ACK. progress означает, что ACK_TILL продвинулся и убрал повторы этого пути.
void etcp_tx_ack_finish(struct ETCP_LINK* link, const struct adaptive_group* group, int progress);

/* Поставить ACK уже сохранённого/доставленного DATA в очередь этого линка; 0/-1, ошибка логируется.
 * При постановке записывает received_at_us по часам ядра после transport/crypto. Отсюда считается удержание ACK.
 * Вызывающий затем запускает etcp_conn_schedule_ack(). Очередь дешифрования остаётся частью RTT. */
int etcp_tx_queue_ack(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id);

/* Поставить ACK принятого оригинала DATA. serial попадает в архив только после принятия пакета транспортом. */
int etcp_tx_queue_data_ack(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id, uint64_t serial);

/* ACK_TILL подтверждает непрерывную доставку по всему соединению. ACK_REPEAT перечисляет
 * уже подтверждённые физические номера DATA одного UDP-пути. Список занимает остаток готовой
 * датаграммы. Совпадение закрывает активную попытку, пропуск номера ничего не говорит о потере.
 * В списке нет времени приёма, поэтому он не даёт нового замера скорости или задержки для BBR. */
#define ETCP_ACK_REPEAT_HEADER_SIZE 12 // type:u8 + first:u64 + span:u16 + codec_and_size:u8, little-endian.
#define ETCP_ACK_REPEAT_SPAN 512       // Максимальная ширина одной записи независимо от кодека.

/* Повторы доступны на UDP с наблюдаемым sendto, без очереди внешнего send_hook. */
int etcp_ack_repeat_supported(const struct ETCP_LINK* link);

/* Выбрать повторы, не меняя архив. out имеет room байтов. Возврат — размер секции или 0.
 * Обычно обходим архив с интервалом в четыре успешные UDP-отправки. Если на пути с малым джиттером
 * они занимают больше 1/5 RTT или при обгонах включены длинные группы ACK, прикладываем к новому ACK
 * последние 64 номера сразу после отправки первичного ACK. Передачу отдельного пакета не планируем. */
unsigned etcp_ack_repeat_snapshot(struct ETCP_DGRAM* dgram, uint8_t* out, unsigned room, uint64_t now_us);

/* Учесть фактическую успешную отправку UDP. Нулевые/устаревшие ordinal игнорируются. */
void etcp_ack_repeat_sent(struct ETCP_LINK* link, uint64_t ordinal);

/* Сбросить архив и подтверждения отправки при смене носителя/эпохи. Не меняет DATA-окно. */
void etcp_ack_repeat_carrier_reset(struct ETCP_LINK* link);

/* Проверить всю секцию, вернуть длину или 0. Вариант apply также снимает точные активные попытки без sample BBR. */
unsigned etcp_ack_repeat_section_size(const uint8_t* data, unsigned len);
unsigned etcp_ack_repeat_apply(struct ETCP_LINK* link, const uint8_t* data, unsigned len);

/* Срочный ACK восстановленного DATA. Отмечает его логическую доставку, но не сетевой приход. */
int etcp_tx_queue_rs_ack(struct ETCP_LINK* link, uint32_t seq, uint64_t attempt_id);
#define ETCP_ACK_RS_RECOVERED (UINT32_MAX - 1)

#endif
