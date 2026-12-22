// See flight_shim.h. Only calls into the flight OS code; no wire logic of its own.

#include "flight_shim.h"

#include <string.h>

#include "ccsds.h"
#include "cfdp_pdu.h"
#include "spp.h"
#include "tasks/uhf_radio/uplink_password.h"
#include "uplink_parse.h"
#include "uslp.h"

static int uslp_ready = 0;

int fv_frame_parse(uint8_t *bytes, size_t len, fv_frame_t *out) {
    uslp_transfer_frame_view_t view;
    if (uslp_transfer_frame_parse(&view, bytes, (uint32_t)len)) {
        return -1;
    }
    out->scid = view.primary_header.spacecraft_id;
    out->src_dest = view.primary_header.src_or_dest;
    out->vcid = view.primary_header.virtual_channel_id;
    out->map_id = view.primary_header.map_id;
    out->bypass = view.primary_header.bypass_sequence_control_flag;
    out->count_len = view.primary_header.vc_frame_count_length;
    out->count = view.primary_header.vc_frame_count;
    out->rules = view.data_field_header.tfdz_construction_rules;
    out->upid = view.data_field_header.protocol_identifier;
    out->data = view.datafield;
    out->data_len = view.datafield_len;
    return 0;
}

int fv_frame_build(uint8_t vcid, uint8_t *sdu, uint16_t sdu_len, uint8_t *buf, size_t *len) {
    if (!uslp_ready) {
        uslp_init();
        uslp_ready = 1;
    }
    // RADIO_GMAP_ID in radio_routing.h: TFVN | SCID | VCID | MAP 0
    uint32_t gmap = ((uint32_t)USLP_TFVN << 26) | ((uint32_t)CCSDS_SCID << 10) | ((uint32_t)vcid << 4);
    return uslp_mapp_request(buf, len, sdu, sdu_len, gmap, SPP_VERSION_NUMBER, 1, USLP_QOS_EXPEDITED) ? -1 : 0;
}

void fv_randomize(uint8_t *data, size_t len) {
    ccsds_pseudorandomize(data, len);
}

int fv_spp_parse(uint8_t *bytes, size_t len, fv_spp_t *out) {
    spp_packet_view_t view;
    if (spp_packet_parse(&view, bytes, (uint32_t)len)) {
        return -1;
    }
    out->version = view.header.version_number;
    out->type = view.header.packet_type;
    out->sec_flag = view.header.secondary_header_flag;
    out->apid = view.header.application_process_id;
    out->seq_flags = view.header.sequence_flags;
    out->seq_count = view.header.sequence_count;
    out->timestamp = view.secondary_header.timestamp;
    out->boot_timestamp = view.secondary_header.boot_timestamp;
    memcpy(out->callsign, view.secondary_header.callsign, 6);
    memcpy(out->password, view.secondary_header.password, 4);
    out->data = (const uint8_t *)view.data;
    // data_length counts the secondary header too (spp.h)
    out->data_len = (size_t)view.header.data_length + 1 - (view.header.secondary_header_flag ? SPP_SECONDARY_HEADER_SIZE : 0);
    return 0;
}

void fv_uplink_password(uint8_t out[4]) {
    static const uint8_t password[] = UPLINK_PASSWORD;
    _Static_assert(sizeof(password) == 4, "UPLINK_PASSWORD must be 4 bytes");
    memcpy(out, password, 4);
}

int fv_spp_build(uint16_t apid, uint8_t type, const uint8_t callsign[6], const uint8_t *data, size_t len, uint8_t *buf,
                 size_t buf_size, size_t *out_len) {
    spp_primary_packet_header_t primary = {0};
    primary.version_number = SPP_VERSION_NUMBER;
    primary.packet_type = type;
    primary.secondary_header_flag = SPP_SECONDARY_HEADER_PRESENT;
    primary.application_process_id = apid;
    primary.sequence_flags = SPP_SEQ_FLAG_UNSEGMENTED_DATA;
    primary.sequence_count = 5;
    spp_secondary_packet_header_t secondary = {0};
    secondary.timestamp = 0x11223344u;
    secondary.boot_timestamp = 0x55667788u;
    memcpy(secondary.callsign, callsign, 6);
    return spp_packet_serialize(&primary, &secondary, data, len, buf, buf_size, out_len) ? -1 : 0;
}

