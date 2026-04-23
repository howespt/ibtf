#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <netdb.h>

#include "conn.h"

static void die(const char *msg)
{
    perror(msg);
    exit(1);
}

static int setup_verbs(struct ibtf_conn *c, struct rdma_cm_id *id)
{
    c->id = id;

    c->pd = ibv_alloc_pd(id->verbs);
    if (!c->pd) die("ibv_alloc_pd");

    c->comp_chan = ibv_create_comp_channel(id->verbs);
    if (!c->comp_chan) die("ibv_create_comp_channel");

    c->cq = ibv_create_cq(id->verbs, IBTF_CQ_DEPTH, NULL, c->comp_chan, 0);
    if (!c->cq) die("ibv_create_cq");

    if (ibv_req_notify_cq(c->cq, 0)) die("ibv_req_notify_cq");

    if (posix_memalign((void **)&c->data_buf, 4096,
                       (size_t)IBTF_CHUNK_SIZE * IBTF_WINDOW_SIZE))
        die("posix_memalign");

    c->data_mr = ibv_reg_mr(c->pd, c->data_buf,
                            (size_t)IBTF_CHUNK_SIZE * IBTF_WINDOW_SIZE,
                            IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    if (!c->data_mr) die("ibv_reg_mr data");

    c->ctrl_mr = ibv_reg_mr(c->pd, c->ctrl_buf,
                            sizeof(c->ctrl_buf),
                            IBV_ACCESS_LOCAL_WRITE);
    if (!c->ctrl_mr) die("ibv_reg_mr ctrl");

    return 0;
}

static int create_qp(struct ibtf_conn *c, struct rdma_cm_id *id)
{
    struct ibv_qp_init_attr attr = {
        .send_cq        = c->cq,
        .recv_cq        = c->cq,
        .qp_type        = IBV_QPT_RC,
        .cap = {
            .max_send_wr     = IBTF_SQ_DEPTH,
            .max_recv_wr     = IBTF_RQ_DEPTH,
            .max_send_sge    = 1,
            .max_recv_sge    = 1,
            .max_inline_data = 64,
        },
    };
    return rdma_create_qp(id, c->pd, &attr);
}

int conn_post_recv(struct ibtf_conn *c, int slot)
{
    struct ibv_sge sge = {
        .addr   = (uintptr_t)&c->ctrl_buf[slot],
        .length = sizeof(struct ibtf_msg),
        .lkey   = c->ctrl_mr->lkey,
    };
    struct ibv_recv_wr wr = {
        .wr_id   = WR_CTRL_RECV | (uint64_t)slot,
        .sg_list = &sge,
        .num_sge = 1,
    };
    struct ibv_recv_wr *bad;
    return ibv_post_recv(c->id->qp, &wr, &bad);
}

int conn_post_send(struct ibtf_conn *c, struct ibtf_msg *msg)
{
    struct ibv_sge sge = {
        .addr   = (uintptr_t)msg,
        .length = sizeof(struct ibtf_msg),
        .lkey   = c->ctrl_mr->lkey,
    };
    struct ibv_send_wr wr = {
        .wr_id      = WR_CTRL_SEND,
        .opcode     = IBV_WR_SEND,
        .send_flags = IBV_SEND_SIGNALED,
        .sg_list    = &sge,
        .num_sge    = 1,
    };
    struct ibv_send_wr *bad;
    return ibv_post_send(c->id->qp, &wr, &bad);
}

int conn_post_write(struct ibtf_conn *c, int slot, uint32_t len,
                    uint64_t raddr, uint32_t rkey, uint32_t imm)
{
    struct ibv_sge sge = {
        .addr   = (uintptr_t)(c->data_buf + (size_t)slot * IBTF_CHUNK_SIZE),
        .length = len,
        .lkey   = c->data_mr->lkey,
    };
    struct ibv_send_wr wr = {
        .wr_id      = (uint64_t)slot,
        .opcode     = IBV_WR_RDMA_WRITE_WITH_IMM,
        .send_flags = IBV_SEND_SIGNALED,
        .imm_data   = imm,
        .sg_list    = len ? &sge : NULL,
        .num_sge    = len ? 1 : 0,
    };
    wr.wr.rdma.remote_addr = raddr;
    wr.wr.rdma.rkey        = rkey;
    struct ibv_send_wr *bad;
    return ibv_post_send(c->id->qp, &wr, &bad);
}

int conn_poll(struct ibtf_conn *c, struct ibv_wc *wc)
{
    for (int i = 0; i < IBTF_POLL_SPIN; i++) {
        int n = ibv_poll_cq(c->cq, 1, wc);
        if (n > 0) return n;
        if (n < 0) return n;
    }
    /* event-driven fallback */
    struct ibv_cq *ev_cq;
    void *ev_ctx;
    if (ibv_get_cq_event(c->comp_chan, &ev_cq, &ev_ctx)) return -1;
    ibv_ack_cq_events(ev_cq, 1);
    if (ibv_req_notify_cq(c->cq, 0)) return -1;
    return ibv_poll_cq(c->cq, 1, wc);
}

/* ------------------------------------------------------------------ */

struct ibtf_conn *conn_server(const char *port)
{
    struct ibtf_conn *c = calloc(1, sizeof(*c));
    if (!c) die("calloc");

    struct rdma_event_channel *echan = rdma_create_event_channel();
    if (!echan) die("rdma_create_event_channel");

    struct rdma_cm_id *listen_id;
    if (rdma_create_id(echan, &listen_id, NULL, RDMA_PS_TCP))
        die("rdma_create_id");

    struct rdma_addrinfo hints = { .ai_flags = RAI_PASSIVE,
                                   .ai_port_space = RDMA_PS_TCP };
    struct rdma_addrinfo *res;
    if (rdma_getaddrinfo(NULL, (char *)port, &hints, &res))
        die("rdma_getaddrinfo");

    if (rdma_bind_addr(listen_id, res->ai_src_addr)) die("rdma_bind_addr");
    rdma_freeaddrinfo(res);

    if (rdma_listen(listen_id, 1)) die("rdma_listen");
    fprintf(stderr, "listening on port %s\n", port);

    struct rdma_cm_event *ev;
    if (rdma_get_cm_event(echan, &ev)) die("rdma_get_cm_event");
    if (ev->event != RDMA_CM_EVENT_CONNECT_REQUEST) {
        fprintf(stderr, "unexpected event %d\n", ev->event);
        exit(1);
    }
    struct rdma_cm_id *conn_id = ev->id;
    rdma_ack_cm_event(ev);

    setup_verbs(c, conn_id);
    if (create_qp(c, conn_id)) die("rdma_create_qp");

    for (int i = 0; i < IBTF_RQ_DEPTH; i++)
        if (conn_post_recv(c, i)) die("conn_post_recv");

    struct rdma_conn_param param = { .retry_count = 7, .rnr_retry = 7 };
    if (rdma_accept(conn_id, &param)) die("rdma_accept");

    if (rdma_get_cm_event(echan, &ev)) die("rdma_get_cm_event");
    if (ev->event != RDMA_CM_EVENT_ESTABLISHED) {
        fprintf(stderr, "expected ESTABLISHED, got %d\n", ev->event);
        exit(1);
    }
    rdma_ack_cm_event(ev);

    rdma_destroy_id(listen_id);
    /* keep echan alive for disconnect event */
    c->id->context = echan;

    return c;
}

struct ibtf_conn *conn_client(const char *host, const char *port)
{
    struct ibtf_conn *c = calloc(1, sizeof(*c));
    if (!c) die("calloc");

    struct rdma_event_channel *echan = rdma_create_event_channel();
    if (!echan) die("rdma_create_event_channel");

    struct rdma_cm_id *id;
    if (rdma_create_id(echan, &id, NULL, RDMA_PS_TCP))
        die("rdma_create_id");

    struct rdma_addrinfo hints = { .ai_port_space = RDMA_PS_TCP };
    struct rdma_addrinfo *res;
    if (rdma_getaddrinfo((char *)host, (char *)port, &hints, &res))
        die("rdma_getaddrinfo");

    if (rdma_resolve_addr(id, NULL, res->ai_dst_addr, 2000))
        die("rdma_resolve_addr");
    rdma_freeaddrinfo(res);

    struct rdma_cm_event *ev;
    if (rdma_get_cm_event(echan, &ev)) die("rdma_get_cm_event (addr)");
    if (ev->event != RDMA_CM_EVENT_ADDR_RESOLVED) {
        fprintf(stderr, "expected ADDR_RESOLVED, got %d\n", ev->event);
        exit(1);
    }
    rdma_ack_cm_event(ev);

    setup_verbs(c, id);
    if (create_qp(c, id)) die("rdma_create_qp");

    for (int i = 0; i < IBTF_RQ_DEPTH; i++)
        if (conn_post_recv(c, i)) die("conn_post_recv");

    if (rdma_resolve_route(id, 2000)) die("rdma_resolve_route");

    if (rdma_get_cm_event(echan, &ev)) die("rdma_get_cm_event (route)");
    if (ev->event != RDMA_CM_EVENT_ROUTE_RESOLVED) {
        fprintf(stderr, "expected ROUTE_RESOLVED, got %d\n", ev->event);
        exit(1);
    }
    rdma_ack_cm_event(ev);

    struct rdma_conn_param param = { .retry_count = 7, .rnr_retry = 7 };
    if (rdma_connect(id, &param)) die("rdma_connect");

    if (rdma_get_cm_event(echan, &ev)) die("rdma_get_cm_event (conn)");
    if (ev->event != RDMA_CM_EVENT_ESTABLISHED) {
        fprintf(stderr, "expected ESTABLISHED, got %d\n", ev->event);
        exit(1);
    }
    rdma_ack_cm_event(ev);

    id->context = echan;
    return c;
}

void conn_destroy(struct ibtf_conn *c)
{
    if (!c) return;
    rdma_disconnect(c->id);
    if (c->data_mr) ibv_dereg_mr(c->data_mr);
    if (c->ctrl_mr)  ibv_dereg_mr(c->ctrl_mr);
    free(c->data_buf);
    if (c->cq)        ibv_destroy_cq(c->cq);
    if (c->comp_chan) ibv_destroy_comp_channel(c->comp_chan);
    if (c->pd)        ibv_dealloc_pd(c->pd);
    struct rdma_event_channel *echan = c->id->context;
    rdma_destroy_id(c->id);
    if (echan) rdma_destroy_event_channel(echan);
    free(c);
}
