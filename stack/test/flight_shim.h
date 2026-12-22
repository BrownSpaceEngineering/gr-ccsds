#pragma once

// A thin C layer over the flight OS parsers and serializers (fsw/PVDXosV2/src), compiled on
// the host. The flight cfdp_pdu.h and the ground cfdp.h both define cfdp_pdu_header_t, so
// the C++ test cannot include both; it talks to the flight code through these plain types.
// Every function returns 0 on success.

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- src/ccsds/uslp.c ----
typedef struct {
    uint16_t scid;
    uint8_t src_dest, vcid, map_id, bypass, count_len, rules, upid;
    uint64_t count;
    const uint8_t *data;
    size_t data_len;
} fv_frame_t;
int fv_frame_parse(uint8_t *bytes, size_t len, fv_frame_t *out);
int fv_frame_build(uint8_t vcid, uint8_t *sdu, uint16_t sdu_len, uint8_t *buf, size_t *len);
void fv_randomize(uint8_t *data, size_t len); // ccsds_pseudorandomize (its own inverse)

// ---- src/ccsds/spp.c ----
typedef struct {
    uint8_t version, type, sec_flag, seq_flags;
    uint16_t apid, seq_count;
    uint32_t timestamp, boot_timestamp;
    uint8_t callsign[6];
    uint8_t password[4]; // Telecommands only (zero in telemetry)
    const uint8_t *data;
    size_t data_len; // User data, after the secondary header
} fv_spp_t;
int fv_spp_parse(uint8_t *bytes, size_t len, fv_spp_t *out);
// Builds a packet the way spp_wrap() does on the satellite: secondary header with callsign
int fv_spp_build(uint16_t apid, uint8_t type, const uint8_t callsign[6], const uint8_t *data, size_t len, uint8_t *buf,
                 size_t buf_size, size_t *out_len);

// ---- src/tasks/cfdp/cfdp_pdu.c (parse section). field points after the directive code ----
typedef struct {
    uint8_t version, pdu_type, direction, tx_mode, crc, large, entity_id_len;
    uint16_t data_len;
    uint32_t source, seq, dest;
    int header_len;
} fv_cfdp_header_t;
int fv_cfdp_header(const uint8_t *pdu, size_t len, fv_cfdp_header_t *out);
int fv_cfdp_metadata(const uint8_t *field, size_t len, uint8_t *closure, uint8_t *checksum_type, uint32_t *file_size);
int fv_cfdp_filedata(const uint8_t *field, size_t len, uint32_t *offset, size_t *data_len);
int fv_cfdp_eof(const uint8_t *field, size_t len, uint8_t *cond, uint32_t *checksum, uint32_t *size);
int fv_cfdp_ack(const uint8_t *field, size_t len, uint8_t *directive, uint8_t *subtype, uint8_t *cond, uint8_t *status);
int fv_cfdp_finished(const uint8_t *field, size_t len, uint8_t *cond, uint8_t *delivery, uint8_t *status);
int fv_cfdp_nak(const uint8_t *field, size_t len, uint32_t *scope_start, uint32_t *scope_end, uint32_t *first_start,
                uint32_t *first_end);

// ---- src/tasks/uhf_radio/uplink_password.h: the password the satellite requires in uplinked packets ----
void fv_uplink_password(uint8_t out[4]);

// ---- src/tasks/cfdp/uplink_parse.c ----
int fv_uplink_parse(const uint8_t *buf, size_t len, uint16_t *n_cmds, uint16_t types[16], uint32_t *timestamp);

#ifdef __cplusplus
}
#endif
