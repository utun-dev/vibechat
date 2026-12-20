/* Деревья независимы по полосам. На старте соседние полосы с одинаковой
 * доступностью идут парой. Перенос всегда проверяется по каждой отдельно. */
#include <limits.h>
#include <string.h>
#include "media_plan.h"
#include "media_trace.h"
#include "media_delivery.h"

static uint16_t elapsed_ms(uint64_t now, uint64_t since) {
    uint64_t ms = (now-since)/10;
    return ms > UINT16_MAX ? UINT16_MAX : (uint16_t)ms;
}

int md_plan_observe(struct md_plan_watch* w, unsigned lane, unsigned ready, unsigned acked,
                    uint64_t now, struct media_plan_lag* lag) {
    if (ready <= acked) {
        *w = (struct md_plan_watch){0};
        return 0;
    }
    unsigned gap = ready-acked;
    // Пропуск среза нельзя принимать за простой выдачи.
    if (!w->sampled || now <= w->sampled || now-w->sampled > 15000 || acked < w->acked) {
        *w = (struct md_plan_watch){.idle=now,.sampled=now,.gap=gap,.acked=acked};
        return 0;
    }
    if (acked != w->acked) w->idle = now;
    if (gap > w->gap) {
        if (!w->increases) { w->rising = w->sampled; w->baseline = w->gap; }
        w->increases++;
    } else {
        w->increases = 0;
        w->rising = w->sampled;
        w->baseline = gap;
    }
    w->gap = gap;
    w->acked = acked;
    w->sampled = now;
    int growing = w->increases >= 2 && gap >= 4 && now-w->rising >= 10000;
    if (!growing && now-w->idle < MEDIA_DL_STALL_TIMEOUT_TB) return 0;
    *lag = (struct media_plan_lag){.mask=1u<<lane,.ready=ready,.acked=acked,.growth=gap-w->baseline,
                                   .span_ms=elapsed_ms(now,w->rising),.idle_ms=elapsed_ms(now,w->idle)};
    return 1;
}

int md_plan_prefer(const uint8_t media[16], const uint8_t key[32], const uint8_t* best) {
    if (!best) return 1;
    for (unsigned i = 0; i < 32; i++) {
        if (key[i] == best[i]) continue;
        return (key[i]^media[i%16]) < (best[i]^media[i%16]);
    }
    return 0;
}

static int fresh(const struct md_tree_peer* p, uint64_t now) {
    return p->updated && !p->status.leave && now < p->updated+MD_TREE_STALE;
}

static unsigned parent(const struct md_tree* t, const uint8_t tag[8]) {
    if (!memcmp(tag,(uint8_t[8]){0},8)) return 0;
    unsigned match = 0;
    for (unsigned i = 0; i < t->count; i++) {
        if (memcmp(t->peers[i].key,tag,8)) continue;
        if (match) return 0;
        match = i+1;
    }
    return match;
}

int md_tree_report(struct md_tree* t, const uint8_t key[32], const struct media_plan_status* s, uint64_t now) {
    unsigned i = 0;
    while (i < t->count && memcmp(key,t->peers[i].key,32)) i++;
    if (i == MD_TREE_LIMIT) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA,"media plan full block=%u, local search",s->key.chunk);
        return -1;
    }
    struct md_tree_peer* p = t->peers+i;
    if (i == t->count) {
        if (s->leave) return 0;
        t->count++;
        memcpy(p->key,key,32);
    } else if (p->status.session == s->session ? s->serial <= p->status.serial :
               (s->session < p->status.session && now < p->updated+MD_TREE_STALE)) return 0;
    if (p->status.session != s->session) {
        memset(p->assigned,0,sizeof(p->assigned));
        memset(p->retry,0,sizeof(p->retry));
        p->replied = 0;
    }
    for (unsigned j = 0; j < MEDIA_LANES; j++) {
        unsigned bit = 1u<<j;
        if ((s->want & bit) && !(p->status.want & bit) && p->status.session == s->session) {
            unsigned prev = parent(t,p->status.parent[j]);
            if (prev) {
                p->rejected[j] = prev;
                p->retry[j] = now+MD_TREE_LEASE;
            }
        }
        if (((s->root & bit) && !(s->repair & bit)) ||
            (p->assigned[j] && !memcmp(t->peers[p->assigned[j]-1].key,s->parent[j],8)))
            p->assigned[j] = 0;
    }
    p->status = *s;
    p->updated = t->touched = now;
    return 1;
}

/* Любой путь назад запрещает ребро, в том числе через незавершённую
 * замену. При поиске глубины считаем длиннейший путь до действующего корня. */
