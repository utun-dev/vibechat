/* Только для стенда. Чтение при незавершённой записи DMA вне контракта Android.
 * Один EGL worker отслеживает слоты и запускает полосы. После штатного fence
 * stripe_return связывает ранние отправки с настоящим SENSOR_TIMESTAMP. */
#pragma once

struct stripe_time {
    int64_t ready, draw, queued;
};

struct stripe_slot {
    AHardwareBuffer *hb;
    uint64_t id;
    uint8_t *base;
    int stride, next;
    int preview_slot; // Индекс + 1. Ноль означает, что кадр пропущен или уже передан окну.
    int64_t pts;
    uint64_t sample[4][3][8];
    struct stripe_time times[4];
    GLuint snapshot;
    float gain[4], matrix[9];
};

static struct stripe_slot slots[12];
static GLuint snapshot_program;
static int64_t previous_sensor, period, last_begin;
static unsigned consecutive;

// Незаконченный кадр не публикуем. Java вернёт слот после fence уже записанных полос.
static void finish_preview(struct stripe_slot *s, bool complete) {
    if (!s->preview_slot) return;
    int index = s->preview_slot - 1;
    s->preview_slot = 0;
    bool publish = complete && s->pts > g.preview_pts;
    if (publish) g.preview_pts = s->pts;
    (*g.env)->CallVoidMethod(g.env, g.owner, g.preview_ready, (jlong)(publish ? s->pts : 0), index);
    if (!jni_ok("preview ready")) {
        WARN("Disabling RAW preview after delivery failure");
        glDeleteProgram(g.preview_program);
        g.preview_program = 0;
    }
}

// На старте компиляция и создание кодеков могут задержать worker. Если очередь
// потеряла кадр, нельзя приписывать ранний PTS следующему обороту того же буфера.
static void stripe_cadence(int64_t ts) {
    int64_t delta = ts - previous_sensor;
    if (previous_sensor && (delta <= 0 || (period && delta > period * 3 / 2))) {
        WARN("RAW discontinuity delta=%.3f ms, invalidate outstanding stripes", delta / 1e6);
        for (struct stripe_slot *s = slots; s < slots + 12 && s->hb; s++) {
            if (s->times[0].ready) WARN("Discard unmatched stripe set pts=%lld sent=%d", (long long)s->pts, s->next);
            finish_preview(s, false);
            memset(s->times, 0, sizeof s->times);
            s->pts = 0;
            s->next = 0;
        }
        // Короткий переходный интервал при смене выдержки не должен блокировать следующие кадры.
        period = 0;
        consecutive = 0;
    } else if (previous_sensor) {
        period = delta;
        if (++consecutive == 24) INFO("Stable RAW cadence %.3f ms, enabling early submits", period / 1e6);
    }
    previous_sensor = ts;
}

static int64_t boot_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_BOOTTIME, &t);
    return t.tv_sec * 1000000000LL + t.tv_nsec;
}

static int boundary(int i) {
    return i == g.stripes ? g.h : ((g.h * i / g.stripes + 7) / 16) * 16;
}

// Верхняя граница без включения. Учитываем соседнюю Bayer-ячейку билинейного фильтра.
static int raw_end(int i) {
    int last = boundary(i + 1) - 1;
    int cell = ((2 * last + 1) * g.ch - 2 * g.h) / (4 * g.h);
    int end = g.exact ? 2 * (last + 1) : 2 * (cell + 2);
    return end < g.ch ? end : g.ch;
}

static void stripe_removed(void *ctx, AImageReader *reader, AHardwareBuffer *hb) {
    WARN("Camera removed RAW slot, retaining reference until shutdown");
}

static bool changed(struct stripe_slot *s, int i, bool reset) {
    uint8_t *row = s->base + (g.top + raw_end(i) - 1) * s->stride;
    for (int j = 0; j < 3; j++) {
        volatile uint64_t *src = (volatile uint64_t *)(row + j * ((g.rw - 32) & ~3));
        bool different = false;
        for (int k = 0; k < 8; k++) {
            uint64_t v = src[k];
            if (reset) s->sample[i][j][k] = v;
            else if (s->sample[i][j][k] != v) {
                different = true;
                break;
            }
        }
        if (!reset && !different) return false;
    }
    return true;
}

// В проверочной серии GPU сохраняет все прочитанные строки для сравнения после fence.
static bool verify_slot(const struct stripe_slot *s) {
    return g.probe_completion && (!g.sample_slot || s == slots);
}

