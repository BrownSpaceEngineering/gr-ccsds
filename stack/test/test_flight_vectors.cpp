// Interop check against the real flight OS code (fsw/PVDXosV2/src), compiled on the host:
// spp.c, uslp.c, uplink_parse.c and the parse section of cfdp_pdu.c (see the Makefile).
//
//   Ground -> flight: CFDP PDUs from ../cfdp, wrapped by SppLink and the ground USLP, made
//     into uplink bursts (phy.cpp), cut to the 512 octets the satellite reads, then
//     derandomized and parsed by the flight code.
//   Flight -> ground: packets and frames built by the flight serializers, randomized by the
//     flight code, decoded and parsed by the ground stack.
//   Uplink file: built by uplink_file.cpp, parsed by the flight uplink_packet_parse().

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <vector>

#include <common/ccs_sl.h>
#include <common/uslp.h>

#include "endpoint.h"
#include "flight_shim.h"
#include "link.h"
#include "phy.h"
#include "pvdx_profile.h"
#include "spp_link.h"
#include "uplink_file.h"

extern "C" {
#include "cfdp.h"
#include "cfdp_class2.h"
}

using namespace stack;

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    std::printf("%s: %s\n", ok ? "PASS" : "FAIL", what.c_str());
    if (!ok) {
        failures++;
    }
}

// One ground USLP instance with the endpoint's configuration, capturing what it sends and
// what it receives
class GroundUslp {
public:
    GroundUslp() : m_config(makePvdxUslpConfig("vectors", pvdx::UHF_UPLINK_RAW_LENGTH)) {
        m_uslp = std::make_unique<USLP>(m_config, m_ccs);
        m_uslp->RegisterFrameSink([this](const uint8_t* f, size_t n) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_frames.emplace_back(f, f + n);
            m_cv.notify_all();
        });
        m_uslp->RegisterPacketSink([this](uint8_t vcid, const uint8_t* p, size_t n) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_packets.emplace_back(vcid, std::vector<uint8_t>(p, p + n));
            m_cv.notify_all();
        });
    }

    std::vector<uint8_t> frameFor(const std::vector<uint8_t>& packet, uint8_t vcid) {
        static uint32_t sdu = 1;
        if (!m_uslp->VCPRequest(packet.data(), packet.size(), vcid, 0, sdu++, ServiceType::EXPEDITED)) {
            return {};
        }
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cv.wait_for(lock, std::chrono::seconds(2), [this] { return !m_frames.empty(); });
        if (m_frames.empty()) {
            return {};
        }
        auto f = std::move(m_frames.front());
        m_frames.pop_front();
        return f;
    }

    bool receive(const std::vector<uint8_t>& frame, uint8_t* vcid, std::vector<uint8_t>* packet) {
        m_uslp->ReceiveFrame(frame.data(), frame.size());
        std::unique_lock<std::mutex> lock(m_mutex);
        m_cv.wait_for(lock, std::chrono::seconds(2), [this] { return !m_packets.empty(); });
        if (m_packets.empty()) {
            return false;
        }
        *vcid = m_packets.front().first;
        *packet = std::move(m_packets.front().second);
        m_packets.pop_front();
        return true;
    }

private:
    USLPConfig m_config; // The packer keeps a reference to it
    CCS_SLConfig m_ccs;
    std::unique_ptr<USLP> m_uslp;
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<std::vector<uint8_t>> m_frames;
    std::deque<std::pair<uint8_t, std::vector<uint8_t>>> m_packets;
};

cfdp_pdu_header_t header(cfdp_pdu_type_t type, cfdp_direction_t direction, uint32_t source, uint32_t dest) {
    cfdp_pdu_header_t h{};
    h.version = 1;
    h.pdu_type = type;
    h.direction = direction;
    h.tx_mode = CFDP_TX_MODE_ACKNOWLEDGED;
    h.entity_id_len = pvdx::CFDP_ENTITY_ID_LENGTH;
    h.seq_num_len = pvdx::CFDP_SEQ_NUM_LENGTH;
    h.source_entity_id = source;
    h.dest_entity_id = dest;
    h.transaction_seq_num = 0x01020304;
    return h;
}

