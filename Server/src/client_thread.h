/*
 * Copyright (c) 2013-2015 Cisco Systems, Inc. and others.  All rights reserved.
 *
 * This program and the accompanying materials are made available under the
 * terms of the Eclipse Public License v1.0 which accompanies this distribution,
 * and is available at http://www.eclipse.org/legal/epl-v10.html
 *
 */

#ifndef CLIENT_THREAD_H_
#define CLIENT_THREAD_H_

#ifndef REDIS_ENABLED
#include "MsgBusImpl_kafka.h"
#else
#include "redis/MsgBusImpl_redis.h"
#include <memory>
#endif

#include "BMPListener.h"
#include "Logger.h"
#include "Config.h"
#include <atomic>
#include <thread>

#define CLIENT_WRITE_BUFFER_BLOCK_SIZE    8192        // Number of bytes to write to BMP reader from buffer

struct ThreadMgmt {
    pthread_t thr;
    BMPListener::ClientInfo client;
    Config *cfg;
    Logger *log;
    std::atomic<bool> running;          // true if running, zero if not running
    bool baselineTimeout;		        // true if past the baseline time of the router
};

/*
 * The client thread owns the client socket (client->c_sock) and both ends of the socket pair
 * (client->pipe_sock and bmp_write_end_sock) for the whole session. The BMP reader thread only
 * reads from client->pipe_sock. The client thread closes the three descriptors, each of them
 * once, and only after the BMP reader thread has ended.
 */
struct ClientThreadInfo {
#ifndef REDIS_ENABLED
    msgBus_kafka *mbus = NULL;
#else
    std::shared_ptr<MsgBusImpl_redis> redis;
#endif
    BMPListener::ClientInfo *client = NULL;
    Logger *log = NULL;

    std::thread *bmp_reader_thread = NULL;
    int bmp_write_end_sock = -1;       // Write end of the socket pair to the BMP reader, -1 if not open

    std::atomic<bool> bmp_run{true};   // Cleared by either thread of the session to end the session

    bool closing = false;              // Indicates if client is closing normally (set when socket is disconnected)

};

/**
 * Client thread function
 *
 * Thread function that is called when starting a new thread.
 * The DB/mysql is initialized for each thread.
 *
 * @param [in]  arg     Pointer to the BMPServer ClientInfo
 */
void *ClientThread(void *arg);



#endif /* CLIENT_THREAD_H_ */
