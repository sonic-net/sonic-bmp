#include "parseBMP.h"
#include "BMPReader.h"
#include "MPReachAttr.h"
#include "MPLinkState.h"
#include "bgp_common.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <future>
#include <iostream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>
#include <unistd.h>
#include <vector>

namespace {

using Bytes = std::vector<u_char>;

void check(bool condition, const char *message) {
    if (!condition)
        throw std::runtime_error(message);
}

template <typename Function>
void rejects(Function function) {
    try {
        function();
    } catch (const char *) {
        return;
    }
    throw std::runtime_error("Malformed message was accepted");
}

void append(Bytes &destination, const Bytes &source) {
    destination.insert(destination.end(), source.begin(), source.end());
}

Bytes tlv(uint16_t type, const Bytes &value) {
    check(value.size() <= 65535, "Test TLV is too large");
    const uint16_t length = static_cast<uint16_t>(value.size());
    Bytes result = {static_cast<u_char>(type >> 8), static_cast<u_char>(type),
                    static_cast<u_char>(length >> 8), static_cast<u_char>(length)};
    append(result, value);
    return result;
}

Bytes message(u_char type, const Bytes &payload) {
    const uint32_t length = static_cast<uint32_t>(payload.size() + 6);
    Bytes result = {3, static_cast<u_char>(length >> 24),
                    static_cast<u_char>(length >> 16), static_cast<u_char>(length >> 8),
                    static_cast<u_char>(length), type};
    append(result, payload);
    return result;
}

class SocketPair {
public:
    int reader;
    int writer;
    SocketPair() {
        int sockets[2];
        check(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0, "socketpair failed");
        reader = sockets[0];
        writer = sockets[1];
        timeval timeout = {2, 0};
        check(setsockopt(reader, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0,
              "Socket timeout setup failed");
    }
    ~SocketPair() {
        if (reader >= 0) close(reader);
        close(writer);
    }
    void send(const Bytes &bytes) {
        size_t written = 0;
        while (written < bytes.size()) {
            const ssize_t count = ::send(writer, bytes.data() + written,
                                         bytes.size() - written, MSG_NOSIGNAL);
            if (count < 0 && errno == EINTR)
                continue;
            check(count > 0, "Socket write failed");
            written += static_cast<size_t>(count);
        }
    }
};

struct Fixture {
    Logger logger;
    MsgBusInterface::obj_bgp_peer peer;
    parseBMP parser;
    MsgBusInterface::obj_router router;

