/* loopyClientAPI - Client API implementation
 *
 * TCP listener for external client connections with text protocol.
 *
 * A CONNECTION RUNS ONE COMMAND AT A TIME (INV-ONE-COMMAND-IN-FLIGHT): a
 * connection holds at most one command between the removal of its line
 * and the queueing of its reply, and processLines runs a line only while
 * none is held.  Replies therefore leave in command order, and a command
 * starts only after every earlier one on the connection was answered.
 *
 * A READ EOF ENDS INPUT, NEVER OUTPUT (INV-EOF-FINISHES-THE-RECEIVED):
 * every complete line received before the EOF is executed in order and
 * answered, an unterminated fragment is answered INCOMPLETE and never
 * executed, and the close follows the flush of the last answer.  Only a
 * failed write or a read error closes a connection with answers owed.
 *
 * A CONNECTION IS FREED ONCE (INV-CONNECTION-FREED-ONCE), by whichever of
 * closeCallback, the command's completion and the outermost processLines
 * frame clears the last of the three holds (the open stream, `inFlight`,
 * `linesRunning`): every one of them calls connRelease after its own
 * clear, and connRelease frees only with all three clear.
 */

#include "loopyClientAPI.h"
#include "loopyKV.h"
#include "loopyPlatform.h"
#include "loopyServer.h"

/* loopy includes */
#include "../../deps/loopy/src/loopy.h"
#include "../../deps/loopy/src/loopyStream.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * Constants
 * ============================================================================
 */

/* Initial buffer size for client reads */
#define CLIENT_BUFFER_INITIAL_SIZE 4096
#define CLIENT_BUFFER_MAX_SIZE 65536 /* Maximum buffer size (64KB) */
#define CLIENT_MAX_LINE_LENGTH 65536 /* Maximum single command line length */

/* The named refusals.  Each tells the client what happened and that what
 * it asked for did not happen (or may not have). */
#define REPLY_LINE_TOO_LONG "Line too long (max 64KB)"
#define REPLY_INCOMPLETE                                                       \
    "INCOMPLETE input ended inside a command line; the line was not executed"
#define REPLY_READ_UNCONFIRMED                                                 \
    "READ_UNCONFIRMED no leader confirmed this read within the read window; "  \
    "nothing was read"
#define REPLY_NOT_COMMITTED                                                    \
    "NOT_COMMITTED another leader's entry took this write's index; the "       \
    "write did not apply"
#define REPLY_UNKNOWN                                                          \
    "UNKNOWN leadership ended before this write committed; it may or may "     \
    "not apply"
#define REPLY_REFUSED                                                          \
    "REFUSED the leader refused this write; nothing was appended"

/* ============================================================================
 * Internal Structures
 * ============================================================================
 */

/**
 * Client connection.
 *
 * Each client connection maintains a dynamically-sized read buffer that grows
 * as needed to accommodate large commands. The buffer starts at
 * CLIENT_BUFFER_INITIAL_SIZE and can grow up to CLIENT_BUFFER_MAX_SIZE.
 */
struct loopyClientConn {
    loopyClientAPI *api; /* Parent API */
    loopyStream *stream; /* TCP stream; NULL once closed (streamGone) */
    uint32_t clientId;   /* Unique client ID */

    /* Read buffer for line accumulation (dynamic) */
    char *buffer;          /* Dynamically allocated buffer */
    size_t bufferLen;      /* Current data length in buffer */
    size_t bufferCapacity; /* Current buffer capacity */

    /* The line being executed: copied out of `buffer` and removed from it
     * BEFORE it runs, so a completion that fires inside the command finds
     * the next line, never the one it answered.  Heap, sized to the read
     * buffer's maximum. */
    char *line;

    /* The command in flight: its parsed form (a GET's key lives here),
     * owned until its completion. */
    void *cmd;
    size_t cmdLen;

    /* Connection state */
    bool closing;      /* A close was requested */
    bool streamGone;   /* closeCallback ran; `stream` is NULL */
    bool inFlight;     /* A command is between its line's removal and reply */
    bool linesRunning; /* A processLines frame for this connection runs */
    bool inputEnded;   /* Read EOF (or the too-long rule): no more input */
    bool finishing;    /* connFinish ran: the flush, then the close */
    bool runnable;     /* On the API's runnable queue */

    /* Runnable queue link */
    struct loopyClientConn *runNext;

    /* Linked list */
    struct loopyClientConn *next;
    struct loopyClientConn *prev;
};

/**
 * Client API.
 */
struct loopyClientAPI {
    loopyLoop *loop;       /* Event loop */
    loopyServer *server;   /* For command submission */
    loopyKV *kv;           /* For local reads */
    loopyStream *listener; /* TCP server */
    int port;              /* Listening port */

    /* Connections until freed, closed or not (doubly-linked list) */
    loopyClientConn *clients;
    uint32_t clientCount;
    uint32_t nextClientId;

    /* Connections a completion unblocked, in the order they were marked.
     * A queue the resume step pops, never a list walked in place. */
    loopyClientConn *runHead;
    loopyClientConn *runTail;

    /* State */
    bool listening;

    /* Statistics */
    loopyClientAPIStats stats;
};

/* ============================================================================
 * Forward Declarations
 * ============================================================================
 */

static void connectionCallback(loopyStream *server, int status, void *userData);
static void allocCallback(loopyStream *stream, size_t suggested, void **buf,
                          size_t *bufLen, void *userData);
static void readCallback(loopyStream *stream, ssize_t nread, const void *buf,
                         void *userData);
static void closeCallback(loopyStream *stream, void *userData);

static uint32_t processLines(loopyClientConn *conn);
static void processCommand(loopyClientConn *conn, const char *line, size_t len);
static void commandCallback(loopyServer *server, uint64_t index,
                            loopyCommandOutcome outcome, const void *result,
                            size_t resultLen, void *userData);
static void getCallback(loopyServer *server, bool success, void *userData);
static bool clientResume(loopyServer *server, void *userData);

