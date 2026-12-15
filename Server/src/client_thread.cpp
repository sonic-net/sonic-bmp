/*
 * Copyright (c) 2013-2015 Cisco Systems, Inc. and others.  All rights reserved.
 *
 * This program and the accompanying materials are made available under the
 * terms of the Eclipse Public License v1.0 which accompanies this distribution,
 * and is available at http://www.eclipse.org/legal/epl-v10.html
 *
 */

#include <sys/socket.h>

#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <thread>
#include <unistd.h>

#include "client_thread.h"
#include "BMPReader.h"
#include "Logger.h"


#include <cxxabi.h>
#include <poll.h>


/**
 * Close a descriptor of the client thread and mark it as closed
 *
 * @param [in,out] fd   Descriptor to close, set to -1 afterwards
 */
static void ClientThread_closeFd(int &fd) {
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
}

/**
 * Client thread cleanup
 *
 * Stops the BMP reader thread and releases the descriptors of the session. It runs when
 * the client thread ends by itself and as cleanup handler when the thread is canceled.
 *
 * The client thread owns the client socket and both ends of the socket pair, and the BMP
 * reader thread reads from the pair. The kernel can hand out the number of a closed
 * descriptor again right away, for instance to the connection of another session. So no
 * descriptor is closed while the BMP reader thread can still use it, and each descriptor
 * is closed once: stop the reader, join it, then close.
 *
 * @param arg       Pointer to ClientThreadInfo struct
 */
static void ClientThread_cleanup(void *arg) {
    ClientThreadInfo *cInfo = static_cast<ClientThreadInfo *>(arg);
    Logger *logger = cInfo->log;
    int cancel_state;

    // The steps below must not be cut short by a cancel request
    pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &cancel_state);

    if (not cInfo->closing) {
        cInfo->closing = true;

        LOG_INFO("Thread terminating due to cancel request.");

        LOG_INFO("Closing client connection to %s:%s", cInfo->client->c_ip, cInfo->client->c_port);
    }

    cInfo->bmp_run = false;

    // End of stream for the BMP reader, which can be waiting for data, and for the client
    if (cInfo->bmp_write_end_sock >= 0)
        shutdown(cInfo->bmp_write_end_sock, SHUT_RDWR);

    if (cInfo->client->c_sock >= 0)
        shutdown(cInfo->client->c_sock, SHUT_RDWR);

    if (cInfo->bmp_reader_thread != NULL) {
        if (cInfo->bmp_reader_thread->joinable())
            cInfo->bmp_reader_thread->join();

        delete cInfo->bmp_reader_thread;
        cInfo->bmp_reader_thread = NULL;
    }

    // The BMP reader thread is gone, nothing else uses the descriptors
    ClientThread_closeFd(cInfo->bmp_write_end_sock);
    ClientThread_closeFd(cInfo->client->pipe_sock);
    ClientThread_closeFd(cInfo->client->c_sock);

#ifndef REDIS_ENABLED
    if (cInfo->mbus != NULL) {
        delete cInfo->mbus;
        cInfo->mbus = NULL;
    }
#endif
}

/**
 * Client thread function
 *
 * Thread function that is called when starting a new thread.
 * The DB/mysql is initialized for each thread.
 *
 * @param [in]  arg     Pointer to the BMPServer ClientInfo
 */
