/* loopyConnection - Per-connection I/O abstraction
 *
 * Implementation wrapping loopyStream for clean TCP connection management.
 */

#include "loopyConnection.h"

/* loopy headers */
#include "../../deps/loopy/src/loopy.h"
#include "../../deps/loopy/src/loopyStream.h"

#include <string.h>

/* ============================================================================
 * Internal Structures
 * ============================================================================
 */

struct loopyConn {
    loopyStream *stream;
    loopyLoop *loop;
    loopyConnCallback *callback;
    void *userData;
    loopyConnState state;
    loopyConnConfig config;
    loopyConnStats stats;

    /* Read buffer */
    void *readBuf;
    size_t readBufSize;
    size_t readBufCapacity;

    /* The end the stream close's completion delivers (connEnd). */
    loopyConnEvent end;
};

/* ============================================================================
 * Default Configuration
 * ============================================================================
 */

#define DEFAULT_READ_BUF_SIZE (4 * 1024)
#define DEFAULT_MAX_READ_BUF_SIZE (64 * 1024)
#define DEFAULT_WRITE_BUF_SIZE (4 * 1024)

void loopyConnConfigInit(loopyConnConfig *cfg) {
    if (!cfg) {
        return;
    }
    memset(cfg, 0, sizeof(*cfg));
    cfg->readBufSize = DEFAULT_READ_BUF_SIZE;
    cfg->maxReadBufSize = DEFAULT_MAX_READ_BUF_SIZE;
    cfg->writeBufSize = DEFAULT_WRITE_BUF_SIZE;
    cfg->tcpNoDelay = true;
    cfg->tcpKeepAlive = true;
}

/* ============================================================================
 * Forward Declarations
 * ============================================================================
 */

static void connCloseCallback(loopyStream *stream, void *userData);

/* ============================================================================
 * The end of a conn
 * ============================================================================
 */

/* INV-CONN-ENDS-ONCE.  A conn delivers its end (CLOSE or ERROR) at most
 * once and is freed exactly once, both in connCloseCallback, which loopy
 * runs once, after every delivery on the conn's stream has returned: a
 * close requested inside such a delivery is taken when it returns
 * (INV-STREAM-NEVER-FREED-UNDER-ITS-OWN-CALLBACK), and one requested
 * outside every delivery completes before connEnd returns.  Only connEnd
 * writes CLOSED, and it reads it first, so its body runs once per conn.
 *
 * INV-CONN-HOLDS-NO-LOOP-STATE.  The conn layer keeps no file-scope state
 * and starts no loop handle: a conn's close touches only its own stream,
 * on the loop that stream was created on. */
static void connEnd(loopyConn *conn, loopyConnEvent end) {
    if (conn->state == LOOPY_CONN_CLOSED) {
        return;
    }
    conn->state = LOOPY_CONN_CLOSED;
    conn->end = end;
    loopyStreamClose(conn->stream, connCloseCallback, conn);
}

/* ============================================================================
 * Internal Callbacks
 * ============================================================================
 */

static void connAllocCallback(loopyStream *stream, size_t suggested, void **buf,
                              size_t *bufLen, void *userData) {
    loopyConn *conn = (loopyConn *)userData;
    (void)stream;
    (void)suggested;

    /* Ensure we have a read buffer */
    if (!conn->readBuf) {
        conn->readBufCapacity = conn->config.readBufSize;
        conn->readBuf = zmalloc(conn->readBufCapacity);
        if (!conn->readBuf) {
            *buf = NULL;
            *bufLen = 0;
            return;
        }
    }

    *buf = conn->readBuf;
    *bufLen = conn->readBufCapacity;
}

static void connReadCallback(loopyStream *stream, ssize_t nread,
                             const void *buf, void *userData) {
    loopyConn *conn = (loopyConn *)userData;
    (void)stream;

    if (nread > 0) {
        /* Data received */
        conn->stats.bytesRead += (uint64_t)nread;
        conn->stats.readCallbacks++;

        if (conn->callback) {
            conn->callback(conn, LOOPY_CONN_EVENT_DATA, buf, (size_t)nread,
                           conn->userData);
        }
    } else if (nread == 0) {
        /* EOF - peer closed: the end is a close */
        connEnd(conn, LOOPY_CONN_EVENT_CLOSE);
    } else {
        /* Error: the end is a close */
        connEnd(conn, LOOPY_CONN_EVENT_ERROR);
    }
}