static bool snapshot(struct stripe_slot *s, int first, int end) {
    if (!snapshot_program) {
        const char *parts[] = {"#version 310 es\n", g.mode == 2 ? read_norm : read_uint,
            "layout(local_size_x=16,local_size_y=8) in; layout(std430,binding=0) writeonly buffer Out{uint v[];};"
            "uniform ivec2 origin; uniform int first,endRow,width;"
            "void main(){int x=2*int(gl_GlobalInvocationID.x),y=first+int(gl_GlobalInvocationID.y);"
            "if(x>=width||y>=endRow)return;ivec2 p=origin+ivec2(x,y);"
            "v[(y*width+x)/2]=uint(rawAt(p))|(uint(rawAt(p+ivec2(1,0)))<<16);}"};
        GLuint shader = compile(GL_COMPUTE_SHADER, parts, 3);
        if (!shader || !(snapshot_program = link_program(shader, 0))) return false;
    }
    if (!s->snapshot) {
        glGenBuffers(1, &s->snapshot);
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, s->snapshot);
        glBufferData(GL_SHADER_STORAGE_BUFFER, g.cw * g.ch * 2, NULL, GL_STREAM_READ);
    }
    glBindBufferBase(GL_SHADER_STORAGE_BUFFER, 0, s->snapshot);
    glUseProgram(snapshot_program);
    glUniform2i(glGetUniformLocation(snapshot_program, "origin"), g.mode ? g.left : 0, g.mode ? g.top : 0);
    glUniform1i(glGetUniformLocation(snapshot_program, "width"), g.cw);
    glUniform1i(glGetUniformLocation(snapshot_program, "first"), first);
    glUniform1i(glGetUniformLocation(snapshot_program, "endRow"), end);
    glDispatchCompute((g.cw + 31) / 32, (end - first + 7) / 8, 1);
    glMemoryBarrier(GL_BUFFER_UPDATE_BARRIER_BIT);
    return true;
}

static bool stripe_submit(struct stripe_slot *s, bool complete);

static bool stripe_return(AHardwareBuffer *hb, int64_t ts) {
    int64_t received = boot_ns();
    stripe_cadence(ts);
    uint64_t id;
    AHardwareBuffer_Desc d;
    AHardwareBuffer_describe(hb, &d);
    if ((g.want_import && !g.mode) || d.width != g.rw || d.height != g.rh || d.format != AIMAGE_FORMAT_RAW16 ||
        d.stride < g.rw || d.stride % 4 || AHardwareBuffer_getId(hb, &id)) {
        ERR("Stripe import or RAW layout invalid, mode=%d stride=%u", g.mode, d.stride);
        return false;
    }
    int n = 0;
    while (n < 12 && slots[n].hb && slots[n].id != id) n++;
    if (n == 12) {
        ERR("Too many RAW slots");
        return false;
    }
    struct stripe_slot *s = &slots[n];
    bool reused = s->hb != NULL;
    if (!s->hb) {
        AHardwareBuffer_acquire(hb);
        s->hb = hb;
        s->id = id;
        s->stride = d.stride * 2;
        INFO("Tracking RAW slot=%d stripes=%d verification=%d rebindPerStripe=%d", n, g.stripes, verify_slot(s), g.mode != 0);
    } else if (AHardwareBuffer_unlock(hb, NULL)) {
        ERR("RAW unlock failed slot=%d", n);
        return false;
    }
    s->base = NULL;
    if (AHardwareBuffer_lock(hb, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, (void **)&s->base)) {
        ERR("RAW lock failed slot=%d", n);
        return false;
    }
    // После штатного fence досылаем оставшиеся полосы даже при неизменных контрольных пикселях.
    if (reused && s->next < g.stripes) {
        while (s->next < g.stripes)
            if (!stripe_submit(s, true)) return false;
    }
#ifdef STREAM_RAW_APP
    // Связываем готовые полосы с SENSOR_TIMESTAMP до повторного использования слота.
    if (s->pts) {
        jboolean trace = (*g.env)->CallBooleanMethod(g.env, g.owner, g.raw_returned, (jlong)s->pts, (jlong)ts, (jlong)received);
        if (!jni_ok("RAW timestamp")) return false;
        if (trace) for (int i = 0; i < g.stripes; i++) {
            const struct stripe_time *t = &s->times[i];
            (*g.env)->CallVoidMethod(g.env, g.owner, g.raw_timing, (jlong)s->pts, i, (jlong)t->ready, (jlong)t->draw, (jlong)t->queued);
            if (!jni_ok("RAW stripe timing")) return false;
        }
    }
#endif
    uint8_t *pixels = NULL;
    if (s->next && verify_slot(s)) {
        glBindBuffer(GL_SHADER_STORAGE_BUFFER, s->snapshot);
        pixels = glMapBufferRange(GL_SHADER_STORAGE_BUFFER, 0, g.cw * g.ch * 2, GL_MAP_READ_BIT);
        if (!pixels) {
            ERR("RAW verification map error=%x", glGetError());
            return false;
        }
    }
    for (int i = 0; i < g.stripes; i++) {
        struct stripe_time t = s->times[i];
        int bad = -1;
        if (pixels && i < s->next) {
            bad = 0;
            for (int y = i ? raw_end(i - 1) : 0; y < raw_end(i); y++)
                bad += memcmp(pixels + y * g.cw * 2, s->base + (g.top + y) * s->stride + g.left * 2, g.cw * 2) != 0;
            if (bad) WARN("RAW mismatch slot=%d lane=%d rows=%d", n, i, bad);
        }
        if (g.log) fprintf(g.log, "%lld,%lld,%d,%d,%lld,%lld,%lld,%lld,%d\n", (long long)(s->pts / 1000), (long long)ts, n, i,
                (long long)t.ready, (long long)t.draw, (long long)t.queued, (long long)received, bad);
        changed(s, i, true);
    }
    if (pixels && !glUnmapBuffer(GL_SHADER_STORAGE_BUFFER)) {
        ERR("Invalid GPU snapshot");
        return false;
    }
    finish_preview(s, false);
    memset(s->times, 0, sizeof s->times);
    s->next = 0;
    s->pts = 0;
    return true;
}

