#include "endpoint.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <stdexcept>

#include "log.h"
#include "pvdx_profile.h"

namespace stack {

namespace {

constexpr auto CONTROL_TICK = std::chrono::milliseconds(2);
// The turn ends once nothing new has been queued for this long (the flight waits for CFDP
// to say it is done, radio_cfdp_turn_done(); this is the simulation's stand-in)
constexpr auto OUTBOUND_IDLE = std::chrono::milliseconds(200);

// Reads the header octets that the endpoint needs from one CFDP PDU
struct CfdpPduInfo {
    cfdp_pdu_header_t header{};
    int headerLength = 0;
    int directive = -1; // Directive code, or -1 for File Data
};

bool readCfdpPdu(const uint8_t* pdu, size_t length, CfdpPduInfo* info) {
    info->headerLength = cfdp_decode_header(pdu, length, &info->header);
    if (info->headerLength < 0) {
        return false;
    }
    if (info->header.pdu_type == CFDP_PDU_FILE_DIRECTIVE) {
        if (static_cast<size_t>(info->headerLength) >= length) {
            return false;
        }
        info->directive = pdu[info->headerLength];
    }
    return true;
}

} // namespace

CfdpPort::SendFn Endpoint::queueTo(Endpoint* self) {
    return [self](const uint8_t* pdu, size_t length, uint8_t vcid) { return self->queueCfdpPdu(pdu, length, vcid); };
}

SppLink::Config Endpoint::sppConfig(Role role) {
    if (role == Role::Ground) {
        return SppLink::Config{TELECOMMAND, pvdx::GROUND_SPP_CALLSIGN, TELEMETRY, pvdx::SAT_SPP_CALLSIGN, true,
                               pvdx::UPLINK_PASSWORD_OCTETS};
    }
    // The satellite drops uplinked packets without a secondary header, or with the wrong password (uhf_radio_task.c)
    return SppLink::Config{TELEMETRY, pvdx::SAT_SPP_CALLSIGN, TELECOMMAND, pvdx::GROUND_SPP_CALLSIGN, true,
                           pvdx::UPLINK_PASSWORD_OCTETS};
}

USLPConfig makePvdxUslpConfig(const std::string& name, uint16_t maxFrameLength) {
    USLPConfig c;
    c.physical.physicalChannelName = name;
    c.physical.frameType = USLPConfig::FrameType::VARIABLE;
    // Variable-length frames: this is the longest frame allowed
    c.physical.transferFrameLength = maxFrameLength;
    c.physical.TFVN = pvdx::USLP_TFVN;
    c.physical.MCMultiplexingScheme = 0;
    c.physical.insertZonePresent = false;
    c.physical.insertZoneLength = 0;
    c.physical.FECFPresent = true;
    c.physical.isCRC32 = true;
    c.physical.maxTFPerDataUnit = 1;
    c.physical.maxRepetitions = 1;

    c.master.frameType = USLPConfig::FrameType::VARIABLE;
    c.master.SCID = pvdx::SCID;
    c.master.VCIDs = {0, 1, 2, 3, 4, 5};
    c.master.VCMultiplexingScheme = 0;

    for (uint8_t vc = 0; vc < pvdx::VC_COUNT; vc++) {
        USLPConfig::VirtualChannelConfig v{};
        v.frameType = USLPConfig::FrameType::VARIABLE;
        v.VCID = vc;
        v.seqControlCountLength = 1;
        v.expeditedCountLength = pvdx::USLP_VC_FRAME_COUNT_LENGTH;
        v.COPInEffect = USLPConfig::COPType::NONE;
        v.SDUType = USLPConfig::SDUType::CCSDS_PACKET;
        v.TFDFCompletionTimeoutMs = 50;
        v.interFrameDelayMs = 1000;
        c.virtualChannelConfigs[vc] = v;
    }
    USLPConfig::VirtualChannelConfig idle{};
    idle.frameType = USLPConfig::FrameType::FIXED;
    idle.VCID = IDLE_VCID;
    idle.expeditedCountLength = 1;
    idle.TFDFCompletionTimeoutMs = 500;
    idle.interFrameDelayMs = 1000;
    c.virtualChannelConfigs[NUM_ACTIVE_CHANNELS - 1] = idle;

    c.packet.validPVNs = {0};
    c.packet.maxPacketLength = static_cast<uint16_t>(pvdx::SPP_PRIMARY_HEADER_SIZE + pvdx::SPP_SECONDARY_HEADER_SIZE +
                                                     pvdx::RADIO_PAYLOAD_MAX_SIZE);
    c.packet.deliverIncompletePackets = false;

    c.runtime.internalLoopback = false;
    c.runtime.sendToGnuRadio = false;
    c.runtime.writeDebugFiles = false;
    return c;
}

Endpoint::Endpoint(Role role, std::string name)
    : m_role(role),
      m_name(name),
      m_spp(sppConfig(role)),
      // sendFile() sets the sender's VC for each transaction
      m_senderPort(name + "/cfdp-tx", pvdx::VC_UPLINK_CMD, queueTo(this)),
      // Ground replies go up on the CFDP reply VC. The satellite answers uplinks on the uplink
      // VC ("CFDP's replies to them: 4", radio_routing_info.md)
      m_receiverPort(name + "/cfdp-rx", role == Role::Ground ? pvdx::VC_CFDP_REPLY : pvdx::VC_UPLINK_CMD,
                     queueTo(this)) {
    m_pusp = std::make_unique<Pusp>(role == Role::Ground ? Pusp::Role::Ground : Pusp::Role::Satellite, name,
                                    [this](uint8_t d, uint8_t n) { sendPusp(d, n); });
    // Ground frames must fit the satellite's 512-octet raw receive length. The satellite's are
    // limited by the ground buffers (MAX_FRAME_BODY_LENGTH, 1024; the flight allows 2043).
    m_uslpConfig =
        makePvdxUslpConfig(m_name, role == Role::Ground ? pvdx::UHF_UPLINK_RAW_LENGTH : MAX_FRAME_BODY_LENGTH);
    m_uslp = std::make_unique<USLP>(m_uslpConfig, m_ccsConfig);
    m_uslp->RegisterFrameSink([this](const uint8_t* frame, size_t length) {
        if (m_frameOut) {
            m_frameOut(frame, length);
        }
    });
    m_uslp->RegisterPacketSink(
        [this](uint8_t vcid, const uint8_t* packet, size_t length) { onPacket(vcid, packet, length); });
}

Endpoint::~Endpoint() {
    stop();
    m_senderPort.close();
    m_receiverPort.close();
    if (m_senderThread.joinable()) {
        m_senderThread.join();
    }
    if (m_receiverThread.joinable()) {
        m_receiverThread.join();
    }
    m_uslp.reset(); // Joins the USLP threads before the sinks' captures go away
}

uint32_t Endpoint::entityId() const {
    return m_role == Role::Ground ? pvdx::ENTITY_ID_GROUND : pvdx::ENTITY_ID_SPACECRAFT;
}

void Endpoint::connect(std::function<void(const uint8_t*, size_t)> frameOut) {
    m_frameOut = std::move(frameOut);
}

void Endpoint::start() {
    if (m_running.exchange(true)) {
        return;
    }
    m_controlThread = std::thread(&Endpoint::controlLoop, this);
}

void Endpoint::stop() {
    if (!m_running.exchange(false)) {
        return;
    }
    if (m_controlThread.joinable()) {
        m_controlThread.join();
    }
}

bool Endpoint::acceptsVc(uint8_t vcid) const {
    if (m_role == Role::Ground) {
        return vcid < pvdx::VC_COUNT;
    }
    const auto& vcs = pvdx::SAT_ACCEPTED_UPLINK_VCS;
    return std::find(vcs.begin(), vcs.end(), vcid) != vcs.end();
}

void Endpoint::receiveFrame(const uint8_t* frame, size_t length) {
    // The checks uslp_transfer_frame_parse() makes first (TFVN, SCID), then the VC rule of
    // radio_route_accepts_uplink(). USLP checks the FECF.
    bool ok = length >= 7 && (frame[0] >> 4) == pvdx::USLP_TFVN &&
              ((((frame[0] & 0x0F) << 12) | (frame[1] << 4) | (frame[2] >> 4)) == pvdx::SCID) &&
              acceptsVc(static_cast<uint8_t>(((frame[2] & 0x07) << 3) | (frame[3] >> 5)));
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_stats.framesIn++;
        if (!ok) {
            m_stats.framesRejected++;
        }
    }
    if (ok) {
        m_uslp->ReceiveFrame(frame, length);
    }
}

