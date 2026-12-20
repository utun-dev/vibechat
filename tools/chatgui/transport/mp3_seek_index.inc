/* Часть desktop miniaudio_impl, использует закрытый ABI dr_mp3 только здесь.
 * Сопутствующий декодер однократно идёт по MP3-кадрам, не хранит PCM и отдаёт точки с прогревом bit reservoir.
 * Фоновый обход уступает той же работе под seek. Живой декодер использует точку только на своём job-потоке. */
#include "mp3_seek_index.h"
#include "debug_config.h"

#define MP3_INDEX_CAPACITY 8192u
#define MP3_INDEX_BATCH 96u
#define MP3_INDEX_PREROLL 12u

struct mp3_index_frame {
    ma_uint64 byte;
    ma_uint64 pcm;
};

struct mp3_index_point {
    ma_uint64 startByte; // Начало прогрева декодера перед контрольным кадром.
    ma_uint64 byte;      // Точная байтовая граница контрольного кадра.
    ma_uint64 pcm;       // Сырой PCM перед этим кадром, включая encoder delay.
};

struct mp3_seek_index {
    ma_dr_mp3 scanner;
    ma_mutex mutex; // Сканер, история и точки общие с ресурсным потоком, не с output callback.
    ma_thread thread;
    MA_ATOMIC(4, ma_uint32) cancel;
    MA_ATOMIC(4, ma_uint32) refs; // Владельцы — декодеры двух звуковых узлов, освобождение на job-потоках.
    MA_ATOMIC(8, ma_uint64) decodedThrough; // Участок, уже прочитанный для воспроизведения.
    ma_bool32 done;
    ma_uint64 length, indexed, interval, nextPoint;
    float fractional;
    ma_uint32 historyCount, count;
    ma_uint64 history[MP3_INDEX_PREROLL];
    struct mp3_index_point points[MP3_INDEX_CAPACITY];
};

struct mp3_index_decoder {
    ma_data_source_base base;
    ma_mp3* source;
    struct mp3_seek_index* index;
    MA_ATOMIC(4, ma_uint32) seekRevision; // Отменяет позицию только этого декодера.
    MA_ATOMIC(4, ma_int32) seekResult; // Результат backend, который miniaudio resource manager не передаёт вызывающему.
};

// Положение отсчитывается до очередного MP3-кадра, как в ma_dr_mp3_calculate_seek_points.
static void mp3_index_step(struct mp3_seek_index* index) {
    ma_dr_mp3* scan = &index->scanner;
    const struct mp3_index_frame frame = {scan->streamCursor - scan->dataSize, index->indexed};
    const ma_uint32 samples = ma_dr_mp3_decode_next_frame_ex(scan, NULL, NULL, NULL);
    if (!samples) {
        index->done = MA_TRUE;
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 index: scan complete indexed_frames=%llu checkpoints=%u",
                   (unsigned long long)index->indexed, index->count);
        return;
    }

    if (index->historyCount == MP3_INDEX_PREROLL) {
        if (frame.pcm >= index->nextPoint && index->count < MP3_INDEX_CAPACITY) {
            index->points[index->count++] = (struct mp3_index_point){index->history[0], frame.byte, frame.pcm};
            index->nextPoint = frame.pcm + index->interval;
        }
        for (ma_uint32 i = 1; i < MP3_INDEX_PREROLL; ++i) index->history[i - 1] = index->history[i];
        index->historyCount--;
    }
    index->history[index->historyCount++] = frame.byte;
    ma_dr_mp3__accumulate_running_pcm_frame_count(scan, samples, &index->indexed, &index->fractional);
}

static ma_thread_result MA_THREADCALL mp3_index_worker(void* arg) {
    struct mp3_seek_index* index = arg;
    while (!ma_atomic_load_32(&index->cancel)) {
        ma_mutex_lock(&index->mutex);
        for (unsigned i = 0; i < MP3_INDEX_BATCH && !index->done && !ma_atomic_load_32(&index->cancel); ++i) mp3_index_step(index);
        const ma_bool32 done = index->done;
        const ma_bool32 caughtUp = index->indexed >= ma_atomic_load_64(&index->decodedThrough);
        ma_mutex_unlock(&index->mutex);
        if (done) break;
        if (caughtUp) ma_sleep(1); // Только дальнейшая часть трека уступает ресурсному потоку.
    }
    return (ma_thread_result)0;
}

