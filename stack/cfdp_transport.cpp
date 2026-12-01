#include "cfdp_transport.h"

#include <chrono>
#include <cstring>

#include "log.h"

namespace stack {

namespace {
constexpr auto RECV_WAIT = std::chrono::milliseconds(100);
}

CfdpPort::CfdpPort(std::string name, uint8_t outboundVcid, SendFn send)
    : m_name(std::move(name)), m_vcid(outboundVcid), m_send(std::move(send)) {
    m_transport.send = &CfdpPort::sendThunk;
    m_transport.recv = &CfdpPort::recvThunk;
    m_transport.priv = this;
}

CfdpPort::~CfdpPort() {
    close();
}

void CfdpPort::deliver(const uint8_t* pdu, size_t length) {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_closed) {
            return;
        }
        m_inbound.emplace_back(pdu, pdu + length);
    }
    m_cv.notify_one();
}

void CfdpPort::close() {
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_closed = true;
    }
    m_cv.notify_all();
}

void CfdpPort::reset() {
    std::lock_guard<std::mutex> lock(m_mutex);
    m_inbound.clear();
    m_closed = false;
}

cfdp_status_t CfdpPort::sendThunk(cfdp_transport_t* t, const uint8_t* buf, size_t len) {
    auto* self = static_cast<CfdpPort*>(t->priv);
    if (!self->m_send || !self->m_send(buf, len, self->m_vcid)) {
        Log::line(self->m_name, "CFDP PDU of " + std::to_string(len) + " octets could not be queued");
        return CFDP_ERR_TRANSPORT;
    }
    return CFDP_OK;
}

int CfdpPort::recvThunk(cfdp_transport_t* t, uint8_t* buf, size_t maxLen) {
    auto* self = static_cast<CfdpPort*>(t->priv);
    std::unique_lock<std::mutex> lock(self->m_mutex);
    self->m_cv.wait_for(lock, RECV_WAIT, [self] { return self->m_closed || !self->m_inbound.empty(); });
    if (self->m_closed) {
        return CFDP_ERR_TRANSPORT;
    }
    if (self->m_inbound.empty()) {
        return 0; // Timeout: the C library checks its timers and calls again
    }
    std::vector<uint8_t> pdu = std::move(self->m_inbound.front());
    self->m_inbound.pop_front();
    lock.unlock();

    if (pdu.size() > maxLen) {
        Log::line(self->m_name, "dropped a " + std::to_string(pdu.size()) + " octet PDU, larger than the CFDP buffer");
        return 0;
    }
    std::memcpy(buf, pdu.data(), pdu.size());
    return static_cast<int>(pdu.size());
}

} // namespace stack