void Endpoint::onPacket(uint8_t vcid, const uint8_t* bytes, size_t length) {
    std::string why;
    auto packet = m_spp.unwrap(bytes, length, &why);
    if (!packet) {
        Log::line(m_name, "dropped a space packet on VC " + std::to_string(vcid) + ": " + why);
        return;
    }

    // PUSP only travels on the PUSP VC, and CFDP PDUs never do
    if (packet->apid == pvdx::APID_PUSP) {
        if (vcid == pvdx::VC_PUSP && packet->data.size() >= 2) {
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                m_stats.puspIn++;
            }
            m_pusp->onDirective(packet->data[0], packet->data[1]);
        }
        return;
    }
    if (packet->apid == pvdx::APID_TELEMETRY && vcid == pvdx::VC_TELEMETRY) {
        // The beacon the satellite sends while no link is open (uhf_beacon_prepare). The
        // downlink format is still "under construction", so only its size and time are logged.
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_stats.telemetryIn++;
        }
        static const char* digits = "0123456789abcdef";
        std::string hex;
        hex.reserve(packet->data.size() * 2);
        for (uint8_t b : packet->data) {
            hex += digits[b >> 4];
            hex += digits[b & 0x0F];
        }
        Log::line(m_name, "telemetry beacon: " + std::to_string(packet->data.size()) + " octets, satellite time " +
                              std::to_string(packet->timestamp) + ", data " + hex);
        if (m_telemetrySink) {
            m_telemetrySink(packet->timestamp, packet->bootTimestamp, packet->data);
        }
        return;
    }
    if (packet->apid == pvdx::APID_CFDP) {
        if (vcid != pvdx::VC_PUSP && m_pusp->onData()) {
            onCfdpPdu(packet->data);
        }
        return;
    }
    Log::line(m_name, "ignored a space packet for APID " + std::to_string(packet->apid));
}

