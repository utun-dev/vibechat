#include "tx_sender.h"
#include "engine.h"

namespace rtla {

TxSender::TxSender() : m_engine(std::make_unique<Engine>()) {}
TxSender::~TxSender() = default;

std::string TxSender::start(const TxConfig& tx, unsigned rate, unsigned channels, unsigned blockFrames) {
    stop();
    auto reject = [](const std::string& error) { log("WARN", "TX start rejected: %s", error.c_str()); return error; };
    if (rateIndex(rate) < 0 || !channels || channels > maxChannels || !blockFrames || blockFrames > 65536)
        return reject("Unsupported TX PCM layout");
    if (tx.packetFrames > maxSamples) return reject("Invalid TX packet size");
    Config cfg;
    cfg.listen = {};
    cfg.passthru = false;
    cfg.to = tx.to;
    cfg.name = tx.name;
    cfg.frames = uint16_t(tx.packetFrames);
    cfg.float32 = tx.float32;
    cfg.redundant = tx.redundant;
    if (!cfg.to[0].port && !cfg.to[1].port && !cfg.to[2].port) return reject("Enter an RTLA destination");
    const auto error = validate(cfg, channels);
    if (!error.empty()) return reject(error);
    const auto setError = m_engine->setConfig(cfg, false);
    if (!setError.empty()) return setError;
    if (!m_engine->startImpl(rate, channels, blockFrames, true)) return "Could not start RTLA worker";
    m_blockFrames = blockFrames;
    return {};
}

void TxSender::stop() {
    m_blockFrames = 0;
    m_engine->stop();
}

TxStatus TxSender::status() const { return m_engine->txStatus(); }

TxSubmit TxSender::submit(const float* pcm, unsigned frames) noexcept {
    if (!m_blockFrames) return TxSubmit::notReady;
    if (!pcm || !frames || frames > m_blockFrames) return TxSubmit::invalid;
    return m_engine->enqueueTx(pcm, frames);
}

} // namespace rtla