std::vector<uint8_t> pdu(cfdp_pdu_header_t h, const uint8_t* field, int fieldLength) {
    h.data_field_len = static_cast<uint16_t>(fieldLength);
    std::vector<uint8_t> out(64 + static_cast<size_t>(fieldLength));
    int n = cfdp_encode_header(&h, out.data(), out.size());
    std::memcpy(out.data() + n, field, static_cast<size_t>(fieldLength));
    out.resize(static_cast<size_t>(n + fieldLength));
    return out;
}

// Ground PDU -> ground stack -> 512 octets as the satellite radio reads them -> flight parsers.
// Returns the CFDP data field (after the directive code for directives) as the flight sees it.
struct FlightView {
    bool ok = false;
    fv_cfdp_header_t header{};
    std::vector<uint8_t> field;
};

FlightView throughFlight(GroundUslp& uslp, SppLink& spp, const std::vector<uint8_t>& cfdpPdu, uint8_t vcid,
                         const std::string& name) {
    FlightView v;
    auto frame = uslp.frameFor(spp.wrap(pvdx::APID_CFDP, cfdpPdu.data(), cfdpPdu.size()), vcid);
    check(!frame.empty() && frame.size() <= pvdx::UHF_UPLINK_RAW_LENGTH,
          name + ": ground frame built, " + std::to_string(frame.size()) + " octets <= 512");
    std::string why;
    auto burst = encodeUplinkBurst(frame.data(), frame.size(), 0, &why);
    if (!burst) {
        check(false, name + ": burst: " + why);
        return v;
    }
    // The satellite's AT86RF215 decodes the FEC and hands the flight code its fixed raw receive length
    std::vector<uint8_t> coded = octetsAfterSfd(*burst);
    std::vector<uint8_t> air = fecDecode(coded.data(), coded.size());
    check(air.size() == pvdx::UHF_UPLINK_RAW_LENGTH, name + ": 512 octets follow the SFD once decoded");
    fv_randomize(air.data(), air.size()); // Flight ccsds_undo_pseudorandomize

    fv_frame_t f{};
    bool frameOk = fv_frame_parse(air.data(), air.size(), &f) == 0;
    check(frameOk, name + ": flight uslp_transfer_frame_parse accepts the frame (TFVN, SCID, FECF)");
    if (!frameOk) {
        return v;
    }
    check(f.scid == pvdx::SCID && f.vcid == vcid && f.map_id == 0 && f.rules == 0b111 && f.upid == 0 &&
              f.count_len == 1 && f.bypass == 1,
          name + ": frame fields SCID 1, VC " + std::to_string(vcid) + ", MAP 0, rule 111, UPID 0, 1-octet count");

    fv_spp_t p{};
    bool sppOk = fv_spp_parse(const_cast<uint8_t*>(f.data), f.data_len, &p) == 0;
    check(sppOk, name + ": flight spp_packet_parse accepts the packet");
    if (!sppOk) {
        return v;
    }
    const uint32_t now = static_cast<uint32_t>(std::time(nullptr));
    check(p.version == 0 && p.type == 1 && p.sec_flag == 1 && p.apid == pvdx::APID_CFDP && p.seq_flags == 3 &&
              std::memcmp(p.callsign, pvdx::GROUND_SPP_CALLSIGN.data(), 6) == 0 && p.timestamp + 5 >= now &&
              p.timestamp <= now + 5,
          name + ": SPP is a telecommand, APID 2, unsegmented, callsign AC1VL, current time");
    uint8_t flightPassword[4];
    fv_uplink_password(flightPassword);
    check(std::memcmp(p.password, flightPassword, 4) == 0,
          name + ": it carries the uplink password the satellite requires (uplink_password.h)");
    check(p.data_len == cfdpPdu.size() && std::memcmp(p.data, cfdpPdu.data(), cfdpPdu.size()) == 0,
          name + ": the CFDP PDU arrives unchanged");

    bool hdrOk = fv_cfdp_header(p.data, p.data_len, &v.header) == 0;
    check(hdrOk && v.header.version == 1 && v.header.entity_id_len == 4 && v.header.header_len == 16 &&
              v.header.data_len == p.data_len - 16 && v.header.seq == 0x01020304,
          name + ": flight cfdp_pdu_header_parse: version 001, 4-octet IDs, length field");
    if (!hdrOk) {
        return v;
    }
    size_t skip = v.header.header_len + (v.header.pdu_type == 0 ? 1 : 0); // Directive code
    v.field.assign(p.data + skip, p.data + p.data_len);
    v.ok = true;
    return v;
}

