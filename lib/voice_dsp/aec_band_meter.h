/* Измерительный фильтр 300–1500 Гц @ 48 кГц. Два независимых моно-входа до AEC и после RES. */
#pragma once

#include <array>
#include <optional>

namespace voice_dsp {

struct AecBandEnergy {
    double before = 0, after = 0; // Средние квадраты PCM [-1, 1] за один блок DSP.
};

class AecBandMeter {
public:
    static constexpr unsigned WindowFrames = 480, BlockUs = 10000;

    /* Один отсчёт каждой линии. Возвращает пару энергий в конце каждого окна. */
    std::optional<AecBandEnergy> push(double before, double after) {
        const double a = m_before.filter(before), b = m_after.filter(after);
        m_energy.before += a * a; m_energy.after += b * b;
        if (++m_frames < WindowFrames) return std::nullopt;
        const AecBandEnergy energy{m_energy.before / WindowFrames, m_energy.after / WindowFrames};
        m_frames = 0; m_energy = {};
        return energy;
    }

    void reset() { *this = {}; }

private:
    struct Section { double b0, b1, b2, a1, a2; };
    // Баттерворт: ФВЧ2 300 Гц, ФНЧ1 + ФНЧ2 1500 Гц. Все секции с a0=1.
    static constexpr std::array<Section, 3> Sections{{
        {0.972613898499844, -1.945227796999687, 0.972613898499844, -1.944477657767093, 0.945977936232281},
        {0.089660604585670, 0.089660604585670, 0, -0.820678790828660, 0},
        {0.008753498388677, 0.017506996777355, 0.008753498388677, -1.787234485189487, 0.822248478744197}
    }};
    struct Line {
        std::array<double, Sections.size()> z1{}, z2{};
        double filter(double x) {
            for (unsigned i = 0; i < Sections.size(); ++i) {
                const auto& s = Sections[i];
                const double y = s.b0 * x + z1[i];
                z1[i] = s.b1 * x - s.a1 * y + z2[i]; z2[i] = s.b2 * x - s.a2 * y;
                x = y;
            }
            return x;
        }
    };
    Line m_before, m_after;
    AecBandEnergy m_energy;
    unsigned m_frames = 0;
};

} // namespace voice_dsp