static void sendText(loopyClientConn *conn, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void sendBulkText(loopyClientConn *conn, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));
static void sendOK(loopyClientConn *conn);
static void sendError(loopyClientConn *conn, const char *msg);
static void sendBulk(loopyClientConn *conn, const char *data, size_t len);
static void sendInteger(loopyClientConn *conn, int64_t val);
static void sendRedirect(loopyClientConn *conn);
static void sendNull(loopyClientConn *conn);

static void connClose(loopyClientConn *conn);
static void connRelease(loopyClientConn *conn);
static bool isWriteCommand(const char *line, size_t len);
static bool isAdminCommand(const char *line, size_t len);
static bool handleAdminCommand(loopyClientConn *conn, const char *line,
                               size_t len);

/* ============================================================================
 * Lifecycle
 * ============================================================================
 */

loopyClientAPI *loopyClientAPICreate(loopyLoop *loop, int port,
                                     loopyServer *server, loopyKV *kv) {
    if (!loop || port <= 0 || !server) {
        return NULL;
    }

    loopyClientAPI *api = calloc(1, sizeof(*api));
    if (!api) {
        return NULL;
    }

    api->loop = loop;
    api->server = server;
    api->kv = kv;
    api->port = port;
    api->nextClientId = 1;

    /* The server's funnel runs the connections a completion unblocked. */
    loopyServerSetResumeCallback(server, clientResume, api);

    return api;
}

static void connFree(loopyClientConn *conn) {
    free(conn->cmd);
    free(conn->line);
    free(conn->buffer);
    free(conn);
}

/**
 * Destroy a client API instance.
 *
 * Closes the listener, disconnects all clients, and frees all resources.
 * Runs with the loop stopped, so it frees outside connRelease's rule: no
 * completion can fire afterwards (the server's destroy frees its pending
 * records without calling back).
 */
void loopyClientAPIDestroy(loopyClientAPI *api) {
    if (!api) {
        return;
    }

    loopyServerSetResumeCallback(api->server, NULL, NULL);

    /* Close listener */
    if (api->listener) {
        loopyStreamClose(api->listener, NULL, NULL);
        api->listener = NULL;
    }

    /* Close all client connections and free resources */
    loopyClientConn *conn = api->clients;
    while (conn) {
        loopyClientConn *next = conn->next;
        if (conn->stream) {
            loopyStreamClose(conn->stream, NULL, NULL);
        }
        connFree(conn);
        conn = next;
    }

    free(api);
}

int loopyClientAPIStart(loopyClientAPI *api) {
    if (!api || api->listening) {
        return -1;
    }

    /* Create TCP stream */
    api->listener = loopyStreamNewTcp(api->loop);
    if (!api->listener) {
        return -1;
    }

    /* Bind to port */
    if (!loopyStreamBind(api->listener, "0.0.0.0", api->port)) {
        loopyStreamClose(api->listener, NULL, NULL);
        api->listener = NULL;
        return -1;
    }

    /* Start listening */
    if (!loopyStreamListen(api->listener, 128, connectionCallback, api)) {
        loopyStreamClose(api->listener, NULL, NULL);
        api->listener = NULL;
        return -1;
    }

    api->listening = true;
    return 0;
}

void loopyClientAPIStop(loopyClientAPI *api) {
    if (!api || !api->listening) {
        return;
    }

    if (api->listener) {
        loopyStreamClose(api->listener, NULL, NULL);
        api->listener = NULL;
    }

    api->listening = false;
}

/* ============================================================================
 * Properties
 * ============================================================================
 */

void loopyClientAPIGetStats(const loopyClientAPI *api,
                            loopyClientAPIStats *stats) {
    if (!stats) {
        return;
    }

    if (!api) {
        memset(stats, 0, sizeof(*stats));
        return;
    }

    *stats = api->stats;
    stats->connectionsActive = api->clientCount;
}

int loopyClientAPIGetPort(const loopyClientAPI *api) {
    return api ? api->port : 0;
}

size_t loopyClientAPIGetConnectionCount(const loopyClientAPI *api) {
    return api ? api->clientCount : 0;
}

bool loopyClientAPIIsListening(const loopyClientAPI *api) {
    return api ? api->listening : false;
}

/* ============================================================================
 * Connection Management
 * ============================================================================
 */

static void connectionCallback(loopyStream *server, int status,
                               void *userData) {
    loopyClientAPI *api = userData;
    (void)server;

    if (status < 0) {
        return;
    }

    /* Accept the connection */
    loopyStream *clientStream = loopyStreamAccept(api->listener);
    if (!clientStream) {
        return;
    }

    /* Create client connection */
    loopyClientConn *conn = calloc(1, sizeof(*conn));
    if (!conn) {
        loopyStreamClose(clientStream, NULL, NULL);
        return;
    }

    /* Allocate initial read buffer and the line copy */
    conn->buffer = malloc(CLIENT_BUFFER_INITIAL_SIZE);
    conn->line = malloc(CLIENT_MAX_LINE_LENGTH);
    if (!conn->buffer || !conn->line) {
        connFree(conn);
        loopyStreamClose(clientStream, NULL, NULL);
        return;
    }
    conn->bufferCapacity = CLIENT_BUFFER_INITIAL_SIZE;
    conn->bufferLen = 0;

    conn->api = api;
    conn->stream = clientStream;
    conn->clientId = api->nextClientId++;

    /* Add to list */
    conn->next = api->clients;
    if (api->clients) {
        api->clients->prev = conn;
    }
    api->clients = conn;
    api->clientCount++;

    /* Start reading */
    if (!loopyStreamReadStart(clientStream, allocCallback, readCallback,
                              conn)) {
        connClose(conn);
        return;
    }

    api->stats.connectionsAccepted++;
}