void groundToFlight() {
    std::printf("\n-- Ground to flight --\n");
    GroundUslp uslp;
    SppLink spp(Endpoint::sppConfig(Endpoint::Role::Ground));
    uint8_t field[600];
    const uint32_t SC = pvdx::ENTITY_ID_SPACECRAFT, GS = pvdx::ENTITY_ID_GROUND;

    // Uplink transaction: the ground is the source
    cfdp_metadata_pdu_t meta{};
    meta.closure_requested = true;
    meta.checksum_type = CFDP_CHECKSUM_MODULAR;
    meta.file_size = 8233;
    std::strcpy(meta.src_filename, "uplink_1.bin");
    std::strcpy(meta.dst_filename, "uplink.bin");
    int n = cfdp_encode_metadata(&meta, field, sizeof(field));
    auto v = throughFlight(uslp, spp, pdu(header(CFDP_PDU_FILE_DIRECTIVE, CFDP_DIR_TOWARD_RECEIVER, GS, SC), field, n),
                           pvdx::VC_UPLINK_CMD, "Metadata");
    if (v.ok) {
        uint8_t closure = 0, cks = 0xFF;
        uint32_t size = 0;
        bool ok = fv_cfdp_metadata(v.field.data(), v.field.size(), &closure, &cks, &size) == 0;
        check(ok && v.header.pdu_type == 0 && v.header.direction == 0 && v.header.source == GS && v.header.dest == SC &&
                  closure == 1 && cks == 0 && size == 8233,
              "Metadata: directive, toward receiver, ground -> spacecraft, closure bit 6, modular checksum, size");
    }

    // The largest File Data PDU the ground sends: 459 octets of data, 479 in all, frame of 512
    std::vector<uint8_t> data(pvdx::GROUND_CFDP_SEGMENT_SIZE);
    for (size_t i = 0; i < data.size(); i++) {
        data[i] = static_cast<uint8_t>(i);
    }
    cfdp_file_data_pdu_t fd{459, data.data(), static_cast<uint16_t>(data.size())};
    n = cfdp_encode_file_data(&fd, field, sizeof(field));
    auto fdPdu = pdu(header(CFDP_PDU_FILE_DATA, CFDP_DIR_TOWARD_RECEIVER, GS, SC), field, n);
    check(fdPdu.size() == pvdx::UPLINK_MAX_CFDP_PDU, "File Data: a full ground segment makes a 479-octet PDU");
    v = throughFlight(uslp, spp, fdPdu, pvdx::VC_UPLINK_CMD, "File Data");
    if (v.ok) {
        uint32_t offset = 0;
        size_t len = 0;
        bool ok = fv_cfdp_filedata(v.field.data(), v.field.size(), &offset, &len) == 0;
        check(ok && v.header.pdu_type == 1 && offset == 459 && len == 459,
              "File Data: PDU type bit 1, offset 459, 459 octets");
    }

    cfdp_eof_pdu_t eof{CFDP_COND_NO_ERROR, 0xDEADBEEF, 8233};
    n = cfdp_encode_eof(&eof, field, sizeof(field));
    v = throughFlight(uslp, spp, pdu(header(CFDP_PDU_FILE_DIRECTIVE, CFDP_DIR_TOWARD_RECEIVER, GS, SC), field, n),
                      pvdx::VC_UPLINK_CMD, "EOF");
    if (v.ok) {
        uint8_t cond = 0xFF;
        uint32_t cks = 0, size = 0;
        bool ok = fv_cfdp_eof(v.field.data(), v.field.size(), &cond, &cks, &size) == 0;
        check(ok && cond == 0 && cks == 0xDEADBEEF && size == 8233, "EOF: condition, checksum, size");
    }

    cfdp_ack_pdu_t ackFin{CFDP_DIRECTIVE_FINISHED, 1, CFDP_COND_NO_ERROR, CFDP_TX_STATUS_TERMINATED};
    n = cfdp2_encode_ack(&ackFin, field, sizeof(field));
    v = throughFlight(uslp, spp, pdu(header(CFDP_PDU_FILE_DIRECTIVE, CFDP_DIR_TOWARD_RECEIVER, GS, SC), field, n),
                      pvdx::VC_UPLINK_CMD, "ACK(Finished)");
    if (v.ok) {
        uint8_t dir = 0, sub = 0, cond = 0xFF, status = 0;
        bool ok = fv_cfdp_ack(v.field.data(), v.field.size(), &dir, &sub, &cond, &status) == 0;
        check(ok && dir == CFDP_DIRECTIVE_FINISHED && sub == 1 && cond == 0 && status == 2,
              "ACK(Finished): directive 5, subtype 0001, terminated");
    }

    // Downlink transaction: the spacecraft is the source, the ground replies toward the sender.
    // The header still names the spacecraft as the source (the flight matches on it).
    cfdp_ack_pdu_t ackEof{CFDP_DIRECTIVE_EOF, 0, CFDP_COND_NO_ERROR, CFDP_TX_STATUS_ACTIVE};
    n = cfdp2_encode_ack(&ackEof, field, sizeof(field));
    v = throughFlight(uslp, spp, pdu(header(CFDP_PDU_FILE_DIRECTIVE, CFDP_DIR_TOWARD_SENDER, SC, GS), field, n),
                      pvdx::VC_CFDP_REPLY, "ACK(EOF)");
    if (v.ok) {
        uint8_t dir = 0, sub = 0xFF, cond = 0xFF, status = 0;
        bool ok = fv_cfdp_ack(v.field.data(), v.field.size(), &dir, &sub, &cond, &status) == 0;
        check(ok && v.header.direction == 1 && v.header.source == SC && v.header.dest == GS && dir == CFDP_DIRECTIVE_EOF &&
                  sub == 0 && status == 1,
              "ACK(EOF): toward sender, source is still the spacecraft, directive 4, subtype 0000, active");
    }

    cfdp_nak_pdu_t nak{};
    nak.scope_start = 0;
    nak.scope_end = 1253946;
    nak.gap_count = CFDP_MAX_NAK_GAPS;
    for (uint32_t i = 0; i < nak.gap_count; i++) {
        nak.gaps[i] = cfdp_nak_gap_t{i * 4920, i * 4920 + 492};
    }
    n = cfdp2_encode_nak(&nak, field, sizeof(field));
    check(CFDP_MAX_NAK_GAPS == pvdx::CFDP_MAX_SEGMENT_REQUESTS, "NAK: the build caps gaps at the flight's 16");
    v = throughFlight(uslp, spp, pdu(header(CFDP_PDU_FILE_DIRECTIVE, CFDP_DIR_TOWARD_SENDER, SC, GS), field, n),
                      pvdx::VC_CFDP_REPLY, "NAK (16 gaps)");
    if (v.ok) {
        uint32_t s0 = 0, s1 = 0, g0 = 1, g1 = 0;
        bool ok = fv_cfdp_nak(v.field.data(), v.field.size(), &s0, &s1, &g0, &g1) == 0;
        check(ok && s0 == 0 && s1 == 1253946 && g0 == 0 && g1 == 492 && v.field.size() == 8 + 16 * 8,
              "NAK: scope and first segment request");
    }

    cfdp_finished_pdu_t fin{CFDP_COND_NO_ERROR, CFDP_DELIVERY_COMPLETE, CFDP_FILESTATUS_RETAINED, 0, 0};
    n = cfdp2_encode_finished(&fin, field, sizeof(field));
    v = throughFlight(uslp, spp, pdu(header(CFDP_PDU_FILE_DIRECTIVE, CFDP_DIR_TOWARD_SENDER, SC, GS), field, n),
                      pvdx::VC_CFDP_REPLY, "Finished");
    if (v.ok) {
        uint8_t cond = 0xFF, delivery = 0xFF, status = 0;
        bool ok = fv_cfdp_finished(v.field.data(), v.field.size(), &cond, &delivery, &status) == 0;
        check(ok && cond == 0 && delivery == 0 && status == 2, "Finished: complete, retained");
    }

    std::vector<uint8_t> oversize(pvdx::UHF_UPLINK_RAW_LENGTH + 1, 0);
    std::string why;
    check(!encodeUplinkBurst(oversize.data(), oversize.size(), 0, &why), "a 513-octet uplink frame is refused");
}

