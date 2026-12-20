#include "mp3_listener.h"

#include "debug_config.h"
#include <algorithm>
#include <utility>

namespace Mp3NetworkAudio {
namespace {
constexpr uint64_t LimitClock = UINT64_C(1000000000000000);
constexpr size_t EarlyBlockLimit = 64;
constexpr uint64_t WarmProbeUs = 200000, WarmDurationUs = 2000000, SteadyProbeUs = 1000000, AudioAckUs = 2000000;

void append(std::vector<uint8_t>& bytes, uint64_t value) {
    for (int shift = 56; shift >= 0; shift -= 8) bytes.push_back(uint8_t(value >> shift));
}

std::vector<uint8_t> packet(Command command, uint64_t host, uint64_t client, uint64_t generation) {
    std::vector<uint8_t> bytes;
    bytes.reserve(Header + 16);
    bytes.push_back(command); bytes.push_back(1);
    append(bytes, host); append(bytes, client); append(bytes, generation);
    return bytes;
}
}

uint64_t word(Bytes bytes, size_t offset) {
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i) value = (value << 8) | bytes[offset + i];
    return value;
}

std::optional<Event> readEvent(Bytes bytes) {
    if (bytes.size() <= CHAT_MP3_EVENT_SIZE || bytes.size() > CHAT_MP3_EVENT_SIZE + CHAT_MP3_MAX_PAYLOAD ||
        bytes[0] > CHAT_MP3_REMOTE) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: invalid event bytes=%zu", bytes.size()); return {};
    }
    Event event{static_cast<chat_mp3_lane>(bytes[0]), {}, {}, word(bytes, 65), bytes.subspan(CHAT_MP3_EVENT_SIZE)};
    std::copy_n(bytes.data() + 1, event.group.size(), event.group.begin());
    std::copy_n(bytes.data() + 33, event.peer.size(), event.peer.begin());
    return event;
}

std::optional<PacketHeader> readHeader(Bytes bytes) {
    if (bytes.size() < Header || bytes[1] != 1 || bytes[0] < Hello || bytes[0] > Leave) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: invalid packet header bytes=%zu", bytes.size()); return {};
    }
    PacketHeader header{static_cast<Command>(bytes[0]), word(bytes, 2), word(bytes, 10), word(bytes, 18)};
    if (!header.host || !header.client) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: missing host/client id command=%u", unsigned(header.command)); return {};
    }
    return header;
}

Listener::Listener(Sink& sink, Send send, NewClientId newClientId)
    : m_sink(sink), m_send(std::move(send)), m_newClientId(std::move(newClientId)) {}

bool Listener::start(Target target, uint64_t now) {
    close();
    const auto client = m_newClientId();
    if (!target.session || !client) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 network: cannot start listener host=%llx client=%llx",
                    (unsigned long long)target.session, (unsigned long long)client);
        return false;
    }
    m_target = target; m_client = client; m_lastState = now; m_phase = Phase::Connecting; m_title.clear(); m_probes = Probes(now);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 network: connecting host=%llx client=%llx",
               (unsigned long long)m_target.session, (unsigned long long)m_client);
    probe(m_probes, m_target.session, m_client, m_generation, now);
    return true;
}

void Listener::close() {
    if (!active()) return;
    discardCandidate();
    leave(m_target.session, m_client, m_generation);
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 network: disconnected host=%llx client=%llx",
               (unsigned long long)m_target.session, (unsigned long long)m_client);
    m_target = {}; m_client = 0; m_phase = Phase::Disconnected;
    resetStream();
}

void Listener::resetStream() {
    m_generation = m_origin = m_end = m_anchor = m_lastState = m_applied = 0;
    m_clock = {}; m_clockNext = 0; m_nextClockLog = 0; m_probes = {};
    m_playing = false; m_title.clear(); m_reorder = {};
    m_sink.stop();
}

void Listener::leave(uint64_t session, uint64_t client, uint64_t generation) {
    if (!client) return;
    auto target = m_target; target.session = session;
    if (!m_send(target, packet(Leave, session, client, generation)))
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 network: Leave not queued host=%llx client=%llx",
                    (unsigned long long)session, (unsigned long long)client);
}

