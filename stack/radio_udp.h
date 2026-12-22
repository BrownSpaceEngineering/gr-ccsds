#pragma once

// The ground station's side of the radio: UDP to and from the GNU Radio flowgraph
// (gr-ccsds/USLP/GNURadioFiles/pvdx_trx.py), which drives one HackRF.
//
//   stack -> flowgraph, txPort (default 5000): one datagram is one whole burst (preamble,
//            SFD, randomized frame padded to 512 octets), ready to modulate as is.
//   flowgraph -> stack, rxPort (default 5001): one datagram holds the octets that followed
//            one detected SFD (pvdx_trx.py sends a fixed count). The stack derandomizes
//            them and cuts the frame to the length in its USLP header.

#include <atomic>
#include <cstdint>
#include <mutex>
#include <random>
#include <string>
#include <thread>

#include <netinet/in.h>

#include "endpoint.h"

namespace stack {

class RadioUdpLink {
public:
    struct Options {
        std::string flowgraphHost = "127.0.0.1";
        uint16_t txPort = 5000;
        uint16_t rxPort = 5001;
        // Address the capture socket listens on. Loopback by default, so that no other host
        // can inject frames into the ground station.
        std::string bindAddress = "127.0.0.1";
        // 0x55 octets added before the standard 8-octet preamble of each uplink burst. 56
        // makes about 10 ms at 50 kb/s, time for the satellite radio to re-arm between bursts.
        size_t extraPreamble = 56;
        // Simulated loss, for testing the link layers over the real radio (pvdx_ground --drop-rate and friends): the
        // chance that an uplink burst is never sent, or goes out with one bit of its frame flipped, and the chance
        // that a decoded downlink frame is thrown away, or has one bit flipped (its FECF then fails). 0 is none.
        double uplinkDropRate = 0.0;
        double uplinkCorruptRate = 0.0;
        double downlinkDropRate = 0.0;
        double downlinkCorruptRate = 0.0;
        uint32_t lossSeed = 1;
    };

    struct Stats {
        unsigned burstsSent = 0;
        unsigned framesRefused = 0; // Over the 512-octet uplink length, or the send failed
        unsigned captures = 0;      // Datagrams from the flowgraph
        unsigned decodeFailures = 0;
        unsigned uplinkDropped = 0; // By the simulated loss above
        unsigned uplinkCorrupted = 0;
        unsigned downlinkDropped = 0;
        unsigned downlinkCorrupted = 0;
    };

    RadioUdpLink(Endpoint& ground, Options options);
    ~RadioUdpLink();

    // Opens the sockets and starts the receive thread. Returns false and logs if a socket fails.
    bool start();
    void stop();

    Stats stats() const;

private:
    void transmit(const uint8_t* frame, size_t length);
    void receiveLoop();

    Endpoint& m_ground;
    Options m_options;
    int m_txSocket = -1;
    sockaddr_in m_flowgraph{}; // Where bursts go, resolved once in start()
    int m_rxSocket = -1;
    std::atomic<bool> m_running{false};
    std::thread m_rxThread;

    // Flips one random bit of octets [begin, end) of data. Caller holds m_mutex
    void flipBit(uint8_t* data, size_t begin, size_t end);
    bool chance(double rate); // Caller holds m_mutex

    mutable std::mutex m_mutex;
    Stats m_stats;
    std::mt19937 m_rng;
};

} // namespace stack