static int depth(const struct md_tree* t, unsigned src, unsigned dst, unsigned lane, int memo[], uint64_t now) {
    if (src == dst) return -1;
    if (memo[src]) return memo[src];
    const struct md_tree_peer* p = t->peers+src;
    memo[src] = -1;
    if (!fresh(p,now)) return -1;
    if (p->status.complete || (p->status.root & (1u<<lane))) return memo[src] = 1;
    int longest = 0;
    unsigned paths[2] = {p->assigned[lane],p->actual[lane]};
    for (unsigned k = 0; k < 2; k++) {
        if (!paths[k]) continue;
        int n = depth(t,paths[k]-1,dst,lane,memo,now);
        if (n < 0) return -1;
        if (n > longest) longest = n;
    }
    if (!longest && !p->status.parts[lane]) return -1;
    return memo[src] = longest ? longest+1 : MD_TREE_LIMIT;
}

/* Учитываем реальную и временную выдачу один раз на пару узлов.
 * Отдельно ограничиваем число потребителей одной полосы. */
static void account(struct md_tree* t, unsigned dst, unsigned src, unsigned mask, int proposed) {
    struct md_tree_peer* q = t->peers+dst;
    struct md_tree_peer* p = t->peers+src;
    int known = 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        if (q->actual[i] == src+1 || q->assigned[i] == src+1) known = 1;
        if (mask & (1u<<i)) p->load[i]++;
    }
    if (!known) {
        p->clients++;
        if (proposed) p->pending++;
    }
}

/* При заполненных входах новый поставщик допустим, только если замена
 * освобождает старую пару. Окончательная проверка UUID остаётся у получателя. */
static int new_input(const struct media_plan_status* s, unsigned mask, int repair) {
    if (!s->rx_full) return 1;
    if (!repair) return 0;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        if (!(mask & (1u<<i))) continue;
        for (unsigned j = 0; j < MEDIA_LANES; j++)
            if ((s->reserved & ~mask & (1u<<j)) && !memcmp(s->parent[i],s->parent[j],8)) return 0;
    }
    return 1;
}

static int choose(struct md_tree* t, unsigned dst, unsigned mask, int repair, uint64_t now) {
    const struct md_tree_peer* q = t->peers+dst;
    int room = new_input(&q->status,mask,repair);
    int best = -1;
    uint64_t score = UINT64_MAX;
    int path[2][MD_TREE_LIMIT] = {{0}};
    for (unsigned j = 0; j < t->count; j++) {
        unsigned src = (t->turn+j)%t->count;
        const struct md_tree_peer* p = t->peers+src;
        const struct media_plan_status* s = &p->status;
        if (src == dst || !fresh(p,now) || (mask & (s->twice | s->blocked | s->repair))) continue;
        int reuse = 0;
        for (unsigned k = 0; k < MEDIA_LANES; k++)
            if (q->actual[k] == src+1 || q->assigned[k] == src+1) reuse = 1;
        if (!reuse && (!room || s->free_slots <= p->pending)) continue;
        unsigned height = 0, load = 0, lead = UINT_MAX, rate = UINT_MAX;
        int eligible = 1;
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            if (!(mask & (1u<<i))) continue;
            unsigned n = p->load[i];
            if (!n && (s->used & (1u<<i))) n = 1;
            if (n >= 2 || q->actual[i] == src+1 || (q->rejected[i] == src+1 && now < q->retry[i])) {
                eligible = 0; break;
            }
            unsigned ahead = s->parts[i] > q->status.parts[i] ? s->parts[i]-q->status.parts[i] : 0;
            if (!ahead && (repair || q->status.parts[i] || (!p->assigned[i] && !p->actual[i] && !(s->root & (1u<<i))))) {
                eligible = 0; break;
            }
            int h = depth(t,src,dst,i,path[i%2],now);
            if (h < 0 || (!ahead && h >= MD_TREE_LIMIT)) { eligible = 0; break; }
            if ((unsigned)h > height) height = h;
            if (ahead < lead) lead = ahead;
            if (s->rate[i] < rate) rate = s->rate[i];
            if (n > load) load = n;
        }
        if (!eligible) continue;
        // При одинаковой глубине добавляем полосы к уже выбранной паре.
        // Ремонт по-прежнему выбирает максимальный запас готовых частей.
        uint64_t quality = ((uint64_t)(65535-lead)<<16) | (65535-rate);
        uint64_t cost = repair ? (quality<<16) | (load<<12) | p->clients :
            ((uint64_t)height<<48) | ((uint64_t)!reuse<<47) | ((uint64_t)p->clients<<36) | ((uint64_t)load<<32) | quality;
        // Сигнал не отменяет связи и не лишает единственного пути.
        if (p->slow & mask) cost |= UINT64_C(1)<<63;
        if (cost < score) { score = cost; best = (int)src; }
    }
    return best;
}