void Listener::probe(Probes& probes, uint64_t session, uint64_t client, uint64_t generation, uint64_t now) {
    if (now < probes.nextProbe) return;
    const auto warmEnd = probes.started + WarmDurationUs;
    const auto [phase, interval] = now < warmEnd ? std::pair{probes.started, WarmProbeUs} : std::pair{warmEnd, SteadyProbeUs};
    // Остаёмся на исходной сетке времени, не отправляя пачку за пропущенные интервалы.
    probes.nextProbe = now + interval - (now - phase) % interval;
    const bool audioAck = now >= probes.nextAck;
    if (audioAck) probes.nextAck = now + AudioAckUs - (now - probes.started) % AudioAckUs;
    while (!probes.pending.empty() && now - probes.pending.front() >= ClientTtl) {
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 network: clock probe expired echo_us=%llu", (unsigned long long)probes.pending.front());
        probes.pending.pop_front();
    }
    auto target = m_target; target.session = session;
    const auto ackGeneration = audioAck ? generation : 0; // Нулевое поколение обновляет аренду, но не подтверждает аудио.
    auto bytes = packet(Hello, session, client, ackGeneration);
    append(bytes, now); append(bytes, ackGeneration ? m_sink.nextBlock() : 0);
    if (!m_send(target, bytes)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: Hello not queued host=%llx client=%llx",
                   (unsigned long long)session, (unsigned long long)client);
        return;
    }
    probes.pending.push_back(now);
    DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 network: clock probe sent host=%llx echo_us=%llu audio_ack=%d",
                (unsigned long long)session, (unsigned long long)now, ackGeneration != 0);
}

std::optional<Listener::ClockSample> Listener::Probes::take(uint64_t echo, uint64_t received, uint64_t serverRx, uint64_t serverTx) {
    if (!echo) return {};
    const auto sent = std::find(pending.begin(), pending.end(), echo);
    if (sent == pending.end()) {
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 network: clock reply without pending probe echo_us=%llu", (unsigned long long)echo);
        return {};
    }
    if (received >= echo && received - echo >= ClientTtl) {
        DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 network: clock reply too late echo_us=%llu age_us=%llu",
                    (unsigned long long)echo, (unsigned long long)(received - echo));
        pending.erase(sent);
        return {};
    }
    if (received < echo || !serverRx || serverTx < serverRx || serverTx - serverRx > received - echo) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: invalid clock timestamps sent_us=%llu rx_us=%llu server_rx_us=%llu server_tx_us=%llu",
                   (unsigned long long)echo, (unsigned long long)received, (unsigned long long)serverRx, (unsigned long long)serverTx);
        return {};
    }
    pending.erase(sent);
    const auto rtt = (received - echo) - (serverTx - serverRx);
    return ClockSample{rtt, int64_t(serverTx) - int64_t(received - rtt / 2)};
}

void Listener::updateClock(ClockSample sample, uint64_t received) {
    m_clockSamples[m_clockNext] = sample;
    m_clockNext = (m_clockNext + 1) % ClockWindow;
    m_clock.samples = std::min(m_clock.samples + 1, ClockWindow);
    uint64_t rtt = 0;
    int64_t offset = 0;
    for (size_t i = 0; i < m_clock.samples; ++i) { rtt += m_clockSamples[i].rttUs; offset += m_clockSamples[i].offsetUs; }
    m_clock.rttUs = rtt / m_clock.samples; m_clock.offsetUs = offset / int64_t(m_clock.samples);
    DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 network: clock sample rtt_us=%llu offset_us=%lld",
                (unsigned long long)sample.rttUs, (long long)sample.offsetUs);
    if (received < m_nextClockLog) return;
    m_nextClockLog = received + SteadyProbeUs;
    DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 network: clock host=%llx samples=%zu rtt_us=%llu one_way_us=%llu offset_us=%lld",
                (unsigned long long)m_target.session, m_clock.samples, (unsigned long long)m_clock.rttUs,
                (unsigned long long)m_clock.oneWayUs(), (long long)m_clock.offsetUs);
}

void Listener::discardCandidate() {
    if (!m_candidate) return;
    leave(m_candidate->session, m_candidate->client, 0);
    m_candidate.reset();
}