void flightToGround() {
    std::printf("\n-- Flight to ground --\n");
    GroundUslp uslp;
    SppLink spp(Endpoint::sppConfig(Endpoint::Role::Ground));

    // A File Data PDU as the satellite would send an image segment: 16 + 4 + 492 = 512
    std::vector<uint8_t> data(pvdx::CFDP_SEGMENT_SIZE, 0xA5);
    uint8_t field[600];
    cfdp_file_data_pdu_t fd{0, data.data(), static_cast<uint16_t>(data.size())};
    int n = cfdp_encode_file_data(&fd, field, sizeof(field));
    auto cfdpPdu = pdu(header(CFDP_PDU_FILE_DATA, CFDP_DIR_TOWARD_RECEIVER, pvdx::ENTITY_ID_SPACECRAFT,
                              pvdx::ENTITY_ID_GROUND),
                       field, n);

    struct Case {
        const char* name;
        uint16_t apid;
        uint8_t vcid;
        std::vector<uint8_t> payload;
    };
    // The telemetry beacon (uhf_beacon_prepare) on VC 2, APID 0x04. Its data is
    // TELEMETRY_DOWNLINK_SIZE: a 512-octet packet less both SPP headers (telemetry.h)
    std::vector<uint8_t> beacon(512 - pvdx::SPP_PRIMARY_HEADER_SIZE - pvdx::SPP_SECONDARY_HEADER_SIZE, 0x3C);
    std::vector<Case> cases = {{"image File Data", pvdx::APID_CFDP, pvdx::VC_IMAGE, cfdpPdu},
                               {"PUSP SYN_ACK", pvdx::APID_PUSP, pvdx::VC_PUSP, {2, 0}},
                               {"telemetry beacon", pvdx::APID_TELEMETRY, pvdx::VC_TELEMETRY, beacon}};

    for (auto& c : cases) {
        std::vector<uint8_t> packet(2048);
        size_t packetLength = 0;
        bool built = fv_spp_build(c.apid, 0 /* telemetry */, pvdx::SAT_SPP_CALLSIGN.data(), c.payload.data(),
                                  c.payload.size(), packet.data(), packet.size(), &packetLength) == 0;
        std::vector<uint8_t> frame(2048);
        size_t frameLength = frame.size();
        built = built && fv_frame_build(c.vcid, packet.data(), static_cast<uint16_t>(packetLength), frame.data(),
                                        &frameLength) == 0;
        check(built, std::string(c.name) + ": flight spp_packet_serialize and uslp_mapp_request build the frame");
        if (!built) {
            continue;
        }
        frame.resize(frameLength);
        fv_randomize(frame.data(), frame.size()); // What the satellite puts on the air

        // The satellite's radio codes the frame; the ground flowgraph captures a fixed count after the SFD, with noise
        // after the burst
        std::vector<uint8_t> capture = fecEncode(frame);
        std::mt19937 rng(7);
        while (capture.size() < Link::GROUND_CAPTURE_LENGTH) {
            capture.push_back(static_cast<uint8_t>(rng()));
        }
        std::string why;
        auto decoded = decodeAfterSfd(capture.data(), capture.size(), &why);
        check(decoded && decoded->size() == frameLength, std::string(c.name) + ": ground decodes the capture" +
                                                             (decoded ? "" : ": " + why));
        if (!decoded) {
            continue;
        }
        uint8_t vcid = 0xFF;
        std::vector<uint8_t> received;
        bool got = uslp.receive(*decoded, &vcid, &received);
        check(got && vcid == c.vcid, std::string(c.name) + ": ground USLP passes the FECF and gives the packet on VC " +
                                         std::to_string(c.vcid));
        if (!got) {
            continue;
        }
        auto parsed = spp.unwrap(received.data(), received.size(), &why);
        check(parsed && parsed->apid == c.apid && parsed->data == c.payload && parsed->timestamp == 0x11223344,
              std::string(c.name) + ": ground SPP accepts it (telemetry, callsign AC1VL) and the payload matches" +
                  (parsed ? "" : ": " + why));
    }

    // Metadata as the flight cfdp_send_metadata() lays it out when the satellite sends a
    // file: directive, flags (checksum type 0, closure bit clear in reliable mode), file
    // size, and empty source and destination names (cfdp_task.c sets both to length 0)
    const uint8_t flightMeta[] = {0x07, 0x00, 0x00, 0x13, 0x22, 0x3A, 0x00, 0x00};
    cfdp_metadata_pdu_t meta{};
    int used = cfdp_decode_metadata(flightMeta, sizeof(flightMeta), &meta);
    check(used == static_cast<int>(sizeof(flightMeta)) && meta.file_size == 1253946 && meta.dst_filename[0] == '\0' &&
              !meta.closure_requested,
          "flight-layout Metadata with empty file names decodes on the ground");

    // Finished as the flight cfdp_send_fin() lays it out: status, then 01 00
    const uint8_t flightFin[] = {0x05, 0x00, 0x01, 0x00};
    cfdp_finished_pdu_t fin{};
    check(cfdp2_decode_finished(flightFin, sizeof(flightFin), &fin) > 0 && fin.condition_code == CFDP_COND_NO_ERROR &&
              fin.delivery_code == CFDP_DELIVERY_COMPLETE,
          "flight-layout Finished with its Filestore Response TLV decodes on the ground");

    std::vector<uint8_t> random(700);
    std::mt19937 rng(3);
    for (auto& b : random) {
        b = static_cast<uint8_t>(rng());
    }
    std::vector<uint8_t> flightCopy = random;
    fv_randomize(flightCopy.data(), flightCopy.size());
    std::vector<uint8_t> groundCopy = random;
    CCS_SL ccs{CCS_SLConfig{}};
    ccs.PseudoRandomize(groundCopy.data(), groundCopy.size());
    check(flightCopy == groundCopy, "randomizer: ground CCS_SL::PseudoRandomize equals flight ccsds_pseudorandomize");
}