/**
 * Alloc callback for stream reads.
 *
 * Provides buffer space for incoming data, growing the buffer up to
 * CLIENT_BUFFER_MAX_SIZE.  It is never asked while the buffer is full: a
 * full buffer behind a command in flight stops reading (processLines), and
 * a full buffer at the maximum with no line in it is the too-long rule.
 * Only a failed growth leaves no space, which loopy reports as a read
 * error.
 */
static void allocCallback(loopyStream *stream, size_t suggested, void **buf,
                          size_t *bufLen, void *userData) {
    loopyClientConn *conn = userData;
    (void)stream;
    (void)suggested;

    /* Calculate remaining space in buffer */
    size_t remaining = conn->bufferCapacity - conn->bufferLen;

    /* If buffer is nearly full, try to grow it */
    if (remaining < 256 && conn->bufferCapacity < CLIENT_BUFFER_MAX_SIZE) {
        size_t newCapacity = conn->bufferCapacity * 2;
        if (newCapacity > CLIENT_BUFFER_MAX_SIZE) {
            newCapacity = CLIENT_BUFFER_MAX_SIZE;
        }

        char *newBuffer = realloc(conn->buffer, newCapacity);
        if (newBuffer) {
            conn->buffer = newBuffer;
            conn->bufferCapacity = newCapacity;
            remaining = newCapacity - conn->bufferLen;
        }
    }

    if (remaining == 0) {
        *buf = NULL;
        *bufLen = 0;
        return;
    }

    *buf = conn->buffer + conn->bufferLen;
    *bufLen = remaining;
}

/* A read EOF ends input: stop reading (loopy leaves reading registered
 * after EOF) and finish what was received.  A read error means the peer
 * reset or the socket failed, so nothing more can be delivered: close. */
static void readCallback(loopyStream *stream, ssize_t nread, const void *buf,
                         void *userData) {
    loopyClientConn *conn = userData;
    (void)buf;

    if (nread > 0) {
        conn->bufferLen += (size_t)nread;
        conn->api->stats.bytesReceived += (size_t)nread;
        processLines(conn);
        return;
    }

    if (nread == 0) {
        conn->inputEnded = true;
        loopyStreamReadStop(stream);
        processLines(conn);
        return;
    }

    connClose(conn);
}

/* Remove a connection from the runnable queue, if it is on it. */
static void connUnmarkRunnable(loopyClientConn *conn) {
    if (!conn->runnable) {
        return;
    }
    loopyClientAPI *api = conn->api;
    loopyClientConn *prev = NULL;
    for (loopyClientConn *c = api->runHead; c; prev = c, c = c->runNext) {
        if (c == conn) {
            if (prev) {
                prev->runNext = c->runNext;
            } else {
                api->runHead = c->runNext;
            }
            if (api->runTail == c) {
                api->runTail = prev;
            }
            break;
        }
    }
    conn->runNext = NULL;
    conn->runnable = false;
}

static void connMarkRunnable(loopyClientConn *conn) {
    if (conn->runnable) {
        return;
    }
    loopyClientAPI *api = conn->api;
    conn->runNext = NULL;
    if (api->runTail) {
        api->runTail->runNext = conn;
    } else {
        api->runHead = conn;
    }
    api->runTail = conn;
    conn->runnable = true;
}

static loopyClientConn *connPopRunnable(loopyClientAPI *api) {
    loopyClientConn *conn = api->runHead;
    if (conn) {
        api->runHead = conn->runNext;
        if (!api->runHead) {
            api->runTail = NULL;
        }
        conn->runNext = NULL;
        conn->runnable = false;
    }
    return conn;
}

/* THE ONE RELEASE.  Frees the connection only when no hold remains: the
 * stream is closed, no command is in flight, and no processLines frame for
 * it is on the stack.  Each holder calls this after its own clear, so the
 * last of them frees, once; the free leaves the runnable queue in the same
 * act. */
static void connRelease(loopyClientConn *conn) {
    if (!conn->streamGone || conn->inFlight || conn->linesRunning) {
        return;
    }
    loopyClientAPI *api = conn->api;
    connUnmarkRunnable(conn);
    if (conn->prev) {
        conn->prev->next = conn->next;
    } else {
        api->clients = conn->next;
    }
    if (conn->next) {
        conn->next->prev = conn->prev;
    }
    api->clientCount--;
    connFree(conn);
}

/**
 * Close callback for client connections: the stream is gone.  The
 * connection stays (on the API's list) while a command or a processLines
 * frame still holds it; `stream` is cleared so nothing writes to the freed
 * stream.
 */
static void closeCallback(loopyStream *stream, void *userData) {
    loopyClientConn *conn = userData;
    (void)stream;

    conn->stream = NULL;
    conn->streamGone = true;
    connRelease(conn);
}

/* Close the connection's stream now.  May free the connection before it
 * returns when nothing else holds it, so a caller holding no hold reads
 * nothing of it afterwards. */
static void connClose(loopyClientConn *conn) {
    if (!conn || conn->closing || !conn->stream) {
        return;
    }

    conn->closing = true;
    loopyStream *stream = conn->stream;
    loopyStreamClose(stream, closeCallback, conn);
}

/* A queued reply's completion: a failed write means the output is gone,
 * so the connection closes at once (answers still owed are undeliverable;
 * a command in flight keeps the connection alive until it completes). */
static void connWriteDone(loopyStream *stream, int status, void *userData) {
    loopyClientConn *conn = userData;
    (void)stream;
    if (status < 0) {
        connClose(conn);
    }
}

/* The FIN went after the last queued reply drained: close. */
static void connShutdownDone(loopyStream *stream, int status, void *userData) {
    loopyClientConn *conn = userData;
    (void)stream;
    (void)status;
    connClose(conn);
}

/* FINISH IS FLUSH, THEN CLOSE.  Runs once (`finishing`), as the tail of a
 * processLines run that finds input ended, nothing in flight and no
 * complete line left.  Leftover bytes are an unterminated fragment: it is
 * answered and never executed.  Then loopy sends the FIN once the queue is
 * empty, and its callback closes. */
