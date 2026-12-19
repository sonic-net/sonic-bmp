/*
 * Stand-in for the parts of sonic-swss-common that the Redis message bus of openbmpd uses.
 *
 * It lets the offline tests build the real client thread and the real Redis message bus
 * (client_thread.cpp, RedisManager.cpp, MsgBusImpl_redis.cpp) without the library and
 * without a Redis server. Only the test targets have this directory on their include path.
 *
 * Like the real client, every connection has a descriptor of its own: it is opened when
 * the connection is made, checked right after it was created and before each command, and
 * closed when the connection goes away. A test can therefore tell when another thread
 * closed a descriptor that did not belong to it.
 */

#ifndef BMP_TESTS_FAKES_SWSS_DBCONNECTOR_H_
#define BMP_TESTS_FAKES_SWSS_DBCONNECTOR_H_

#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace swss {

typedef std::pair<std::string, std::string> FieldValueTuple;

class RedisError : public std::runtime_error {
public:
    explicit RedisError(const std::string &what) : std::runtime_error(what) { }
};

/**
 * The data of the fake server, and the switches and counters of the tests
 */
class FakeRedis {
public:
    static FakeRedis &get() {
        static FakeRedis instance;
        return instance;
    }

    std::mutex mutex;
    std::map<std::string, std::vector<FieldValueTuple>> data;   ///< Key is "<db>|<redis key>"
    std::string fail_table;                     ///< Writes to this table fail as if the connection had broken

    std::atomic<bool> fail_connect{false};      ///< New connections cannot be made
    std::atomic<bool> hold_writes{false};       ///< Writes wait until this is cleared, like on a server that does not answer
    std::atomic<int>  held_writes{0};           ///< Number of writes that are waiting
    std::atomic<int>  connections{0};           ///< Number of connections made
    std::atomic<int>  writes{0};                ///< Number of successful writes
    std::atomic<int>  stolen_descriptors{0};    ///< A connection found its descriptor closed by someone else

    /// Back to an empty server that enables the three BMP tables
    void reset() {
        std::lock_guard<std::mutex> guard(mutex);
        data.clear();
        data["CONFIG_DB|BMP|table"] = {{"bgp_neighbor_table", "true"},
                                       {"bgp_rib_in_table", "true"},
                                       {"bgp_rib_out_table", "true"}};
        fail_table.clear();
        fail_connect = false;
        hold_writes = false;
        held_writes = 0;
        connections = 0;
        writes = 0;
        stolen_descriptors = 0;
    }

    void failWrites(const std::string &table) {
        std::lock_guard<std::mutex> guard(mutex);
        fail_table = table;
    }

    size_t count(const std::string &prefix) {
        std::lock_guard<std::mutex> guard(mutex);
        size_t found = 0;
        for (const auto &entry : data)
            if (entry.first.compare(0, prefix.size(), prefix) == 0)
                ++found;
        return found;
    }

private:
    FakeRedis() { reset(); }
};

class SonicDBConfig {
public:
    static bool isInit() { return true; }
    static void initialize() { }
    static std::string getSeparator(const std::string &) { return "|"; }
};

class DBConnector {
public:
    DBConnector(const std::string &dbName, unsigned int, bool = false, const std::string & = "", bool = false)
            : m_dbName(dbName), m_fd(-1) {
        FakeRedis &server = FakeRedis::get();

        if (server.fail_connect)
            throw std::system_error(std::make_error_code(std::errc::address_not_available),
                                    "Unable to connect to redis (unix-socket) - Connection refused(1)");

        m_fd = socket(AF_UNIX, SOCK_STREAM, 0);

        // The real client needs several system calls on the new socket before it is connected
        usleep(100);

        if (m_fd < 0 or fcntl(m_fd, F_GETFL) < 0) {
            m_fd = -1;
            ++server.stolen_descriptors;
            throw std::system_error(std::make_error_code(std::errc::address_not_available),
                                    "Unable to connect to redis (unix-socket) - fcntl(F_GETFL): Bad file descriptor(1)");
        }

        ++server.connections;
    }

    ~DBConnector() {
        if (m_fd >= 0)
            close(m_fd);
    }

    DBConnector(const DBConnector &) = delete;
    DBConnector &operator=(const DBConnector &) = delete;

    DBConnector *newConnector(unsigned int timeout) const {
        return new DBConnector(m_dbName, timeout);
    }

    const std::string &getDbName() const { return m_dbName; }

    /// Each command of the real client fails when the descriptor of its connection is gone
    void command(const char *name) const {
        if (fcntl(m_fd, F_GETFD) < 0) {
            ++FakeRedis::get().stolen_descriptors;
            throw RedisError(std::string("RedisError: Failed to redisGetReply in ") + name +
                             ", err=1: errstr=Bad file descriptor");
        }
    }

    void del(const std::vector<std::string> &keys) {
        command("del");
        FakeRedis &server = FakeRedis::get();
        std::lock_guard<std::mutex> guard(server.mutex);
        for (const auto &key : keys)
            server.data.erase(m_dbName + "|" + key);
    }

private:
    std::string m_dbName;
    int m_fd;
};

}

#endif /* BMP_TESTS_FAKES_SWSS_DBCONNECTOR_H_ */