void Listener::tick(uint64_t now) {
    if (!active()) return;
    if (m_client && now >= m_lastState + PresenceTtl) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: server timed out, waiting for presence host=%llx client=%llx",
                   (unsigned long long)m_target.session, (unsigned long long)m_client);
        leave(m_target.session, m_client, m_generation);
        m_client = 0; m_phase = Phase::Reconnecting;
        resetStream();
    } else if (m_client) probe(m_probes, m_target.session, m_client, m_generation, now);
    if (!m_candidate) return;
    if (now >= m_candidate->seen + PresenceTtl) {
        DEBUG_DEBUG(DEBUG_CATEGORY_MEDIA, "MP3 network: reconnect probe expired host=%llx", (unsigned long long)m_candidate->session);
        discardCandidate();
    } else probe(m_candidate->probes, m_candidate->session, m_candidate->client, 0, now);
}

Listener::Snapshot Listener::snapshot(uint64_t now) {
    uint64_t position = m_origin;
    const auto hostNow = int64_t(now) + m_clock.offsetUs;
    if (m_playing && m_clock.samples && hostNow >= int64_t(m_anchor)) {
        const auto elapsed = uint64_t(hostNow - int64_t(m_anchor));
        position += std::min(m_end - m_origin, elapsed / 1000000 * Rate + elapsed % 1000000 * Rate / 1000000);
    }
    if (m_playing) {
        const auto start = m_sink.activation();
        const bool ready = m_generation && start.generation == m_generation;
        m_phase = ready ? Phase::Listening : Phase::Buffering;
        if (ready && m_applied != m_generation) {
            m_applied = m_generation;
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 network: buffer switched generation=%llu frame=%llu late_us=%llu reserve_ms=%u fade_in=%d",
                       (unsigned long long)m_applied, (unsigned long long)start.frame, (unsigned long long)start.lateUs,
                       start.reserveMs, start.fadeIn);
        }
    }
    return {m_phase, position, m_end, m_generation, m_target.session, m_title};
}

void Listener::presence(const Event& event, uint64_t now) {
    const auto p = event.payload;
    if (p.size() != 8 || !word(p, 0)) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: invalid reconnect presence bytes=%zu", p.size()); return;
    }
    if (event.received > now || now - event.received >= PresenceTtl || (m_candidate && event.received < m_candidate->seen)) return;
    const auto session = word(p, 0);
    if (m_client && session == m_target.session) return;
    if (m_candidate && m_candidate->session == session) { m_candidate->seen = event.received; return; }
    const auto client = m_newClientId();
    if (!client) {
        DEBUG_ERROR(DEBUG_CATEGORY_MEDIA, "MP3 network: no client ID for reconnect host=%llx", (unsigned long long)session); return;
    }
    discardCandidate();
    m_candidate = Candidate{session, client, event.received, Probes(now), {}};
    DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 network: probing reconnect old_host=%llx host=%llx client=%llx",
               (unsigned long long)m_target.session, (unsigned long long)session, (unsigned long long)client);
    probe(m_candidate->probes, session, client, 0, now);
}

void Listener::receive(const Event& event, uint64_t now) {
    if (!active() || event.group != m_target.group || event.peer != m_target.peer) return;
    if (event.lane == CHAT_MP3_PRESENCE) { presence(event, now); return; }
    if (event.lane != CHAT_MP3_CONTROL && event.lane != CHAT_MP3_AUDIO) return;
    const auto header = readHeader(event.payload);
    if (!header) return;
    const bool candidate = m_candidate && header->host == m_candidate->session && header->client == m_candidate->client &&
                           now < m_candidate->seen + PresenceTtl;
    if (!candidate && (!m_client || header->host != m_target.session || header->client != m_client)) return;
    if (event.lane == CHAT_MP3_CONTROL && header->command == State) state(header->generation, event.received, event.payload, candidate);
    else if (event.lane == CHAT_MP3_AUDIO && header->command == Block) block(header->generation, event.payload, candidate);
}