static void connFinish(loopyClientConn *conn) {
    conn->finishing = true;
    if (conn->bufferLen > 0) {
        sendError(conn, REPLY_INCOMPLETE);
        conn->bufferLen = 0;
    }
    if (!conn->stream || conn->closing) {
        return;
    }
    if (!loopyStreamShutdown(conn->stream, connShutdownDone, conn)) {
        /* The output already failed (`writable` cleared). */
        connClose(conn);
    }
}

/* ============================================================================
 * Command Processing
 * ============================================================================
 */

/* The length of the first complete line in the buffer and the bytes it
 * occupies with its ending (\n or \r\n), or false when there is none. */
static bool findLine(const loopyClientConn *conn, size_t *lineLen,
                     size_t *consumed) {
    const char *nl = memchr(conn->buffer, '\n', conn->bufferLen);
    if (!nl) {
        return false;
    }
    size_t len = (size_t)(nl - conn->buffer);
    *consumed = len + 1;
    if (len > 0 && conn->buffer[len - 1] == '\r') {
        len--;
    }
    *lineLen = len;
    return true;
}

/**
 * Run the connection's complete lines, one at a time, while no command is
 * in flight; returns how many lines it ran.
 *
 * Each line is copied out of the buffer and removed BEFORE it runs.  A
 * completion that fires inside the command (a sole voter answers inline)
 * only clears `inFlight` and marks the connection runnable, and this loop
 * takes the next line itself.  `linesRunning` marks this frame: the
 * funnel's resume skips a connection that carries it, so at most one
 * processLines frame per connection is on the stack
 * (INV-STACK-ONE-FRAME-OF-EACH, with the funnel's guard).
 *
 * Every run clears the runnable mark when it starts and ends with the
 * finish test, so the answer to the last line after EOF leads to
 * connFinish whichever frame delivers it.
 */
static uint32_t processLines(loopyClientConn *conn) {
    if (conn->linesRunning) {
        return 0;
    }
    conn->linesRunning = true;
    connUnmarkRunnable(conn);

    uint32_t ran = 0;
    size_t lineLen = 0;
    size_t consumed = 0;
    while (!conn->inFlight && !conn->finishing && !conn->closing &&
           conn->stream) {
        if (!findLine(conn, &lineLen, &consumed)) {
            if (conn->bufferLen >= CLIENT_BUFFER_MAX_SIZE) {
                /* A full buffer at the maximum holds no line: the line can
                 * never complete.  Answered, never executed, and then the
                 * connection finishes instead of closing over its reply. */
                sendError(conn, REPLY_LINE_TOO_LONG);
                conn->bufferLen = 0;
                conn->inputEnded = true;
                if (conn->stream) {
                    loopyStreamReadStop(conn->stream);
                }
            }
            break;
        }

        memcpy(conn->line, conn->buffer, lineLen);
        if (consumed < conn->bufferLen) {
            memmove(conn->buffer, conn->buffer + consumed,
                    conn->bufferLen - consumed);
        }
        conn->bufferLen -= consumed;
        ran++;

        if (lineLen > 0) {
            processCommand(conn, conn->line, lineLen);
        }
    }

    /* READ BACKPRESSURE.  A full buffer behind a command in flight stops
     * reading, so the alloc callback is never asked for space it does not
     * have; removing a line frees space, so reading resumes unless input
     * has ended. */
    if (conn->stream && !conn->closing && !conn->inputEnded) {
        if (conn->inFlight && conn->bufferLen == conn->bufferCapacity) {
            loopyStreamReadStop(conn->stream);
        } else if (!loopyStreamIsReading(conn->stream)) {
            loopyStreamReadStart(conn->stream, allocCallback, readCallback,
                                 conn);
        }
    }

    if (conn->inputEnded && !conn->inFlight && !conn->finishing &&
        !conn->closing && conn->stream &&
        !findLine(conn, &lineLen, &consumed)) {
        connFinish(conn);
    }

    conn->linesRunning = false;
    connRelease(conn);
    return ran;
}

/* THE RESUME STEP (loopyServerResumeCallback), one step of every funnel
 * pass.  Pops each connection a completion marked and runs its lines.  A
 * connection whose own processLines frame is on the stack keeps its mark
 * (that frame takes its next line); one that is finishing or whose stream
 * is gone has nothing to run.  The step pops at most the connections
 * queued at its start, so a connection re-queued during it is popped in a
 * later pass. */
static bool clientResume(loopyServer *server, void *userData) {
    loopyClientAPI *api = userData;
    (void)server;
    bool ranLine = false;
    size_t queued = 0;
    for (loopyClientConn *c = api->runHead; c; c = c->runNext) {
        queued++;
    }
    for (size_t i = 0; i < queued; i++) {
        loopyClientConn *conn = connPopRunnable(api);
        if (!conn) {
            break;
        }
        if (conn->linesRunning) {
            connMarkRunnable(conn);
            continue;
        }
        if (conn->finishing || conn->streamGone) {
            continue;
        }
        if (processLines(conn) > 0) {
            ranLine = true;
        }
    }
    return ranLine;
}

/* A command's completion, after its one reply is queued: the command
 * leaves flight, and the connection either goes (its stream is gone) or is
 * marked runnable for its next line.  Never runs processLines. */
static void connCommandDone(loopyClientConn *conn) {
    free(conn->cmd);
    conn->cmd = NULL;
    conn->cmdLen = 0;
    conn->inFlight = false;
    if (conn->streamGone) {
        connRelease(conn);
        return;
    }
    connMarkRunnable(conn);
}

