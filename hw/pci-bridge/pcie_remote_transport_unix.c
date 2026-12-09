/*
 * PCIe Remote Bridge Unix Domain Socket Transport Backend
 *
 * Implements the "unix" transport backend over AF_UNIX stream sockets using
 * QIOChannelSocket / QIONetListener. Detects link-down via socket EOF/HUP/
 * errors and per-request millisecond timeouts.
 *
 * This work is licensed under the terms of the GNU GPL, version 2 or later.
 * See the COPYING file in the top-level directory.
 */

#include "qemu/osdep.h"
#include <poll.h>
#include "qapi/error.h"
#include "qapi/qapi-types-sockets.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "io/channel-socket.h"
#include "io/net-listener.h"
#include "hw/pci-bridge/pcie_remote_transport.h"

typedef struct PcieRemoteUnixTransport {
    PcieRemoteTransport base;

    char *path;
    bool server;
    bool link_up;

    QIONetListener *listener;
    QIOChannelSocket *peer;
    guint rx_watch_id;

    uint8_t rx_buf[PCIE_REMOTE_MAX_MSG_SIZE];
    size_t rx_len;
} PcieRemoteUnixTransport;

static void unix_notify_link(PcieRemoteUnixTransport *u, bool up)
{
    if (u->link_up == up) {
        return;
    }
    u->link_up = up;
    if (u->base.link_cb) {
        u->base.link_cb(&u->base, up, u->base.cb_opaque);
    }
}

static void unix_drop_peer(PcieRemoteUnixTransport *u)
{
    if (u->rx_watch_id) {
        g_source_remove(u->rx_watch_id);
        u->rx_watch_id = 0;
    }
    u->rx_len = 0;
    if (u->peer) {
        qio_channel_close(QIO_CHANNEL(u->peer), NULL);
        object_unref(OBJECT(u->peer));
        u->peer = NULL;
    }
    unix_notify_link(u, false);
}

static int unix_write_all_fd(int fd, const void *buf, size_t len,
                             uint32_t timeout_ms, Error **errp)
{
    const uint8_t *p = buf;
    size_t sent = 0;
    int64_t deadline = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + timeout_ms;

    while (sent < len) {
        int64_t rem = deadline - qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        struct pollfd pfd;
        ssize_t n;
        int rc;

        if (rem <= 0) {
            error_setg(errp, "PCIe remote unix transport write timed out");
            return -ETIMEDOUT;
        }

        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;
        rc = poll(&pfd, 1, (int)MIN(rem, INT_MAX));
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            error_setg_errno(errp, errno,
                             "PCIe remote unix transport poll(POLLOUT) failed");
            return -errno;
        }
        if (rc == 0) {
            error_setg(errp, "PCIe remote unix transport write timed out");
            return -ETIMEDOUT;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
            error_setg(errp, "PCIe remote unix transport peer disconnected");
            return -EPIPE;
        }

        n = send(fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            error_setg_errno(errp, errno,
                             "PCIe remote unix transport send failed");
            return -errno;
        }
        if (n == 0) {
            error_setg(errp, "PCIe remote unix transport peer closed on write");
            return -EPIPE;
        }
        sent += (size_t)n;
    }
    return 0;
}

static int unix_read_exact_fd(int fd, void *buf, size_t len,
                              uint32_t timeout_ms, Error **errp)
{
    uint8_t *p = buf;
    size_t got = 0;
    int64_t deadline = qemu_clock_get_ms(QEMU_CLOCK_REALTIME) + timeout_ms;

    while (got < len) {
        int64_t rem = deadline - qemu_clock_get_ms(QEMU_CLOCK_REALTIME);
        struct pollfd pfd;
        ssize_t n;
        int rc;

        if (rem <= 0) {
            error_setg(errp, "PCIe remote unix transport read timed out");
            return -ETIMEDOUT;
        }

        pfd.fd = fd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        rc = poll(&pfd, 1, (int)MIN(rem, INT_MAX));
        if (rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            error_setg_errno(errp, errno,
                             "PCIe remote unix transport poll(POLLIN) failed");
            return -errno;
        }
        if (rc == 0) {
            error_setg(errp, "PCIe remote unix transport read timed out");
            return -ETIMEDOUT;
        }

        n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            error_setg_errno(errp, errno,
                             "PCIe remote unix transport recv failed");
            return -errno;
        }
        if (n == 0) {
            error_setg(errp, "PCIe remote unix transport peer closed");
            return -ECONNRESET;
        }
        got += (size_t)n;
    }
    return 0;
}