static void connConnectCallback(loopyStream *stream, int status,
                                void *userData) {
    loopyConn *conn = (loopyConn *)userData;
    (void)stream;

    if (status == 0) {
        /* Connected successfully */
        conn->state = LOOPY_CONN_CONNECTED;

        /* Start reading */
        loopyStreamReadStart(conn->stream, connAllocCallback, connReadCallback,
                             conn);

        if (conn->callback) {
            conn->callback(conn, LOOPY_CONN_EVENT_CONNECTED, NULL, 0,
                           conn->userData);
        }
    } else {
        /* Connection failed: the end is a close */
        connEnd(conn, LOOPY_CONN_EVENT_ERROR);
    }
}

static void connCloseCallback(loopyStream *stream, void *userData) {
    loopyConn *conn = (loopyConn *)userData;
    (void)stream;

    /* The conn's one end and its one free (INV-CONN-ENDS-ONCE). */
    if (conn->callback) {
        conn->callback(conn, conn->end, NULL, 0, conn->userData);
    }
    zfree(conn->readBuf);
    zfree(conn);
}

static void connShutdownCallback(loopyStream *stream, int status,
                                 void *userData) {
    loopyConn *conn = (loopyConn *)userData;
    (void)stream;

    /* The shutdown completed (status 0) or failed with its write: either
     * way the conn ends.  Inside the stream's own write delivery loopy
     * defers the close to the delivery's end, so nothing loopy reads after
     * this callback is freed. */
    connEnd(conn,
            status == 0 ? LOOPY_CONN_EVENT_CLOSE : LOOPY_CONN_EVENT_ERROR);
}

/* ============================================================================
 * Internal Helpers
 * ============================================================================
 */

static loopyConn *connCreate(loopyLoop *loop, loopyStream *stream,
                             loopyConnCallback *cb, void *userData,
                             const loopyConnConfig *cfg) {
    loopyConn *conn = zcalloc(1, sizeof(*conn));
    if (!conn) {
        return NULL;
    }

    conn->stream = stream;
    conn->loop = loop;
    conn->callback = cb;
    conn->userData = userData;

    /* Apply configuration */
    if (cfg) {
        conn->config = *cfg;
    } else {
        loopyConnConfigInit(&conn->config);
    }

    return conn;
}

/* ============================================================================
 * Lifecycle
 * ============================================================================
 */

loopyConn *loopyConnFromStream(loopyStream *stream, loopyConnCallback *cb,
                               void *userData, const loopyConnConfig *cfg) {
    if (!stream) {
        return NULL;
    }

    loopyLoop *loop = loopyStreamGetLoop(stream);
    if (!loop) {
        return NULL;
    }

    loopyConn *conn = connCreate(loop, stream, cb, userData, cfg);
    if (!conn) {
        return NULL;
    }

    conn->state = LOOPY_CONN_CONNECTED;

    /* Start reading */
    if (!loopyStreamReadStart(stream, connAllocCallback, connReadCallback,
                              conn)) {
        zfree(conn);
        return NULL;
    }

    return conn;
}

loopyConn *loopyConnConnect(loopyLoop *loop, const char *addr, int port,
                            loopyConnCallback *cb, void *userData,
                            const loopyConnConfig *cfg) {
    if (!loop || !addr || port <= 0) {
        return NULL;
    }

    loopyStream *stream = loopyStreamNewTcp(loop);
    if (!stream) {
        return NULL;
    }

    loopyConn *conn = connCreate(loop, stream, cb, userData, cfg);
    if (!conn) {
        loopyStreamClose(stream, NULL, NULL);
        return NULL;
    }

    conn->state = LOOPY_CONN_CONNECTING;

    if (!loopyStreamConnect(stream, addr, port, connConnectCallback, conn)) {
        zfree(conn);
        loopyStreamClose(stream, NULL, NULL);
        return NULL;
    }

    return conn;
}