static void processCommand(loopyClientConn *conn, const char *line,
                           size_t len) {
    loopyClientAPI *api = conn->api;
    loopyServer *server = api->server;

    api->stats.commandsReceived++;

    fprintf(stderr, "[CLIENT-API] Received command: len=%zu, first_char='%c'\n",
            len, len > 0 ? line[0] : '?');

    /* Skip empty lines */
    if (len == 0) {
        return;
    }

    /* Handle admin/cluster management commands first */
    if (isAdminCommand(line, len)) {
        fprintf(stderr, "[CLIENT-API] Detected as admin command\n");
        if (handleAdminCommand(conn, line, len)) {
            return;
        }
        /* Fall through if admin command handler returned false */
    }

    /* A write on a node that does not lead (kraft's role) is redirected */
    if (isWriteCommand(line, len) && !loopyServerIsLeader(server)) {
        sendRedirect(conn);
        api->stats.redirectsSent++;
        return;
    }

    /* Parse command using loopyKV */
    void *cmdData = NULL;
    size_t cmdLen = 0;

    if (!loopyKVParseCommand(line, len, &cmdData, &cmdLen)) {
        sendError(conn, "Invalid command");
        api->stats.commandsFailed++;
        return;
    }

    /* Determine command type from first byte */
    uint8_t cmdType = ((uint8_t *)cmdData)[0];

    /* A GET is a linearizable read: parked on the server's one read entry
     * and answered by getCallback, on every role. */
    if (cmdType == LOOPY_KV_CMD_GET) {
        /* Extract key from command */
        if (cmdLen < 4) {
            sendError(conn, "Invalid GET command");
            free(cmdData);
            api->stats.commandsFailed++;
            return;
        }

        uint16_t keyLen =
            ((uint8_t *)cmdData)[1] | (((uint8_t *)cmdData)[2] << 8);
        const char *key = (const char *)cmdData + 3;

        if (keyLen + 3 > cmdLen) {
            sendError(conn, "Invalid GET command");
            free(cmdData);
            api->stats.commandsFailed++;
            return;
        }

        (void)key;
        /* In flight from here until getCallback, which may fire before the
         * read entry returns (a sole voter confirms inside Begin). */
        conn->cmd = cmdData;
        conn->cmdLen = cmdLen;
        conn->inFlight = true;
        if (!loopyServerReadLinearizable(server, getCallback, conn)) {
            conn->inFlight = false;
            free(conn->cmd);
            conn->cmd = NULL;
            conn->cmdLen = 0;
            sendError(conn, "Out of memory");
            api->stats.commandsFailed++;
        }
        return;
    }

    /* Handle KEYS locally */
    if (cmdType == LOOPY_KV_CMD_KEYS) {
        /* For now, just send a simple response */
        /* TODO: Implement proper KEYS iteration */
        sendError(conn, "KEYS not yet implemented over client API");
        free(cmdData);
        api->stats.commandsFailed++;
        return;
    }

    /* Handle STAT locally */
    if (cmdType == LOOPY_KV_CMD_STAT) {
        loopyKVStats kvStats;
        loopyKVGetStats(api->kv, &kvStats);
        sendBulkText(conn,
                     "keys:%" PRIu64 ",sets:%" PRIu64 ",gets:%" PRIu64
                     ",hits:%" PRIu64,
                     (uint64_t)kvStats.keyCount, (uint64_t)kvStats.setsTotal,
                     (uint64_t)kvStats.getsTotal, (uint64_t)kvStats.hitsTotal);
        free(cmdData);
        api->stats.commandsSucceeded++;
        return;
    }

    /* Write commands go through Raft.  The command is in flight from here
     * until its completion, which may fire before Submit returns (a sole
     * voter commits inside the send). */
    conn->inFlight = true;
    uint64_t idx =
        loopyServerSubmit(server, cmdData, cmdLen, commandCallback, conn);
    free(cmdData);

    if (idx == 0) {
        /* Refused, and no callback fired: answered here, once. */
        conn->inFlight = false;
        if (!loopyServerIsLeader(server)) {
            sendRedirect(conn);
            api->stats.redirectsSent++;
        } else {
            sendError(conn, REPLY_REFUSED);
            api->stats.commandsFailed++;
        }
    }
}

/* A write's completion (from the server's funnel, never inside kraft).
 * Its user data is the connection itself: the command holds it
 * (`inFlight`), so it is live here even when its stream is gone. */
static void commandCallback(loopyServer *server, uint64_t index,
                            loopyCommandOutcome outcome, const void *result,
                            size_t resultLen, void *userData) {
    loopyClientConn *conn = userData;
    (void)server;
    (void)index;

    loopyClientAPI *api = conn->api;

    if (conn->streamGone) {
        api->stats.repliesDropped++;
        connCommandDone(conn);
        return;
    }

    switch (outcome) {
    case LOOPY_COMMAND_NOT_COMMITTED:
        sendError(conn, REPLY_NOT_COMMITTED);
        api->stats.commandsFailed++;
        break;
    case LOOPY_COMMAND_UNKNOWN:
        sendError(conn, REPLY_UNKNOWN);
        api->stats.commandsFailed++;
        break;
    case LOOPY_COMMAND_APPLY_FAILED:
        sendError(conn, "Command failed");
        api->stats.commandsFailed++;
        break;
    case LOOPY_COMMAND_APPLIED:
        if (result && resultLen > 0) {
            /* Parse response to determine type */
            loopyKVStatus status;
            char *value = NULL;
            size_t valueLen = 0;

            if (loopyKVDecodeResponse(result, resultLen, &status, &value,
                                      &valueLen)) {
                if (status == LOOPY_KV_OK) {
                    if (value && valueLen > 0) {
                        /* Check if it's a numeric response (for INCR) */
                        bool isNumeric = true;
                        for (size_t i = 0; i < valueLen && isNumeric; i++) {
                            if (i == 0 && value[i] == '-') {
                                continue;
                            }
                            if (!isdigit((unsigned char)value[i])) {
                                isNumeric = false;
                            }
                        }

                        if (isNumeric && valueLen < 20) {
                            char numBuf[24];
                            memcpy(numBuf, value, valueLen);
                            numBuf[valueLen] = '\0';
                            sendInteger(conn, strtoll(numBuf, NULL, 10));
                        } else {
                            sendBulk(conn, value, valueLen);
                        }
                    } else {
                        sendOK(conn);
                    }
                } else if (status == LOOPY_KV_ERR_NOTFOUND) {
                    sendNull(conn);
                } else {
                    sendError(conn, loopyKVStatusName(status));
                }
                free(value);
            } else {
                sendOK(conn);
            }
        } else {
            sendOK(conn);
        }
        api->stats.commandsSucceeded++;
        break;
    }

    connCommandDone(conn);
}

