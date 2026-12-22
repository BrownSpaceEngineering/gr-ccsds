/*
 * test_pdu.c — Unit tests for PDU encode/decode round-trips and checksum
 *
 * Each test prints PASS or FAIL. Returns 0 if all pass.
 */

#include "cfdp.h"
#include "cfdp_class2.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <unistd.h>

static int failures = 0;

#define CHECK(cond, msg) \
    do { \
        if (!(cond)) { \
            fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
            failures++; \
        } else { \
            printf("PASS: %s\n", msg); \
        } \
    } while (0)

/* -----------------------------------------------------------------------
 * PDU Header round-trip
 * ---------------------------------------------------------------------- */
static void test_header_roundtrip(void)
{
    cfdp_pdu_header_t orig = {
        .version            = 1,
        .pdu_type           = CFDP_PDU_FILE_DIRECTIVE,
        .direction          = CFDP_DIR_TOWARD_RECEIVER,
        .tx_mode            = CFDP_TX_MODE_UNACKNOWLEDGED,
        .crc_flag           = false,
        .large_file         = false,
        .data_field_len     = 42,
        .entity_id_len      = 2,
        .seq_num_len        = 2,
        .source_entity_id   = 0x1234,
        .dest_entity_id     = 0x5678,
        .transaction_seq_num= 0xABCD,
    };

    uint8_t buf[64];
    int enc = cfdp_encode_header(&orig, buf, sizeof(buf));
    CHECK(enc > 0, "header encode returns positive length");

    cfdp_pdu_header_t decoded = {0};
    int dec = cfdp_decode_header(buf, (size_t)enc + orig.data_field_len,
                                 &decoded);
    CHECK(dec == enc, "header decode consumes same bytes as encode");

    CHECK(decoded.version            == orig.version,            "version");
    CHECK(decoded.pdu_type           == orig.pdu_type,           "pdu_type");
    CHECK(decoded.direction          == orig.direction,          "direction");
    CHECK(decoded.tx_mode            == orig.tx_mode,            "tx_mode");
    CHECK(decoded.data_field_len     == orig.data_field_len,     "data_field_len");
    CHECK(decoded.entity_id_len      == orig.entity_id_len,      "entity_id_len");
    CHECK(decoded.seq_num_len        == orig.seq_num_len,        "seq_num_len");
    CHECK(decoded.source_entity_id   == orig.source_entity_id,   "source_entity_id");
    CHECK(decoded.dest_entity_id     == orig.dest_entity_id,     "dest_entity_id");
    CHECK(decoded.transaction_seq_num== orig.transaction_seq_num,"transaction_seq_num");
}

/* -----------------------------------------------------------------------
 * Metadata PDU round-trip
 * ---------------------------------------------------------------------- */
static void test_metadata_roundtrip(void)
{
    cfdp_metadata_pdu_t orig = {
        .closure_requested = true,
        .checksum_type     = CFDP_CHECKSUM_MODULAR,
        .file_size         = 123456,
    };
    strncpy(orig.src_filename, "/data/telemetry.bin", CFDP_MAX_FILENAME_LEN);
    strncpy(orig.dst_filename, "telemetry.bin",       CFDP_MAX_FILENAME_LEN);

    uint8_t buf[512];
    int enc = cfdp_encode_metadata(&orig, buf, sizeof(buf));
    CHECK(enc > 0, "metadata encode returns positive length");

    cfdp_metadata_pdu_t dec = {0};
    int consumed = cfdp_decode_metadata(buf, (size_t)enc, &dec);
    CHECK(consumed == enc, "metadata decode consumes same bytes as encode");

    CHECK(dec.closure_requested == orig.closure_requested, "closure_requested");
    CHECK(dec.checksum_type     == orig.checksum_type,     "checksum_type");
    CHECK(dec.file_size         == orig.file_size,         "file_size");
    CHECK(strcmp(dec.src_filename, orig.src_filename) == 0, "src_filename");
    CHECK(strcmp(dec.dst_filename, orig.dst_filename) == 0, "dst_filename");
}

/* -----------------------------------------------------------------------
 * File Data PDU round-trip
 * ---------------------------------------------------------------------- */
static void test_file_data_roundtrip(void)
{
    uint8_t  payload[8] = { 0xDE, 0xAD, 0xBE, 0xEF, 0x01, 0x02, 0x03, 0x04 };
    cfdp_file_data_pdu_t orig = {
        .offset   = 0x400,
        .data     = payload,
        .data_len = sizeof(payload),
    };

    uint8_t buf[64];
    int enc = cfdp_encode_file_data(&orig, buf, sizeof(buf));
    CHECK(enc == (int)(4 + sizeof(payload)), "file_data encode length");

    cfdp_file_data_pdu_t dec = {0};
    int consumed = cfdp_decode_file_data(buf, (size_t)enc, &dec);
    CHECK(consumed == enc, "file_data decode consumes all bytes");
    CHECK(dec.offset   == orig.offset,   "offset");
    CHECK(dec.data_len == orig.data_len, "data_len");
    CHECK(memcmp(dec.data, orig.data, orig.data_len) == 0, "payload bytes");
}