void uplinkFile() {
    std::printf("\n-- Uplink command file --\n");
    UplinkFile file;
    file.timestamp = 1764547200;
    std::vector<uint8_t> bitmap(UPLINK_DISPLAY_BITMAP_SIZE, 0x3C);
    std::vector<uint8_t> four = {0, 0, 0, 7};
    std::vector<uint8_t> kepler(24, 0x40);
    std::vector<uint8_t> adcs(UPLINK_ADCS_PARAMETERS_SIZE, 0x00);
    // Apply both maps and the coils: as built, with coil x reversed
    const std::vector<uint8_t> adcsConfig = {0x07, 1, 2, 3, 1, 2, 3, 0x0F};
    const std::vector<uint8_t> adcsOverride = {1, 0x00, 0x1E}; // B-dot only for 30 min
    file.commands = {UplinkCommand::updateDisplay(bitmap),
                     UplinkCommand{UplinkCmd::TAKE_IV_CURVE, four},
                     UplinkCommand{UplinkCmd::SEND_IV_CURVE, {0}},
                     UplinkCommand{UplinkCmd::TRANSMIT_ON_OFF, {1}},
                     UplinkCommand{UplinkCmd::REBOOT, {0}},
                     UplinkCommand::takePhoto(1764547260),
                     UplinkCommand::sendPhoto(2),
                     UplinkCommand{UplinkCmd::SET_KEPLER_COEFF, kepler},
                     UplinkCommand::setUnixTime(1764547200),
                     UplinkCommand::setAdcsOpMode(1),
                     UplinkCommand{UplinkCmd::ADCS_UPDATE_PARAMS, adcs},
                     UplinkCommand::setPowerMode(2),
                     UplinkCommand{UplinkCmd::SET_ADCS_CONFIG, adcsConfig},
                     UplinkCommand{UplinkCmd::ADCS_OVERRIDE, adcsOverride}};
    auto bytes = buildUplinkFile(file);

    uint16_t nCmds = 0, types[16] = {};
    uint32_t ts = 0;
    bool ok = fv_uplink_parse(bytes.data(), bytes.size(), &nCmds, types, &ts) == 0;
    const size_t count = file.commands.size();
    bool order = ok && nCmds == count;
    for (uint16_t i = 0; order && i < count; i++) {
        order = types[i] == i + 1; // Every command type in order, from 1: type 0 is reserved
    }
    check(ok, "flight uplink_packet_parse accepts all " + std::to_string(count) + " commands");
    std::string got;
    for (uint16_t i = 0; ok && i < nCmds && i < 16; i++) {
        got += (i ? "," : "") + std::to_string(types[i]);
    }
    check(order && ts == file.timestamp, "flight reads the " + std::to_string(count) +
                                             " command types in order and the timestamp (types " + got + ", timestamp " +
                                             std::to_string(ts) + " of " + std::to_string(file.timestamp) + ")");
    std::string why;
    check(parseUplinkFile(bytes, &why).has_value(), "ground parseUplinkFile accepts the same file");

    auto bothReject = [&](std::vector<uint8_t> bad, const std::string& what) {
        uint16_t n = 0, t[16] = {};
        uint32_t s = 0;
        bool flightRejects = fv_uplink_parse(bad.data(), bad.size(), &n, t, &s) != 0;
        bool groundRejects = !parseUplinkFile(bad, nullptr).has_value();
        check(flightRejects && groundRejects, "flight and ground both reject " + what);
    };
    auto bad = bytes;
    bad[0] = 'X';
    bothReject(bad, "a wrong callsign");
    UplinkFile one;
    one.commands = {UplinkCommand::setPowerMode(3)};
    bothReject(buildUplinkFile(one), "power override 3");
    // The builder refuses type 0, so patch a valid command's type field (right after the 16-octet preamble)
    bad = buildUplinkFile(UplinkFile{0, {UplinkCommand::sendPhoto(1)}});
    bad[UPLINK_PREAMBLE_SIZE] = 0;
    bad[UPLINK_PREAMBLE_SIZE + 1] = 0;
    bothReject(bad, "command type 0 (reserved, was ENABLE_DISABLE_DEVICE)");
    one.commands = {UplinkCommand::setAdcsOpMode(2)};
    bothReject(buildUplinkFile(one), "ADCS op mode 2");
    bad = buildUplinkFile(UplinkFile{0, {UplinkCommand::sendPhoto(1)}});
    bad.push_back(0);
    bad[9] = static_cast<uint8_t>(bad[9] + 1); // message_size one longer than the command
    bothReject(bad, "octets left over after the last command");
}

} // namespace