/* A GET's completion (from the server's funnel).  On success the read is
 * safe now, and the store is read in this same call, with nothing between
 * the server's check and this read.  The connection is held by the read
 * (`inFlight`), so it is live here even when its stream is gone. */
static void getCallback(loopyServer *server, bool success, void *userData) {
    loopyClientConn *conn = userData;
    (void)server;
    loopyClientAPI *api = conn->api;

    if (conn->streamGone) {
        api->stats.repliesDropped++;
        connCommandDone(conn);
        return;
    }

    if (!success) {
        sendError(conn, REPLY_READ_UNCONFIRMED);
        api->stats.commandsFailed++;
        connCommandDone(conn);
        return;
    }

    const uint8_t *cmd = conn->cmd;
    const uint16_t keyLen = (uint16_t)(cmd[1] | (cmd[2] << 8));
    const char *key = (const char *)cmd + 3;
    char *value = NULL;
    size_t valueLen = 0;
    if (loopyKVGet(api->kv, key, keyLen, &value, &valueLen)) {
        sendBulk(conn, value, valueLen);
        free(value);
    } else {
        sendNull(conn);
    }
    api->stats.commandsSucceeded++;
    connCommandDone(conn);
}

/* ============================================================================
 * Response Helpers
 *
 * ONE REPLY, ONE WRITE, ONE COMPLETION.  Each reply is composed whole and
 * queued with one loopyStreamWrite whose completion is connWriteDone.  A
 * write loopy refuses (no memory, or the output already failed) is the
 * output gone: the connection closes at once.
 * ============================================================================
 */

static void connSend(loopyClientConn *conn, const void *bytes, size_t len) {
    if (!conn->stream || conn->closing) {
        return;
    }
    if (loopyStreamWrite(conn->stream, bytes, len, connWriteDone, conn)) {
        conn->api->stats.bytesSent += len;
        return;
    }
    connClose(conn);
}

/* `fmt` composed into a heap string with `reserve` spare bytes after the
 * text (and its terminator), *textLen its length; NULL when formatting or
 * memory fails. */
static char *formatText(size_t *textLen, size_t reserve, const char *fmt,
                        va_list ap) {
    va_list measure;
    va_copy(measure, ap);
    const int n = vsnprintf(NULL, 0, fmt, measure);
    va_end(measure);
    if (n < 0) {
        return NULL;
    }
    char *text = malloc((size_t)n + reserve + 1);
    if (!text) {
        return NULL;
    }
    vsnprintf(text, (size_t)n + 1, fmt, ap);
    *textLen = (size_t)n;
    return text;
}

/* Compose `fmt` followed by CRLF and send it as one reply. */
static void sendText(loopyClientConn *conn, const char *fmt, ...) {
    if (!conn->stream || conn->closing) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    size_t textLen = 0;
    char *reply = formatText(&textLen, 2, fmt, ap);
    va_end(ap);
    if (!reply) {
        connClose(conn);
        return;
    }
    reply[textLen] = '\r';
    reply[textLen + 1] = '\n';
    connSend(conn, reply, textLen + 2);
    free(reply);
}

/* Compose `fmt` and send it as one bulk reply. */
static void sendBulkText(loopyClientConn *conn, const char *fmt, ...) {
    if (!conn->stream || conn->closing) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    size_t textLen = 0;
    char *text = formatText(&textLen, 0, fmt, ap);
    va_end(ap);
    if (!text) {
        connClose(conn);
        return;
    }
    sendBulk(conn, text, textLen);
    free(text);
}

static void sendOK(loopyClientConn *conn) {
    sendText(conn, "+OK");
}

static void sendError(loopyClientConn *conn, const char *msg) {
    sendText(conn, "-ERR %s", msg);
}

static void sendBulk(loopyClientConn *conn, const char *data, size_t len) {
    if (!conn->stream || conn->closing) {
        return;
    }
    const int h = snprintf(NULL, 0, "$%zu\r\n", len);
    if (h < 0) {
        connClose(conn);
        return;
    }
    const size_t headerLen = (size_t)h;
    const size_t total = headerLen + len + 2;
    char *reply = malloc(total + 1); /* snprintf's terminator */
    if (!reply) {
        connClose(conn);
        return;
    }
    snprintf(reply, headerLen + 1, "$%zu\r\n", len);
    if (len > 0) {
        memcpy(reply + headerLen, data, len);
    }
    reply[headerLen + len] = '\r';
    reply[headerLen + len + 1] = '\n';
    connSend(conn, reply, total);
    free(reply);
}

static void sendInteger(loopyClientConn *conn, int64_t val) {
    sendText(conn, ":%" PRId64, val);
}

static void sendRedirect(loopyClientConn *conn) {
    sendText(conn, "-REDIRECT %" PRIu64,
             loopyServerGetLeaderId(conn->api->server));
}

static void sendNull(loopyClientConn *conn) {
    sendText(conn, "$-1");
}

/* ============================================================================
 * Helpers
 * ============================================================================
 */

