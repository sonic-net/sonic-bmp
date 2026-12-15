/*
 * Tests of the client thread: how a BMP session ends.
 *
 * The tests run the real ClientThread() with the real Redis message bus on top of the
 * stand-in for sonic-swss-common in fakes/swss. The router is the other end of a socket
 * pair, so no network and no Redis server are needed.
 *
 * The client thread owns the client socket and the socket pair to its BMP reader thread.
 * For every way a session can end, the tests check that
 *   - the session ends in time and nothing of it is left running;
 *   - the client socket is closed exactly once. The tests put another descriptor on the
 *     number of the client socket at the moment it is closed, as another thread of the
 *     daemon could. A second close of that number would close that descriptor;
 *   - close() is never called for a descriptor that is not open, nor for the standard
 *     streams;
 *   - no descriptor is left open;
 *   - no connection of the message bus loses its descriptor.
 *
 * close() is replaced with the linker option --wrap=close. socketpair() is replaced in the
 * same way, so that a test can give the socket pair of a session a small send buffer.
 */

#include "client_thread.h"

#include <atomic>
#include <cerrno>
#include <cstring>
#include <ctime>
#include <dirent.h>
#include <fcntl.h>
#include <functional>
#include <iostream>
#include <linux/sockios.h>
#include <mutex>
#include <poll.h>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <thread>
#include <unistd.h>
#include <vector>

extern "C" int __real_close(int fd);
extern "C" int __real_socketpair(int domain, int type, int protocol, int fds[2]);

namespace {

using Bytes = std::vector<u_char>;

const int SESSION_END_TIMEOUT_MS = 20000;

/// The socket pairs that the code under test makes get the smallest send buffer
std::atomic<bool> small_session_buffers{false};

/**
 * Bookkeeping of the close() calls
 */
class CloseWatch {
public:
    enum State : int { NOT_WATCHED = 0, OPEN = 1, CLOSED_ONCE = 2 };

    static const int MAX_FD = 4096;

    std::atomic<int> state[MAX_FD];
    std::atomic<int> double_closes{0};      ///< A client socket was closed a second time
    std::atomic<int> bad_closes{0};         ///< close() of a descriptor that was not open
    std::atomic<int> stdio_closes{0};       ///< close() of stdin, stdout or stderr
    int placeholder = -1;                   ///< Takes the number of a client socket when it is closed

    CloseWatch() {
        for (auto &entry : state)
            entry = NOT_WATCHED;
    }

    void watch(int fd) {
        if (fd >= 0 and fd < MAX_FD)
            state[fd] = OPEN;
    }

    /// Stop watching a client socket; returns how often the session closed it
    int release(int fd) {
        const int closes = state[fd].exchange(NOT_WATCHED) == CLOSED_ONCE ? 1 : 0;

        // Either the placeholder or, if the session left it open, the client socket
        __real_close(fd);
        return closes;
    }

    void reset() {
        double_closes = 0;
        bad_closes = 0;
        stdio_closes = 0;
    }
};

CloseWatch watcher;

}

extern "C" int __wrap_close(int fd) {
    if (fd >= 0 and fd < CloseWatch::MAX_FD) {
        int expected = CloseWatch::OPEN;

        if (watcher.state[fd].compare_exchange_strong(expected, CloseWatch::CLOSED_ONCE)) {
            // Closes the client socket and gives its number to the placeholder in one step
            return dup2(watcher.placeholder, fd) < 0 ? -1 : 0;
        }

        if (expected == CloseWatch::CLOSED_ONCE)
            ++watcher.double_closes;
    }

    const int rc = __real_close(fd);
    const int error = errno;

    if (rc < 0 and error == EBADF)
        ++watcher.bad_closes;

    else if (rc == 0 and fd >= 0 and fd <= 2)
        ++watcher.stdio_closes;

    errno = error;
    return rc;
}

