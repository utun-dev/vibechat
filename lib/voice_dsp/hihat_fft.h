/* Внутренняя обёртка KissFFT. Буфер плана выделяется один раз управляющим потоком. */
#pragma once

#include <cstddef>
#include <vector>

#include "kiss_fftr.h"

namespace voice_dsp {

struct HihatFftPlan {
    std::vector<std::max_align_t> storage;
    kiss_fftr_cfg cfg = nullptr;

    void init(int size, bool inverse) {
        size_t bytes = 0;
        kiss_fftr_alloc(size, inverse, nullptr, &bytes);
        storage.resize((bytes + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
        cfg = kiss_fftr_alloc(size, inverse, storage.data(), &bytes);
    }
};

} // namespace voice_dsp