void Endpoint::onCfdpPdu(const std::vector<uint8_t>& pdu) {
    CfdpPduInfo info;
    if (!readCfdpPdu(pdu.data(), pdu.size(), &info)) {
        return;
    }

    const auto& h = info.header;
    std::unique_lock<std::mutex> lock(m_mutex);
    m_stats.cfdpPdusIn++;
    if (info.directive == CFDP_DIRECTIVE_NAK) {
        m_stats.naksIn++;
    }

    if (h.direction == CFDP_DIR_TOWARD_RECEIVER) {
        // For our receiver. Drop PDUs of transactions that already ended, or the next
        // receiver would latch onto them.
        std::pair<uint32_t, uint32_t> id{h.source_entity_id, h.transaction_seq_num};
        if (h.dest_entity_id != entityId() || m_finishedReceives.count(id) != 0) {
            return;
        }
        if (!m_currentReceive) {
            m_currentReceive = id;
        }
        lock.unlock();
        m_receiverPort.deliver(pdu.data(), pdu.size());
    } else {
        if (!m_senderActive) {
            return;
        }
        lock.unlock();
        m_senderPort.deliver(pdu.data(), pdu.size());
    }
}

bool Endpoint::queueCfdpPdu(const uint8_t* pdu, size_t length, uint8_t vcid) {
    // The ground's PDUs must fit one 512-octet raw uplink frame; the satellite's must fit its
    // 512-octet radio payload (RADIO_PAYLOAD_MAX_SIZE)
    const size_t limit = m_role == Role::Ground ? pvdx::UPLINK_MAX_CFDP_PDU : pvdx::RADIO_PAYLOAD_MAX_SIZE;
    if (length > limit) {
        Log::line(m_name, "CFDP PDU of " + std::to_string(length) + " octets is over the " + std::to_string(limit) +
                              "-octet limit");
        return false;
    }
    CfdpPduInfo info;
    bool parsed = readCfdpPdu(pdu, length, &info);

    std::vector<uint8_t> packet;
    try {
        packet = m_spp.wrap(pvdx::APID_CFDP, pdu, length);
    } catch (const std::exception& e) {
        Log::line(m_name, std::string("could not wrap a CFDP PDU: ") + e.what());
        return false;
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    m_outbound.push_back(Outbound{std::move(packet), vcid});
    m_lastQueued = std::chrono::steady_clock::now();
    m_stats.cfdpPdusOut++;
    if (parsed && info.directive == -1) {
        m_stats.cfdpFileDataOut++;
    }
    return true;
}

bool Endpoint::sendNow(const std::vector<uint8_t>& packet, uint8_t vcid) {
    uint32_t sduId;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        sduId = m_nextSduId++;
    }
    return m_uslp->VCPRequest(packet.data(), packet.size(), vcid, 0 /* PVN: Space Packet */, sduId,
                              ServiceType::EXPEDITED);
}

