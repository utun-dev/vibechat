/* Снимок устройства для одного callback общего микшера. Время монотонное в мкс, позиции в stereo frames 48 кГц. */
#pragma once
#include <cstdint>

enum class StreamMixOutput { Unknown, System, Wasapi, WaveRt, Alsa };
// Состояние очереди одного производителя ALSA. Счётчики в кадрах 48 кГц, снимок для управления из GUI.
struct StreamMixBuffer {
    // Для минимальной устойчивой задержки перед ALSA-микшером нужен один запас готового PCM.
    // У low latency он уже в очереди декодера. Не прибавлять его второй раз при attachTimedStream.
    // При 2 мс под полной нагрузкой на ALC274 измерены недоборы. Кольцо ALSA и запас сети учитываются отдельно.
    static constexpr unsigned DefaultReserve = 3 * 48; // 3 мс стерео PCM при 48 кГц.
    unsigned reserve, buffered, free; // Цель, готовый PCM и свободное место в кольце.
    uint64_t position, next, missing; // Позиции чтения, записи и суммарная длительность провалов.
    int64_t nextUs; // Ожидаемое время вывода следующего записываемого кадра, 0 до первого запроса.
};
struct StreamMixTiming {
    StreamMixOutput output; // Фактический backend, независимо от пользовательской настройки.
    unsigned quantum; // Полный callback в кадрах 48 кГц, до разбиения микшером.
    uint64_t generation;
    int64_t firstUs; // Существующие часы воспроизведения.
    int64_t outputUs; // Оценка вывода первого кадра блока, 0 при отсутствии снимка.
    int64_t queueUs; // Общая очередь в начале callback, -1 при отсутствии оценки.
    uint64_t missedFrames = 0; // Просроченный звук перед этим квантом, уже выданные микшером кадры исключены.
    // 0 сохраняет старую политику системных выходов. LC3plus передаёт размер своего пакета.
    static constexpr unsigned pcmTarget(StreamMixOutput output, unsigned quantum, unsigned selected, unsigned packet) {
        if (!quantum || !packet || (output != StreamMixOutput::WaveRt && output != StreamMixOutput::Alsa)) return 0;
        const auto frames = quantum > selected ? quantum : selected;
        return (frames + packet - 1) / packet * packet;
    }
};