    Fixture() : logger("/dev/null", "/dev/null"), peer{}, parser(&logger, &peer), router{} {
        std::strcpy(router.initiate_data, "old-value");
        std::strcpy(reinterpret_cast<char *>(router.name), "old-value");
        std::memcpy(router.descr, "old-value", sizeof("old-value"));
        std::strcpy(router.term_data, "old-value");
        std::memcpy(peer.table_name, "old-value", sizeof("old-value"));
    }
    void parse(u_char type, const Bytes &payload) {
        if (type == parseBMP::TYPE_PEER_UP) {
            Bytes copy = payload;
            parser.parsePeerUpInfo(copy.data(), static_cast<int>(copy.size()));
        } else {
            SocketPair sockets;
            sockets.send(message(type, payload));
            shutdown(sockets.writer, SHUT_WR);
            check(parser.handleMessage(sockets.reader) == type, "Wrong message type");
            if (type == parseBMP::TYPE_INIT_MSG)
                parser.handleInitMsg(sockets.reader, router);
            else
                parser.handleTermMsg(sockets.reader, router);
        }
    }
};

struct StringField {
    const char *name;
    u_char message_type;
    uint16_t tlv_type;
    size_t capacity;
    std::function<const char *(const Fixture &)> value;
};

const std::vector<StringField> fields = {
    {"init-free", 4, 0, 4096, [](const Fixture &f) { return f.router.initiate_data; }},
    {"init-name", 4, 2, 255, [](const Fixture &f) {
        return reinterpret_cast<const char *>(f.router.name); }},
    {"init-descr", 4, 1, 255, [](const Fixture &f) {
        return reinterpret_cast<const char *>(f.router.descr); }},
    {"term-free", 5, 0, 4096, [](const Fixture &f) { return f.router.term_data; }},
    {"peer-vrf", 3, 3, 255, [](const Fixture &f) {
        return reinterpret_cast<const char *>(f.peer.table_name); }}
};

class RecordingBus : public MsgBusInterface {
public:
    int init = 0, up = 0, remote_term = 0, local_error = 0, raw = 0, prefixes = 0;
    bool fail_router = false, fail_prefix = false;      // Throw like a message bus that lost its backend
    obj_router router{};
    obj_bgp_peer peer{};
    void update_Collector(obj_collector &, collector_action_code) override {}
    void update_Router(obj_router &value, router_action_code code) override {
        if (fail_router)
            throw std::runtime_error("message bus is down");
        if (code == ROUTER_ACTION_INIT) { ++init; router = value; }
        if (code == ROUTER_ACTION_TERM) {
            if (value.term_reason_code == parseBMP::TERM_REASON_OPENBMP_CONN_ERR)
                ++local_error;
            else
                ++remote_term;
        }
    }
    void update_Peer(obj_bgp_peer &value, obj_peer_up_event *, obj_peer_down_event *,
                     peer_action_code code) override {
        if (code == PEER_ACTION_UP) { ++up; peer = value; }
    }
    void update_baseAttribute(obj_bgp_peer &, obj_path_attr &, base_attr_action_code) override {}
    void update_unicastPrefix(obj_bgp_peer &, std::vector<obj_rib> &, obj_path_attr *,
                              unicast_prefix_action_code) override {
        if (fail_prefix)
            throw std::runtime_error("message bus is down");
        ++prefixes;
    }
    void update_L3Vpn(obj_bgp_peer &, std::vector<obj_vpn> &, obj_path_attr *,
                      vpn_action_code) override {}
    void update_eVPN(obj_bgp_peer &, std::vector<obj_evpn> &, obj_path_attr *,
                     vpn_action_code) override {}
    void add_StatReport(obj_bgp_peer &, obj_stats_report &) override {}
    void update_LsNode(obj_bgp_peer &, obj_path_attr &, std::list<obj_ls_node> &,
                       ls_action_code) override {}
    void update_LsLink(obj_bgp_peer &, obj_path_attr &, std::list<obj_ls_link> &,
                       ls_action_code) override {}
    void update_LsPrefix(obj_bgp_peer &, obj_path_attr &, std::list<obj_ls_prefix> &,
                         ls_action_code) override {}
    void send_bmp_raw(u_char *, obj_bgp_peer &, u_char *, size_t) override { ++raw; }
};

Bytes peerUpPayload(const Bytes &information) {
    Bytes payload(BMP_PEER_HDR_LEN + BMP_PEER_UP_HDR_LEN, 0);
    payload[1] = 0x80; // IPv4 peer.
    Bytes open(16, 0xff);
    append(open, {0, 29, 1, 4, 0xfd, 0xe8, 0, 90, 192, 0, 2, 1, 0});
    append(payload, open);
    append(payload, open);
    append(payload, information);
    return payload;
}

struct ReaderFixture {
    Logger logger;
    Config config;
    BMPReader reader;
    RecordingBus bus;
    SocketPair sockets;
    BMPListener::ClientInfo client{};
    ReaderFixture() : logger("/dev/null", "/dev/null"), config(), reader(&logger, &config) {
        config.pat_enabled = false;
        client.c_sock = sockets.reader;
        std::strcpy(client.c_ip, "192.0.2.1");
    }
    // BMPReader only reads from the descriptor. Its owner, here the fixture, closes it.
    bool socketLeftOpen() const {
        return client.c_sock == sockets.reader && fcntl(sockets.reader, F_GETFD) != -1;
    }
};

struct Case {
    std::string name;
    bool positive;
    std::function<void()> function;
};

}

int main(int argc, char **argv) {
    std::vector<Case> cases;
    auto add = [&](const std::string &name, bool positive, std::function<void()> function) {
        cases.push_back({name, positive, function});
    };
    for (const auto &field : fields) {
        for (const size_t length : {size_t(0), size_t(1), field.capacity - 1,
                                   field.capacity, field.capacity + 1, field.capacity + 2,
                                   size_t(8192), size_t(65531)}) {
            add(std::string(field.name) + "-length-" + std::to_string(length),
                length < field.capacity && (length > 0 || field.message_type == 4), [=] {
                Fixture f;
                if (length > 0) {
                    std::memset(f.router.initiate_data, 0, sizeof(f.router.initiate_data));
                    std::memset(f.router.name, 0, sizeof(f.router.name));
                    std::memset(f.router.descr, 0, sizeof(f.router.descr));
                    std::memset(f.router.term_data, 0, sizeof(f.router.term_data));
                    std::memset(f.peer.table_name, 0, sizeof(f.peer.table_name));
                }
                f.parse(field.message_type, tlv(field.tlv_type, Bytes(length, 'x')));
                const std::string expected = length == 0 ? "old-value" :
                    std::string(std::min(length, field.capacity - 1), 'x');
                check(std::string(field.value(f)) == expected, "String bounds/termination mismatch");
                check(f.router.term_reason_code == 0, "Copy corrupted adjacent metadata");
            });
        }
        add(std::string(field.name) + "-duplicate-shorter", false, [=] {
            Fixture f;
            Bytes payload = tlv(field.tlv_type, {'a', 'b', 'c', 'd'});
            append(payload, tlv(field.tlv_type, {'x'}));
            append(payload, tlv(field.tlv_type, {}));
            f.parse(field.message_type, payload);
            check(std::string(field.value(f)) == "x", "Duplicate value retained stale tail");
        });
        add(std::string(field.name) + "-embedded-nul", true, [=] {
            Fixture f;
            f.parse(field.message_type, tlv(field.tlv_type, {'a', 0, 'b'}));
            check(std::string(field.value(f)) == "a", "Embedded-NUL string semantics changed");
        });
        add(std::string(field.name) + "-long-unknown-before-known", false, [=] {
            Fixture f;
            Bytes payload = tlv(100, Bytes(8192, 0));
            append(payload, tlv(field.tlv_type, {'o', 'k'}));
            f.parse(field.message_type, payload);
            check(std::string(field.value(f)) == "ok", "TLV cursor advanced by clipped length");
        });
        add(std::string(field.name) + "-long-known-before-known", false, [=] {
            Fixture f;
            Bytes payload = tlv(field.tlv_type, Bytes(8192, 'x'));
            append(payload, tlv(field.tlv_type, {'o', 'k'}));
            f.parse(field.message_type, payload);
            check(std::string(field.value(f)) == "ok", "Long string desynchronized later TLVs");
        });
        for (int tail = 1; tail <= 3; ++tail) {
            add(std::string(field.name) + "-truncated-header-" + std::to_string(tail), false, [=] {
                Fixture f;
                const auto before_router = f.router;
                const auto before_peer = f.peer;
                Bytes payload = tlv(field.tlv_type, {'x'});
                append(payload, Bytes(tail, 0));
                rejects([&] { f.parse(field.message_type, payload); });
                check(std::memcmp(&f.router, &before_router, sizeof(f.router)) == 0,
                      "Malformed message partially changed router metadata");
                check(std::memcmp(&f.peer, &before_peer, sizeof(f.peer)) == 0,
                      "Malformed message partially changed peer metadata");
            });
        }
        add(std::string(field.name) + "-truncated-value", false, [=] {
            Fixture f;
            const auto before_router = f.router;
            const auto before_peer = f.peer;
            Bytes payload = tlv(field.tlv_type, {'o', 'k'});
            Bytes truncated = tlv(field.tlv_type, {'x'});
            truncated[3] = 2;
            append(payload, truncated);
            rejects([&] { f.parse(field.message_type, payload); });
            check(std::memcmp(&f.router, &before_router, sizeof(f.router)) == 0,
                  "Truncated value partially changed router metadata");
            check(std::memcmp(&f.peer, &before_peer, sizeof(f.peer)) == 0,
                  "Truncated value partially changed peer metadata");
        });
    }
    // Leave room for a valid BGP ID and sysName around the ignored TLV.
    const int max_bgp_id_length = BGP_MAX_MSG_SIZE - 3 * BMP_INFO_TLV_HDR_LEN - 4 - 1;
    for (int length : {0, 1, 2, 3, 4, 5, 255, 256, 8192, max_bgp_id_length}) {
        add("bgp-id-width-" + std::to_string(length), length <= 5, [=] {
            Fixture f;
            Bytes value(length, 1);
            if (length != 4) {
                Bytes payload = tlv(2, {'n'});
                append(payload, tlv(65531, value));
                append(payload, tlv(1, {'d'}));
                f.parse(4, payload);
                check(std::string(reinterpret_cast<const char *>(f.router.name)) == "n" &&
                      std::string(reinterpret_cast<const char *>(f.router.descr)) == "d",
                      "Ignored BGP ID lost surrounding metadata");
                check(f.router.hash_type == 1 && f.router.bgp_id[0] == '\0',
                      "Ignored BGP ID changed router identity");

                payload = tlv(65531, {192, 0, 2, 9});
                append(payload, tlv(65531, value));
                append(payload, tlv(2, {'n'}));
                f.parse(4, payload);
                check(std::string(f.router.bgp_id) == "192.0.2.9" && f.router.hash_type == 2,
                      "Ignored BGP ID overrode a valid BGP ID");
            } else {
                f.parse(4, tlv(65531, {192, 0, 2, 9}));
                check(std::string(f.router.bgp_id) == "192.0.2.9", "BGP ID not decoded");
                check(f.router.hash_type == 2, "BGP ID hash precedence changed");
            }
        });
        if (length != 4) {
            add("reader-ignored-bgp-id-width-" + std::to_string(length), length <= 5, [=] {
                ReaderFixture f;
                Bytes payload = tlv(2, {'n'});
                append(payload, tlv(65531, Bytes(length, 1)));
                append(payload, tlv(1, {'d'}));
                Bytes packet = message(4, payload);
                append(packet, message(4, tlv(2, {'m'})));
                f.sockets.send(packet);
                check(f.reader.ReadIncomingMsg(&f.client, &f.bus),
                      "Unsupported BGP ID closed the session");
                check(f.client.initRec && f.client.c_sock == f.sockets.reader &&
                      f.bus.init == 1 && f.bus.local_error == 0 && f.bus.raw == 1,
                      "Unsupported BGP ID did not publish a successful Initiation");
                check(std::string(reinterpret_cast<const char *>(f.bus.router.name)) == "n" &&
                      std::string(reinterpret_cast<const char *>(f.bus.router.descr)) == "d" &&
                      f.bus.router.bgp_id[0] == '\0' && f.bus.router.hash_type == 1,
                      "Unsupported BGP ID corrupted published metadata");
                check(f.reader.ReadIncomingMsg(&f.client, &f.bus),
                      "Session could not process the next message");
                check(f.bus.init == 2 && f.bus.raw == 2 && f.bus.local_error == 0 &&
                      std::string(reinterpret_cast<const char *>(f.bus.router.name)) == "m",
                      "Message after unsupported BGP ID was not published");
            });
        }
    }
    add("init-bgp-id-truncated-value", false, [] {
        Fixture f;
        const auto before = f.router;
        Bytes payload = tlv(2, {'n'});
        Bytes truncated = tlv(65531, {192, 0, 2});
        truncated[3] = 4;
        append(payload, truncated);
        rejects([&] { f.parse(4, payload); });
        check(std::memcmp(&f.router, &before, sizeof(f.router)) == 0,
              "Truncated BGP ID partially changed router metadata");
    });
    add("reader-truncated-bgp-id-value", false, [] {
        ReaderFixture f;
        Bytes payload = tlv(2, {'n'});
        Bytes truncated = tlv(65531, {192, 0, 2});
        truncated[3] = 4;
        append(payload, truncated);
        f.sockets.send(message(4, payload));
        shutdown(f.sockets.writer, SHUT_WR);
        rejects([&] { f.reader.ReadIncomingMsg(&f.client, &f.bus); });
        check(f.bus.init == 0 && f.bus.local_error == 1 && f.bus.raw == 0 &&
              f.socketLeftOpen() && !f.client.initRec,
              "Truncated BGP ID did not follow the disconnect/error path");
    });
    for (int length = 0; length <= 3; ++length) {
        add("reason-width-" + std::to_string(length), length == 2, [=] {
            Fixture f;
            if (length != 2) {
                const auto before = f.router;
                Bytes payload = tlv(0, {'n'});
                append(payload, tlv(1, Bytes(length, 0)));
                rejects([&] { f.parse(5, payload); });
                check(std::memcmp(&f.router, &before, sizeof(f.router)) == 0,
                      "Invalid reason width partially changed router metadata");
            } else {
                f.parse(5, tlv(1, {0, 2}));
                check(f.router.term_reason_code == 2, "Termination reason not decoded");
            }
        });
    }
    add("peer-negative-length", false, [] {
        Fixture f;
        rejects([&] { f.parser.parsePeerUpInfo(nullptr, -1); });
    });
    add("peer-null-positive-length", false, [] {
        Fixture f;
        rejects([&] { f.parser.parsePeerUpInfo(nullptr, 4); });
    });
    add("peer-empty-information", true, [] {
        Fixture f;
        f.parser.parsePeerUpInfo(nullptr, 0);
        check(std::string(reinterpret_cast<const char *>(f.peer.table_name)) == "old-value",
              "Empty peer data changed metadata");
    });
    add("init-bgp-id-precedence", true, [] {
        Fixture f;
        Bytes payload = tlv(65531, {192, 0, 2, 9});
        append(payload, tlv(2, {'n'}));
        f.parse(4, payload);
        check(f.router.hash_type == 2, "Name overrode BGP ID hashing");
    });
    for (const u_char type : {u_char(4), u_char(5), u_char(3)}) {
        add("reader-malformed-type-" + std::to_string(type), false, [=] {
            ReaderFixture f;
            Bytes payload = {0, 0, 0};
            if (type == 3) payload = peerUpPayload(payload);
            f.sockets.send(message(type, payload));
            shutdown(f.sockets.writer, SHUT_WR);
            rejects([&] { f.reader.ReadIncomingMsg(&f.client, &f.bus); });
            check(f.bus.init == 0 && f.bus.up == 0 && f.bus.remote_term == 0,
                  "Malformed message published a successful event");
            check(f.bus.local_error == 1 && f.bus.raw == 0 && f.socketLeftOpen(),
                  "Malformed session did not follow disconnect/error path");
            check(!f.client.initRec, "Malformed Init marked as received");
        });
    }
    add("reader-valid-peer-up", true, [] {
        ReaderFixture f;
        f.sockets.send(message(3, peerUpPayload(tlv(3, {'v', 'r', 'f'}))));
        check(f.reader.ReadIncomingMsg(&f.client, &f.bus), "Valid peer session closed");
        check(f.bus.up == 1 &&
              std::string(reinterpret_cast<const char *>(f.bus.peer.table_name)) == "vrf",
              "Valid peer metadata not published");
    });
    add("reader-short-peer-header", false, [] {
        ReaderFixture f;
        f.sockets.send(message(3, Bytes(BMP_PEER_HDR_LEN + BMP_PEER_UP_HDR_LEN - 1, 0)));
        shutdown(f.sockets.writer, SHUT_WR);
        rejects([&] { f.reader.ReadIncomingMsg(&f.client, &f.bus); });
        check(f.bus.up == 0 && f.bus.local_error == 1, "Short peer header was accepted");
    });
    add("reader-multiple-messages", true, [] {
        ReaderFixture f;
        Bytes packet = message(4, tlv(2, {'n'}));
        append(packet, message(5, tlv(1, {0, 0})));
        f.sockets.send(packet);
        check(f.reader.ReadIncomingMsg(&f.client, &f.bus), "Valid Init closed session");
        check(f.client.initRec && f.bus.init == 1, "Init metadata was not committed");
        check(!f.reader.ReadIncomingMsg(&f.client, &f.bus), "Termination did not close session");
        check(f.bus.remote_term == 1 && f.bus.raw == 2, "Valid events not published");
        check(f.socketLeftOpen(), "Reader closed a descriptor it does not own on Termination");
    });
    // The reader loop is the body of a thread: it reports the end of the stream through its
    // flag, and no exception may leave it, whatever ends the stream.
    add("reader-loop-ends-on-termination", true, [] {
        ReaderFixture f;
        std::atomic<bool> run{true};
        Bytes packet = message(4, tlv(2, {'n'}));
        append(packet, message(5, tlv(1, {0, 0})));
        f.sockets.send(packet);
        f.reader.readerThreadLoop(run, &f.client, &f.bus);
        check(!run && f.bus.init == 1 && f.bus.remote_term == 1, "Reader loop did not report the Termination");
        check(f.socketLeftOpen(), "Reader loop closed a descriptor it does not own");
    });
    add("reader-loop-ends-on-malformed-message", false, [] {
        ReaderFixture f;
        std::atomic<bool> run{true};
        f.sockets.send({'G', 'E', 'T', ' ', '/'});
        f.reader.readerThreadLoop(run, &f.client, &f.bus);
        check(!run && f.bus.local_error == 1, "Reader loop did not report the malformed stream");
        check(f.socketLeftOpen(), "Reader loop closed a descriptor it does not own");
    });
    add("reader-loop-ends-on-end-of-stream", false, [] {
        ReaderFixture f;
        std::atomic<bool> run{true};
        shutdown(f.sockets.writer, SHUT_WR);
        f.reader.readerThreadLoop(run, &f.client, &f.bus);
        check(!run && f.bus.local_error == 1, "Reader loop did not report the end of the stream");
        check(f.socketLeftOpen(), "Reader loop closed a descriptor it does not own");
    });
    add("reader-loop-stops-when-asked", true, [] {
        ReaderFixture f;
        std::atomic<bool> run{false};
        f.sockets.send(message(4, tlv(2, {'n'})));
        f.reader.readerThreadLoop(run, &f.client, &f.bus);
        check(f.bus.init == 0, "Reader loop read a message although it was asked to stop");
    });
    add("reader-loop-survives-bus-exception", false, [] {
        ReaderFixture f;
        std::atomic<bool> run{true};
        f.bus.fail_router = true;
        f.sockets.send(message(4, tlv(2, {'n'})));
        f.reader.readerThreadLoop(run, &f.client, &f.bus);
        check(!run && f.bus.local_error == 0, "Reader loop did not report the message bus error");
        check(f.socketLeftOpen(), "Reader loop closed a descriptor it does not own");
    });
    add("reader-loop-survives-bus-exception-in-update", false, [] {
        // The exception crosses the BGP parser, which must be freed (checked by the leak sanitizer).
        ReaderFixture f;
        std::atomic<bool> run{true};
        f.bus.fail_prefix = true;
        Bytes payload(BMP_PEER_HDR_LEN, 0);
        payload[25] = 9;                                    // IPv4 peer 0.0.0.9
        Bytes update(16, 0xff);
        append(update, {0, 41, 2,                           // length, type UPDATE
                        0, 0, 0, 14,                        // no withdrawn routes, 14 bytes of attributes
                        0x40, 1, 1, 0,                      // ORIGIN IGP
                        0x40, 2, 0,                         // empty AS_PATH
                        0x40, 3, 4, 192, 0, 2, 1,           // NEXT_HOP
                        24, 198, 51, 100});                 // NLRI 198.51.100.0/24
        append(payload, update);
        f.sockets.send(message(0, payload));
        f.reader.readerThreadLoop(run, &f.client, &f.bus);
        check(!run && f.bus.prefixes == 0 && f.bus.local_error == 0,
              "Reader loop did not report the message bus error");
        check(f.socketLeftOpen(), "Reader loop closed a descriptor it does not own");
    });
    add("reader-publishes-update", true, [] {
        ReaderFixture f;
        Bytes payload(BMP_PEER_HDR_LEN, 0);
        payload[25] = 9;
        Bytes update(16, 0xff);
        append(update, {0, 41, 2, 0, 0, 0, 14, 0x40, 1, 1, 0, 0x40, 2, 0, 0x40, 3, 4, 192, 0, 2, 1,
                        24, 198, 51, 100});
        append(payload, update);
        f.sockets.send(message(0, payload));
        check(f.reader.ReadIncomingMsg(&f.client, &f.bus), "Valid route monitoring message closed the session");
        check(f.bus.prefixes == 1 && f.bus.raw == 1, "Valid route was not published");
    });
    add("reader-split-message", true, [] {
        ReaderFixture f;
        const Bytes packet = message(4, tlv(2, {'n'}));
        f.sockets.send(Bytes(packet.begin(), packet.begin() + 3));
        auto writer = std::async(std::launch::async, [&] {
            f.sockets.send(Bytes(packet.begin() + 3, packet.end()));
        });
        check(f.reader.ReadIncomingMsg(&f.client, &f.bus), "Split Init was rejected");
        writer.get();
        check(f.bus.init == 1 && f.bus.raw == 1, "Split Init did not publish exactly once");
    });
    add("nlri-ipv6-valid", true, [] {
        BMPReader::peer_info peer_info{};
        Bytes nlri = {0x80, 0x26, 0x03, 0x10, 0xe2, 0x04, 0x00, 0x00, 0x00,
                      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
        std::list<bgp::prefix_tuple> prefixes;
        bgp_msg::MPReachAttr::parseNlriData_IPv4IPv6(
            false, nlri.data(), static_cast<uint16_t>(nlri.size()), &peer_info, prefixes);
        check(prefixes.size() == 1 && prefixes.front().len == 128 &&
                  prefixes.front().path_id == 0 &&
                  prefixes.front().prefix == "2603:10e2:400::1",
              "Valid IPv6 /128 NLRI was not parsed");
    });
    add("nlri-ipv6-addpath-fallback", true, [] {
        Logger logger("/dev/null", "/dev/null");
        BMPReader::peer_info peer_info{};
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, true);
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, false);
        // Exact T2 BMP route-monitoring IPv6 /128 without 4-byte Add-Path ID:
        // Add-Path framing fails (byte 4 = 0xe2 > 128), non-Add-Path framing lands on exact len.
        Bytes nlri = {0x80, 0x26, 0x03, 0x10, 0xe2, 0x04, 0x00, 0x00, 0x00,
                      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
        std::list<bgp::prefix_tuple> prefixes;
        bgp_msg::MPReachAttr::parseNlriData_IPv4IPv6(
            false, nlri.data(), static_cast<uint16_t>(nlri.size()), &peer_info, prefixes,
            &logger, "3333::3:1");
        check(prefixes.size() == 1 && prefixes.front().len == 128 &&
                  prefixes.front().path_id == 0 &&
                  prefixes.front().prefix == "2603:10e2:400::1",
              "Add-Path mismatch did not fall back cleanly to non-Add-Path IPv6 /128");
        check(peer_info.add_path_omitted_v6, "IPv6 Add-Path omission latch was not set");
        check(peer_info.add_path_mismatch_logged, "Add-Path fallback notice flag was not set");
    });
    add("nlri-ipv6-frr-latch-prevents-collision", true, [] {
        Logger logger("/dev/null", "/dev/null");
        BMPReader::peer_info peer_info{};
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, true);
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, false);
        // Route #1: unambiguous non-Add-Path IPv6 /128 trips the sticky per-peer/AFI latch.
        Bytes route1 = {0x80, 0x26, 0x03, 0x10, 0xe2, 0x04, 0x00, 0x00, 0x00,
                        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
        std::list<bgp::prefix_tuple> prefixes1;
        bgp_msg::MPReachAttr::parseNlriData_IPv4IPv6(
            false, route1.data(), static_cast<uint16_t>(route1.size()), &peer_info, prefixes1,
            &logger, "3333::3:1");
        check(peer_info.add_path_omitted_v6, "Sticky IPv6 Add-Path omission latch did not trip");

        // Route #2: colliding IPv6 /128 (2603:105a:400::1/128) where byte 4 = 0x5a (90 bits -> 12 bytes)
        // makes BOTH Add-Path (4 + 1 + 12 = 17) and non-Add-Path (1 + 16 = 17) validate cleanly.
        // With the sticky latch active, it must be recovered as 2603:105a:400::1/128 (no data loss).
        Bytes route2 = {0x80, 0x26, 0x03, 0x10, 0x5a, 0x04, 0x00, 0x00, 0x00,
                        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
        check(bgp_msg::MPReachAttr::validateNlriFraming_IPv4IPv6(false, route2.data(), route2.size(), true) &&
                  bgp_msg::MPReachAttr::validateNlriFraming_IPv4IPv6(false, route2.data(), route2.size(), false),
              "Test fixture must validate under both Add-Path and non-Add-Path framing");
        std::list<bgp::prefix_tuple> prefixes2;
        bgp_msg::MPReachAttr::parseNlriData_IPv4IPv6(
            false, route2.data(), static_cast<uint16_t>(route2.size()), &peer_info, prefixes2,
            &logger, "3333::3:1");
        check(prefixes2.size() == 1 && prefixes2.front().len == 128 &&
                  prefixes2.front().path_id == 0 &&
                  prefixes2.front().prefix == "2603:105a:400::1",
              "Latched peer did not recover colliding IPv6 /128 without data loss");
    });
    add("nlri-ipv6-frr-sysdescr-first-route-collision", true, [] {
        Logger logger("/dev/null", "/dev/null");
        BMPReader::peer_info peer_info{};
        peer_info.is_frr_router = true;
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, true);
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, false);
        // Very first route from an FRRouting BMP sender is a colliding 1-prefix IPv6 /128.
        Bytes nlri = {0x80, 0x26, 0x03, 0x10, 0x5a, 0x04, 0x00, 0x00, 0x00,
                      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
        std::list<bgp::prefix_tuple> prefixes;
        bgp_msg::MPReachAttr::parseNlriData_IPv4IPv6(
            false, nlri.data(), static_cast<uint16_t>(nlri.size()), &peer_info, prefixes,
            &logger, "3333::3:1");
        check(prefixes.size() == 1 && prefixes.front().len == 128 &&
                  prefixes.front().path_id == 0 &&
                  prefixes.front().prefix == "2603:105a:400::1",
              "FRR sysDescr safeguard did not recover first-route colliding IPv6 /128");
    });
    add("nlri-ipv6-frr-fixed-addpath-unaffected", true, [] {
        BMPReader::peer_info peer_info{};
        peer_info.is_frr_router = true;
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, true);
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, false);
        // Future fixed FRR sending genuine 21-byte Add-Path IPv6 /128 (path_id = 42).
        Bytes nlri = {0x00, 0x00, 0x00, 0x2a,
                      0x80, 0x26, 0x03, 0x10, 0xe2, 0x04, 0x00, 0x00, 0x00,
                      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
        std::list<bgp::prefix_tuple> prefixes;
        bgp_msg::MPReachAttr::parseNlriData_IPv4IPv6(
            false, nlri.data(), static_cast<uint16_t>(nlri.size()), &peer_info, prefixes);
        check(prefixes.size() == 1 && prefixes.front().len == 128 &&
                  prefixes.front().path_id == 42 &&
                  prefixes.front().prefix == "2603:10e2:400::1",
              "Genuine Add-Path IPv6 /128 from fixed FRR was affected by FRR safeguard");
    });
    add("nlri-ipv6-latch-clears-on-true-addpath", true, [] {
        Logger logger("/dev/null", "/dev/null");
        BMPReader::peer_info peer_info{};
        peer_info.add_path_omitted_v6 = true;
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, true);
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, false);
        // Latched peer later sends a genuine Add-Path IPv6 /128 (path_id = 7) failing non-Add-Path framing.
        Bytes nlri = {0x00, 0x00, 0x00, 0x07,
                      0x80, 0x26, 0x03, 0x10, 0xe2, 0x04, 0x00, 0x00, 0x00,
                      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
        std::list<bgp::prefix_tuple> prefixes;
        bgp_msg::MPReachAttr::parseNlriData_IPv4IPv6(
            false, nlri.data(), static_cast<uint16_t>(nlri.size()), &peer_info, prefixes,
            &logger, "3333::3:1");
        check(prefixes.size() == 1 && prefixes.front().len == 128 &&
                  prefixes.front().path_id == 7 &&
                  prefixes.front().prefix == "2603:10e2:400::1",
              "Latched peer failed to recover when true Add-Path frame arrived");
        check(!peer_info.add_path_omitted_v6, "Sticky IPv6 latch was not cleared on true Add-Path frame");
    });
    add("nlri-ipv6-addpath-valid", true, [] {
        BMPReader::peer_info peer_info{};
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, true);
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, false);
        Bytes nlri = {0x00, 0x00, 0x00, 0x2a,
                      0x80, 0x26, 0x03, 0x10, 0xe2, 0x04, 0x00, 0x00, 0x00,
                      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01};
        std::list<bgp::prefix_tuple> prefixes;
        bgp_msg::MPReachAttr::parseNlriData_IPv4IPv6(
            false, nlri.data(), static_cast<uint16_t>(nlri.size()), &peer_info, prefixes);
        check(prefixes.size() == 1 && prefixes.front().len == 128 &&
                  prefixes.front().path_id == 42 &&
                  prefixes.front().prefix == "2603:10e2:400::1",
              "Valid Add-Path IPv6 /128 NLRI did not preserve path_id");
    });
    add("nlri-ipv6-addpath-malformed-both", false, [] {
        Logger logger("/dev/null", "/dev/null");
        BMPReader::peer_info peer_info{};
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, true);
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV6, bgp::BGP_SAFI_UNICAST, 3, false);
        // Trailing garbage byte (0xff) causes both Add-Path and non-Add-Path framings to fail exact len.
        Bytes nlri = {0x80, 0x26, 0x03, 0x10, 0xe2, 0x04, 0x00, 0x00, 0x00,
                      0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0xff};
        std::list<bgp::prefix_tuple> prefixes;
        bgp_msg::MPReachAttr::parseNlriData_IPv4IPv6(
            false, nlri.data(), static_cast<uint16_t>(nlri.size()), &peer_info, prefixes,
            &logger, "3333::3:1");
        check(prefixes.empty(), "Malformed IPv6 NLRI with trailing garbage was accepted");
    });
    add("nlri-ipv4-truncated", false, [] {
        BMPReader::peer_info peer_info{};
        Bytes nlri = {32, 10, 0};
        std::list<bgp::prefix_tuple> prefixes;
        bgp_msg::MPReachAttr::parseNlriData_IPv4IPv6(
            true, nlri.data(), static_cast<uint16_t>(nlri.size()), &peer_info, prefixes);
        check(prefixes.empty(), "Truncated IPv4 NLRI was accepted");
    });
    add("nlri-ipv4-update-addpath-fallback", true, [] {
        Logger logger("/dev/null", "/dev/null");
        BMPReader::peer_info peer_info{};
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV4, bgp::BGP_SAFI_UNICAST, 3, true);
        peer_info.add_path_capability.addAddPath(bgp::BGP_AFI_IPV4, bgp::BGP_SAFI_UNICAST, 3, false);
        // Minimal BGP UPDATE payload: withdrawn_len=0, attr_len=0, NLRI=10.1.2.0/24 (non-Add-Path).
        Bytes update = {0x00, 0x00, 0x00, 0x00, 24, 10, 1, 2};
        bgp_msg::UpdateMsg msg(&logger, "10.0.0.1", "127.0.0.1", &peer_info, false);
        bgp_msg::UpdateMsg::parsed_update_data parsed{};
        msg.parseUpdateMsg(update.data(), update.size(), parsed);
        check(parsed.advertised.size() == 1 && parsed.advertised.front().len == 24 &&
                  parsed.advertised.front().path_id == 0 &&
                  parsed.advertised.front().prefix == "10.1.2.0",
              "UpdateMsg IPv4 NLRI Add-Path fallback failed");
    });
    add("nlri-ipv4-update-malformed", false, [] {
        Logger logger("/dev/null", "/dev/null");
        BMPReader::peer_info peer_info{};
        // Valid 10.1.2.0/24 followed by truncated /32 prefix -> whole buffer rejected.
        Bytes update = {0x00, 0x00, 0x00, 0x00, 24, 10, 1, 2, 32, 10, 0};
        bgp_msg::UpdateMsg msg(&logger, "10.0.0.1", "127.0.0.1", &peer_info, false);
        bgp_msg::UpdateMsg::parsed_update_data parsed{};
        msg.parseUpdateMsg(update.data(), update.size(), parsed);
        check(parsed.advertised.empty(), "Malformed IPv4 UpdateMsg NLRI emitted partial prefixes");
    });
    add("nlri-label-ipv6-oversized-prefix-len", false, [] {
        BMPReader::peer_info peer_info{};
        // 24-bit label (bottom-of-stack bit set) + 192-bit bogus prefix length (> 128).
        Bytes nlri = {216, 0x00, 0x01, 0x01};
        nlri.insert(nlri.end(), 24, 0xaa);
        std::list<bgp::prefix_tuple> prefixes;
        bgp_msg::MPReachAttr::parseNlriData_LabelIPv4IPv6(
            false, nlri.data(), static_cast<uint16_t>(nlri.size()), &peer_info, prefixes);
        check(prefixes.empty(), "Oversized labeled IPv6 prefix length was accepted");
    });
    add("linkstate-nexthop-gt-16", false, [] {
        Logger logger("/dev/null", "/dev/null");
        bgp_msg::UpdateMsg::parsed_update_data parsed_data{};
        bgp_msg::MPLinkState ls(&logger, "10.0.0.1", &parsed_data, false);
        Bytes nh(32, 0);
        nh[0] = 0x20;
        nh[1] = 0x01;
        nh[15] = 0x01;
        bgp_msg::MPReachAttr::mp_reach_nlri nlri{};
        nlri.afi = bgp::BGP_AFI_BGPLS;
        nlri.safi = bgp::BGP_SAFI_BGPLS;
        nlri.nh_len = static_cast<u_char>(nh.size());
        nlri.next_hop = nh.data();
        nlri.nlri_data = nullptr;
        nlri.nlri_len = 0;
        ls.parseReachLinkState(nlri);
        check(parsed_data.attrs[bgp_msg::ATTR_TYPE_NEXT_HOP] == "2001::1",
              "BGP-LS >16-byte next-hop was not clamped safely");
    });
    const bool positive_only = argc == 2 && std::string(argv[1]) == "--positive";
    const std::string selected = argc == 3 && std::string(argv[1]) == "--case" ? argv[2] : "";
    int passed = 0, failed = 0;
    for (const auto &test : cases) {
        if ((positive_only && !test.positive) || (!selected.empty() && test.name != selected))
            continue;
        try {
            test.function();
            ++passed;
        } catch (const std::exception &error) {
            std::cerr << "FAIL " << test.name << ": " << error.what() << '\n';
            ++failed;
        } catch (const char *error) {
            std::cerr << "FAIL " << test.name << ": " << error << '\n';
            ++failed;
        }
    }
    std::cout << passed << " passed, " << failed << " failed\n";
    return failed || passed == 0 ? 1 : 0;
}
