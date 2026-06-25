/*
 * Minimal RC pingpong over RoCE/IB using libibverbs.
 * Server: ./rc_pp                (waits on TCP 18515)
 * Client: ./rc_pp <server_ip>
 *
 * One-shot exchange: client sends "ping", server replies "pong".
 * QP info is exchanged out-of-band via TCP.
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <infiniband/verbs.h>
#include <netdb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#define TCP_PORT  18515
#define IB_PORT   1
#define GID_INDEX 3
#define MSG_SIZE  64

struct qp_info {
    uint32_t qpn;
    uint32_t psn;
    union ibv_gid gid;
    uint16_t lid;
} __attribute__((packed));

struct app {
    struct ibv_device **dev_list;
    struct ibv_context *ctx;
    struct ibv_pd *pd;
    struct ibv_mr *mr;
    struct ibv_cq *cq;
    struct ibv_qp *qp;
    struct ibv_sge sge[2];
    char *buf;
};

static int die(const char *msg)
{
    perror(msg);
    return 1;
}

static void usage(const char *prog)
{
    fprintf(stderr,
            "Usage:\n"
            "  %s              Start as server\n"
            "  %s <server_ip>  Start as client\n",
            prog, prog);
}

static ssize_t write_full(int fd, const void *buf, size_t len)
{
    const char *p = buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = write(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        done += (size_t)n;
    }

    return (ssize_t)done;
}

static ssize_t read_full(int fd, void *buf, size_t len)
{
    char *p = buf;
    size_t done = 0;

    while (done < len) {
        ssize_t n = read(fd, p + done, len - done);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = ECONNRESET;
            return -1;
        }
        done += (size_t)n;
    }

    return (ssize_t)done;
}

static int tcp_server(int port)
{
    int one = 1;
    int listen_fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(port),
        .sin_addr.s_addr = INADDR_ANY,
    };

    if (listen_fd < 0) {
        return -1;
    }
    if (setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one)) < 0) {
        close(listen_fd);
        return -1;
    }
    if (bind(listen_fd, (void *)&addr, sizeof(addr)) < 0) {
        close(listen_fd);
        return -1;
    }
    if (listen(listen_fd, 1) < 0) {
        close(listen_fd);
        return -1;
    }

    int conn_fd = accept(listen_fd, NULL, NULL);
    close(listen_fd);
    return conn_fd;
}

static int tcp_client(const char *host, int port)
{
    int fd = -1;
    char port_str[16];
    struct addrinfo hints = {
        .ai_family = AF_INET,
        .ai_socktype = SOCK_STREAM,
    };
    struct addrinfo *res = NULL;

    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0) {
        return -1;
    }

    fd = socket(res->ai_family, res->ai_socktype, 0);
    if (fd >= 0 && connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
        close(fd);
        fd = -1;
    }

    freeaddrinfo(res);
    return fd;
}

/* 
    QP state transitions: INIT -> RTR -> RTS
*/
static int qp_to_init(struct ibv_qp *qp)
{
    struct ibv_qp_attr attr = {
        .qp_state = IBV_QPS_INIT,
        .pkey_index = 0,
        .port_num = IB_PORT,
        .qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE,
    };

    return ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_PKEY_INDEX |
                                   IBV_QP_PORT | IBV_QP_ACCESS_FLAGS);
}

static int qp_to_rtr(struct ibv_qp *qp, const struct qp_info *remote)
{
    struct ibv_qp_attr attr = {
        .qp_state = IBV_QPS_RTR,
        .path_mtu = IBV_MTU_1024,
        .dest_qp_num = remote->qpn,
        .rq_psn = remote->psn,
        .max_dest_rd_atomic = 1,
        .min_rnr_timer = 12,
        .ah_attr = {
            .is_global = 1,
            .dlid = remote->lid,
            .sl = 0,
            .src_path_bits = 0,
            .port_num = IB_PORT,
            .grh = {
                .hop_limit = 1,
                .dgid = remote->gid,
                .sgid_index = GID_INDEX,
            },
        },
    };

    return ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU |
                                   IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
                                   IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER);
}