static gboolean unix_rx_watch_cb(QIOChannel *ioc, GIOCondition cond,
                                 gpointer opaque)
{
    PcieRemoteUnixTransport *u = opaque;
    Error *local_err = NULL;

    for (;;) {
        ssize_t n;
        size_t space = sizeof(u->rx_buf) - u->rx_len;

        if (space == 0) {
            error_report("PCIe remote unix transport RX buffer overflow");
            u->rx_watch_id = 0;
            unix_drop_peer(u);
            return G_SOURCE_REMOVE;
        }

        n = qio_channel_read(ioc, (char *)(u->rx_buf + u->rx_len),
                             space, &local_err);
        if (n == QIO_CHANNEL_ERR_BLOCK) {
            break;
        }
        if (n <= 0) {
            if (local_err) {
                error_free(local_err);
            }
            u->rx_watch_id = 0;
            unix_drop_peer(u);
            return G_SOURCE_REMOVE;
        }
        u->rx_len += (size_t)n;

        while (u->rx_len >= sizeof(PcieRemoteMsgHdr)) {
            PcieRemoteMsgHdr hdr;
            uint32_t payload_len;
            size_t frame_len;

            memcpy(&hdr, u->rx_buf, sizeof(hdr));
            if (!pcie_remote_hdr_valid(&hdr)) {
                error_report("PCIe remote unix transport invalid frame header");
                u->rx_watch_id = 0;
                unix_drop_peer(u);
                return G_SOURCE_REMOVE;
            }
            payload_len = le32_to_cpu(hdr.payload_len);
            frame_len = sizeof(hdr) + payload_len;
            if (u->rx_len < frame_len) {
                break;
            }

            if (u->base.rx_cb) {
                u->base.rx_cb(&u->base, &hdr,
                              payload_len ? (u->rx_buf + sizeof(hdr)) : NULL,
                              u->base.cb_opaque);
            }

            if (!u->peer) {
                /* Callback dropped the connection */
                u->rx_watch_id = 0;
                return G_SOURCE_REMOVE;
            }

            if (u->rx_len > frame_len) {
                memmove(u->rx_buf, u->rx_buf + frame_len,
                        u->rx_len - frame_len);
            }
            u->rx_len -= frame_len;
        }
    }

    if (cond & (G_IO_HUP | G_IO_ERR)) {
        u->rx_watch_id = 0;
        unix_drop_peer(u);
        return G_SOURCE_REMOVE;
    }

    return G_SOURCE_CONTINUE;
}

static void unix_attach_rx_watch(PcieRemoteUnixTransport *u)
{
    if (!u->peer || !u->base.rx_cb || u->rx_watch_id) {
        return;
    }
    qio_channel_set_blocking(QIO_CHANNEL(u->peer), false, NULL);
    u->rx_watch_id = qio_channel_add_watch(QIO_CHANNEL(u->peer),
                                           G_IO_IN | G_IO_HUP | G_IO_ERR,
                                           unix_rx_watch_cb, u, NULL);
}

static void unix_server_accept_cb(QIONetListener *listener,
                                  QIOChannelSocket *sioc,
                                  gpointer opaque)
{
    PcieRemoteUnixTransport *u = opaque;

    if (u->peer) {
        unix_drop_peer(u);
    }

    object_ref(OBJECT(sioc));
    u->peer = sioc;
    u->rx_len = 0;
    unix_attach_rx_watch(u);
    unix_notify_link(u, true);
}

