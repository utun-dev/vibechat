/* Адаптация Speex-тракта Mumble для моно микрофона и стереореференса @ 48 кГц.
 * Подавайте полные 10-мс блоки в порядке поступления, из одного DSP-потока.
 * Автомат синхронизации заимствован из Mumble, см. LICENSE.mumble. */
#pragma once

#include <array>
#include <cstdint>

struct SpeexEchoState_;
struct SpeexPreprocessState_;

namespace voice_dsp {

constexpr unsigned Rate = 48000, MumbleFrame = 480;
inline int64_t frameUs(int64_t frames) { return frames * 1000000 / Rate; }

struct MumbleMicFrame {
    std::array<int16_t, MumbleFrame> pcm{};
    int64_t firstUs = 0;
};

template<class Block> class MumblePairQueue {
public:
    bool addMic(const Block& mic) {
        static constexpr State next[] = {S1a, S2, S2, S3, S4a, S5, S4b, S5};
        const bool drop = m_state == S4b || m_state == S5;
        m_queue[(m_head + depth()) % m_queue.size()] = mic;
        if (drop) m_head = (m_head + 1) % m_queue.size();
        m_state = next[m_state];
        return drop;
    }

    bool takeMicForSpeaker(Block& mic) {
        static constexpr State next[] = {S0, S1a, S0, S1b, S2, S3, S3, S4b};
        const bool drop = m_state == S0 || m_state == S1a;
        m_state = next[m_state];
        if (drop) return false;
        mic = m_queue[m_head]; m_head = (m_head + 1) % m_queue.size();
        return true;
    }

    const Block* front() const { return depth() ? &m_queue[m_head] : nullptr; }

    bool takeWithoutSpeaker(Block& mic) {
        if (!depth()) return false;
        static constexpr State next[] = {S0, S0, S0, S1b, S2, S3, S3, S4a};
        mic = m_queue[m_head]; m_head = (m_head + 1) % m_queue.size();
        m_state = next[m_state]; return true;
    }

    void reset() { m_head = 0; m_state = S0; }

    unsigned depth() const {
        static constexpr unsigned depths[] = {0, 1, 1, 2, 3, 4, 4, 5};
        return depths[m_state];
    }

private:
    enum State { S0, S1a, S1b, S2, S3, S4a, S4b, S5 };
    std::array<Block, 5> m_queue;
    unsigned m_head = 0;
    State m_state = S0;
};

using MumbleResynchronizer = MumblePairQueue<MumbleMicFrame>;

class MumbleEcho {
public:
    explicit MumbleEcho(unsigned referenceChannels, bool agc = false);
    ~MumbleEcho();
    MumbleEcho(const MumbleEcho&) = delete;
    MumbleEcho& operator=(const MumbleEcho&) = delete;
    bool reset(); // Заново создаёт и MDF, и спектральный фильтр.
    void resetEcho(); // Сбрасывает адаптацию MDF без разрыва 10-мс PCM постфильтра.
    void clearHistory(); // Убирает старые сэмплы и градиент, сохраняя выученное эхо.

    bool valid() const { return m_echo && m_pre; }

    // stereo == nullptr пропускает MDF без обучения и смены режима. Постфильтр продолжает выдавать предыдущий блок.
    bool process(const MumbleMicFrame& mic, const int16_t* stereo, int16_t* linear, int16_t* clean,
                 bool cancel = true, bool denoise = true);

    int gainDb() const { return m_gain; }

    int speechPercent() const { return m_speech; }

private:
    const int m_channels;
    const bool m_agc;
    SpeexEchoState_* m_echo = nullptr;
    SpeexPreprocessState_* m_pre = nullptr;
    int m_gain = 0, m_speech = 0;
    bool m_cancel = true, m_denoise = true;
    void close();
};

} // namespace voice_dsp