static ma_result mp3_index_read(ma_data_source* source, void* out, ma_uint64 count, ma_uint64* read) {
    struct mp3_index_decoder* decoder = source;
    const ma_result result = ma_mp3_read_pcm_frames(decoder->source, out, count, read);
    const ma_uint64 cursor = decoder->source->dr.currentPCMFrame;
    ma_uint64 through = ma_atomic_load_64(&decoder->index->decodedThrough);
    while (cursor > through && ma_atomic_compare_and_swap_64(&decoder->index->decodedThrough, through, cursor) != through)
        through = ma_atomic_load_64(&decoder->index->decodedThrough);
    return result;
}

// Bit reservoir может отбросить первые кадры после байтового seek. Прогреваем до известной границы, не по счётчику декодированных кадров.
static ma_bool32 mp3_index_preroll(ma_dr_mp3* decoder, const struct mp3_index_point* point) {
    if (!ma_dr_mp3__on_seek_64(decoder, point->startByte, MA_DR_MP3_SEEK_SET)) return MA_FALSE;
    ma_dr_mp3_reset(decoder);
    ma_uint64 byte = point->startByte;
    ma_uint32 warmed = 0;
    while (byte < point->byte) {
        if (!ma_dr_mp3_decode_next_frame(decoder)) return MA_FALSE;
        byte = decoder->streamCursor - decoder->dataSize;
        ++warmed;
    }
    if (byte != point->byte || warmed < 2) return MA_FALSE;
    decoder->currentPCMFrame = point->pcm;
    decoder->pcmFramesRemainingInMP3Frame = 0;
    decoder->pcmFramesConsumedInMP3Frame = 0;
    return MA_TRUE;
}

static ma_result mp3_index_seek_frame(struct mp3_index_decoder* owner, ma_uint64 frame) {
    struct mp3_seek_index* index = owner->index;
    ma_dr_mp3* decoder = &owner->source->dr;
    if (!frame) return ma_mp3_seek_to_pcm_frame(owner->source, 0);
    if (frame > index->length) frame = index->length;
    // Индекс отсчитывается от кадров файла. Публичный курсор отсчитывается от начала слышимого PCM.
    const ma_uint64 rawFrame = frame + decoder->delayInPCMFrames;
    const ma_uint32 revision = ma_atomic_load_32(&owner->seekRevision);
    ma_mutex_lock(&index->mutex);
    const ma_bool32 priority = index->indexed < rawFrame && !index->done;
    while (!index->done && index->indexed < rawFrame && !ma_atomic_load_32(&index->cancel) &&
           ma_atomic_load_32(&owner->seekRevision) == revision) mp3_index_step(index);
    const ma_bool32 superseded = ma_atomic_load_32(&index->cancel) || ma_atomic_load_32(&owner->seekRevision) != revision;
    ma_uint32 lo = 0, hi = index->count;
    while (lo < hi) {
        const ma_uint32 middle = lo + (hi - lo) / 2;
        if (index->points[middle].pcm <= rawFrame) lo = middle + 1;
        else hi = middle;
    }
    struct mp3_index_point point;
    if (lo) point = index->points[lo - 1];
    const ma_uint64 indexed = index->indexed;
    ma_mutex_unlock(&index->mutex);
    if (superseded) return MA_CANCELLED;

    const ma_bool32 warm = lo && mp3_index_preroll(decoder, &point);
    if (lo && !warm)
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 index: lost checkpoint boundary frame=%llu byte=%llu",
                   (unsigned long long)point.pcm, (unsigned long long)point.byte);
    const ma_result result = warm ? ma_mp3_seek_to_pcm_frame(owner->source, rawFrame) :
        (ma_dr_mp3_seek_to_start_of_stream(decoder) ? ma_mp3_seek_to_pcm_frame(owner->source, frame) : MA_BAD_SEEK);
    if (result != MA_SUCCESS) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 index: seek failed frame=%llu covered=%llu checkpoint=%d result=%d",
                   (unsigned long long)frame, (unsigned long long)indexed, warm, result);
    } else {
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 index: seek frame=%llu covered=%llu checkpoint=%d priority=%d",
                    (unsigned long long)frame, (unsigned long long)indexed, warm, priority);
    }
    return result;
}