bool Endpoint::sendTelemetry(const std::vector<uint8_t>& data) {
    try {
        return sendNow(m_spp.wrap(pvdx::APID_TELEMETRY, data.data(), data.size()), pvdx::VC_TELEMETRY);
    } catch (const std::exception& e) {
        Log::line(m_name, std::string("could not send telemetry: ") + e.what());
        return false;
    }
}

void Endpoint::sendPusp(uint8_t directive, uint8_t notifs) {
    const uint8_t payload[2] = {directive, notifs};
    try {
        sendNow(m_spp.wrap(pvdx::APID_PUSP, payload, sizeof(payload)), pvdx::VC_PUSP);
    } catch (const std::exception& e) {
        Log::line(m_name, std::string("could not send PUSP: ") + e.what());
    }
}

void Endpoint::controlLoop() {
    while (m_running) {
        // Send what is queued while we have the turn
        if (m_pusp->mayTransmitData()) {
            std::deque<Outbound> batch;
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                batch.swap(m_outbound);
            }
            for (const auto& out : batch) {
                if (!sendNow(out.packet, out.vcid)) {
                    Log::line(m_name, "USLP refused a packet on VC " + std::to_string(out.vcid));
                }
            }
        }

        bool idle;
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            idle = m_outbound.empty() && std::chrono::steady_clock::now() - m_lastQueued >= OUTBOUND_IDLE;
        }
        m_pusp->tick(idle);
        std::this_thread::sleep_for(CONTROL_TICK);
    }
}

void Endpoint::sendFile(const std::string& src, const std::string& dst, uint32_t sequenceNumber, uint8_t vcid) {
    if (m_senderThread.joinable()) {
        m_senderThread.join();
    }
    m_senderPort.reset();
    m_senderPort.setVcid(vcid);
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_senderResult = Result{};
        m_senderActive = true;
    }
    const uint32_t peer = m_role == Role::Ground ? pvdx::ENTITY_ID_SPACECRAFT : pvdx::ENTITY_ID_GROUND;

    m_senderThread = std::thread([this, src, dst, sequenceNumber, peer] {
        cfdp2_sender_t sender{};
        const uint16_t segment =
            m_role == Role::Ground ? pvdx::GROUND_CFDP_SEGMENT_SIZE : pvdx::CFDP_SEGMENT_SIZE;
        cfdp_status_t rc = cfdp2_sender_init(&sender, entityId(), peer, sequenceNumber, pvdx::CFDP_ENTITY_ID_LENGTH,
                                             pvdx::CFDP_SEQ_NUM_LENGTH, segment, m_senderPort.transport());
        if (rc == CFDP_OK) {
            rc = cfdp2_sender_start(&sender, src.c_str(), dst.c_str());
        }
        if (rc == CFDP_OK) {
            Log::line(m_name, "CFDP send " + src + " -> " + dst + " (transaction " + std::to_string(sequenceNumber) + ")");
            rc = cfdp2_sender_run(&sender);
        }
        Log::line(m_name, std::string("CFDP send ended: ") + cfdp_status_str(rc) + ", state " +
                              cfdp2_sender_state_str(sender.state) +
                              (sender.finished_received
                                   ? std::string(", peer Finished: delivery ") +
                                         (sender.finished_delivery == CFDP_DELIVERY_COMPLETE ? "complete" : "INCOMPLETE") +
                                         ", condition " + std::to_string(static_cast<int>(sender.finished_condition))
                                   : std::string(", no Finished from the peer")));
        cfdp2_sender_destroy(&sender);
        m_senderPort.close();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_senderActive = false;
            m_senderResult.done = true;
            m_senderResult.status = rc;
            m_senderResult.fileSize = sender.file_size;
            m_senderResult.finishedReceived = sender.finished_received;
            m_senderResult.finishedCondition = sender.finished_condition;
            m_senderResult.finishedDelivery = sender.finished_delivery;
        }
        m_doneCv.notify_all();
    });
}

