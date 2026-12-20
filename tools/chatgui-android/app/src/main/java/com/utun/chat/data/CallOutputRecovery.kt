package com.utun.chat.data

/** Политика playback worker. Android может сразу дать SHARED на запрос EXCLUSIVE.
 * Сравниваем запросы, чтобы такой ответ не запускал бесконечные повторные открытия. */
internal class CallOutputRecovery {
    var deviceId = Int.MIN_VALUE
        private set
    var exclusive = false
        private set
    var failures = 0
        private set

    /** Новый маршрут или режим доступа разрешает заново попробовать быстрый выход. */
    fun route(id: Int, requestExclusive: Boolean = false): Boolean {
        if (id == deviceId && exclusive == requestExclusive) return false
        deviceId = id
        exclusive = requestExclusive
        failures = 0
        return true
    }

    /** Сначала пробуем общий AAudio после потери монопольного, затем AudioTrack. */
    fun failed(): Boolean { failures++; return failures <= 2 }
    val tryFast get() = failures == 0 || (exclusive && failures == 1)
    val tryExclusive get() = exclusive && failures == 0
}

/** Перевод локальных позиций выхода в общую шкалу принятых PCM-сэмплов 48 кГц.
 * Playback worker меняет состояние; reporter читает timestamp, а reopen/reset согласованы с ним через trackLock.
 * При reopen старый аппаратный остаток считается пройденным: base=written, новая локальная позиция=0.
 * Незаписанный остаток текущего блока остаётся у worker, native JB и общий written не сбрасываются. */
internal class CallOutputPosition {
    var base = 0L
        private set
    private var head = CallPlaybackHead()

    /** Новый запуск: обнулить base и проверку head. */
    fun reset() { base = 0; head = CallPlaybackHead() }

    /** Замена выхода: written — общий счётчик принятых сэмплов, не меньше прежнего base. */
    fun reopen(written: Long) {
        require(written >= base)
        base = written
        head = CallPlaybackHead()
    }

    /** raw — unsigned 32-bit head нового выхода; null при регрессии/выходе за его принятый PCM. */
    fun played(raw: Int, written: Long): Long? = head.update(raw, written - base)?.let { base + it }
    /** Развернуть локальный timestamp относительно written и добавить base; -1 при отрицательной позиции.
     * Это перевод шкалы: возраст/поколение/допустимость аппаратного якоря проверяет CallPlaybackClock. */
    fun timestamp(local: Long, written: Long): Long {
        if (local < 0) return -1
        var extended = local
        if (local <= 0xffffffffL) {
            extended = ((written - base) and -0x100000000L) or local
            if (extended > written - base) extended -= 0x100000000L
        }
        return if (extended < 0) -1 else base + extended
    }
}