/* -----------------------------------------------------------------------
 * EOF PDU round-trip
 * ---------------------------------------------------------------------- */
static void test_eof_roundtrip(void)
{
    cfdp_eof_pdu_t orig = {
        .condition_code = CFDP_COND_NO_ERROR,
        .checksum       = 0xDEADBEEF,
        .file_size      = 4096,
    };

    uint8_t buf[16];
    int enc = cfdp_encode_eof(&orig, buf, sizeof(buf));
    CHECK(enc == 10, "eof encode length == 10");

    cfdp_eof_pdu_t dec = {0};
    int consumed = cfdp_decode_eof(buf, (size_t)enc, &dec);
    CHECK(consumed == enc, "eof decode consumes all bytes");
    CHECK(dec.condition_code == orig.condition_code, "condition_code");
    CHECK(dec.checksum       == orig.checksum,       "checksum");
    CHECK(dec.file_size      == orig.file_size,      "eof file_size");
}

/* -----------------------------------------------------------------------
 * Checksum: known value
 *
 * The modular checksum of the 8-byte sequence:
 *   [0x01, 0x02, 0x03, 0x04,  0x05, 0x06, 0x07, 0x08]
 *
 * Word 0: 0x01020304
 * Word 1: 0x05060708
 * Sum   : 0x06080A0C
 * ---------------------------------------------------------------------- */
static void test_checksum_known(void)
{
    uint8_t data[8] = { 0x01, 0x02, 0x03, 0x04,
                         0x05, 0x06, 0x07, 0x08 };
    uint32_t sum = cfdp_checksum_modular(0, data, sizeof(data));
    CHECK(sum == 0x06080A0Cu, "modular checksum known value");
}

/* Verify that chunking gives the same result as one-shot */
static void test_checksum_incremental(void)
{
    uint8_t data[12] = { 0x11, 0x22, 0x33, 0x44,
                          0x55, 0x66, 0x77, 0x88,
                          0x99, 0xAA, 0xBB, 0xCC };

    uint32_t sum_full  = cfdp_checksum_modular(0, data, sizeof(data));

    /* Compute in two 4-byte chunks */
    uint32_t sum_inc   = cfdp_checksum_modular(0, data,     4);
    sum_inc            = cfdp_checksum_modular(sum_inc, data + 4, 4);
    sum_inc            = cfdp_checksum_modular(sum_inc, data + 8, 4);

    CHECK(sum_full == sum_inc, "incremental checksum matches full checksum");
}

/* -----------------------------------------------------------------------
 * Edge cases
 * ---------------------------------------------------------------------- */
static void test_encode_buf_too_small(void)
{
    cfdp_eof_pdu_t eof = {
        .condition_code = CFDP_COND_NO_ERROR,
        .checksum       = 0,
        .file_size      = 0,
    };
    uint8_t tiny[4];
    int rc = cfdp_encode_eof(&eof, tiny, sizeof(tiny));
    CHECK(rc == CFDP_ERR_BUF_TOO_SMALL, "eof encode into tiny buffer errors");
}

static void test_decode_truncated_header(void)
{
    /* Feed only 2 bytes of header — must fail gracefully */
    uint8_t two_bytes[2] = { 0x20, 0x00 };
    cfdp_pdu_header_t hdr;
    int rc = cfdp_decode_header(two_bytes, sizeof(two_bytes), &hdr);
    CHECK(rc == CFDP_ERR_INVALID_PDU, "truncated header decode fails cleanly");
}

/* Chunks of odd lengths, summed with their file offsets, give the whole-file sum */
static void test_checksum_unaligned_chunks(void)
{
    uint8_t data[1000];
    for (size_t i = 0; i < sizeof(data); i++) data[i] = (uint8_t)(i * 37 + 11);
    uint32_t whole = cfdp_checksum_modular(CFDP_MODULAR_SUM_INIT, data, sizeof(data));
    uint32_t chunked = CFDP_MODULAR_SUM_INIT;
    for (uint32_t off = 0; off < sizeof(data); off += 459) {
        size_t n = sizeof(data) - off < 459 ? sizeof(data) - off : 459;
        chunked = cfdp_checksum_modular_at(chunked, off, data + off, n);
    }
    CHECK(chunked == whole, "checksum of 459-octet chunks with offsets equals whole-file checksum");
}