static bool isWriteCommand(const char *line, size_t len) {
    /* Skip leading whitespace */
    while (len > 0 && isspace((unsigned char)*line)) {
        line++;
        len--;
    }

    /* Write commands: SET, DEL, INCR, APPEND */
    if (len >= 3 && strncasecmp(line, "SET", 3) == 0 &&
        (len == 3 || isspace((unsigned char)line[3]))) {
        return true;
    }
    if (len >= 3 && strncasecmp(line, "DEL", 3) == 0 &&
        (len == 3 || isspace((unsigned char)line[3]))) {
        return true;
    }
    if (len >= 4 && strncasecmp(line, "INCR", 4) == 0 &&
        (len == 4 || isspace((unsigned char)line[4]))) {
        return true;
    }
    if (len >= 6 && strncasecmp(line, "APPEND", 6) == 0 &&
        (len == 6 || isspace((unsigned char)line[6]))) {
        return true;
    }

    return false;
}

/* ============================================================================
 * Admin/Cluster Management Commands
 * ============================================================================
 */

/**
 * Check if a command is an admin/cluster command.
 */
static bool isAdminCommand(const char *line, size_t len) {
    /* Skip leading whitespace */
    while (len > 0 && isspace((unsigned char)*line)) {
        line++;
        len--;
    }

    /* Admin commands: STATUS, SNAPSHOT, TRANSFER, ADD, REMOVE */
    if (len >= 6 && strncasecmp(line, "STATUS", 6) == 0 &&
        (len == 6 || isspace((unsigned char)line[6]))) {
        return true;
    }
    if (len >= 8 && strncasecmp(line, "SNAPSHOT", 8) == 0 &&
        (len == 8 || isspace((unsigned char)line[8]))) {
        return true;
    }
    if (len >= 8 && strncasecmp(line, "TRANSFER", 8) == 0 &&
        (len == 8 || isspace((unsigned char)line[8]))) {
        return true;
    }
    if (len >= 3 && strncasecmp(line, "ADD", 3) == 0 &&
        (len == 3 || isspace((unsigned char)line[3]))) {
        return true;
    }
    if (len >= 6 && strncasecmp(line, "REMOVE", 6) == 0 &&
        (len == 6 || isspace((unsigned char)line[6]))) {
        return true;
    }
    if (len >= 4 && strncasecmp(line, "INFO", 4) == 0 &&
        (len == 4 || isspace((unsigned char)line[4]))) {
        return true;
    }

    return false;
}

/**
 * Handle admin/cluster commands.
 * Returns true if command was handled, false to fall through.
 */
