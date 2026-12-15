/*
 * Stand-in for swss::Table, see dbconnector.h in this directory.
 */

#ifndef BMP_TESTS_FAKES_SWSS_TABLE_H_
#define BMP_TESTS_FAKES_SWSS_TABLE_H_

#include <memory>
#include <string>
#include <vector>

#include "dbconnector.h"

namespace swss {

class Table {
public:
    /// Like the real class, a table makes a connection of its own
    Table(const DBConnector *db, const std::string &tableName)
            : m_db(db->newConnector(0)), m_tableName(tableName) { }

    void set(const std::string &key, const std::vector<FieldValueTuple> &values) {
        m_db->command("RedisPipeline::pop");
        FakeRedis &server = FakeRedis::get();

        if (server.hold_writes) {
            ++server.held_writes;
            while (server.hold_writes)
                usleep(1000);
            --server.held_writes;
        }

        std::lock_guard<std::mutex> guard(server.mutex);

        if (server.fail_table == m_tableName)
            throw RedisError("RedisError: Failed to redisGetReply in RedisPipeline::pop, err=3: errstr=Server closed the connection");

        server.data[redisKey(key)] = values;
        ++server.writes;
    }

    bool get(const std::string &key, std::vector<FieldValueTuple> &values) {
        m_db->command("get");
        FakeRedis &server = FakeRedis::get();
        std::lock_guard<std::mutex> guard(server.mutex);
        auto entry = server.data.find(redisKey(key));
        if (entry == server.data.end())
            return false;

        values = entry->second;
        return true;
    }

    /// Like the real class, returns the keys without the name of the table
    void getKeys(std::vector<std::string> &keys) {
        m_db->command("getKeys");
        FakeRedis &server = FakeRedis::get();
        const std::string prefix = redisKey("");
        std::lock_guard<std::mutex> guard(server.mutex);
        keys.clear();
        for (const auto &entry : server.data)
            if (entry.first.compare(0, prefix.size(), prefix) == 0)
                keys.push_back(entry.first.substr(prefix.size()));
    }

private:
    std::string redisKey(const std::string &key) const {
        return m_db->getDbName() + "|" + m_tableName + "|" + key;
    }

    std::unique_ptr<DBConnector> m_db;
    std::string m_tableName;
};

}

#endif /* BMP_TESTS_FAKES_SWSS_TABLE_H_ */