// A beacon the flatsat's AT86RF215 sent (FEC on, PVDXos main 0c57157), recorded with the HackRF and cut after its SFD
// (1200 octets, as pvdx_trx.py captures them): the ground's FEC decoder must turn it back into a frame the flight
// parser accepts, CRC included. Pins the code (generator order, inverted outputs) to the real chip.
void recordedBeacon() {
    std::printf("\n-- Recorded flatsat beacon (FEC) --\n");
    std::ifstream in("test/vectors/flatsat_beacon_after_sfd.hex");
    std::string hex((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    std::vector<uint8_t> capture;
    for (size_t i = 0; i + 1 < hex.size(); i += 2) {
        capture.push_back(static_cast<uint8_t>(std::stoi(hex.substr(i, 2), nullptr, 16)));
    }
    check(!capture.empty(), "the recording is there (test/vectors/flatsat_beacon_after_sfd.hex)");
    std::string why;
    auto frame = decodeAfterSfd(capture.data(), capture.size(), &why);
    check(frame.has_value(), "ground FEC-decodes the recorded beacon" + (frame ? "" : ": " + why));
    if (!frame) {
        return;
    }
    std::vector<uint8_t> copy = *frame;
    fv_frame_t f{};
    check(fv_frame_parse(copy.data(), copy.size(), &f) == 0, "flight uslp_transfer_frame_parse accepts it (FECF)");
    const std::string callsign(pvdx::SAT_SPP_CALLSIGN.begin(), pvdx::SAT_SPP_CALLSIGN.end());
    check(std::string(frame->begin(), frame->end()).find(callsign) != std::string::npos,
          "it carries the satellite's callsign");
}

int main() {
    std::FILE* quiet = std::freopen("/dev/null", "w", stderr); // USLP and CFDP log to stderr per frame
    (void)quiet;
    std::cout.setstate(std::ios::failbit);                    // and to std::cout
    groundToFlight();
    flightToGround();
    uplinkFile();
    recordedBeacon();
    std::printf("\n%s (%d failed)\n", failures == 0 ? "All flight vector tests PASSED" : "Flight vector tests FAILED",
                failures);
    return failures == 0 ? 0 : 1;
}