void Endpoint::receiveFile() {
    if (m_receiverThread.joinable()) {
        m_receiverThread.join();
    }
    m_receiverPort.reset();
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_receiverResult = Result{};
        m_currentReceive.reset();
    }

    m_receiverThread = std::thread([this] {
        cfdp2_receiver_t receiver{};
        cfdp_status_t rc = cfdp2_receiver_init(&receiver, entityId(), pvdx::CFDP_ENTITY_ID_LENGTH,
                                               pvdx::CFDP_SEQ_NUM_LENGTH, m_receiverPort.transport());
        if (rc == CFDP_OK) {
            rc = cfdp2_receiver_run(&receiver);
        }
        if (rc != CFDP_OK && receiver.state == CFDP2_RECV_AWAIT_FINISHED_ACK) {
            // The checksum passed and Finished(complete) went out; only the sender's ACK of it is missing (the pass
            // ended first). The receiver keeps such a file when its Finished retries run out, so keep it here too
            Log::line(m_name, std::string("CFDP receive: file verified, but the link ended (") + cfdp_status_str(rc) +
                                  ") before the sender acknowledged Finished; keeping it");
            receiver.state = CFDP2_RECV_FINISHED;
            rc = CFDP_OK;
        }
        std::string fileName;
        if (rc == CFDP_OK) {
            std::string base = std::filesystem::path(receiver.dst_filename).filename().string();
            if (base.empty() || base == "." || base == "..") {
                base = "received_" + std::to_string(receiver.source_entity_id) + "_" + std::to_string(receiver.seq_num) +
                       ".bin";
            }
            fileName = (std::filesystem::path(m_receiveDir) / base).string();
            if (fileName.size() > CFDP_MAX_FILENAME_LEN) {
                rc = CFDP_ERR_FILENAME_LEN;
            } else {
                std::strncpy(receiver.dst_filename, fileName.c_str(), sizeof(receiver.dst_filename) - 1);
                receiver.dst_filename[sizeof(receiver.dst_filename) - 1] = '\0';
                rc = cfdp2_receiver_write_file(&receiver);
            }
        }
        if (rc == CFDP_ERR_CHECKSUM && receiver.rx_buf.data != nullptr && receiver.expected_file_size > 0 &&
            receiver.expected_file_size <= receiver.rx_buf.capacity) {
            // Keep what arrived, to tell bit errors in the data from a checksum mismatch between the two sides
            fileName = (std::filesystem::path(m_receiveDir) /
                        ("checksum_failed_" + std::to_string(receiver.seq_num) + ".bin"))
                           .string();
            if (FILE* f = std::fopen(fileName.c_str(), "wb")) {
                std::fwrite(receiver.rx_buf.data, 1, receiver.expected_file_size, f);
                std::fclose(f);
            }
        }
        Log::line(m_name, std::string("CFDP receive ended: ") + cfdp_status_str(rc) + ", state " +
                              cfdp2_recv_state_str(receiver.state) + ", file " + fileName);
        cfdp2_receiver_destroy(&receiver);
        m_receiverPort.close();
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_currentReceive) {
                m_finishedReceives.insert(*m_currentReceive);
            }
            m_receiverResult.done = true;
            m_receiverResult.status = rc;
            m_receiverResult.fileName = fileName;
            m_receiverResult.fileSize = receiver.expected_file_size;
        }
        m_doneCv.notify_all();
    });
}

void Endpoint::setReceiveDirectory(const std::string& dir) {
    m_receiveDir = dir;
}

bool Endpoint::wait(const Result& result, std::chrono::milliseconds timeout, Result* out) {
    std::unique_lock<std::mutex> lock(m_mutex);
    bool done = m_doneCv.wait_for(lock, timeout, [&result] { return result.done; });
    if (out) {
        *out = result;
    }
    return done;
}

bool Endpoint::waitSender(std::chrono::milliseconds timeout, Result* out) {
    return wait(m_senderResult, timeout, out);
}

bool Endpoint::waitReceiver(std::chrono::milliseconds timeout, Result* out) {
    return wait(m_receiverResult, timeout, out);
}

size_t Endpoint::outboundPending() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_outbound.size();
}

Endpoint::Stats Endpoint::stats() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    Stats s = m_stats;
    s.framesCrcFailed = static_cast<unsigned>(m_uslp->CrcErrorCount());
    return s;
}

} // namespace stack
