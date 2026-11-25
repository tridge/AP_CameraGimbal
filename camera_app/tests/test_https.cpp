/* Exercises camera_app/https.h against tests/test_https.py's loopback TLS
 * server. Usage: test_https <port> <ca.pem> <other-ca.pem> */
#include "camera_app/https.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <mutex>
#include <string>
#include <sys/socket.h>
#include <vector>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <time.h>
#include <unistd.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); } } while (0)

static double now_s()
{
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* A DNS server on loopback, for names the C library is not asked about (the client is told this server, so it asks it
 * and nothing else). `mode` says how it answers; it records the name it was asked for. */
enum dns_mode { DNS_ANSWER, DNS_CNAME_THEN_A, DNS_SPOOF_FIRST, DNS_NXDOMAIN, DNS_SILENT, DNS_OTHER_NAME_A, DNS_WRONG_QUESTION,
                DNS_CNAME_ONLY, DNS_TRUNCATED };
struct fake_dns {
    int fd = -1;
    unsigned port = 0;
    std::atomic<int> mode{DNS_ANSWER};
    std::atomic<bool> done{false};
    std::atomic<int> queries{0};
    std::string asked_name;
    std::mutex asked_lock;
    std::string asked()
    {
        std::lock_guard<std::mutex> hold(asked_lock);
        return asked_name;
    }
    std::thread worker;

    bool start()
    {
        fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
        sockaddr_in a = {};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (fd < 0 || bind(fd, (sockaddr *)&a, sizeof(a)) != 0) return false;
        socklen_t length = sizeof(a);
        getsockname(fd, (sockaddr *)&a, &length);
        port = ntohs(a.sin_port);
        timeval timeout = {0, 100000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        worker = std::thread([this] { serve(); });
        return true;
    }
    void stop()
    {
        done = true;
        if (worker.joinable()) worker.join();
        if (fd >= 0) close(fd);
    }
    void serve()
    {
        while (!done) {
            unsigned char q[512];
            sockaddr_in from;
            socklen_t from_length = sizeof(from);
            const ssize_t n = recvfrom(fd, q, sizeof(q), 0, (sockaddr *)&from, &from_length);
            if (n < 13) continue;
            queries++;
            std::string name;
            size_t pos = 12;
            while (pos < (size_t)n && q[pos]) {
                if (!name.empty()) name += '.';
                name.append((const char *)q + pos + 1, q[pos]);
                pos += 1U + q[pos];
            }
            {
                std::lock_guard<std::mutex> hold(asked_lock);
                asked_name = name;
            }
            const size_t question_end = pos + 5; /* the zero, type and class */
            const int m = mode.load();
            if (m == DNS_SILENT) continue;
            std::vector<unsigned char> reply(q, q + question_end);
            reply[2] = 0x81; reply[3] = m == DNS_NXDOMAIN ? 0x83 : 0x80; /* a response, no error unless NXDOMAIN */
            reply[6] = 0; reply[7] = 0; reply[8] = reply[9] = reply[10] = reply[11] = 0;
            auto add_a = [&](unsigned char last) {
                const unsigned char rr[] = {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 127, 0, 0, last};
                reply.insert(reply.end(), rr, rr + sizeof(rr));
                reply[7]++;
            };
            if (m == DNS_CNAME_THEN_A || m == DNS_CNAME_ONLY) { /* alias.<name> (compressed) first; the alias's address follows */
                const unsigned char rr[] = {0xC0, 0x0C, 0, 5, 0, 1, 0, 0, 0, 60, 0, 8, 5, 'a', 'l', 'i', 'a', 's', 0xC0, 0x0C};
                reply.insert(reply.end(), rr, rr + sizeof(rr));
                reply[7]++;
                if (m == DNS_CNAME_THEN_A) { /* a record for another name comes first and must not be used */
                    const unsigned char other[] = {5, 'o', 't', 'h', 'e', 'r', 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 10, 9, 9, 9};
                    reply.insert(reply.end(), other, other + sizeof(other));
                    reply[7]++;
                    const unsigned char rr2[] = {5, 'a', 'l', 'i', 'a', 's', 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 127, 0, 0, 1};
                    reply.insert(reply.end(), rr2, rr2 + sizeof(rr2));
                    reply[7]++;
                }
            } else if (m == DNS_OTHER_NAME_A) { /* an address, but for a name nobody asked about */
                const unsigned char rr[] = {5, 'o', 't', 'h', 'e', 'r', 0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 10, 9, 9, 9};
                reply.insert(reply.end(), rr, rr + sizeof(rr));
                reply[7]++;
            } else if (m == DNS_WRONG_QUESTION) { /* the right id, but the question is for another name */
                reply[13] ^= 0x20 ^ 0x01; /* the first letter changes (not just its case) */
                add_a(9);
            } else if (m == DNS_TRUNCATED) { /* cut short: the client must go on to another server, not use this */
                reply[2] |= 0x02;
                add_a(9);
            } else if (m == DNS_ANSWER || m == DNS_SPOOF_FIRST) {
                if (m == DNS_SPOOF_FIRST) { /* a packet with the wrong id, which must be ignored, then the real one */
                    std::vector<unsigned char> bad = reply;
                    bad[0] ^= 0xFF;
                    bad.insert(bad.end(), {0xC0, 0x0C, 0, 1, 0, 1, 0, 0, 0, 60, 0, 4, 10, 9, 9, 9});
                    bad[7] = 1;
                    sendto(fd, bad.data(), bad.size(), 0, (sockaddr *)&from, from_length);
                }
                add_a(1);
            }
            sendto(fd, reply.data(), reply.size(), 0, (sockaddr *)&from, from_length);
        }
    }
};

static int get(ca_https *c, const char *path, ca_https_response &r, char *body, size_t cap, char *error, size_t error_size)
{
    ca_https_req q = {};
    q.method = "GET";
    q.path = path;
    q.fd = -1;
    r = ca_https_response {};
    r.body = body;
    r.body_capacity = cap;
    return ca_https_request(c, &q, &r, error, error_size);
}

int main(int argc, char **argv)
{
    if (argc != 4) return 2;
    const unsigned port = (unsigned)atoi(argv[1]);
    const char *ca = argv[2], *other_ca = argv[3];
    char error[200] = "", body[8192];
    ca_https_response r;
    std::atomic<bool> stop(false);
    ca_https_options options = {};
    options.ca_file = ca;
    options.stop = &stop;

    CHECK(ca_https_clock_plausible());

    /* a certificate for the wrong name, or from the wrong CA, is refused */
    options.server_name = "wrong.example";
    CHECK(ca_https_connect("127.0.0.1", port, &options, error, sizeof(error)) == NULL);
    CHECK(strstr(error, "certificate") != NULL);
    options.server_name = NULL;
    ca_https_options wrong = options;
    wrong.ca_file = other_ca;
    CHECK(ca_https_connect("localhost", port, &wrong, error, sizeof(error)) == NULL);
    CHECK(strstr(error, "certificate") != NULL);
    wrong.ca_file = "/nonexistent.pem";
    CHECK(ca_https_connect("localhost", port, &wrong, error, sizeof(error)) == NULL);
    CHECK(ca_https_connect("localhost", 1, &options, error, sizeof(error)) == NULL); /* nothing listens */

    /* the same roots given as text, as the cameras that build them into the program do, and the wrong ones refused */
    auto read_text = [](const char *path) {
        std::string text;
        FILE *f = fopen(path, "rb");
        char chunk[4096];
        size_t n;
        while (f && (n = fread(chunk, 1, sizeof(chunk), f)) > 0) text.append(chunk, n);
        if (f) fclose(f);
        return text;
    };
    const std::string pem = read_text(ca), other_pem = read_text(other_ca);
    ca_https_options text_options = options;
    text_options.ca_file = NULL;
    text_options.ca_pem = pem.c_str();
    ca_https *from_text = ca_https_connect("localhost", port, &text_options, error, sizeof(error));
    CHECK(from_text != NULL);
    if (from_text) {
        char reply[64];
        ca_https_response rt;
        CHECK(get(from_text, "/json", rt, reply, sizeof(reply), error, sizeof(error)) == CA_HTTPS_OK && rt.status == 200);
        ca_https_close(from_text);
    }
    text_options.ca_pem = other_pem.c_str();
    CHECK(ca_https_connect("localhost", port, &text_options, error, sizeof(error)) == NULL && strstr(error, "certificate") != NULL);
    text_options.ca_pem = "not a certificate\n";
    CHECK(ca_https_connect("localhost", port, &text_options, error, sizeof(error)) == NULL);

    ca_https *c = ca_https_connect("localhost", port, &options, error, sizeof(error));
    if (!c) { fprintf(stderr, "FAIL connect: %s\n", error); return 1; }

    /* content-length and chunked bodies on one kept-alive connection */
    CHECK(get(c, "/json", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK);
    CHECK(r.status == 200 && !strcmp(body, "{\"ok\":true}"));
    CHECK(get(c, "/chunked", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK);
    CHECK(r.status == 200 && !strcmp(body, "hello world"));
    CHECK(get(c, "/count", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK);
    CHECK(!strcmp(body, "2")); /* two TLS connections so far: the one made from PEM text, and this one */

    /* statuses and headers */
    CHECK(get(c, "/nobody", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK);
    CHECK(r.status == 204 && r.body_length == 0);
    CHECK(get(c, "/missing", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK);
    CHECK(r.status == 404 && strstr(body, "not found"));
    CHECK(get(c, "/resume", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK);
    CHECK(r.status == 308 && !strcmp(r.range, "bytes=0-99") && !strcmp(r.location, "https://example.test/next") &&
          !strcmp(r.retry_after, "7"));

    /* a body longer than the buffer is read and cut */
    char small[100];
    CHECK(get(c, "/big", r, small, sizeof(small), error, sizeof(error)) == CA_HTTPS_OK);
    CHECK(r.truncated && r.body_length == 99 && strlen(small) == 99);
    CHECK(get(c, "/json", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK && !strcmp(body, "{\"ok\":true}"));

    /* request bodies: from memory, and from a slice of a file */
    unsigned char data[30000];
    for (size_t i = 0; i < sizeof(data); i++) data[i] = (unsigned char)(i % 251);
    auto sum = [&](size_t from, size_t count) { unsigned long s = 0; for (size_t i = 0; i < count; i++) s += data[from + i]; return s; };
    char expected[64];
    ca_https_req put = {};
    put.method = "PUT";
    put.path = "/echo";
    put.fd = -1;
    put.body = data;
    put.length = 10000;
    r = ca_https_response {};
    r.body = body; r.body_capacity = sizeof(body);
    CHECK(ca_https_request(c, &put, &r, error, sizeof(error)) == CA_HTTPS_OK);
    snprintf(expected, sizeof(expected), "10000:%lu", sum(0, 10000));
    CHECK(r.status == 200 && !strcmp(body, expected));

    char name[] = "/tmp/test_https_XXXXXX";
    const int fd = mkstemp(name);
    CHECK(fd >= 0 && write(fd, data, sizeof(data)) == (ssize_t)sizeof(data));
    unlink(name);
    put.body = NULL; put.fd = fd; put.offset = 1234; put.length = 20000;
    r = ca_https_response {};
    r.body = body; r.body_capacity = sizeof(body);
    CHECK(ca_https_request(c, &put, &r, error, sizeof(error)) == CA_HTTPS_OK);
    snprintf(expected, sizeof(expected), "20000:%lu", sum(1234, 20000));
    CHECK(r.status == 200 && !strcmp(body, expected));
    put.length = 0; put.fd = -1; /* an empty PUT still sends Content-Length: 0 */
    r = ca_https_response {};
    r.body = body; r.body_capacity = sizeof(body);
    CHECK(ca_https_request(c, &put, &r, error, sizeof(error)) == CA_HTTPS_OK && !strcmp(body, "0:0"));

    /* a server that closes after a response, with or without saying so */
    CHECK(get(c, "/close", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK && r.status == 200);
    CHECK(get(c, "/json", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK && r.status == 200);
    CHECK(get(c, "/silentclose", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK && r.status == 200);
    CHECK(get(c, "/json", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK && r.status == 200);
    CHECK(get(c, "/eof", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK && !strcmp(body, "until close"));
    CHECK(get(c, "/count", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK);
    CHECK(!strcmp(body, "5")); /* those two, then new ones after close, silentclose and eof */

    /* the bandwidth limit applies to sent data */
    ca_https_set_bandwidth(c, 16);
    put.body = data; put.length = 24576;
    double start = now_s();
    r = ca_https_response {};
    r.body = body; r.body_capacity = sizeof(body);
    CHECK(ca_https_request(c, &put, &r, error, sizeof(error)) == CA_HTTPS_OK);
    const double took = now_s() - start;
    CHECK(took >= 1.3 && took < 4.0);
    ca_https_set_bandwidth(c, 0);

    /* a body that arrives together with the headers, when the length is the end of the connection */
    CHECK(get(c, "/eofsame", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK && !strcmp(body, "arrived with the headers"));

    /* stop ends a wait quickly */
    std::thread stopper([&] { usleep(400000); stop = true; });
    start = now_s();
    CHECK(get(c, "/slow", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_ERR_STOPPED);
    CHECK(now_s() - start < 1.5);
    stopper.join();
    ca_https_close(c);
    stop = false;

    /* so does the idle timeout */
    options.timeout_ms = 600;
    c = ca_https_connect("localhost", port, &options, error, sizeof(error));
    CHECK(c != NULL);
    if (c) {
        start = now_s();
        CHECK(get(c, "/slow", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_ERR_IO);
        CHECK(now_s() - start < 2.0);
        ca_https_close(c);
    }

    /* A name the C library cannot resolve is looked up by the client itself (the A8's C library has no DNS module).
     * ".invalid" never exists, so the C library's lookup is no help; the connection goes where the fake DNS says. */
    {
        fake_dns dns;
        CHECK(dns.start());
        const std::string server = "127.0.0.1:" + std::to_string(dns.port);
        ca_https_options by_name = options;
        by_name.server_name = "localhost"; /* the test certificate is for this */
        by_name.dns_server = server.c_str();
        stop = false;
        for (const int mode : {DNS_ANSWER, DNS_CNAME_THEN_A, DNS_SPOOF_FIRST}) {
            dns.mode = mode;
            ca_https *named = ca_https_connect("files.example.invalid", port, &by_name, error, sizeof(error));
            CHECK(named != NULL);
            CHECK(dns.asked() == "files.example.invalid");
            if (named) {
                CHECK(get(named, "/json", r, body, sizeof(body), error, sizeof(error)) == CA_HTTPS_OK && r.status == 200);
                ca_https_close(named);
            }
        }
        dns.mode = DNS_NXDOMAIN;
        CHECK(ca_https_connect("nothing.example.invalid", port, &by_name, error, sizeof(error)) == NULL);
        CHECK(strstr(error, "cannot resolve nothing.example.invalid") != NULL);
        /* replies that are not an answer for the name asked, or cannot be used, are never taken */
        for (const int mode : {DNS_OTHER_NAME_A, DNS_WRONG_QUESTION, DNS_CNAME_ONLY, DNS_TRUNCATED}) {
            dns.mode = mode;
            CHECK(ca_https_connect("files.example.invalid", port, &by_name, error, sizeof(error)) == NULL);
            CHECK(strstr(error, "cannot resolve files.example.invalid") != NULL);
        }
        dns.mode = DNS_SILENT; /* no answer at all: it gives up after a couple of seconds, and the stop flag ends it sooner */
        std::thread stop_dns([&] { usleep(300000); stop = true; });
        start = now_s();
        CHECK(ca_https_connect("silent.example.invalid", port, &by_name, error, sizeof(error)) == NULL);
        CHECK(now_s() - start < 1.5 && dns.queries >= 1);
        stop_dns.join();
        stop = false;
        start = now_s();
        CHECK(ca_https_connect("silent.example.invalid", port, &by_name, error, sizeof(error)) == NULL); /* it does give up */
        CHECK(now_s() - start < 4.0 && strstr(error, "cannot resolve") != NULL);
        dns.stop();
        by_name.dns_server = "127.0.0.1:1"; /* nothing listens: refused at once, not waited for */
        start = now_s();
        CHECK(ca_https_connect("files.example.invalid", port, &by_name, error, sizeof(error)) == NULL);
        CHECK(now_s() - start < 1.0 && strstr(error, "cannot resolve") != NULL);
        by_name.dns_server = "not an address";
        CHECK(ca_https_connect("files.example.invalid", port, &by_name, error, sizeof(error)) == NULL);
        CHECK(strstr(error, "no usable DNS server") != NULL);
    }

    if (failures) { fprintf(stderr, "%d failures\n", failures); return 1; }
    printf("PASS https client\n");
    return 0;
}