static int qp_to_rts(struct ibv_qp *qp, uint32_t psn)
{
    struct ibv_qp_attr attr = {
        .qp_state = IBV_QPS_RTS,
        .timeout = 14,
        .retry_cnt = 7,
        .rnr_retry = 7,
        .sq_psn = psn,
        .max_rd_atomic = 1,
    };

    return ibv_modify_qp(qp, &attr, IBV_QP_STATE | IBV_QP_TIMEOUT |
                                   IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY |
                                   IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC);
}
/* 
    QP state transitions: INIT -> RTR -> RTS
*/

static void cleanup_app(struct app *app)
{
    if (app->qp) {
        ibv_destroy_qp(app->qp);
    }
    if (app->cq) {
        ibv_destroy_cq(app->cq);
    }
    if (app->mr) {
        ibv_dereg_mr(app->mr);
    }
    free(app->buf);
    if (app->pd) {
        ibv_dealloc_pd(app->pd);
    }
    if (app->ctx) {
        ibv_close_device(app->ctx);
    }
    if (app->dev_list) {
        ibv_free_device_list(app->dev_list);
    }
}

static int post_recv(struct app *app)
{
    struct ibv_recv_wr wr = {
        .wr_id = 1,
        .sg_list = &app->sge[0],
        .num_sge = 1,
    };
    struct ibv_recv_wr *bad_wr = NULL;

    return ibv_post_recv(app->qp, &wr, &bad_wr);
}

static int post_send_msg(struct app *app, uint64_t wr_id, const char *msg)
{
    struct ibv_send_wr wr = {
        .wr_id = wr_id,
        .sg_list = &app->sge[0],
        .num_sge = 1,
        .opcode = IBV_WR_SEND,
        .send_flags = IBV_SEND_SIGNALED,
    };
    struct ibv_send_wr *bad_wr = NULL;

    memset(app->buf, 0, MSG_SIZE);
    snprintf(app->buf, MSG_SIZE, "%s", msg);
    return ibv_post_send(app->qp, &wr, &bad_wr);
}