int fv_cfdp_header(const uint8_t *pdu, size_t len, fv_cfdp_header_t *out) {
    cfdp_pdu_header_t h;
    int n = cfdp_pdu_header_parse(pdu, len, &h);
    if (n < 0) {
        return -1;
    }
    out->version = h.version_number;
    out->pdu_type = h.pdu_type;
    out->direction = h.direction;
    out->tx_mode = h.transmission_mode;
    out->crc = h.crc;
    out->large = h.largefile;
    out->entity_id_len = h.entity_id_len;
    out->data_len = h.pdu_data_length;
    out->source = h.source_entity_id;
    out->seq = h.transaction_seq;
    out->dest = h.dest_entity_id;
    out->header_len = n;
    return 0;
}

int fv_cfdp_metadata(const uint8_t *field, size_t len, uint8_t *closure, uint8_t *checksum_type, uint32_t *file_size) {
    cfdp_pdu_metadata_t m;
    if (cfdp_pdu_metadata_parse(field, len, &m) < 0) {
        return -1;
    }
    *closure = m.closure_req;
    *checksum_type = m.checksum_type;
    *file_size = m.file_length;
    return 0;
}

int fv_cfdp_filedata(const uint8_t *field, size_t len, uint32_t *offset, size_t *data_len) {
    cfdp_pdu_filedata_t f;
    if (cfdp_pdu_filedata_parse(field, len, false, false, &f) < 0) {
        return -1;
    }
    *offset = f.offset;
    *data_len = f.data.len;
    return 0;
}

int fv_cfdp_eof(const uint8_t *field, size_t len, uint8_t *cond, uint32_t *checksum, uint32_t *size) {
    cfdp_pdu_eof_t e;
    if (cfdp_pdu_eof_parse(field, len, false, &e) < 0) {
        return -1;
    }
    *cond = e.condition_code;
    *checksum = e.checksum;
    *size = e.filesize;
    return 0;
}

int fv_cfdp_ack(const uint8_t *field, size_t len, uint8_t *directive, uint8_t *subtype, uint8_t *cond, uint8_t *status) {
    cfdp_pdu_ack_t a;
    if (cfdp_pdu_ack_parse(field, len, &a) < 0) {
        return -1;
    }
    *directive = a.directive_code;
    *subtype = a.directive_subtype_code;
    *cond = a.condition_code;
    *status = a.transaction_status;
    return 0;
}

int fv_cfdp_finished(const uint8_t *field, size_t len, uint8_t *cond, uint8_t *delivery, uint8_t *status) {
    cfdp_pdu_finished_t f;
    if (cfdp_pdu_finished_parse(field, len, &f) < 0) {
        return -1;
    }
    *cond = f.condition_code;
    *delivery = f.delivery_code;
    *status = f.file_status;
    return 0;
}

int fv_cfdp_nak(const uint8_t *field, size_t len, uint32_t *scope_start, uint32_t *scope_end, uint32_t *first_start,
                uint32_t *first_end) {
    cfdp_pdu_nak_t n;
    if (cfdp_pdu_nak_parse(field, len, &n) < 0) {
        return -1;
    }
    *scope_start = n.start_of_scope;
    *scope_end = n.end_of_scope;
    cfdp_pdu_segment_request_t s;
    if (len < 16 || cfdp_pdu_segment_request_parse(field + 8, len - 8, &s) < 0) {
        return -1;
    }
    *first_start = s.start_offset;
    *first_end = s.end_offset;
    return 0;
}

int fv_uplink_parse(const uint8_t *buf, size_t len, uint16_t *n_cmds, uint16_t types[16], uint32_t *timestamp) {
    uplink_packet_t packet;
    if (uplink_packet_parse(&packet, buf, len)) {
        return -1;
    }
    *n_cmds = packet.n_cmds;
    *timestamp = packet.timestamp;
    for (uint16_t i = 0; i < packet.n_cmds && i < 16; i++) {
        types[i] = packet.cmds[i].type;
    }
    return 0;
}