// Камера может начать следующий кадр до окончания предыдущего. Храним FBO за RAW-слотом
// с первой полосы до последней. При нехватке буферов пропускаем целиком только превью.
static void stripe_preview(struct stripe_slot *s, int top, int height) {
    if (!g.preview_program) return;
    if (!top) {
        int index = (*g.env)->CallIntMethod(g.env, g.owner, g.preview_acquire);
        if (!jni_ok("acquire preview")) goto disable;
        if (index < 0) return;
        if (index >= PREVIEW_SLOTS) {
            WARN("Invalid RAW preview slot %d", index);
            goto disable;
        }
        s->preview_slot = index + 1;
    }
    if (!s->preview_slot) return;
    glUseProgram(g.preview_program);
    glUniform4fv(g.preview_gain, 1, s->gain);
    glUniformMatrix3fv(g.preview_color, 1, GL_FALSE, s->matrix);
    glBindFramebuffer(GL_FRAMEBUFFER, g.preview_fbo[s->preview_slot - 1]);
    // Снимок для дисплея транспонирован. Каждая полоса пишет только свои столбцы.
    glViewport(top / 2, 0, height / 2, g.w / 2);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    GLenum err = glGetError();
    if (err) {
        WARN("RAW preview draw failed GL=%x", err);
        goto disable;
    }
    if (top + height == g.h) finish_preview(s, true);
    else glFlush(); // Отправить полосу GPU сейчас, не оставлять её в очереди команд до конца кадра.
    return;
disable:
    WARN("Disabling RAW preview, keeping encoder running");
    glDeleteProgram(g.preview_program);
    g.preview_program = 0;
}