static int setup_ib(struct app *app, struct qp_info *local)
{
    int num_devices = 0;
    struct ibv_port_attr port_attr;
    union ibv_gid gid;
    struct ibv_qp_init_attr init_attr = {
        .send_cq = NULL,
        .recv_cq = NULL,
        .qp_type = IBV_QPT_RC,
        .cap = {
            .max_send_wr = 4,
            .max_recv_wr = 4,
            .max_send_sge = 1,
            .max_recv_sge = 1,
        },
    };

    app->dev_list = ibv_get_device_list(&num_devices);
    if (!app->dev_list || num_devices == 0) {
        return die("ibv_get_device_list");
    }

    app->ctx = ibv_open_device(app->dev_list[0]);
    if (!app->ctx) {
        return die("ibv_open_device");
    }
    printf("device: %s\n", ibv_get_device_name(app->dev_list[0]));

    app->pd = ibv_alloc_pd(app->ctx);
    if (!app->pd) {
        return die("ibv_alloc_pd");
    }

    app->buf = aligned_alloc(4096, MSG_SIZE);
    if (!app->buf) {
        return die("aligned_alloc");
    }
    memset(app->buf, 0, MSG_SIZE);

    app->mr = ibv_reg_mr(app->pd, app->buf, MSG_SIZE,
                         IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    if (!app->mr) {
        return die("ibv_reg_mr");
    }

    app->cq = ibv_create_cq(app->ctx, 16, NULL, NULL, 0);
    if (!app->cq) {
        return die("ibv_create_cq");
    }

    init_attr.send_cq = app->cq;
    init_attr.recv_cq = app->cq;
    app->qp = ibv_create_qp(app->pd, &init_attr);
    if (!app->qp) {
        return die("ibv_create_qp");
    }
    if (qp_to_init(app->qp)) {
        return die("qp_to_init");
    }

    app->sge[0].addr = (uintptr_t)app->buf;
    app->sge[0].length = MSG_SIZE;
    app->sge[0].lkey = app->mr->lkey;
    if (post_recv(app)) {
        return die("ibv_post_recv");
    }

    if (ibv_query_port(app->ctx, IB_PORT, &port_attr)) {
        return die("ibv_query_port");
    }
    if (ibv_query_gid(app->ctx, IB_PORT, GID_INDEX, &gid)) {
        return die("ibv_query_gid");
    }

    local->qpn = app->qp->qp_num;
    local->psn = lrand48() & 0xffffff;
    local->lid = port_attr.lid;
    local->gid = gid;
    return 0;
}

static int exchange_qp_info(int is_server,
                            const char *peer,
                            const struct qp_info *local,
                            struct qp_info *remote)
{
    int sock = is_server ? tcp_server(TCP_PORT) : tcp_client(peer, TCP_PORT);
    if (sock < 0) {
        return die("tcp");
    }

    if (write_full(sock, local, sizeof(*local)) < 0) {
        close(sock);
        return die("write");
    }
    if (read_full(sock, remote, sizeof(*remote)) < 0) {
        close(sock);
        return die("read");
    }

    printf("local : qpn=0x%06x psn=0x%06x lid=%u\n", local->qpn, local->psn, local->lid);
    printf("remote: qpn=0x%06x psn=0x%06x lid=%u\n", remote->qpn, remote->psn, remote->lid);

    close(sock);
    return 0;
}

static int run_pingpong(struct app *app, int is_server)
{
    int need_send = is_server ? 0 : 1;
    int need_recv = 1;

    while (need_send || need_recv) {
        struct ibv_wc wc;
        int n = ibv_poll_cq(app->cq, 1, &wc);

        if (n < 0) {
            return die("ibv_poll_cq");
        }
        if (n == 0) {
            continue;
        }
        if (wc.status != IBV_WC_SUCCESS) {
            fprintf(stderr, "WC bad: %s (op %d)\n",
                    ibv_wc_status_str(wc.status), wc.opcode);
            return 1;
        }

        if (wc.opcode == IBV_WC_RECV) {
            printf("RECV: %.*s\n", (int)wc.byte_len, app->buf);
            need_recv = 0;

            if (is_server) {
                if (post_send_msg(app, 3, "pong")) {
                    return die("ibv_post_send");
                }
                need_send = 1;
            }
            continue;
        }

        if (wc.opcode == IBV_WC_SEND) {
            printf("SEND complete\n");
            need_send = 0;
        }
    }

    printf("done.\n");
    return 0;
}

int main(int argc, char **argv)
{
    int rc = 1;
    int is_server = 0;
    const char *peer = NULL;
    struct app app = {0};
    struct qp_info local = {0};
    struct qp_info remote = {0};

    if (argc > 2 || (argc == 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")))) {
        usage(argv[0]);
        return argc == 2 ? 0 : 1;
    }

    is_server = (argc == 1);
    peer = is_server ? NULL : argv[1];
    srand48(time(NULL) ^ getpid());

    if (setup_ib(&app, &local)) {
        goto out;
    }
    if (exchange_qp_info(is_server, peer, &local, &remote)) {
        goto out;
    }
    if (qp_to_rtr(app.qp, &remote)) {
        rc = die("qp_to_rtr");
        goto out;
    }
    if (qp_to_rts(app.qp, local.psn)) {
        rc = die("qp_to_rts");
        goto out;
    }

    if (!is_server && post_send_msg(&app, 2, "ping")) {
        rc = die("ibv_post_send");
        goto out;
    }

    rc = run_pingpong(&app, is_server);

out:
    cleanup_app(&app);
    return rc;
}