static unsigned assign(struct md_tree* t, unsigned dst, unsigned mask, int repair, uint64_t now) {
    int src = choose(t,dst,mask,repair,now);
    if (src < 0) return 0;
    struct md_tree_peer* q = t->peers+dst;
    account(t,dst,src,mask,1);
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        if (!(mask & (1u<<i))) continue;
        q->assigned[i] = src+1;
        q->until[i] = 0;
    }
    t->turn = src+1;
    return mask;
}

/* Дерево уже рассчитано целиком. В сеть выпускаем следующие два перехода
 * от подтверждённого резерва. Дальние связи подготовятся на следующем GRANTED.
 * Это оставляет дорогу первым подключениям через общий выход суперузла. */
static void announce(struct md_tree* t, struct md_tree_peer* q) {
    struct media_pkt_plan* out = &q->out;
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        unsigned src = q->assigned[i], bit = 1u<<i;
        if (!src || q->until[i]) continue;
        const struct md_tree_peer* p = t->peers+src-1;
        if (!p->status.parts[i] && !(p->status.reserved & bit)) {
            unsigned parent_id = p->actual[i] ? p->actual[i] : p->assigned[i];
            if (!parent_id || !(t->peers[parent_id-1].status.reserved & bit)) continue;
        }
        unsigned j = 0;
        while (j < out->count && memcmp(out->edges[j].peer,p->key,32)) j++;
        if (j == MEDIA_QUERY_MAX_HOLDERS) continue;
        if (j == out->count) {
            out->count++;
            memcpy(out->edges[j].peer,p->key,32);
        }
        out->edges[j].lanes |= bit;
        out->edges[j].repair |= bit & q->status.repair;
        // Повторный обход дерева не продлевает спрос из старого снимка.
        q->until[i] = q->updated+MD_TREE_LEASE;
    }
}

/* Только автор может продолжить самый длинный префикс, если до конца
 * полосы ещё далеко, а последнего резерва у автора уже нет. Предложение
 * само по себе корнем не считается. Ждём обычный отчёт о GRANTED. */
static void reseed(struct md_tree* t, uint64_t now) {
    unsigned root = 0, need = 0, best[MEDIA_LANES] = {0};
    for (unsigned j = 0; j < t->count; j++) {
        const struct md_tree_peer* p = t->peers+j;
        if (!fresh(p,now)) continue;
        root |= p->status.root;
        need |= p->status.want;
        for (unsigned i = 0; i < MEDIA_LANES; i++)
            if (best[i] < p->status.parts[i]) best[i] = p->status.parts[i];
    }
    for (unsigned i = 0; i < MEDIA_LANES; i++) {
        unsigned bit = 1u<<i;
        // На старте даём отработать CHECK. При исчезновении уже известного
        // корня можно назначать замену на том же снимке.
        if (root & bit) t->seed_after[i] = now;
        else if (!t->seed_after[i]) t->seed_after[i] = now+MD_TREE_LEASE;
        if (now < t->seed_after[i] || best[i]*MEDIA_PIECE_BYTES >= md_lane_size(t->key.size,i)) need &= ~bit;
    }
    need &= ~root;
    for (unsigned i = 0; i < MEDIA_LANES && need; i++) {
        unsigned bit = 1u<<i;
        if (!(need & bit)) continue;
        for (unsigned step = 0; step < t->count; step++) {
            unsigned j = (t->seed_next[i]+step)%t->count;
            struct md_tree_peer* p = t->peers+j;
            const struct media_plan_status* s = &p->status;
            if (!fresh(p,now) || now >= p->updated+MD_TREE_LEASE || s->complete || (s->rx_full && !s->root) ||
                !(s->want & bit) || p->assigned[i] || s->parts[i] < best[i] || p->out.count) continue;
            unsigned mask = bit, other = i^1;
            if ((need & s->want & (1u<<other)) && !p->assigned[other] && s->parts[other] == best[other]) mask |= 1u<<other;
            p->out.edges[p->out.count++].lanes = mask;
            for (unsigned k = 0; k < MEDIA_LANES; k++) {
                if (!(mask & (1u<<k))) continue;
                t->seed_after[k] = now+MD_TREE_LEASE;
                t->seed_next[k] = j+1;
            }
            need &= ~mask;
            MD_SEARCH(t->key.media,t->key.chunk,"plan_reseed","receiver=%s mask=%u root=%u lane=%u parts=%u reuse=%u",
                      sc_public_key_hex(p->key,(char[65]){0}),mask,root,i,best[i],!!s->root);
            break;
        }
    }
}