static int unix_try_connect(PcieRemoteUnixTransport *u, Error **errp)
{
    QIOChannelSocket *sioc;
    SocketAddress saddr = {
        .type = SOCKET_ADDRESS_TYPE_UNIX,
        .u.q_unix.path = u->path,
    };

    if (u->peer) {
        return 0;
    }

    sioc = qio_channel_socket_new();
    if (qio_channel_socket_connect_sync(sioc, &saddr, errp) < 0) {
        object_unref(OBJECT(sioc));
        return -ECONNREFUSED;
    }

    u->peer = sioc;
    u->rx_len = 0;
    unix_attach_rx_watch(u);
    unix_notify_link(u, true);
    return 0;
}

static PcieRemoteTransport *unix_create(const PcieRemoteTransportConfig *cfg,
                                        Error **errp)
{
    PcieRemoteUnixTransport *u;

    if (!cfg->path || !cfg->path[0]) {
        error_setg(errp, "PCIe remote unix transport requires 'path'");
        return NULL;
    }

    u = g_new0(PcieRemoteUnixTransport, 1);
    u->path = g_strdup(cfg->path);
    u->server = cfg->server;
    return &u->base;
}

static int unix_open(PcieRemoteTransport *t, Error **errp)
{
    PcieRemoteUnixTransport *u = (PcieRemoteUnixTransport *)t;

    if (u->server) {
        SocketAddress saddr = {
            .type = SOCKET_ADDRESS_TYPE_UNIX,
            .u.q_unix.path = u->path,
        };

        unlink(u->path);
        u->listener = qio_net_listener_new();
        qio_net_listener_set_name(u->listener, "pcie-remote-unix");
        if (qio_net_listener_open_sync(u->listener, &saddr, 1, errp) < 0) {
            object_unref(OBJECT(u->listener));
            u->listener = NULL;
            return -1;
        }
        qio_net_listener_set_client_func(u->listener, unix_server_accept_cb,
                                         u, NULL);
        return 0;
    }

    /*
     * Client mode: attempt initial connect non-fatally. If the peer is not
     * ready yet, request_sync() will lazily connect when traffic arrives.
     */
    Error *local_err = NULL;
    if (unix_try_connect(u, &local_err) < 0) {
        error_free(local_err);
    }
    return 0;
}

static void unix_close(PcieRemoteTransport *t)
{
    PcieRemoteUnixTransport *u = (PcieRemoteUnixTransport *)t;

    unix_drop_peer(u);
    if (u->listener) {
        qio_net_listener_disconnect(u->listener);
        object_unref(OBJECT(u->listener));
        u->listener = NULL;
        unlink(u->path);
    }
}

static void unix_destroy(PcieRemoteTransport *t)
{
    PcieRemoteUnixTransport *u = (PcieRemoteUnixTransport *)t;

    unix_close(t);
    g_free(u->path);
    g_free(u);
}

static bool unix_is_link_up(PcieRemoteTransport *t)
{
    PcieRemoteUnixTransport *u = (PcieRemoteUnixTransport *)t;

    return u->link_up && u->peer != NULL;
}

static int unix_send_msg(PcieRemoteTransport *t,
                         const PcieRemoteMsgHdr *hdr,
                         const void *payload,
                         Error **errp)
{
    PcieRemoteUnixTransport *u = (PcieRemoteUnixTransport *)t;
    uint32_t payload_len = le32_to_cpu(hdr->payload_len);
    int rc;

    if (!u->peer) {
        if (!u->server) {
            if (unix_try_connect(u, errp) < 0) {
                return -ENOTCONN;
            }
        } else {
            error_setg(errp, "PCIe remote unix transport is not connected");
            return -ENOTCONN;
        }
    }
    if (payload_len > PCIE_REMOTE_MAX_PAYLOAD_SIZE) {
        error_setg(errp, "PCIe remote message payload too large: %u",
                   payload_len);
        return -EMSGSIZE;
    }

    rc = unix_write_all_fd(u->peer->fd, hdr, sizeof(*hdr),
                           t->timeout_ms, errp);
    if (rc < 0) {
        unix_drop_peer(u);
        return rc;
    }
    if (payload_len > 0) {
        rc = unix_write_all_fd(u->peer->fd, payload, payload_len,
                               t->timeout_ms, errp);
        if (rc < 0) {
            unix_drop_peer(u);
            return rc;
        }
    }
    return 0;
}