static ma_result mp3_index_seek(ma_data_source* source, ma_uint64 frame) {
    struct mp3_index_decoder* owner = source;
    const ma_result result = mp3_index_seek_frame(owner, frame);
    ma_atomic_exchange_i32(&owner->seekResult, result);
    return result;
}

static ma_result mp3_index_format(ma_data_source* source, ma_format* format, ma_uint32* channels, ma_uint32* rate,
                                 ma_channel* map, size_t map_size) {
    return ma_mp3_get_data_format(((struct mp3_index_decoder*)source)->source, format, channels, rate, map, map_size);
}

static ma_result mp3_index_cursor(ma_data_source* source, ma_uint64* cursor) {
    const ma_dr_mp3* decoder = &((struct mp3_index_decoder*)source)->source->dr;
    *cursor = decoder->currentPCMFrame >= decoder->delayInPCMFrames ? decoder->currentPCMFrame - decoder->delayInPCMFrames : 0;
    return MA_SUCCESS;
}

static ma_result mp3_index_length(ma_data_source* source, ma_uint64* length) {
    return ma_mp3_get_length_in_pcm_frames(((struct mp3_index_decoder*)source)->source, length);
}

static void mp3_index_release(struct mp3_seek_index* index, const ma_allocation_callbacks* alloc) {
    if (ma_atomic_fetch_sub_32(&index->refs, 1) != 1) return;
    ma_atomic_exchange_32(&index->cancel, 1);
    ma_thread_wait(&index->thread);
    ma_dr_mp3_uninit(&index->scanner);
    ma_mutex_uninit(&index->mutex);
    ma_free(index, alloc);
}

static void mp3_index_uninit(void* unused, ma_data_source* source, const ma_allocation_callbacks* alloc) {
    struct mp3_index_decoder* decoder = source;
    (void)unused;
    ma_data_source_uninit(&decoder->base);
    ma_decoding_backend_uninit__mp3(NULL, decoder->source, alloc);
    mp3_index_release(decoder->index, alloc);
    ma_free(decoder, alloc);
}

static const ma_data_source_vtable mp3_index_source = {
    mp3_index_read, mp3_index_seek, mp3_index_format, mp3_index_cursor, mp3_index_length, NULL, 0
};
static const ma_decoding_backend_vtable mp3_index_backend = {NULL, NULL, NULL, NULL, mp3_index_uninit};

static ma_resource_manager_data_stream* mp3_index_stream(const ma_sound* sound) {
    ma_resource_manager_data_source* data = sound ? sound->pResourceManagerDataSource : NULL;
    return data && (data->flags & MA_RESOURCE_MANAGER_DATA_SOURCE_FLAG_STREAM) ? &data->backend.stream : NULL;
}

static struct mp3_index_decoder* mp3_index_decoder_for(const ma_sound* sound) {
    ma_resource_manager_data_stream* stream = mp3_index_stream(sound);
    return stream && stream->decoder.pBackendVTable == &mp3_index_backend ? stream->decoder.pBackend : NULL;
}

static ma_result mp3_index_install(ma_decoder* decoder, struct mp3_seek_index* index) {
    if (decoder->pBackendVTable != &g_ma_decoding_backend_vtable_mp3) return MA_FORMAT_NOT_SUPPORTED;
    const ma_allocation_callbacks* alloc = &decoder->allocationCallbacks;
    struct mp3_index_decoder* owner = ma_malloc(sizeof(*owner), alloc);
    if (!owner) return MA_OUT_OF_MEMORY;
    MA_ZERO_OBJECT(owner);
    ma_data_source_config config = ma_data_source_config_init();
    config.vtable = &mp3_index_source;
    const ma_result result = ma_data_source_init(&config, &owner->base);
    if (result != MA_SUCCESS) { ma_free(owner, alloc); return result; }
    owner->source = decoder->pBackend;
    owner->index = index;
    ma_atomic_fetch_add_32(&index->refs, 1);
    // WAIT_INIT закончил первичное чтение. Не запущенный узел ещё не заказывал следующих страниц.
    decoder->pBackend = owner;
    decoder->pBackendVTable = &mp3_index_backend;
    return MA_SUCCESS;
}