/* -----------------------------------------------------------------------
 * Wire bit positions (CCSDS 727.0-B-5, and the PVDX flight CFDP in
 * fsw/PVDXosV2/src/tasks/cfdp/cfdp_pdu.c). Round trips alone cannot catch
 * a field that both sides put in the same wrong place.
 * ---------------------------------------------------------------------- */
static void test_wire_bits(void)
{
    uint8_t buf[64];
    cfdp_pdu_header_t hdr = {
        .version = 1, .pdu_type = CFDP_PDU_FILE_DATA,
        .direction = CFDP_DIR_TOWARD_RECEIVER, .tx_mode = CFDP_TX_MODE_ACKNOWLEDGED,
        .entity_id_len = 4, .seq_num_len = 4,
        .source_entity_id = 0x50564485u, .dest_entity_id = 0x02u, .transaction_seq_num = 7,
    };
    int n = cfdp_encode_header(&hdr, buf, sizeof(buf));
    CHECK(n == 16, "4-octet IDs give a 16-octet header");
    CHECK(((buf[0] >> 4) & 1u) == 1u, "File Data PDU sets the PDU type bit to 1");
    CHECK(buf[3] == 0x33, "octet 3 encodes 4-octet entity IDs and sequence numbers");
    hdr.pdu_type = CFDP_PDU_FILE_DIRECTIVE;
    cfdp_encode_header(&hdr, buf, sizeof(buf));
    CHECK(((buf[0] >> 4) & 1u) == 0u, "File Directive PDU clears the PDU type bit");

    cfdp_metadata_pdu_t meta = { .closure_requested = true, .checksum_type = CFDP_CHECKSUM_MODULAR };
    cfdp_encode_metadata(&meta, buf, sizeof(buf));
    CHECK(buf[1] == 0x40, "Metadata closure requested is bit 6");

    cfdp_ack_pdu_t ack = {
        .acked_directive = CFDP_DIRECTIVE_FINISHED, .directive_subtype = 1,
        .condition_code = CFDP_COND_NO_ERROR, .transaction_status = CFDP_TX_STATUS_TERMINATED,
    };
    cfdp2_encode_ack(&ack, buf, sizeof(buf));
    CHECK(buf[1] == 0x51, "ACK(Finished) octet 1 is directive 5, subtype 0001");
    CHECK(buf[2] == 0x02, "ACK transaction status is bits 1-0");
    cfdp_ack_pdu_t ack_dec = {0};
    cfdp2_decode_ack(buf, 3, &ack_dec);
    CHECK(ack_dec.directive_subtype == 1, "ACK subtype decodes from bits 3-0");

    cfdp_finished_pdu_t fin = {
        .condition_code = CFDP_COND_NO_ERROR, .delivery_code = CFDP_DELIVERY_INCOMPLETE,
        .file_status = CFDP_FILESTATUS_RETAINED,
    };
    int fin_len = cfdp2_encode_finished(&fin, buf, sizeof(buf));
    CHECK(buf[1] == 0x06, "Finished delivery code is bit 2, file status bits 1-0");
    CHECK(fin_len == 4 && buf[2] == 0x01 && buf[3] == 0x00,
          "Finished carries the empty Filestore Response TLV the flight requires");

    cfdp_finished_pdu_t fin_err = {
        .condition_code = CFDP_COND_FILE_CHECKSUM_FAILURE, .delivery_code = CFDP_DELIVERY_COMPLETE,
        .file_status = CFDP_FILESTATUS_DISCARDED_ERROR, .fault_entity_id = 0x02, .fault_entity_id_len = 4,
    };
    fin_len = cfdp2_encode_finished(&fin_err, buf, sizeof(buf));
    CHECK(fin_len == 10 && buf[4] == 0x06 && buf[5] == 4 && buf[9] == 0x02,
          "Finished with an error carries the Fault Location TLV");
}

/* -----------------------------------------------------------------------
 * Main
 * ---------------------------------------------------------------------- */

/* -----------------------------------------------------------------------
 * Sender: a NAK before EOF arrived doesn't stand in for ACK(EOF)
 *
 * Seen on the flat sat (soak run 20261221T064756Z): the Metadata and EOF
 * were lost, PVDXos NAKed the Metadata when the File Data came, and the
 * sender took the NAK as an ACK(EOF): it re-sent the Metadata and waited
 * for a Finished that the receiver, still without EOF, could never send.
 * ---------------------------------------------------------------------- */

typedef struct {
    int     metadata_sent, eof_sent;
    int     eof_after_resent_metadata;  /* EOFs sent after the 2nd Metadata */
    bool    nak_pending, nak_given;
    cfdp2_sender_t *s;
} lossy_link_t;

static int directive_of(const uint8_t *buf, size_t len, bool *is_data)
{
    cfdp_pdu_header_t hdr;
    int n = cfdp_decode_header(buf, len, &hdr);
    if (n < 0) return -1;
    *is_data = hdr.pdu_type == CFDP_PDU_FILE_DATA;
    return *is_data ? -1 : buf[n];
}

