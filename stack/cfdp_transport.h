#pragma once

// A cfdp_transport_t for one CFDP engine (a Class 2 sender or receiver from ../cfdp).
// The C library calls send() for each PDU it makes and polls recv() for PDUs to read.
// send() passes the PDU on with the VC this engine's PDUs go out on. recv() waits up to
// 100 ms for a PDU that the endpoint delivered, and returns 0 if none came.

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

extern "C" {
#include "cfdp.h"
}

namespace stack {

class CfdpPort {
public:
    // Called for every PDU the engine sends, with the VC it must go out on
    using SendFn = std::function<bool(const uint8_t* pdu, size_t length, uint8_t vcid)>;

    CfdpPort(std::string name, uint8_t outboundVcid, SendFn send);
    ~CfdpPort();

    CfdpPort(const CfdpPort&) = delete;
    CfdpPort& operator=(const CfdpPort&) = delete;

    // The transport to pass to cfdp2_sender_init or cfdp2_receiver_init
    cfdp_transport_t* transport() { return &m_transport; }

    // Gives the engine one received PDU
    void deliver(const uint8_t* pdu, size_t length);

    // Makes every later recv() fail, so a blocking cfdp2_*_run() returns
    void close();

    // Empties the inbound queue and undoes close(), for the next transaction
    void reset();

    // The VC this engine's PDUs go out on. Set it before the engine thread starts.
    void setVcid(uint8_t vcid) { m_vcid = vcid; }

private:
    static cfdp_status_t sendThunk(cfdp_transport_t* t, const uint8_t* buf, size_t len);
    static int recvThunk(cfdp_transport_t* t, uint8_t* buf, size_t maxLen);

    std::string m_name;
    uint8_t m_vcid;
    SendFn m_send;
    cfdp_transport_t m_transport{};

    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::vector<uint8_t>> m_inbound;
    bool m_closed = false;
};

} // namespace stack
