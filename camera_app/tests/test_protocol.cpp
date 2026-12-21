#include "camera_app/private_uart.h"
#include "camera_app/siyi.h"
#include "camera_app/mounting_cache.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>

struct captured {
    unsigned count;
    uint8_t opcode;
    uint16_t private_sequence;
};

static void capture_frame(void *opaque, const struct ca_private_frame *frame)
{
    struct captured *captured = (struct captured*)(opaque);
    struct ca_siyi_packet packet;
    size_t consumed;

    assert(frame->source == 0x34);
    assert(frame->destination == 0x2e);
    assert(frame->link == 0x6b);
    assert(frame->command == 0x16);
    assert(ca_siyi_parse_one(frame->payload, frame->payload_length,
                             &packet, &consumed) == 1);
    assert(consumed == frame->payload_length);
    captured->count++;
    captured->opcode = packet.opcode;
    captured->private_sequence = frame->sequence;
}

int main(void)
{
    {
        // Exact UniGCS A8 status query: header CRC32 and whole-frame CRC32.
        const uint8_t query[]={0x55,0x66,0xaa,0xbb,1,0,0,0,0,0,0,0x80,
                               0x2d,0x97,0x7a,0x34,0xb7,0xad,0x40,0xeb};
        uint8_t built[sizeof(query)];
        assert(ca_long_build(built,sizeof(built),1,0,0x80,nullptr,0)==sizeof(query));
        assert(memcmp(built,query,sizeof(query))==0);
        unsigned count=0;
        auto receive=[](void *opaque,const ca_private_frame *f) {
            assert(f->control==9 && f->command==0x80 && f->payload_length==0);
            assert(f->source==0xd0 && f->destination==0x34 && f->link==0x16);
            ++*static_cast<unsigned *>(opaque);
        };
        ca_private_parser network {};
        for(unsigned i=0;i<sizeof(query);i++)
            ca_private_network_parser_feed(&network,query+i,1,receive,&count);
        assert(count==1);
        // Bad header length and CRC must not block the following valid frame.
        built[5]=0xff;
        ca_private_network_parser_feed(&network,built,sizeof(built),receive,&count);
        ca_private_network_parser_feed(&network,query,sizeof(query),receive,&count);
        assert(count==2 && network.bad_header_crc>0);
        memcpy(built,query,sizeof(built)); built[19]^=1;
        ca_private_network_parser_feed(&network,built,sizeof(built),receive,&count);
        ca_private_network_parser_feed(&network,query,sizeof(query),receive,&count);
        assert(count==3 && network.bad_frame_crc>0);
        // The MCU parser must never dispatch old network frames.
        ca_private_parser uart {};
        ca_private_parser_feed(&uart,query,sizeof(query),receive,&count);
        assert(count==3);
    }
    uint8_t public_packet[64];
    uint8_t private_frame[128];
    uint8_t payload[] = {0xd4, 0xfe, 0xd2, 0xfe};
    size_t public_length;
    size_t private_length;
    struct ca_siyi_packet parsed;
    size_t consumed;
    struct ca_private_parser parser;
    struct captured captured = {};

    assert(ca_crc16((const uint8_t *)"123456789", 9) == 0x31c3);
    public_length = ca_siyi_build(public_packet, sizeof(public_packet), 1,
                                  3, 0x0e, payload, sizeof(payload));
    assert(public_length == 14);
    assert(ca_siyi_parse_one(public_packet, public_length, &parsed, &consumed) == 1);
    assert(consumed == public_length);
    assert(parsed.opcode == 0x0e && parsed.sequence == 3);
    assert(parsed.payload_length == sizeof(payload));
    assert(memcmp(parsed.payload, payload, sizeof(payload)) == 0);

    private_length = ca_private_build(private_frame, sizeof(private_frame),
                                      0x08, 42, 0x34, 0x2e, 0x6b, 0x16,
                                      public_packet, (uint16_t)public_length);
    assert(private_length == public_length + 14);
    ca_private_parser_init(&parser);
    ca_private_parser_feed(&parser, private_frame, 7, capture_frame, &captured);
    assert(captured.count == 0);
    ca_private_parser_feed(&parser, private_frame + 7, private_length - 7,
                           capture_frame, &captured);
    assert(captured.count == 1);
    assert(captured.opcode == 0x0e && captured.private_sequence == 42);
    assert(parser.bad_header_crc == 0 && parser.bad_frame_crc == 0);

    // A damaged length/header must not stall TCP reassembly waiting for a
    // bogus 4096-byte payload ahead of a valid short command.
    {
        const uint8_t corrupt_header[] = {0xaa, 9, 3, 0, 16, 0};
        ca_private_parser_init(&parser);
        ca_private_parser_feed(&parser, corrupt_header, sizeof(corrupt_header),
                               capture_frame, &captured);
        assert(parser.bad_header_crc == 1);
        ca_private_parser_feed(&parser, private_frame, private_length,
                               capture_frame, &captured);
        assert(captured.count == 2);
    }

    {
        static const uint8_t captured_public[] = {
            0x55, 0x66, 0x01, 0x00, 0x00, 0x03, 0x00, 0x0d, 0xb8, 0x5c};
        static const uint8_t captured_private[] = {
            0xaa, 0x08, 0x03, 0x0a, 0x00, 0x91, 0xb1, 0x00,
            0x34, 0x2e, 0x6b, 0x16, 0x55, 0x66, 0x01, 0x00,
            0x00, 0x03, 0x00, 0x0d, 0xb8, 0x5c, 0x0f, 0xa4};
        assert(ca_siyi_build(public_packet, sizeof(public_packet), 1, 3,
                             0x0d, NULL, 0) == sizeof(captured_public));
        assert(memcmp(public_packet, captured_public, sizeof(captured_public)) == 0);
        assert(ca_private_build(private_frame, sizeof(private_frame), 0x08,
                                177, 0x34, 0x2e, 0x6b, 0x16,
                                public_packet, sizeof(captured_public)) ==
               sizeof(captured_private));
        assert(memcmp(private_frame, captured_private, sizeof(captured_private)) == 0);
    }

    public_length = ca_siyi_build(public_packet, sizeof(public_packet), 2,
                                  99, 0x0a,
                                  (const uint8_t *)"\0\0\0\0\0\1\0\0", 8);
    assert(ca_siyi_rewrite_payload_byte(public_packet, public_length, 3, 1));
    assert(ca_siyi_parse_one(public_packet, public_length, &parsed, &consumed) == 1);
    assert(parsed.payload[3] == 1);
    assert(ca_siyi_opcode_known(0x0e));
    assert(ca_siyi_opcode_known(0x19));
    assert(ca_siyi_opcode_known(0x22));
    assert(ca_siyi_opcode_known(0x17));
    assert(!ca_siyi_opcode_known(0x7f));
    {
        struct ca_vehicle_state state = {};
        state.time_ms = 0x01020304U;
        state.attitude_rad[1] = 1.0f;
        state.lat_e7 = -352823360;
        state.alt_msl_cm = 61234;
        state.velocity_ned_m_s[2] = -1.5f;
        uint8_t payload[CA_SIYI_POSITION_LENGTH];
        ca_siyi_pack_attitude(payload, &state);
        assert(!memcmp(payload, "\x04\x03\x02\x01\0\0\0\0\0\0\x80\x3f", 12));
        ca_siyi_pack_position(payload, &state);
        assert(!memcmp(payload + 4, "\xc0\x57\xf8\xea", 4));    // lat
        assert(!memcmp(payload + 12, "\x32\xef\0\0\x32\xef\0\0", 8)); // both altitudes
        assert(!memcmp(payload + 28, "\x24\xfa\xff\xff", 4)); // -1500 mm/s down
        // found whole, split across calls and after junk; not with a bad CRC or as a bare pattern
        uint8_t raw[CA_SIYI_MIN_PACKET + CA_SIYI_POSITION_LENGTH];
        const size_t raw_length = ca_siyi_build(raw, sizeof(raw), 1, 7, 0x3e, payload, CA_SIYI_POSITION_LENGTH);
        ca_siyi_vehicle_feed scan = {};
        assert(scan.external_data(raw, raw_length, 1000));
        scan = {};
        assert(!scan.external_data((const uint8_t *)"\xfd\x55\x66", 3, 1000));
        assert(!scan.external_data(raw, 9, 1000));
        assert(scan.external_data(raw + 9, raw_length - 9, 1000));
        scan = {};
        raw[20] ^= 1U;
        assert(!scan.external_data(raw, raw_length, 1000));
        const uint8_t pattern[] = {0x55, 0x66, 0, 0, 0, 0, 0, 0x22, 0, 0, 0, 0};
        assert(!scan.external_data(pattern, sizeof(pattern), 1000));
        const size_t attitude_length = ca_siyi_build(raw, sizeof(raw), 1, 8, 0x22,
                                                      payload, CA_SIYI_ATTITUDE_LENGTH);
        assert(scan.external_data(raw, attitude_length, 1000));
        assert(!scan.external_data(raw, 3, 1000));
        assert(scan.external_data(raw + 3, attitude_length - 3, 1000));
        assert(!scan.external_data(pattern, sizeof(pattern), 1000));

        ca_siyi_vehicle_feed feed = {};
        feed.own_attitude = feed.own_position = true;
        assert(feed.own_reply(0x22, 2) && feed.own_reply(0x3e, 2) && !feed.own_reply(0x0d, 2));
        assert(!feed.own_reply(0x22, 1) && !feed.own_reply(0x3e, 0));
        uint8_t ack[CA_SIYI_MIN_PACKET + 1];
        const uint8_t ok = 1;
        ca_siyi_build(ack, sizeof(ack), 2, 9, 0x22, &ok, 1);
        assert(feed.log_reply(ack, sizeof(ack), 1000));
        assert(!feed.log_reply(ack, sizeof(ack), 1999));
        assert(feed.log_reply(ack, sizeof(ack), 2000));
        ca_siyi_build(ack, sizeof(ack), 2, 10, 0x3e, &ok, 1);
        assert(feed.log_reply(ack, sizeof(ack), 2000));
        assert(!feed.log_reply(ack, sizeof(ack), 2001));
        ca_siyi_packet request = {};
        size_t consumed;
        assert(ca_siyi_parse_one(raw, attitude_length, &request, &consumed) == 1);
        feed.client_sent(request, 1000);
        assert(!feed.own_reply(0x22, 2) && feed.own_reply(0x3e, 2));
        ca_siyi_build(ack, sizeof(ack), 2, 11, 0x22, &ok, 1);
        assert(feed.log_reply(ack, sizeof(ack), 2001));
        feed.own_attitude = true;
        feed.external_data(raw, attitude_length, 2000);
        assert(feed.own_reply(0x22, 2) && feed.own_reply(0x3e, 2));
        assert(feed.client_active(3999));
        feed.external_data(pattern, sizeof(pattern), 4000);
        assert(!feed.client_active(4000));
    }
    puts("PASS protocol framing and stream parser");
    // the gimbal's reported mounting direction survives an app restart
    char cache[] = "/tmp/camera-app-mounting-XXXXXX";
    int cache_fd = mkstemp(cache);
    assert(cache_fd >= 0 && close(cache_fd) == 0);
    assert(ca_mounting_cache_load(cache) == 0);
    ca_mounting_cache_save(cache, 0);
    ca_mounting_cache_save(cache, 3);
    assert(ca_mounting_cache_load(cache) == 0);
    ca_mounting_cache_save(cache, 1);
    assert(ca_mounting_cache_load(cache) == 1);
    struct stat before, after;
    assert(stat(cache, &before) == 0);
    ca_mounting_cache_save(cache, 1); // unchanged: no write
    assert(stat(cache, &after) == 0 && before.st_mtim.tv_nsec == after.st_mtim.tv_nsec &&
           before.st_mtim.tv_sec == after.st_mtim.tv_sec);
    ca_mounting_cache_save(cache, 2);
    assert(ca_mounting_cache_load(cache) == 2);
    char unfinished[64];
    snprintf(unfinished, sizeof(unfinished), "%s.new", cache);
    assert(access(unfinished, F_OK) < 0); // replaced by rename, nothing left behind
    assert(unlink(cache) == 0 && ca_mounting_cache_load(cache) == 0);

    return 0;
}