static bool stripe_submit(struct stripe_slot *s, bool complete) {
    int i = s->next;
    struct stripe_time *t = &s->times[i];
    if (complete && !t->ready) t->ready = boot_ns();
    if (!t->ready) {
        if ((i == 1 && g.negative_control) || changed(s, i, false)) t->ready = boot_ns();
        return true;
    }
    if (!complete && boot_ns() - t->ready < 160000) return true;
    int top = boundary(i), height = boundary(i + 1) - top;
    if (!i) {
        // Если HAL успел вернуть другой кадр между обнаружением и отправкой, старая метка уже непригодна.
        if (t->ready < last_begin + 1000) {
            WARN("RAW stale first stripe slot=%d ready=%lld last=%lld complete=%d", (int)(s - slots),
                 (long long)t->ready, (long long)last_begin, complete);
            t->ready = 0;
            if (!complete) return true;
            t->ready = boot_ns();
        }
        last_begin = s->pts = t->ready;
        pthread_mutex_lock(&lock);
        memcpy(s->gain, g.gain, sizeof s->gain);
        memcpy(s->matrix, g.matrix, sizeof s->matrix);
        if (g.color_write) {
            unsigned latest = (g.color_write - 1) % 12;
            memcpy(s->gain, g.colors[latest].gain, sizeof s->gain);
            memcpy(s->matrix, g.colors[latest].matrix, sizeof s->matrix);
        }
        pthread_mutex_unlock(&lock);
        if (!g.preview_only) {
            glUseProgram(g.program);
            glUniform4fv(g.gains, 1, s->gain);
            glUniformMatrix3fv(g.ccm, 1, GL_FALSE, s->matrix);
        }
    }
    // После возврата HAL все оставшиеся строки уже доступны.
    if (g.preview_only) {
        if (g.preview_program) {
            if (!bind_import(s->hb)) {
                ERR("RAW setup import failed slot=%d", (int)(s - slots));
                return false;
            }
            t->draw = boot_ns();
            stripe_preview(s, top, complete ? g.h - top : height);
        }
        s->next = complete ? g.stripes : i + 1;
        return true;
    }
    int first = i ? raw_end(i - 1) : 0, end = raw_end(i);
    if (g.mode) {
        if (!bind_import(s->hb)) {
            ERR("RAW stripe import failed");
            return false;
        }
    } else {
        glBindTexture(GL_TEXTURE_2D, g.texture);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, s->stride / (g.pair ? 4 : 2));
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, first, g.pair ? g.cw / 2 : g.cw, end - first,
                        g.pair ? GL_RG_INTEGER : GL_RED_INTEGER, GL_UNSIGNED_SHORT, s->base + (g.top + first) * s->stride + g.left * 2);
        glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    }
    if (!bind_destination(i, height)) return false;
    t->draw = boot_ns();
    if (verify_slot(s) && !snapshot(s, first, end)) return false;
    glUseProgram(g.program);
    glUniform1i(glGetUniformLocation(g.program, "top"), top);
    glViewport(0, 0, g.w, height);
    int q = g.output % 8;
    if (g.query_active[q]) drain_queries();
    bool timed = g.begin_query && !g.query_active[q];
    if (timed) g.begin_query(GL_TIME_ELAPSED_EXT, g.queries[q]);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    if (timed) {
        g.end_query(GL_TIME_ELAPSED_EXT);
        g.query_active[q] = true;
        g.query_ts[q] = s->pts / 1000;
        g.query_lane[q] = i;
    }
    GLenum err = glGetError();
    if (err) {
        ERR("Stripe draw failed lane=%d GL=%x", i, err);
        return false;
    }
    (*g.env)->CallVoidMethod(g.env, g.owner, g.queue_yuv, (jlong)s->pts, i);
    if (!jni_ok("stripe queue")) return false;
    t->queued = boot_ns();
    // При запуске HAL сначала набирает стабильный ритм. В это время окно показывает штатный ISP.
    if (consecutive >= 24 || s->preview_slot) stripe_preview(s, top, height);
    s->next++;
    g.output++;
    return true;
}

static bool stripe_poll(void) {
    if (consecutive < 24) return true;
    // После паузы worker мог увидеть начало нескольких кадров за один опрос.
    // Индекс слота не определяет порядок экспозиций. Для таких кадров порядок задаёт acquireNextImage.
    struct stripe_slot *first = NULL;
    for (struct stripe_slot *s = slots; s < slots + 12 && s->hb; s++) {
        if (s->next) {
            if (s->next < g.stripes && !stripe_submit(s, false)) return false;
            continue;
        }
        if (!s->times[0].ready && !changed(s, 0, false)) continue;
        if (first) {
            WARN("RAW simultaneous starts slots=%d,%d, resuming in HAL order", (int)(first - slots), (int)(s - slots));
            first->times[0].ready = s->times[0].ready = 0;
            consecutive = 0;
            return true;
        }
        if (!s->times[0].ready) s->times[0].ready = boot_ns();
        first = s;
    }
    return !first || stripe_submit(first, false);
}

static void stripe_close(void) {
    glFinish();
    for (struct stripe_slot *s = slots; s < slots + 12 && s->hb; s++) {
        if (s->base && AHardwareBuffer_unlock(s->hb, NULL)) WARN("RAW unlock at shutdown failed");
        AHardwareBuffer_release(s->hb);
        glDeleteBuffers(1, &s->snapshot);
    }
    glDeleteProgram(snapshot_program);
    snapshot_program = 0;
    previous_sensor = period = last_begin = consecutive = 0;
    memset(slots, 0, sizeof slots);
}