void md_tree_build(struct md_tree* t, uint64_t now) {
    for (unsigned j = 0; j < t->count; j++) {
        struct md_tree_peer* p = t->peers+j;
        p->clients = p->pending = 0;
        p->slow = 0;
        memset(p->load,0,sizeof(p->load));
        memset(&p->out,0,sizeof(p->out));
        p->out.key = t->key;
        p->out.subcmd = MEDIA_SUBCMD_PLAN;
        p->out.session = p->status.session;
        p->out.report = p->status.serial;
    }
    // Обе стороны должны указывать друг на друга. После смены входа
    // или продвижения получателя старое предупреждение теряет смысл.
    for (unsigned j = 0; j < t->count; j++) {
        const struct md_tree_peer* p = t->peers+j;
        const struct media_plan_lag* lag = &p->status.lag;
        if (!lag->mask || !fresh(p,now) || now >= p->updated+MD_TREE_LEASE) continue;
        unsigned id = parent(t,lag->child);
        if (!id || id == j+1) continue;
        struct md_tree_peer* child = t->peers+id-1;
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            unsigned bit = 1u<<i;
            if (!(lag->mask & child->status.reserved & bit) || child->status.parts[i] > lag->acked ||
                parent(t,child->status.parent[i]) != j+1) continue;
            child->slow |= bit;
        }
    }
    for (unsigned j = 0; j < t->count; j++) {
        struct md_tree_peer* p = t->peers+j;
        uint8_t planned[MEDIA_LANES];
        memcpy(planned,p->assigned,sizeof(planned));
        memset(p->assigned,0,sizeof(p->assigned));
        memset(p->actual,0,sizeof(p->actual));
        if (!fresh(p,now)) continue;
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            unsigned a = parent(t,p->status.parent[i]);
            if (!a || a == j+1 || (p->status.root & (1u<<i))) continue;
            account(t,j,a-1,1u<<i,!(p->status.reserved & (1u<<i)));
            p->actual[i] = a;
        }
        for (unsigned i = 0; i < MEDIA_LANES; i++) {
            unsigned a = planned[i];
            if (!a || !p->until[i] || a == p->actual[i] || !fresh(t->peers+a-1,now) ||
                !((p->status.want | p->status.repair) & (1u<<i))) continue;
            if (now >= p->until[i]) {
                p->rejected[i] = a;
                p->retry[i] = now+MD_TREE_LEASE;
                continue;
            }
            account(t,j,a-1,1u<<i,1);
            p->assigned[i] = a;
        }
    }
    // Один обход на каждую пару. Внутри раунда первым обслуживаем
    // тех, у кого пока нет ни одного входа. За проход даём одну пару.
    for (unsigned pass = 0; pass < MEDIA_LANES; pass++) {
        unsigned changed = 0;
        for (unsigned step = 0; step < 3; step++) {
            for (unsigned j = 0; j < t->count; j++) {
                struct md_tree_peer* p = t->peers+j;
                // Реальные входы нужны для проверки циклов дольше, чем заявка на новую пару.
                if (!fresh(p,now) || p->status.complete || now >= p->updated+MD_TREE_LEASE) continue;
                unsigned live = p->status.root, pending = 0;
                for (unsigned i = 0; i < MEDIA_LANES; i++) {
                    if (p->actual[i]) live |= 1u<<i;
                    if (p->assigned[i]) pending |= 1u<<i;
                }
                int repair = step == 0;
                if (!repair && step != (live || pending ? 2u : 1u)) continue;
                unsigned need = (repair ? p->status.repair : p->status.want & ~live) & ~pending;
                for (unsigned k = 0; k < MEDIA_LANES && need; k+=2) {
                    unsigned lane = (k + 2*(j+pass))%MEDIA_LANES;
                    unsigned mask = need & (3u<<lane);
                    if (!mask) continue;
                    unsigned selected = 0;
                    int pair = mask == (3u<<lane) && p->status.rx_full &&
                        !memcmp(p->status.parent[lane],p->status.parent[lane+1],8);
                    if (!repair || pair) selected = assign(t,j,mask,repair,now);
                    if (!selected && (repair || mask == (3u<<lane))) {
                        for (unsigned i = lane; i < lane+2 && !selected; i++)
                            if (mask & (1u<<i)) selected = assign(t,j,1u<<i,repair,now);
                    }
                    if (selected) { changed++; break; }
                }
            }
        }
        if (!changed) break;
    }
    reseed(t,now);
    for (unsigned j = 0; j < t->count; j++) announce(t,t->peers+j);
}
