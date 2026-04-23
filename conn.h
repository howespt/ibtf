#pragma once

#include <stdint.h>
#include <rdma/rdma_cma.h>
#include <infiniband/verbs.h>

#define IBTF_DEFAULT_PORT   "4791"
#define IBTF_CHUNK_SIZE     (2 * 1024 * 1024)
#define IBTF_WINDOW_SIZE    4
#define IBTF_CQ_DEPTH       (IBTF_WINDOW_SIZE * 2 + 8)
#define IBTF_SQ_DEPTH       (IBTF_WINDOW_SIZE + 4)
#define IBTF_RQ_DEPTH       16
#define IBTF_MAX_RELPATH    512
#define IBTF_POLL_SPIN      1000

/* wr_id encoding */
#define WR_DATA_MASK    0x00FF   /* slot index for RDMA writes */
#define WR_CTRL_SEND    0x0100   /* control Send WR */
#define WR_CTRL_RECV    0x0200   /* control Recv WR — slot in low byte */

enum msg_type {
    MSG_MR      = 1,
    MSG_SESSION = 2,
    MSG_META    = 3,
    MSG_READY   = 4,
    MSG_DONE    = 5,
};

struct msg_mr {
    uint64_t addr;
    uint32_t rkey;
    uint32_t buf_size;
};

struct msg_session {
    uint32_t file_count;
};

struct msg_meta {
    char     relpath[IBTF_MAX_RELPATH];
    uint64_t file_size;
};

struct ibtf_msg {
    uint32_t type;
    union {
        struct msg_mr      mr;
        struct msg_session session;
        struct msg_meta    meta;
        uint8_t            pad[640];
    } u;
};

struct ibtf_conn {
    struct rdma_cm_id       *id;
    struct ibv_pd           *pd;
    struct ibv_cq           *cq;
    struct ibv_comp_channel *comp_chan;

    uint8_t                 *data_buf;
    struct ibv_mr           *data_mr;

    struct ibtf_msg          ctrl_buf[IBTF_RQ_DEPTH];
    struct ibv_mr           *ctrl_mr;

    uint64_t                 remote_addr;
    uint32_t                 remote_rkey;
    uint32_t                 remote_buf_size;

    int                      credits;
    int                      outstanding;
};

/* conn.c */
struct ibtf_conn *conn_server(const char *port);
struct ibtf_conn *conn_client(const char *host, const char *port);
void              conn_destroy(struct ibtf_conn *c);
int               conn_post_recv(struct ibtf_conn *c, int slot);
int               conn_post_send(struct ibtf_conn *c, struct ibtf_msg *msg);
int               conn_poll(struct ibtf_conn *c, struct ibv_wc *wc);
int               conn_post_write(struct ibtf_conn *c, int slot, uint32_t len,
                                  uint64_t raddr, uint32_t rkey, uint32_t imm);

/* transfer.c */
int client_send_session(struct ibtf_conn *c, const char **paths,
                        const char **relpaths, int nfiles);
int server_recv_session(struct ibtf_conn *c, const char *outdir);