static cfdp_status_t lossy_send(cfdp_transport_t *t, const uint8_t *buf, size_t len)
{
    lossy_link_t *l = t->priv;
    bool is_data = false;
    int code = directive_of(buf, len, &is_data);
    if (code == CFDP_DIRECTIVE_METADATA) {
        l->metadata_sent++;            /* The first one is lost */
    } else if (code == CFDP_DIRECTIVE_EOF) {
        l->eof_sent++;                 /* So is the first EOF */
        if (l->metadata_sent >= 2) l->eof_after_resent_metadata++;
    } else if (is_data && !l->nak_given) {
        l->nak_pending = true;         /* File Data without Metadata: NAK [0,0) */
    }
    return CFDP_OK;
}

static int lossy_recv(cfdp_transport_t *t, uint8_t *buf, size_t max_len)
{
    lossy_link_t *l = t->priv;
    if (!l->nak_pending || l->eof_sent == 0) return 0;  /* Answer once the sender waits */
    l->nak_pending = false;
    l->nak_given = true;

    cfdp_nak_pdu_t nak = {.scope_start = 0, .scope_end = 0, .gap_count = 1, .gaps = {{0, 0}}};
    uint8_t df[64];
    int dlen = cfdp2_encode_nak(&nak, df, sizeof(df));
    cfdp_pdu_header_t hdr = {
        .version = 1, .pdu_type = CFDP_PDU_FILE_DIRECTIVE, .direction = CFDP_DIR_TOWARD_SENDER,
        .tx_mode = CFDP_TX_MODE_ACKNOWLEDGED, .data_field_len = (uint16_t)dlen,
        .entity_id_len = l->s->entity_id_len, .seq_num_len = l->s->seq_num_len,
        .source_entity_id = l->s->source_entity_id, .dest_entity_id = l->s->dest_entity_id,
        .transaction_seq_num = l->s->seq_num,
    };
    int hlen = cfdp_encode_header(&hdr, buf, max_len);
    memcpy(buf + hlen, df, (size_t)dlen);
    return hlen + dlen;
}

static void test_sender_resends_eof_after_an_early_nak(void)
{
    char path[512];
    const char *dir = getenv("TMPDIR");
    snprintf(path, sizeof(path), "%s/cfdp_test_XXXXXX", dir && *dir ? dir : "/tmp");
    int fd = mkstemp(path);
    CHECK(fd >= 0, "early NAK: temp file");
    if (fd < 0) return;
    CHECK(write(fd, "PVDX uplink", 11) == 11, "early NAK: temp file written");
    close(fd);

    cfdp2_sender_t s;
    lossy_link_t link = {0};
    link.s = &s;
    cfdp_transport_t t = {.send = lossy_send, .recv = lossy_recv, .priv = &link};
    CHECK(cfdp2_sender_init(&s, 1, 2, 7, 1, 1, 64, &t) == CFDP_OK, "early NAK: sender init");
    CHECK(cfdp2_sender_start(&s, path, "uplink.bin") == CFDP_OK, "early NAK: sender start");

    /* Far fewer steps than the 5 s ACK timer would need to resend EOF on its own */
    for (int i = 0; i < 50 && link.eof_after_resent_metadata == 0; i++) {
        if (cfdp2_sender_step(&s) != CFDP_OK) break;
    }
    CHECK(link.metadata_sent == 2, "early NAK: Metadata re-sent");
    CHECK(link.eof_after_resent_metadata == 1, "early NAK: EOF sent again after it, not taken as ACKed");
    cfdp2_sender_destroy(&s);
    unlink(path);
}

int main(void)
{
    printf("=== CFDP PDU Unit Tests ===\n\n");

    printf("-- Header round-trip --\n");
    test_header_roundtrip();

    printf("\n-- Metadata round-trip --\n");
    test_metadata_roundtrip();

    printf("\n-- File Data round-trip --\n");
    test_file_data_roundtrip();

    printf("\n-- EOF round-trip --\n");
    test_eof_roundtrip();

    printf("\n-- Checksum --\n");
    test_checksum_known();
    test_checksum_incremental();
    test_checksum_unaligned_chunks();

    printf("\n-- Wire bit positions --\n");
    test_wire_bits();

    printf("\n-- Edge cases --\n");
    test_encode_buf_too_small();
    test_decode_truncated_header();

    printf("\n-- Class 2 sender --\n");
    test_sender_resends_eof_after_an_early_nak();

    printf("\n===========================\n");
    if (failures == 0) {
        printf("All tests PASSED.\n");
        return 0;
    } else {
        printf("%d test(s) FAILED.\n", failures);
        return 1;
    }
}