void loopyConnClose(loopyConn *conn) {
    if (!conn || (conn->state != LOOPY_CONN_CONNECTING &&
                  conn->state != LOOPY_CONN_CONNECTED)) {
        return;
    }

    conn->state = LOOPY_CONN_CLOSING;

    /* Graceful shutdown: flush writes, then the shutdown's completion ends
     * the conn; a shutdown refused at once ends it now. */
    if (!loopyStreamShutdown(conn->stream, connShutdownCallback, conn)) {
        connEnd(conn, LOOPY_CONN_EVENT_CLOSE);
    }
}

void loopyConnCloseImmediate(loopyConn *conn) {
    /* Supersedes a pending graceful close: the stream close drains the
     * queue and the shutdown's callback never fires. */
    if (conn) {
        connEnd(conn, LOOPY_CONN_EVENT_CLOSE);
    }
}

/* ============================================================================
 * I/O Operations
 * ============================================================================
 */

bool loopyConnWrite(loopyConn *conn, const void *data, size_t len) {
    if (!conn || !data || len == 0) {
        return false;
    }

    if (conn->state != LOOPY_CONN_CONNECTED) {
        return false;
    }

    conn->stats.bytesWritten += len;
    conn->stats.writeCallbacks++;

    return loopyStreamWrite(conn->stream, data, len, NULL, NULL);
}

size_t loopyConnGetWriteQueueSize(const loopyConn *conn) {
    if (!conn || !conn->stream) {
        return 0;
    }
    return loopyStreamGetWriteQueueSize(conn->stream);
}

void loopyConnPauseRead(loopyConn *conn) {
    if (!conn || !conn->stream) {
        return;
    }
    loopyStreamReadStop(conn->stream);
}

void loopyConnResumeRead(loopyConn *conn) {
    if (!conn || !conn->stream) {
        return;
    }
    loopyStreamReadStart(conn->stream, connAllocCallback, connReadCallback,
                         conn);
}

/* ============================================================================
 * Properties
 * ============================================================================
 */

loopyConnState loopyConnGetState(const loopyConn *conn) {
    if (!conn) {
        return LOOPY_CONN_CLOSED;
    }
    return conn->state;
}

loopyLoop *loopyConnGetLoop(const loopyConn *conn) {
    if (!conn) {
        return NULL;
    }
    return conn->loop;
}

loopyStream *loopyConnGetStream(const loopyConn *conn) {
    if (!conn) {
        return NULL;
    }
    return conn->stream;
}

void *loopyConnGetUserData(const loopyConn *conn) {
    if (!conn) {
        return NULL;
    }
    return conn->userData;
}

void loopyConnSetUserData(loopyConn *conn, void *userData) {
    if (!conn) {
        return;
    }
    conn->userData = userData;
}

void loopyConnSetCallback(loopyConn *conn, loopyConnCallback *cb,
                          void *userData) {
    if (!conn) {
        return;
    }
    conn->callback = cb;
    conn->userData = userData;
}

bool loopyConnGetLocalAddr(loopyConn *conn, char *addr, size_t addrLen,
                           int *port) {
    if (!conn || !conn->stream || !addr || addrLen == 0) {
        return false;
    }
    return loopyStreamGetSockName(conn->stream, addr, addrLen, port);
}

bool loopyConnGetPeerAddr(loopyConn *conn, char *addr, size_t addrLen,
                          int *port) {
    if (!conn || !conn->stream || !addr || addrLen == 0) {
        return false;
    }
    return loopyStreamGetPeerName(conn->stream, addr, addrLen, port);
}

void loopyConnGetStats(const loopyConn *conn, loopyConnStats *stats) {
    if (!stats) {
        return;
    }

    if (!conn) {
        memset(stats, 0, sizeof(*stats));
        return;
    }

    *stats = conn->stats;
}