static int unix_request_sync(PcieRemoteTransport *t,
                             const PcieRemoteMsgHdr *req_hdr,
                             const void *req_payload,
                             PcieRemoteMsgHdr *rsp_hdr,
                             void *rsp_payload,
                             size_t max_rsp_len,
                             Error **errp)
{
    PcieRemoteUnixTransport *u = (PcieRemoteUnixTransport *)t;
    uint32_t rsp_len;
    int rc;

    if (!u->peer) {
        if (u->server) {
            error_setg(errp, "PCIe remote unix transport has no peer");
            return -ENOTCONN;
        }
        rc = unix_try_connect(u, errp);
        if (rc < 0) {
            return rc;
        }
    }

    rc = unix_send_msg(t, req_hdr, req_payload, errp);
    if (rc < 0) {
        return rc;
    }

    rc = unix_read_exact_fd(u->peer->fd, rsp_hdr, sizeof(*rsp_hdr),
                            t->timeout_ms, errp);
    if (rc < 0) {
        unix_drop_peer(u);
        return rc;
    }

    if (!pcie_remote_hdr_valid(rsp_hdr)) {
        error_setg(errp, "PCIe remote unix transport received invalid header");
        unix_drop_peer(u);
        return -EPROTO;
    }

    if (le32_to_cpu(rsp_hdr->seq_id) != le32_to_cpu(req_hdr->seq_id)) {
        error_setg(errp,
                   "PCIe remote unix transport seq_id mismatch: got %u, exp %u",
                   le32_to_cpu(rsp_hdr->seq_id),
                   le32_to_cpu(req_hdr->seq_id));
        unix_drop_peer(u);
        return -EPROTO;
    }

    rsp_len = le32_to_cpu(rsp_hdr->payload_len);
    if (rsp_len > max_rsp_len) {
        error_setg(errp,
                   "PCIe remote unix transport payload %u exceeds buffer %zu",
                   rsp_len, max_rsp_len);
        unix_drop_peer(u);
        return -EMSGSIZE;
    }

    if (rsp_len > 0) {
        rc = unix_read_exact_fd(u->peer->fd, rsp_payload, rsp_len,
                                t->timeout_ms, errp);
        if (rc < 0) {
            unix_drop_peer(u);
            return rc;
        }
    }

    return 0;
}

static void unix_set_callbacks(PcieRemoteTransport *t,
                               PcieRemoteRxCb rx_cb,
                               PcieRemoteLinkCb link_cb,
                               void *opaque)
{
    PcieRemoteUnixTransport *u = (PcieRemoteUnixTransport *)t;

    if (u->peer && rx_cb && !u->rx_watch_id) {
        unix_attach_rx_watch(u);
    }
}

static const PcieRemoteTransportOps pcie_remote_unix_ops = {
    .name = "unix",
    .create = unix_create,
    .destroy = unix_destroy,
    .open = unix_open,
    .close = unix_close,
    .is_link_up = unix_is_link_up,
    .send_msg = unix_send_msg,
    .request_sync = unix_request_sync,
    .set_callbacks = unix_set_callbacks,
};

static void pcie_remote_unix_register(void)
{
    pcie_remote_transport_register(&pcie_remote_unix_ops);
}

type_init(pcie_remote_unix_register)