ma_result chatgui_mp3_index_start(ma_sound* sound, const wchar_t* path, ma_uint64 frames) {
    ma_resource_manager_data_stream* stream = mp3_index_stream(sound);
    if (!stream || !stream->isDecoderInitialized || !path || !frames || frames > MA_UINT64_MAX - UINT32_MAX) return MA_INVALID_ARGS;
    ma_decoder* decoder = &stream->decoder;
    if (decoder->pBackendVTable != &g_ma_decoding_backend_vtable_mp3) return MA_FORMAT_NOT_SUPPORTED;

    const ma_allocation_callbacks* alloc = &decoder->allocationCallbacks;
    struct mp3_seek_index* index = ma_malloc(sizeof(*index), alloc);
    if (!index) return MA_OUT_OF_MEMORY;
    MA_ZERO_OBJECT(index);
    index->refs = 1;
    ma_result result = ma_mutex_init(&index->mutex);
    if (result != MA_SUCCESS) goto free_index;
    if (!ma_dr_mp3_init_file_w(&index->scanner, path, alloc)) { result = MA_INVALID_FILE; goto free_mutex; }
    if (!ma_dr_mp3_seek_to_start_of_stream(&index->scanner)) { result = MA_BAD_SEEK; goto free_scan; }
    index->length = frames;
    const ma_uint64 span = frames / (MP3_INDEX_CAPACITY - 1) + 1;
    index->interval = span > index->scanner.sampleRate / 4 ? span : index->scanner.sampleRate / 4;
    index->nextPoint = index->interval;
    result = ma_thread_create(&index->thread, ma_thread_priority_normal, 0, mp3_index_worker, index, alloc);
    if (result != MA_SUCCESS) goto free_scan;

    result = mp3_index_install(decoder, index);
    if (result == MA_SUCCESS)
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 index: background scan started interval_frames=%llu source_rate=%u",
                   (unsigned long long)index->interval, index->scanner.sampleRate);
    mp3_index_release(index, alloc);
    return result;

free_scan:
    ma_dr_mp3_uninit(&index->scanner);
free_mutex:
    ma_mutex_uninit(&index->mutex);
free_index:
    ma_free(index, alloc);
    return result;
}

ma_result chatgui_mp3_index_share(ma_sound* target, const ma_sound* source) {
    ma_resource_manager_data_stream* stream = mp3_index_stream(target);
    struct mp3_index_decoder* owner = mp3_index_decoder_for(source);
    if (!stream || !stream->isDecoderInitialized || !owner) return MA_INVALID_ARGS;
    return mp3_index_install(&stream->decoder, owner->index);
}

void chatgui_mp3_index_cancel(ma_sound* sound) {
    struct mp3_index_decoder* owner = mp3_index_decoder_for(sound);
    if (owner) ma_atomic_exchange_32(&owner->index->cancel, 1);
}

ma_bool32 chatgui_mp3_seek_busy(const ma_sound* sound) {
    ma_resource_manager_data_stream* stream = mp3_index_stream(sound);
    return stream && ma_resource_manager_data_stream_seek_counter(stream) != 0;
}

ma_result chatgui_mp3_prepare_seek(ma_sound* standby, ma_uint64 frame) {
    ma_resource_manager_data_stream* stream = mp3_index_stream(standby);
    if (!stream || ma_sound_is_playing(standby)) return MA_INVALID_OPERATION;
    if (chatgui_mp3_seek_busy(standby)) return MA_BUSY;
    struct mp3_index_decoder* owner = mp3_index_decoder_for(standby);
    if (owner && ma_atomic_exchange_i32(&owner->seekResult, MA_SUCCESS) != MA_SUCCESS) {
        // Даже отменённый seek успевает опубликовать курсор. Повтор той же цели должен подготовить её заново.
        ma_atomic_exchange_64(&stream->absoluteCursor, MA_UINT64_MAX);
    }
    const ma_result result = ma_data_source_seek_to_pcm_frame(ma_sound_get_data_source(standby), frame);
    if (result == MA_SUCCESS) {
        standby->processingCacheFramesRemaining = 0;
        ma_sound_set_at_end(standby, MA_FALSE);
        ma_node_set_time(standby, frame);
    }
    return result;
}