static bool handleAdminCommand(loopyClientConn *conn, const char *line,
                               size_t len) {
    loopyClientAPI *api = conn->api;
    loopyServer *server = api->server;

    fprintf(stderr, "[CLIENT-API] handleAdminCommand: len=%zu, cmd='%.*s'\n",
            len, (int)len, line);

    /* Skip leading whitespace */
    while (len > 0 && isspace((unsigned char)*line)) {
        line++;
        len--;
    }

    /* STATUS - Return cluster status as bulk string */
    if (len >= 6 && strncasecmp(line, "STATUS", 6) == 0) {
        const char *roleNames[] = {"follower", "candidate", "leader"};
        loopyServerRole role = loopyServerGetRole(server);
        fprintf(stderr, "[CLIENT-API] STATUS: role=%u (%s)\n", role,
                roleNames[role]);

        loopyKVStats kvStats;
        if (api->kv) {
            loopyKVGetStats(api->kv, &kvStats);
        } else {
            memset(&kvStats, 0, sizeof(kvStats));
        }

        loopyServerStats serverStats;
        loopyServerGetStats(server, &serverStats);

        sendBulkText(
            conn,
            "node_id:%" PRIu64 "\r\n"
            "cluster_id:%" PRIu64 "\r\n"
            "role:%s\r\n"
            "term:%" PRIu64 "\r\n"
            "leader_id:%" PRIu64 "\r\n"
            "commit_index:%" PRIu64 "\r\n"
            "last_applied:%" PRIu64 "\r\n"
            "is_leader:%d\r\n"
            "kv_keys:%" PRIu64 "\r\n"
            "kv_memory:%" PRIu64 "\r\n"
            "reads_parked:%" PRIu64 "\r\n"
            "read_forwards_refused:%" PRIu64 "\r\n"
            "replies_dropped:%" PRIu64,
            loopyServerGetNodeId(server), loopyServerGetClusterId(server),
            roleNames[role], loopyServerGetTerm(server),
            loopyServerGetLeaderId(server), loopyServerGetCommitIndex(server),
            loopyServerGetLastApplied(server),
            loopyServerIsLeader(server) ? 1 : 0, (uint64_t)kvStats.keyCount,
            (uint64_t)kvStats.memoryUsed, serverStats.readsParked,
            serverStats.readForwardsRefused, api->stats.repliesDropped);
        api->stats.commandsSucceeded++;
        return true;
    }

    /* INFO - Alias for STATUS */
    if (len >= 4 && strncasecmp(line, "INFO", 4) == 0) {
        /* Recursive call to STATUS handler */
        return handleAdminCommand(conn, "STATUS", 6);
    }

    /* SNAPSHOT - Trigger manual snapshot */
    if (len >= 8 && strncasecmp(line, "SNAPSHOT", 8) == 0) {
        if (!api->kv) {
            sendError(conn, "No state machine");
            api->stats.commandsFailed++;
            return true;
        }

        loopyStateMachine *sm = loopyKVGetStateMachine(api->kv);
        if (!sm || !sm->snapshot) {
            sendError(conn, "Snapshots not supported");
            api->stats.commandsFailed++;
            return true;
        }

        void *snapData = NULL;
        size_t snapLen = 0;
        uint64_t lastIndex = 0;
        uint64_t lastTerm = 0;

        if (sm->snapshot(sm, &snapData, &snapLen, &lastIndex, &lastTerm)) {
            char buf[128];
            int bufLen =
                snprintf(buf, sizeof(buf),
                         "size:%lu\r\n"
                         "last_index:%lu\r\n"
                         "last_term:%lu",
                         (unsigned long)snapLen, (unsigned long)lastIndex,
                         (unsigned long)lastTerm);

            /* Free the snapshot data (we just demonstrate it works) */
            free(snapData);

            sendBulk(conn, buf, (size_t)bufLen);
            api->stats.commandsSucceeded++;
        } else {
            sendError(conn, "Snapshot creation failed");
            api->stats.commandsFailed++;
        }
        return true;
    }

    /* TRANSFER <node-id> - Transfer leadership */
    if (len >= 8 && strncasecmp(line, "TRANSFER", 8) == 0) {
        /* Must be leader to transfer */
        if (!loopyServerIsLeader(server)) {
            sendRedirect(conn);
            api->stats.redirectsSent++;
            return true;
        }

        /* Parse node ID */
        const char *arg = line + 8;
        size_t argLen = len - 8;
        while (argLen > 0 && isspace((unsigned char)*arg)) {
            arg++;
            argLen--;
        }

        if (argLen == 0) {
            sendError(conn, "Usage: TRANSFER <node-id>");
            api->stats.commandsFailed++;
            return true;
        }

        char nodeIdStr[32];
        size_t i = 0;
        while (i < argLen && i < sizeof(nodeIdStr) - 1 &&
               isdigit((unsigned char)arg[i])) {
            nodeIdStr[i] = arg[i];
            i++;
        }
        nodeIdStr[i] = '\0';

        uint64_t targetNodeId = strtoull(nodeIdStr, NULL, 10);
        if (targetNodeId == 0) {
            sendError(conn, "Invalid node ID");
            api->stats.commandsFailed++;
            return true;
        }

        if (loopyServerTransferLeadership(server, targetNodeId)) {
            sendOK(conn);
            api->stats.commandsSucceeded++;
        } else {
            sendError(conn, "TRANSFER is not implemented by kraft-loopy");
            api->stats.commandsFailed++;
        }
        return true;
    }

    /* ADD <node-id> <addr:port> - Add node to cluster */
    if (len >= 3 && strncasecmp(line, "ADD", 3) == 0) {
        /* Must be leader to add nodes */
        if (!loopyServerIsLeader(server)) {
            sendRedirect(conn);
            api->stats.redirectsSent++;
            return true;
        }

        /* Parse: ADD <node-id> <addr:port> */
        const char *arg = line + 3;
        size_t argLen = len - 3;
        while (argLen > 0 && isspace((unsigned char)*arg)) {
            arg++;
            argLen--;
        }

        if (argLen == 0) {
            sendError(conn, "Usage: ADD <node-id> <addr:port>");
            api->stats.commandsFailed++;
            return true;
        }

        /* Parse node ID */
        char nodeIdStr[32];
        size_t i = 0;
        while (i < argLen && i < sizeof(nodeIdStr) - 1 &&
               isdigit((unsigned char)arg[i])) {
            nodeIdStr[i] = arg[i];
            i++;
        }
        nodeIdStr[i] = '\0';

        uint64_t nodeId = strtoull(nodeIdStr, NULL, 10);
        if (nodeId == 0) {
            sendError(conn, "Invalid node ID");
            api->stats.commandsFailed++;
            return true;
        }

        /* Skip to address */
        while (i < argLen && isspace((unsigned char)arg[i])) {
            i++;
        }

        if (i >= argLen) {
            sendError(conn, "Usage: ADD <node-id> <addr:port>");
            api->stats.commandsFailed++;
            return true;
        }

        /* Parse addr:port */
        char addr[64] = {0};
        int port = 0;
        size_t addrStart = i;

        while (i < argLen && arg[i] != ':' && !isspace((unsigned char)arg[i])) {
            if (i - addrStart < sizeof(addr) - 1) {
                addr[i - addrStart] = arg[i];
            }
            i++;
        }

        if (i < argLen && arg[i] == ':') {
            i++;
            char portStr[16] = {0};
            size_t j = 0;
            while (i < argLen && isdigit((unsigned char)arg[i]) &&
                   j < sizeof(portStr) - 1) {
                portStr[j++] = arg[i++];
            }
            port = atoi(portStr);
        }

        if (addr[0] == '\0' || port <= 0) {
            sendError(conn, "Invalid address format (use addr:port)");
            api->stats.commandsFailed++;
            return true;
        }

        if (loopyServerAddNode(server, nodeId, addr, port)) {
            sendOK(conn);
            api->stats.commandsSucceeded++;
        } else {
            sendError(conn, "ADD is not implemented by kraft-loopy; "
                            "the configuration is unchanged");
            api->stats.commandsFailed++;
        }
        return true;
    }

    /* REMOVE <node-id> - Remove node from cluster */
    if (len >= 6 && strncasecmp(line, "REMOVE", 6) == 0) {
        /* Must be leader to remove nodes */
        if (!loopyServerIsLeader(server)) {
            sendRedirect(conn);
            api->stats.redirectsSent++;
            return true;
        }

        /* Parse node ID */
        const char *arg = line + 6;
        size_t argLen = len - 6;
        while (argLen > 0 && isspace((unsigned char)*arg)) {
            arg++;
            argLen--;
        }

        if (argLen == 0) {
            sendError(conn, "Usage: REMOVE <node-id>");
            api->stats.commandsFailed++;
            return true;
        }

        char nodeIdStr[32];
        size_t i = 0;
        while (i < argLen && i < sizeof(nodeIdStr) - 1 &&
               isdigit((unsigned char)arg[i])) {
            nodeIdStr[i] = arg[i];
            i++;
        }
        nodeIdStr[i] = '\0';

        uint64_t nodeId = strtoull(nodeIdStr, NULL, 10);
        if (nodeId == 0) {
            sendError(conn, "Invalid node ID");
            api->stats.commandsFailed++;
            return true;
        }

        if (loopyServerRemoveNode(server, nodeId)) {
            sendOK(conn);
            api->stats.commandsSucceeded++;
        } else {
            sendError(conn, "REMOVE is not implemented by kraft-loopy; "
                            "the configuration is unchanged");
            api->stats.commandsFailed++;
        }
        return true;
    }

    return false;
}
