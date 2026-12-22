#include "radio_udp.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <vector>

#include "log.h"
#include "phy.h"
#include "pvdx_profile.h"

namespace stack {

RadioUdpLink::RadioUdpLink(Endpoint& ground, Options options)
    : m_ground(ground), m_options(std::move(options)), m_rng(m_options.lossSeed) {
    m_ground.connect([this](const uint8_t* frame, size_t length) { transmit(frame, length); });
}

RadioUdpLink::~RadioUdpLink() {
    stop();
}

bool RadioUdpLink::start() {
    m_txSocket = socket(AF_INET, SOCK_DGRAM, 0);
    m_rxSocket = socket(AF_INET, SOCK_DGRAM, 0);
    if (m_txSocket < 0 || m_rxSocket < 0) {
        Log::line("radio", std::string("socket failed: ") + std::strerror(errno));
        return false;
    }

    m_flowgraph.sin_family = AF_INET;
    m_flowgraph.sin_port = htons(m_options.txPort);
    if (inet_pton(AF_INET, m_options.flowgraphHost.c_str(), &m_flowgraph.sin_addr) != 1) {
        Log::line("radio", "bad flowgraph address " + m_options.flowgraphHost);
        return false;
    }

    int reuse = 1;
    setsockopt(m_rxSocket, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    timeval timeout{0, 200 * 1000}; // So the receive thread notices stop()
    setsockopt(m_rxSocket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));

    sockaddr_in local{};
    local.sin_family = AF_INET;
    if (inet_pton(AF_INET, m_options.bindAddress.c_str(), &local.sin_addr) != 1) {
        Log::line("radio", "bad bind address " + m_options.bindAddress);
        return false;
    }
    local.sin_port = htons(m_options.rxPort);
    if (bind(m_rxSocket, reinterpret_cast<sockaddr*>(&local), sizeof(local)) < 0) {
        Log::line("radio", "could not bind UDP port " + std::to_string(m_options.rxPort) + ": " + std::strerror(errno));
        return false;
    }

    m_running = true;
    m_rxThread = std::thread(&RadioUdpLink::receiveLoop, this);
    Log::line("radio", "bursts to " + m_options.flowgraphHost + ":" + std::to_string(m_options.txPort) +
                           ", captures from port " + std::to_string(m_options.rxPort));
    return true;
}

void RadioUdpLink::stop() {
    if (m_running.exchange(false) && m_rxThread.joinable()) {
        m_rxThread.join();
    }
    if (m_txSocket >= 0) {
        close(m_txSocket);
        m_txSocket = -1;
    }
    if (m_rxSocket >= 0) {
        close(m_rxSocket);
        m_rxSocket = -1;
    }
}

RadioUdpLink::Stats RadioUdpLink::stats() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_stats;
}

void RadioUdpLink::transmit(const uint8_t* frame, size_t length) {
    // Simulated corruption flips a frame bit before coding: an error the satellite's FEC decoder didn't correct
    std::vector<uint8_t> copy(frame, frame + length);
    bool corrupted = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (length > 0 && chance(m_options.uplinkCorruptRate)) {
            flipBit(copy.data(), 0, length);
            corrupted = true;
        }
    }
    std::string why;
    auto burst = encodeUplinkBurst(copy.data(), length, m_options.extraPreamble, &why);
    if (!burst || m_txSocket < 0) {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stats.framesRefused++;
        Log::line("radio", burst ? "frame dropped: radio link not started" : "frame dropped: " + why);
        return;
    }

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (chance(m_options.uplinkDropRate)) {
            m_stats.uplinkDropped++;
            Log::line("radio", "uplink burst dropped (simulated loss)");
            return;
        }
        if (corrupted) {
            m_stats.uplinkCorrupted++;
            Log::line("radio", "uplink burst corrupted (simulated loss)");
        }
    }

    ssize_t sent = sendto(m_txSocket, burst->data(), burst->size(), 0, reinterpret_cast<const sockaddr*>(&m_flowgraph),
                          sizeof(m_flowgraph));

    std::lock_guard<std::mutex> lock(m_mutex);
    if (sent != static_cast<ssize_t>(burst->size())) {
        m_stats.framesRefused++;
        Log::line("radio", std::string("sendto failed: ") + std::strerror(errno));
    } else {
        m_stats.burstsSent++;
    }
}

void RadioUdpLink::receiveLoop() {
    std::vector<uint8_t> buffer(65536);
    while (m_running) {
        ssize_t n = recv(m_rxSocket, buffer.data(), buffer.size(), 0);
        if (n <= 0) {
            continue; // Timeout, or the socket closed
        }
        std::string why;
        auto frame = decodeAfterSfd(buffer.data(), static_cast<size_t>(n), &why);
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stats.captures++;
            if (!frame) {
                m_stats.decodeFailures++;
            }
        }
        if (!frame) {
            Log::line("radio", "capture of " + std::to_string(n) + " octets dropped: " + why);
            continue;
        }
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (chance(m_options.downlinkDropRate)) {
                m_stats.downlinkDropped++;
                Log::line("radio", "downlink frame dropped (simulated loss)");
                continue;
            }
            if (chance(m_options.downlinkCorruptRate) && !frame->empty()) {
                flipBit(frame->data(), 0, frame->size());
                m_stats.downlinkCorrupted++;
                Log::line("radio", "downlink frame corrupted (simulated loss)");
            }
        }
        m_ground.receiveFrame(frame->data(), frame->size()); // Endpoint and USLP check SCID, VC and FECF
    }
}

bool RadioUdpLink::chance(double rate) {
    if (rate <= 0.0) {
        return false;
    }
    std::uniform_real_distribution<double> draw(0.0, 1.0);
    return draw(m_rng) < rate;
}

void RadioUdpLink::flipBit(uint8_t* data, size_t begin, size_t end) {
    std::uniform_int_distribution<size_t> bit(begin * 8, end * 8 - 1);
    const size_t b = bit(m_rng);
    data[b / 8] ^= static_cast<uint8_t>(1u << (b % 8));
}

} // namespace stack