ma_result chatgui_mp3_seek_ready(const ma_sound* standby, ma_uint32 minimum) {
    ma_resource_manager_data_stream* stream = mp3_index_stream(standby);
    if (!stream) return MA_INVALID_ARGS;
    if (ma_resource_manager_data_stream_seek_counter(stream)) return MA_BUSY;
    struct mp3_index_decoder* owner = mp3_index_decoder_for(standby);
    const ma_result result = owner ? ma_atomic_load_i32(&owner->seekResult) : MA_SUCCESS;
    if (result != MA_SUCCESS) return result;
    ma_uint64 available = 0;
    ma_resource_manager_data_stream_get_available_frames(stream, &available);
    return available >= minimum || ma_atomic_load_32(&stream->isDecoderAtEnd) ? MA_SUCCESS : MA_BUSY;
}

void chatgui_mp3_index_interrupt_seek(ma_sound* sound) {
    struct mp3_index_decoder* owner = mp3_index_decoder_for(sound);
    if (owner) ma_atomic_fetch_add_32(&owner->seekRevision, 1);
}

static void mp3_copy_stereo(float* out, const float* pcm, ma_uint32 frames, ma_uint32 channels) {
    if (channels == 2) {
        MA_COPY_MEMORY(out, pcm, (size_t)frames * 2 * sizeof(*out));
    } else {
        for (ma_uint32 i = 0; i < frames; ++i) out[2 * i] = out[2 * i + 1] = pcm[i];
    }
}

ma_result chatgui_mp3_peek_stereo(const ma_sound* sound, float* out, ma_uint32 frames) {
    ma_resource_manager_data_stream* stream = mp3_index_stream(sound);
    if (!stream || ma_resource_manager_data_stream_result(stream) != MA_SUCCESS) return MA_INVALID_OPERATION;
    if (ma_resource_manager_data_stream_seek_counter(stream)) return MA_BUSY;
    const ma_uint32 channels = stream->decoder.outputChannels;
    if (stream->decoder.outputFormat != ma_format_f32 || channels < 1 || channels > 2) return MA_FORMAT_NOT_SUPPORTED;

    ma_uint32 copied = ma_min(frames, sound->processingCacheFramesRemaining);
    if (copied) mp3_copy_stereo(out, sound->pProcessingCache, copied, channels);
    ma_bool32 allPagesReady = MA_TRUE;
    for (unsigned i = 0; i < 2 && copied < frames; ++i) {
        const ma_uint32 page = (stream->currentPageIndex + i) & 1;
        // Ресурсный worker больше не трогает опубликованную страницу до следующего unmap/seek.
        if (!ma_atomic_load_32(&stream->isPageValid[page])) { allPagesReady = MA_FALSE; break; }
        const ma_uint32 offset = i ? 0 : stream->relativeCursor;
        const ma_uint32 available = ma_atomic_load_32(&stream->pageFrameCount[page]) - offset;
        const ma_uint32 count = ma_min(frames - copied, available);
        const float* pcm = ma_resource_manager_data_stream_get_page_data_pointer(stream, page, offset);
        mp3_copy_stereo(out + 2 * copied, pcm, count, channels);
        copied += count;
        // Короткая опубликованная страница включает конец файла, следующее содержимое уже не относится к треку.
        if (offset + available < ma_resource_manager_data_stream_get_page_size_in_frames(stream)) break;
    }
    if (copied == frames) return MA_SUCCESS;
    if (!allPagesReady || !ma_atomic_load_32(&stream->isDecoderAtEnd)) return MA_BUSY;
    MA_ZERO_MEMORY(out + 2 * copied, (size_t)(frames - copied) * 2 * sizeof(*out));
    return MA_SUCCESS;
}