void Listener::state(uint64_t generation, uint64_t received, Bytes p, bool candidate) {
    constexpr size_t Fixed = Header + 59;
    if (!candidate && generation < m_generation) return;
    if (p.size() < Fixed || p.size() > Fixed + 512 || !generation || p[Header] > 1 || p[Header + 1] != 1) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: invalid state bytes=%zu", p.size()); return;
    }
    const auto echo = word(p, Header + 2), serverRx = word(p, Header + 10), serverTx = word(p, Header + 18);
    const auto at = word(p, Header + 26), start = word(p, Header + 34), finish = word(p, Header + 42), first = word(p, Header + 50);
    const uint8_t flags = p[Header + 58];
    const bool playingNow = p[Header] != 0, scheduled = flags & ScheduledStart;
    if (start > finish || finish > LimitFrames || first > LimitFrames / BlockFrames || serverTx > LimitClock ||
        (at > serverTx && (!scheduled || at - serverTx > MaxFutureStartUs)) || (scheduled && (!playingNow || start != 0)) ||
        (flags & ~(ResetBuffer | ScheduledStart))) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: invalid timeline generation=%llu anchor=%llu server_tx=%llu flags=%u",
                   (unsigned long long)generation, (unsigned long long)at, (unsigned long long)serverTx, unsigned(flags)); return;
    }
    auto& probes = candidate ? m_candidate->probes : m_probes;
    const auto sample = probes.take(echo, received, serverRx, serverTx);
    if (candidate) {
        if (!sample) {
            DEBUG_TRACE(DEBUG_CATEGORY_MEDIA, "MP3 network: reconnect State without valid probe host=%llx echo_us=%llu",
                        (unsigned long long)m_candidate->session, (unsigned long long)echo);
            return;
        }
        leave(m_target.session, m_client, m_generation);
        resetStream();
        m_target.session = m_candidate->session; m_client = m_candidate->client; m_probes = std::move(m_candidate->probes);
        m_reorder = std::move(m_candidate->reorder); m_candidate.reset();
        DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 network: reconnected host=%llx client=%llx generation=%llu",
                   (unsigned long long)m_target.session, (unsigned long long)m_client, (unsigned long long)generation);
    }
    if (sample) updateClock(*sample, received);
    m_lastState = std::max(m_lastState, received); m_anchor = at; m_origin = start; m_end = finish;
    const bool restart = generation != m_generation || ((flags & ResetBuffer) && first > m_sink.nextBlock());
    if (restart) {
        m_generation = generation; m_applied = 0;
        const bool blocksMatch = m_reorder.select(generation);
        if (!playingNow) m_sink.stop();
        else if (m_clock.samples) {
            m_sink.begin({generation, start, finish, int64_t(at) - m_clock.offsetUs, PreSkip, scheduled}, first);
            if (blocksMatch) {
                auto& blocks = m_reorder.blocks;
                blocks.erase(blocks.begin(), blocks.lower_bound(first)); flushBlocks();
            }
            DEBUG_INFO(DEBUG_CATEGORY_MEDIA, "MP3 network: new buffer generation=%llu first=%llu frame=%llu",
                       (unsigned long long)generation, (unsigned long long)first, (unsigned long long)start);
        } else m_generation = 0;
    } else if (m_clock.samples) m_sink.align(m_generation, int64_t(at) - m_clock.offsetUs);
    m_playing = playingNow;
    m_phase = playingNow ? Phase::Buffering : Phase::Paused;
    m_title.assign(reinterpret_cast<const char*>(p.data() + Fixed), p.size() - Fixed);
}

void Listener::flushBlocks() {
    auto& blocks = m_reorder.blocks;
    while (true) {
        const auto it = blocks.find(m_sink.nextBlock());
        if (it == blocks.end()) break;
        const auto index = it->first;
        const bool accepted = m_sink.push(m_generation, index, it->second);
        blocks.erase(it);
        if (!accepted) {
            DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: rejected Opus block index=%llu", (unsigned long long)index); break;
        }
    }
}

bool Listener::Reorder::select(uint64_t nextGeneration) {
    if (nextGeneration < generation) return false;
    if (nextGeneration > generation) { generation = nextGeneration; blocks.clear(); }
    return true;
}

void Listener::block(uint64_t generation, Bytes p, bool candidate) {
    if (!candidate && generation < m_generation) return;
    if (!generation || p.size() <= Header + 8) {
        DEBUG_WARN(DEBUG_CATEGORY_MEDIA, "MP3 network: invalid audio block bytes=%zu", p.size()); return;
    }
    const auto index = word(p, Header);
    auto& reorder = candidate ? m_candidate->reorder : m_reorder;
    if (!reorder.select(generation)) return;
    if (candidate || generation > m_generation || !m_clock.samples) {
        if (reorder.blocks.size() < EarlyBlockLimit) reorder.blocks.try_emplace(index, p.begin() + Header + 8, p.end());
        return;
    }
    const auto next = m_sink.nextBlock();
    if (!m_playing || index < next || index - next > 220) return;
    reorder.blocks.try_emplace(index, p.begin() + Header + 8, p.end());
    flushBlocks();
}
}
