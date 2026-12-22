#pragma once

// One PVDX endpoint: the ground station or the simulated satellite. It owns:
//   - a USLP instance with variable-length frames on VCs 0-5 (one SPP packet per frame)
//   - an SppLink for the PVDX packet layout
//   - a Pusp state machine, which decides when CFDP PDUs may go out
//   - a CFDP Class 2 sender and receiver from ../cfdp, each on its own thread
//
// Send path: CFDP engine -> CfdpPort -> SPP (APID 0x02) -> outbound queue -> (our turn) -> USLP -> frame out
// Receive path: frame in -> USLP -> SPP -> APID 0x02: CFDP sender or receiver by the direction bit
//                                       -> APID 0x03: Pusp

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <common/uslp.h>

#include "cfdp_transport.h"
#include "pusp.h"
#include "spp_link.h"

extern "C" {
#include "cfdp_class2.h"
}

namespace stack {

// The USLP configuration of a PVDX endpoint: variable-length frames on VCs 0-5, SCID 0x0001,
// CRC-32 FECF, no loopback, no GNU Radio socket, no debug files. USLP refuses frames longer
// than maxFrameLength.
USLPConfig makePvdxUslpConfig(const std::string& name, uint16_t maxFrameLength);

class Endpoint {
public:
    enum class Role { Ground, Satellite };

    // The SPP rules of each side: type, callsigns, and whether a secondary header is required
    static SppLink::Config sppConfig(Role role);

    Endpoint(Role role, std::string name);
    ~Endpoint();

    Endpoint(const Endpoint&) = delete;
    Endpoint& operator=(const Endpoint&) = delete;

    // Where this endpoint's serialized frames go (set by the Link before start())
    void connect(std::function<void(const uint8_t* frame, size_t length)> frameOut);

    // One frame from the link, after derandomizing
    void receiveFrame(const uint8_t* frame, size_t length);

    void start();
    void stop();

    Pusp& pusp() { return *m_pusp; }
    uint32_t entityId() const;

    // Starts a CFDP Class 2 transaction that sends src to the peer, which writes it to dst.
    // vcid is the VC every PDU of this transaction goes out on.
    void sendFile(const std::string& src, const std::string& dst, uint32_t sequenceNumber, uint8_t vcid);

    // Starts a CFDP Class 2 receiver for the next transaction from the peer
    void receiveFile();

    // Received files are written here. Only the base name of the name in the Metadata is
    // used, so the peer cannot write outside this directory. The flight sends empty names
    // (cfdp_task.c), so an empty name becomes received_<source entity>_<sequence>.bin.
    void setReceiveDirectory(const std::string& dir);

    // Ends a running receiver early (its result becomes CFDP_ERR_TRANSPORT)
    void cancelReceive() { m_receiverPort.close(); }

    // Sends one PUSP directive now, outside the PUSP state machine (uplink-only test)
    void sendDirective(uint8_t directive) { sendPusp(directive, 0); }

    // Sends one telemetry beacon packet now (VC 2, APID 0x04), outside PUSP, as the satellite
    // does while no link is open. For the simulated satellite.
    bool sendTelemetry(const std::vector<uint8_t>& data);

    struct Result {
        bool done = false;
        cfdp_status_t status = CFDP_OK;
        std::string fileName; // Receiver: where the file was written
        uint32_t fileSize = 0;
        // Sender: what the peer's Finished PDU said. A Finished with delivery INCOMPLETE still
        // ends the transaction with CFDP_OK, so check finishedDelivery for whether the file arrived.
        bool finishedReceived = false;
        cfdp_condition_code_t finishedCondition = CFDP_COND_NO_ERROR;
        cfdp_delivery_code_t finishedDelivery = CFDP_DELIVERY_COMPLETE;
    };
    // Wait for the sender or receiver thread. Returns false on timeout.
    bool waitSender(std::chrono::milliseconds timeout, Result* out);
    bool waitReceiver(std::chrono::milliseconds timeout, Result* out);

    // Called on the receive thread for every telemetry beacon packet (VC 2, APID 0x04), with the
    // satellite time and boot time from its secondary header and its user data. Set before start().
    using TelemetrySink =
        std::function<void(uint32_t satelliteTime, uint32_t bootTime, const std::vector<uint8_t>& data)>;
    void onTelemetry(TelemetrySink sink) { m_telemetrySink = std::move(sink); }

    // CFDP PDUs queued that haven't gone out yet (they wait for this side's PUSP turn)
    size_t outboundPending() const;

    struct Stats {
        unsigned framesIn = 0;
        unsigned framesRejected = 0; // Wrong TFVN or SCID, or a VC this side does not accept
        unsigned framesCrcFailed = 0; // Passed those checks, then failed USLP's FECF check (bit errors the FEC missed)
        unsigned cfdpPdusOut = 0;
        unsigned cfdpFileDataOut = 0;
        unsigned cfdpPdusIn = 0;
        unsigned naksIn = 0;
        unsigned puspIn = 0;      // PUSP directives received
        unsigned telemetryIn = 0; // Telemetry beacons received (VC 2, APID 0x04)
    };
    Stats stats() const;

private:
    struct Outbound {
        std::vector<uint8_t> packet; // A whole space packet
        uint8_t vcid;
    };

    void controlLoop();
    void onPacket(uint8_t vcid, const uint8_t* bytes, size_t length);
    void onCfdpPdu(const std::vector<uint8_t>& pdu);
    bool queueCfdpPdu(const uint8_t* pdu, size_t length, uint8_t vcid);
    void sendPusp(uint8_t directive, uint8_t notifs);
    bool sendNow(const std::vector<uint8_t>& packet, uint8_t vcid);
    bool acceptsVc(uint8_t vcid) const;
    bool wait(const Result& result, std::chrono::milliseconds timeout, Result* out);
    static CfdpPort::SendFn queueTo(Endpoint* self); // Both CFDP ports queue through queueCfdpPdu

    Role m_role;
    std::string m_name;

    // The USLP packer keeps a reference to this configuration, so it must outlive m_uslp
    USLPConfig m_uslpConfig;
    CCS_SLConfig m_ccsConfig;
    std::unique_ptr<USLP> m_uslp;

    SppLink m_spp;
    std::unique_ptr<Pusp> m_pusp;
    CfdpPort m_senderPort;
    CfdpPort m_receiverPort;

    std::function<void(const uint8_t*, size_t)> m_frameOut;
    std::string m_receiveDir = ".";
    TelemetrySink m_telemetrySink;

    mutable std::mutex m_mutex; // Guards everything below
    std::deque<Outbound> m_outbound;
    std::chrono::steady_clock::time_point m_lastQueued;
    uint32_t m_nextSduId = 1;
    bool m_senderActive = false; // The C sender itself drops PDUs of other transactions
    // (source entity, sequence number). The C receiver latches onto the first PDU it gets, so
    // PDUs of transactions that already ended must not reach the next one.
    std::set<std::pair<uint32_t, uint32_t>> m_finishedReceives;
    std::optional<std::pair<uint32_t, uint32_t>> m_currentReceive;
    Stats m_stats;

    std::condition_variable m_doneCv;
    Result m_senderResult;
    Result m_receiverResult;
    std::thread m_senderThread;
    std::thread m_receiverThread;

    std::atomic<bool> m_running{false};
    std::thread m_controlThread;
};

} // namespace stack