/// The code under test makes its socket pairs through this; the tests themselves call __real_socketpair()
extern "C" int __wrap_socketpair(int domain, int type, int protocol, int fds[2]) {
    const int rc = __real_socketpair(domain, type, protocol, fds);

    if (rc == 0 and small_session_buffers) {
        const int size = 1;                 // the kernel raises it to its minimum
        setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
        setsockopt(fds[1], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
    }

    return rc;
}

namespace {

void check(bool condition, const std::string &message) {
    if (not condition)
        throw std::runtime_error(message);
}

/// A session that does not end cannot be cleaned up, so the test program ends here
void fatal(const std::string &message) {
    std::cerr << "FATAL " << message << std::endl;
    _exit(2);
}

int openDescriptors() {
    int count = 0;
    DIR *dir = opendir("/proc/self/fd");
    check(dir != NULL, "Cannot list the open descriptors");

    while (readdir(dir) != NULL)
        ++count;

    closedir(dir);
    return count;
}

void append(Bytes &destination, const Bytes &source) {
    destination.insert(destination.end(), source.begin(), source.end());
}

Bytes tlv(uint16_t type, const Bytes &value) {
    const uint16_t length = static_cast<uint16_t>(value.size());
    Bytes result = {static_cast<u_char>(type >> 8), static_cast<u_char>(type),
                    static_cast<u_char>(length >> 8), static_cast<u_char>(length)};
    append(result, value);
    return result;
}

/// BMP version 3 message
Bytes message(u_char type, const Bytes &payload) {
    const uint32_t length = static_cast<uint32_t>(payload.size() + 6);
    Bytes result = {3, static_cast<u_char>(length >> 24), static_cast<u_char>(length >> 16),
                    static_cast<u_char>(length >> 8), static_cast<u_char>(length), type};
    append(result, payload);
    return result;
}

/// BMP per-peer header of the IPv4 peer 192.0.2.<peer>, pre-policy Adj-RIB-In
Bytes peerHeader(u_char peer) {
    Bytes header(42, 0);
    header[22] = 192; header[23] = 0; header[24] = 2; header[25] = peer;   // peer address
    header[28] = 0xfd; header[29] = 0xe9;                                  // peer AS 65001
    header[30] = 192; header[31] = 0; header[32] = 2; header[33] = peer;   // peer BGP ID
    return header;
}

Bytes bgpMessage(u_char type, const Bytes &body) {
    const uint16_t length = static_cast<uint16_t>(body.size() + 19);
    Bytes result(16, 0xff);
    append(result, {static_cast<u_char>(length >> 8), static_cast<u_char>(length), type});
    append(result, body);
    return result;
}

Bytes initiation() {
    return message(4, tlv(2, {'r', '1'}));
}

Bytes termination() {
    return message(5, tlv(1, {0, 0}));
}

Bytes peerUp(u_char peer) {
    Bytes payload = peerHeader(peer);
    Bytes local(20, 0);                                         // local address and the two ports
    local[12] = 192; local[13] = 0; local[14] = 2; local[15] = 254;
    local[17] = 179; local[18] = 0x80;
    append(payload, local);
    const Bytes open = bgpMessage(1, {4, 0xfd, 0xe8, 0, 90, 192, 0, 2, 1, 0});
    append(payload, open);
    append(payload, open);
    return message(3, payload);
}

/// Route monitoring message that advertises 198.<second>.<third>.0/24 from peer 192.0.2.<peer>
Bytes routeMonitoring(u_char peer, u_char second, u_char third) {
    Bytes update = {0, 0,                       // no withdrawn routes
                    0, 14,                      // length of the path attributes
                    0x40, 1, 1, 0,              // ORIGIN IGP
                    0x40, 2, 0,                 // empty AS_PATH
                    0x40, 3, 4, 192, 0, 2, 1,   // NEXT_HOP
                    24, 198, second, third};    // NLRI
    Bytes payload = peerHeader(peer);
    append(payload, bgpMessage(2, update));
    return message(0, payload);
}

const Bytes junk = {'G', 'E', 'T', ' ', '/', ' ', 'H', 'T', 'T', 'P', '/', '1', '.', '0', '\r', '\n', '\r', '\n'};

/// Wait until the message bus holds the given number of keys that start with the prefix
bool waitForKeys(const std::string &prefix, size_t count) {
    swss::FakeRedis &redis = swss::FakeRedis::get();

    for (int waited = 0; redis.count(prefix) < count; waited += 5) {
        if (waited >= SESSION_END_TIMEOUT_MS)
            return false;
        usleep(5000);
    }

    return true;
}

Logger *logger = NULL;
Config *config = NULL;

/**
 * One BMP session: a client thread and the router's end of its connection
 */
class Session {
public:
    ThreadMgmt thr;
    int router;
    int client_sock;

    Session() : joined(false) {
        int fds[2];
        check(__real_socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0, "socketpair failed");
        client_sock = fds[0];
        router = fds[1];
        watcher.watch(client_sock);

        std::memset(&thr.client, 0, sizeof(thr.client));
        thr.client.c_sock = client_sock;
        std::strcpy(thr.client.c_ip, "192.0.2.1");
        std::strcpy(thr.client.c_port, "179");
        gettimeofday(&thr.client.startTime, NULL);
        thr.cfg = config;
        thr.log = logger;
        thr.running = true;
        thr.baselineTimeout = false;

        if (pthread_create(&thr.thr, NULL, ClientThread, &thr) != 0)
            fatal("pthread_create failed");
    }

    ~Session() {
        closeRouter();

        if (joined)
            return;

        // A check of the test failed. With its router gone, the session has to end.
        for (int waited = 0; thr.running; waited += 5) {
            if (waited >= SESSION_END_TIMEOUT_MS)
                fatal("A session of a failed test did not end");
            usleep(5000);
        }

        if (not timedJoin())
            fatal("A session of a failed test could not be joined");

        watcher.release(client_sock);
    }

    void send(const Bytes &bytes) {
        size_t written = 0;
        while (written < bytes.size()) {
            const ssize_t count = ::send(router, bytes.data() + written, bytes.size() - written, MSG_NOSIGNAL);
            if (count < 0 and errno == EINTR)
                continue;
            check(count > 0, "Write to the client thread failed");
            written += static_cast<size_t>(count);
        }
    }

    void closeRouter() {
        if (router >= 0) {
            close(router);
            router = -1;
        }
    }

    bool running() {
        return thr.running;
    }

    /// The router sees the end of the connection only when openbmpd has closed the client socket
    bool routerSeesEnd(int timeout_ms) {
        pollfd pfd = {router, POLLIN, 0};
        char byte;
        return poll(&pfd, 1, timeout_ms) > 0 and recv(router, &byte, 1, 0) <= 0;
    }

    /// Wait for the client thread to say that it is done, then check what it left behind
    void finish(const std::string &name) {
        for (int waited = 0; thr.running; waited += 5) {
            if (waited >= SESSION_END_TIMEOUT_MS)
                fatal(name + ": the client thread did not end");
            usleep(5000);
        }

        join(name);
    }

    /// The client thread stops its BMP reader and closes its descriptors before it exits
    void join(const std::string &name) {
        if (not timedJoin())
            fatal(name + ": the client thread could not be joined");

        joined = true;

        const int closes = watcher.release(client_sock);
        check(closes == 1, name + ": the client socket was not closed by the client thread");
        check(thr.client.c_sock == -1 and thr.client.pipe_sock == -1,
              name + ": the descriptors of the session are not marked as closed");
    }

private:
    bool timedJoin() {
        timespec deadline;
        clock_gettime(CLOCK_REALTIME, &deadline);
        deadline.tv_sec += SESSION_END_TIMEOUT_MS / 1000;
        return pthread_timedjoin_np(thr.thr, NULL, &deadline) == 0;
    }

    bool joined;
};

/**
 * What must hold for every test, whatever happens in it
 */
class Invariants {
public:
    Invariants() : descriptors(openDescriptors()) {
        swss::FakeRedis::get().reset();
        watcher.reset();
        small_session_buffers = false;
    }

    void verify() {
        check(watcher.double_closes == 0, "A client socket was closed twice");
        check(watcher.bad_closes == 0, "close() was called for a descriptor that was not open");
        check(watcher.stdio_closes == 0, "A standard stream was closed");
        check(swss::FakeRedis::get().stolen_descriptors == 0,
              "A connection of the message bus lost its descriptor");
        check(openDescriptors() == descriptors, "Descriptors were left open");
    }

private:
    int descriptors;
};

struct Case {
    std::string name;
    std::function<void()> function;
};

}

int main(int argc, char **argv) {
    // A read of descriptor 0 by mistake must block, and not read the input of the test run
    int quiet[2];
    if (pipe(quiet) != 0 or dup2(quiet[0], 0) < 0)
        fatal("Cannot replace the standard input");
    __real_close(quiet[0]);

    int placeholder[2];
    if (pipe(placeholder) != 0)
        fatal("Cannot create the placeholder descriptor");
    watcher.placeholder = placeholder[0];

    Logger test_logger("/dev/null", "/dev/null");
    Config test_config;
    test_config.pat_enabled = false;
    test_config.bmp_buffer_size = 256 * 1024;
    logger = &test_logger;
    config = &test_config;

    std::vector<Case> cases;
    auto add = [&](const std::string &name, std::function<void()> function) {
        cases.push_back({name, function});
    };

    add("peer-closes-at-once", [] {
        Session session;
        session.closeRouter();
        session.finish("peer-closes-at-once");
    });

    add("peer-sends-junk-and-closes", [] {
        Session session;
        session.send(junk);
        session.closeRouter();
        session.finish("peer-sends-junk-and-closes");
    });

    // The BMP reader ends the session; the client thread must notice and close the connection
    add("peer-sends-junk-and-stays", [] {
        Session session;
        session.send(junk);
        check(session.routerSeesEnd(SESSION_END_TIMEOUT_MS), "The connection of a non-BMP peer was not closed");
        session.finish("peer-sends-junk-and-stays");
    });

    add("router-sends-termination", [] {
        Session session;
        Bytes stream = initiation();
        append(stream, termination());
        session.send(stream);
        check(session.routerSeesEnd(SESSION_END_TIMEOUT_MS), "The connection was not closed after a Termination message");
        session.finish("router-sends-termination");
    });

    add("routes-are-published", [] {
        Session session;
        Bytes stream = initiation();
        append(stream, peerUp(10));
        for (u_char third = 1; third <= 3; ++third)
            append(stream, routeMonitoring(10, 51, third));
        session.send(stream);

        check(waitForKeys("BMP_STATE_DB|BGP_RIB_IN_TABLE|198.51.", 3), "The routes were not published");
        check(swss::FakeRedis::get().count("BMP_STATE_DB|BGP_NEIGHBOR_TABLE|192.0.2.10") == 1, "The peer was not published");
        check(swss::FakeRedis::get().count("BMP_STATE_DB|BGP_RIB_IN_TABLE|") == 3, "Other routes were published");
        check(session.running(), "A valid session ended");

        session.closeRouter();
        session.finish("routes-are-published");
    });

    // An error of the message bus ends the session of that router, not openbmpd
    for (const std::string table : {"BGP_NEIGHBOR_TABLE", "BGP_RIB_IN_TABLE"}) {
        add("bus-write-fails-" + table, [table] {
            Session session;
            session.send(initiation());
            swss::FakeRedis::get().failWrites(table);
            Bytes stream = peerUp(10);
            append(stream, routeMonitoring(10, 51, 1));
            session.send(stream);
            check(session.routerSeesEnd(SESSION_END_TIMEOUT_MS), "The connection was not closed after a message bus error");
            session.finish("bus-write-fails");
        });
    }

    add("bus-connect-fails", [] {
        swss::FakeRedis::get().fail_connect = true;
        Session session;
        check(session.routerSeesEnd(SESSION_END_TIMEOUT_MS), "The connection was not closed although the message bus is down");
        session.finish("bus-connect-fails");
    });

    // openbmpd cancels its client threads when it is told to stop
    add("client-thread-is-canceled", [] {
        Session session;
        Bytes stream = initiation();
        append(stream, peerUp(10));
        const Bytes next = peerUp(11);
        stream.insert(stream.end(), next.begin(), next.begin() + 20);   // the BMP reader waits for the rest
        session.send(stream);

        // Once the peer is published, the client thread is past its setup and the BMP reader is at work
        check(waitForKeys("BMP_STATE_DB|BGP_NEIGHBOR_TABLE|192.0.2.10", 1), "The peer was not published");
        check(session.running(), "A valid session ended");

        check(pthread_cancel(session.thr.thr) == 0, "pthread_cancel failed");
        session.join("client-thread-is-canceled");
    });

    /*
     * openbmpd's signal handler cancels and joins every client thread that still counts as
     * running. A thread that has begun to end its session must not be one of them: it waits
     * for its BMP reader, and the reader can be waiting for the message bus.
     */
    add("session-end-is-reported-before-the-reader-is-joined", [] {
        struct Release {
            ~Release() { swss::FakeRedis::get().hold_writes = false; }
        };

        Session session;
        Release release;                // opens the message bus again before the session is torn down
        Bytes stream = initiation();
        append(stream, peerUp(10));
        session.send(stream);
        check(waitForKeys("BMP_STATE_DB|BGP_NEIGHBOR_TABLE|192.0.2.10", 1), "The peer was not published");

        // The BMP reader gets stuck in the write of a route
        swss::FakeRedis &redis = swss::FakeRedis::get();
        redis.hold_writes = true;
        session.send(routeMonitoring(10, 51, 1));
        for (int waited = 0; redis.held_writes == 0; waited += 5) {
            check(waited < SESSION_END_TIMEOUT_MS, "The BMP reader did not write the route");
            usleep(5000);
        }

        session.closeRouter();
        for (int waited = 0; session.running(); waited += 5) {
            check(waited < SESSION_END_TIMEOUT_MS,
                  "The client thread waits for its BMP reader before it reports the end of the session");
            usleep(5000);
        }
        check(redis.held_writes == 1, "The BMP reader was not held back any more");

        redis.hold_writes = false;
        session.finish("session-end-is-reported-before-the-reader-is-joined");
        check(redis.count("BMP_STATE_DB|BGP_RIB_IN_TABLE|198.51.1.0/24") == 1, "The held route was not published");
    });

    /*
     * The client thread must not wait in a write to its BMP reader. With a small send buffer
     * the write can be for more than the buffer has room for, and once the reader has ended
     * the session, nobody makes room again: the client thread would never see that the
     * session is over, and the connection would stay open.
     */
    add("reader-ends-while-the-client-thread-forwards-data", [] {
        struct Restore {
            ~Restore() {
                swss::FakeRedis::get().hold_writes = false;
                small_session_buffers = false;
            }
        };

        small_session_buffers = true;
        Session session;
        Restore restore;                // before the session is torn down
        Bytes stream = initiation();
        append(stream, peerUp(10));
        session.send(stream);
        check(waitForKeys("BMP_STATE_DB|BGP_NEIGHBOR_TABLE|192.0.2.10", 1), "The peer was not published");

        // The BMP reader gets stuck in the write of a route and stops reading
        swss::FakeRedis &redis = swss::FakeRedis::get();
        redis.hold_writes = true;
        session.send(routeMonitoring(10, 51, 1));
        for (int waited = 0; redis.held_writes == 0; waited += 5) {
            check(waited < SESSION_END_TIMEOUT_MS, "The BMP reader did not write the route");
            usleep(5000);
        }

        // Far more than the socket pair to the reader takes, and not BMP
        session.send(Bytes(64 * 1024, 'x'));
        for (int waited = 0, queued = 1; queued != 0; waited += 5) {
            check(ioctl(session.router, SIOCOUTQ, &queued) == 0, "Cannot read the length of the send queue");
            check(waited < SESSION_END_TIMEOUT_MS, "The client thread did not take the data");
            usleep(5000);
        }
        usleep(100000);                 // time for the client thread to fill the socket pair

        // The reader goes on, meets the bytes that are not BMP and ends the session
        redis.hold_writes = false;
        check(session.routerSeesEnd(SESSION_END_TIMEOUT_MS),
              "The connection was not closed although the BMP reader had ended the session");
        session.finish("reader-ends-while-the-client-thread-forwards-data");
    });

    /*
     * Sessions come and go next to a session that keeps writing to the message bus. Each
     * write of that session opens a connection, so it gets the descriptor numbers that the
     * other sessions give back. It must not lose any of them.
     */
    add("sessions-come-and-go-beside-a-busy-one", [] {
        Session busy;
        Bytes stream = initiation();
        append(stream, peerUp(10));
        busy.send(stream);

        std::atomic<bool> stop{false};
        std::string failure;
        std::mutex failure_mutex;
        auto guarded = [&](std::function<void()> function) {
            try {
                function();
            } catch (const std::exception &error) {
                std::lock_guard<std::mutex> guard(failure_mutex);
                failure = error.what();
                stop = true;
            }
        };

        std::thread feeder([&] {
            guarded([&] {
                for (int route = 0; not stop; ++route) {
                    busy.send(routeMonitoring(10, static_cast<u_char>(route >> 8), static_cast<u_char>(route)));
                    if (route % 16 == 15)
                        usleep(1000);
                }
            });
        });

        std::vector<std::thread> visitors;
        std::atomic<int> visits{0};
        for (int worker = 0; worker < 3; ++worker) {
            visitors.emplace_back([&, worker] {
                guarded([&] {
                    for (int visit = 0; not stop; ++visit) {
                        Session session;
                        switch ((visit + worker) % 3) {
                            case 0:
                                session.closeRouter();
                                break;
                            case 1:
                                session.send(junk);
                                session.closeRouter();
                                break;
                            default:
                                session.send(junk);
                                break;
                        }
                        session.finish("visiting session");
                        ++visits;
                    }
                });
            });
        }

        const int writes_before = swss::FakeRedis::get().writes;
        sleep(3);
        stop = true;
        for (auto &visitor : visitors)
            visitor.join();
        feeder.join();

        check(failure.empty(), failure);
        check(visits >= 10, "Too few sessions came and went");
        check(swss::FakeRedis::get().writes > writes_before + 20, "The busy session stopped publishing");
        check(busy.running(), "The busy session ended");

        busy.closeRouter();
        busy.finish("busy session");
    });

    const std::string selected = argc == 3 and std::string(argv[1]) == "--case" ? argv[2] : "";
    int passed = 0, failed = 0;
    for (const auto &test : cases) {
        if (not selected.empty() and test.name != selected)
            continue;
        try {
            Invariants invariants;
            test.function();
            invariants.verify();
            ++passed;
        } catch (const std::exception &error) {
            std::cerr << "FAIL " << test.name << ": " << error.what() << '\n';
            ++failed;
        }
    }
    std::cout << passed << " passed, " << failed << " failed\n";
    return failed or passed == 0 ? 1 : 0;
}