void *ClientThread(void *arg) {
    // Setup the args
    ThreadMgmt *thr = static_cast<ThreadMgmt *>(arg);
    Logger *logger = thr->log;

    // Setup the client thread info struct
    ClientThreadInfo cInfo;
    cInfo.client = &thr->client;
    cInfo.log = thr->log;
    cInfo.client->pipe_sock = -1;

    /*
     * The BMP reader thread works on rBMP. It is declared before the cleanup routine is
     *  set up, so that it is still there when the routine stops that thread.
     */
    BMPReader rBMP(logger, thr->cfg);
    std::unique_ptr<unsigned char[]> sock_buf_mem;

    int sock_fds[2] = {-1, -1};
    pollfd pfd;

    /*
     * Setup the cleanup routine for when the thread ends or is canceled.
     *  A thread is only canceled if openbmpd is terminated.
     */
    pthread_cleanup_push(ClientThread_cleanup, &cInfo);

    try {
#ifndef REDIS_ENABLED
        // connect to message bus
        cInfo.mbus = new msgBus_kafka(logger, thr->cfg, thr->cfg->c_hash_id);

        if (thr->cfg->debug_msgbus)
            cInfo.mbus->enableDebug();
#else
        // connect to redis
        cInfo.redis = std::make_shared<MsgBusImpl_redis>(logger, thr->cfg, cInfo.client);
        cInfo.redis->ResetAllTables();
#endif
        LOG_INFO("Thread started to monitor BMP from router %s using socket %d buffer in bytes = %u",
                cInfo.client->c_ip, cInfo.client->c_sock, thr->cfg->bmp_buffer_size);

        // Buffer client socket using pipe
        if (socketpair(PF_LOCAL, SOCK_STREAM, 0, sock_fds) < 0)
            throw "Unable to create the socket pair for the BMP reader";

        cInfo.bmp_write_end_sock = sock_fds[1];
        cInfo.client->pipe_sock = sock_fds[0];

        /*
         * Create and start the reader thread to monitor the pipe fd (read end)
         */
#ifndef REDIS_ENABLED
        //cInfo.bmp_reader_thread = new std::thread([&] {rBMP.readerThreadLoop(bmp_run,cInfo.client,
        cInfo.bmp_reader_thread = new std::thread(&BMPReader::readerThreadLoop, &rBMP, std::ref(cInfo.bmp_run), cInfo.client,
                                                                             (MsgBusInterface *)cInfo.mbus );
#else
        cInfo.bmp_reader_thread = new std::thread(&BMPReader::readerThreadLoop, &rBMP, std::ref(cInfo.bmp_run), cInfo.client,
                                                                             (MsgBusInterface *)cInfo.redis.get());
#endif
        // Variables to handle circular buffer
        sock_buf_mem.reset(new unsigned char[thr->cfg->bmp_buffer_size]);
        unsigned char *sock_buf = sock_buf_mem.get();
        int bytes_read = 0;
        int write_buf_pos = 0;
        int read_buf_pos = 0;
        bool wrap_state = false;
        unsigned char *sock_buf_read_ptr = sock_buf;
        unsigned char *sock_buf_write_ptr = sock_buf;

        /*
         * monitor and buffer the client socket
         *  The loop only ends the session. The cleanup routine closes the descriptors
         *  when the BMP reader thread has ended.
         */
        while (cInfo.bmp_run) {

            if ((wrap_state and (write_buf_pos + 1) < read_buf_pos) or
                    (not wrap_state and write_buf_pos < thr->cfg->bmp_buffer_size)) {

                pfd.fd = cInfo.client->c_sock;
                pfd.events = POLLIN | POLLHUP | POLLERR;
                pfd.revents = 0;

                // Attempt to read from socket
                if (poll(&pfd, 1, 5) > 0) {
                    if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
                        bytes_read = 0;                     // Indicate to close the connection

                    } else {
                            if (not wrap_state)     // write is ahead of read in terms of buffer pointer
                                bytes_read = read(cInfo.client->c_sock, sock_buf_write_ptr,
                                                  thr->cfg->bmp_buffer_size - write_buf_pos);

                            else if (read_buf_pos > write_buf_pos) // read is ahead of write in terms of buffer pointer
                                bytes_read = read(cInfo.client->c_sock, sock_buf_write_ptr,
                                                  read_buf_pos - write_buf_pos - 1);
                    }

                    if (bytes_read <= 0) {
                        cInfo.bmp_run = false;
                        break;
                    }
                    else {
                        sock_buf_write_ptr += bytes_read;
                        write_buf_pos += bytes_read;
                    }

                }

            } else if (write_buf_pos >= thr->cfg->bmp_buffer_size) { // if reached end of buffer space
                // Reached end of buffer, wrap to start
                write_buf_pos = 0;
                sock_buf_write_ptr = sock_buf;
                wrap_state = true;
                //LOG_INFO("write buffer wrapped");
            }

            /** DEBUG ONLY

            else {
                LOG_INFO("%s: buffer stall, waiting for read to catch up  w=%u r=%u",  cInfo.client->c_ipv4,
                         write_buf_pos, read_buf_pos);
            }

            if (write_buf_pos != read_buf_pos)
                LOG_INFO("%s: CHECK: state=%d w=%u r=%u",  cInfo.client->c_ipv4, wrap_state, write_buf_pos, read_buf_pos);
            **/

            if ((not wrap_state and read_buf_pos < write_buf_pos) or
                    (wrap_state and read_buf_pos < thr->cfg->bmp_buffer_size)) {

                pfd.fd = cInfo.bmp_write_end_sock;
                pfd.events = POLLOUT | POLLHUP | POLLERR;
                pfd.revents = 0;

                // Attempt to write buffer to bmp reader
                if (poll(&pfd, 1, 10) > 0) {

                    if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) {
                        cInfo.bmp_run = false;
                        break;
                    }

                    /*
                     * Never wait in the write: with a small send buffer it can take more than
                     *  the buffer has room for, and if the BMP reader has ended meanwhile, nobody
                     *  makes room again. A short or refused write is tried again in the next
                     *  round, after the loop has looked at bmp_run.
                     */
                    if (not wrap_state) // Write buffer is a head of read in terms of buffer pointer
                        bytes_read = send(cInfo.bmp_write_end_sock, sock_buf_read_ptr,
                                          (write_buf_pos - read_buf_pos) > CLIENT_WRITE_BUFFER_BLOCK_SIZE ?
                                          CLIENT_WRITE_BUFFER_BLOCK_SIZE : (write_buf_pos - read_buf_pos),
                                          MSG_DONTWAIT);

                    else // Read buffer is ahead of write in terms of buffer pointer
                        bytes_read = send(cInfo.bmp_write_end_sock, sock_buf_read_ptr,
                                          (thr->cfg->bmp_buffer_size - read_buf_pos) > CLIENT_WRITE_BUFFER_BLOCK_SIZE ?
                                          CLIENT_WRITE_BUFFER_BLOCK_SIZE : (thr->cfg->bmp_buffer_size - read_buf_pos),
                                          MSG_DONTWAIT);

                    if (bytes_read > 0) {
                        sock_buf_read_ptr += bytes_read;
                        read_buf_pos += bytes_read;
                    }
                }
            }
            else if (read_buf_pos >= thr->cfg->bmp_buffer_size) {
                read_buf_pos = 0;
                sock_buf_read_ptr = sock_buf;
                wrap_state = false;
                //LOG_INFO("read buffer wrapped");
            }
        }

        LOG_INFO("%s: Thread for sock [%d] ended normally", cInfo.client->c_ip, cInfo.client->c_sock);

    } catch (char const *str) {
        LOG_INFO("%s: %s - Thread for sock [%d] ended", cInfo.client->c_ip, str, cInfo.client->c_sock);
#ifndef __APPLE__
    } catch (abi::__forced_unwind&) {
        // The thread is canceled, the cleanup routine runs next
        throw;
#endif

    } catch (const std::exception &e) {
        LOG_ERR("%s: Thread for sock [%d] ended abnormally: %s", cInfo.client->c_ip, cInfo.client->c_sock, e.what());

    } catch (...) {
        LOG_INFO("%s: Thread for sock [%d] ended abnormally: ", cInfo.client->c_ip, cInfo.client->c_sock);
    }

    /*
     * The session is over. The thread counts as not running from here on, before the cleanup
     *  starts: the signal handler of openbmpd then leaves this thread alone instead of waiting
     *  for the steps below, which take as long as the BMP reader and the message bus need.
     */
    thr->running = false;

    // Stop the BMP reader thread and close the descriptors
    cInfo.closing = true;
    pthread_cleanup_pop(1);

    // Exit the thread
    pthread_exit(NULL);

    return NULL;
}
