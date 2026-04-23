#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <arpa/inet.h>
#include <libgen.h>
#include <endian.h>

#include "conn.h"

extern int verbose;

static void check_wc(const struct ibv_wc *wc)
{
    if (wc->status != IBV_WC_SUCCESS) {
        fprintf(stderr, "WC error: %s (opcode %d wr_id %lu)\n",
                ibv_wc_status_str(wc->status), wc->opcode,
                (unsigned long)wc->wr_id);
        exit(1);
    }
}

/*
 * Drain completions until we get the expected control message.
 * Any recv completions for other message types (MSG_READY while waiting
 * for MSG_DONE, for instance) are re-armed and discarded.
 * Returns the ctrl_buf slot holding the message.
 */
static int wait_msg(struct ibtf_conn *c, enum msg_type expected)
{
    struct ibv_wc wc;
    for (;;) {
        for (;;) {
            int n = conn_poll(c, &wc);
            if (n < 0) { perror("conn_poll"); exit(1); }
            if (n > 0) break;
        }
        check_wc(&wc);

        if (wc.opcode == IBV_WC_RECV || wc.opcode == IBV_WC_RECV_RDMA_WITH_IMM) {
            int slot = (int)(wc.wr_id & 0xFF);
            enum msg_type t = (enum msg_type)ntohl(c->ctrl_buf[slot].type);
            if (t == expected)
                return slot;  /* caller must re-arm */
            /* unexpected recv: re-arm and continue */
            conn_post_recv(c, slot);
            continue;
        }
        /* send completions: ignore */
    }
}

/*
 * Post a control Send and wait for its completion.
 * Any recv completions seen while waiting are re-armed.
 */
static void send_msg(struct ibtf_conn *c, struct ibtf_msg *msg)
{
    msg->type = htonl(msg->type);
    if (conn_post_send(c, msg)) { perror("conn_post_send"); exit(1); }

    struct ibv_wc wc;
    for (;;) {
        for (;;) {
            int n = conn_poll(c, &wc);
            if (n < 0) { perror("conn_poll"); exit(1); }
            if (n > 0) break;
        }
        check_wc(&wc);
        if (wc.wr_id == WR_CTRL_SEND) return;
        /* recv completion arrived while waiting: re-arm and continue */
        if (wc.opcode == IBV_WC_RECV || wc.opcode == IBV_WC_RECV_RDMA_WITH_IMM)
            conn_post_recv(c, (int)(wc.wr_id & 0xFF));
    }
}

static void mkdir_p(const char *path)
{
    char tmp[2048];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

/* ------------------------------------------------------------------ */
/* SERVER                                                               */
/* ------------------------------------------------------------------ */

static int server_recv_one_file(struct ibtf_conn *c, const char *outdir)
{
    int slot = wait_msg(c, MSG_META);
    char relpath[IBTF_MAX_RELPATH];
    memcpy(relpath, c->ctrl_buf[slot].u.meta.relpath, IBTF_MAX_RELPATH);
    relpath[IBTF_MAX_RELPATH - 1] = '\0';
    uint64_t file_size = be64toh(c->ctrl_buf[slot].u.meta.file_size);
    conn_post_recv(c, slot);

    char outpath[2560];
    snprintf(outpath, sizeof(outpath), "%s/%s", outdir, relpath);

    /* mkdir -p for parent directory */
    char parent[2560];
    snprintf(parent, sizeof(parent), "%s", outpath);
    char *slash = strrchr(parent, '/');
    if (slash && slash != parent) {
        *slash = '\0';
        mkdir_p(parent);
    }

    int fd = open(outpath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) { perror(outpath); exit(1); }

    if (verbose)
        fprintf(stderr, "receiving %s (%lu bytes)\n", relpath,
                (unsigned long)file_size);

    /* signal sender to start */
    struct ibtf_msg ready = { .type = MSG_READY };
    send_msg(c, &ready);

    uint64_t bytes_written = 0;
    uint64_t chunk_index   = 0;
    struct ibv_wc wc;

    for (;;) {
        for (;;) {
            int n = conn_poll(c, &wc);
            if (n < 0) { perror("conn_poll"); exit(1); }
            if (n > 0) break;
        }
        check_wc(&wc);

        if (wc.opcode == IBV_WC_RECV_RDMA_WITH_IMM) {
            int rslot = (int)(wc.wr_id & 0xFF);
            conn_post_recv(c, rslot);  /* re-arm immediately */

            uint32_t chunk = ntohl(wc.imm_data);
            if (chunk == 0) break; /* EOF sentinel */

            int data_slot = (int)(chunk_index % IBTF_WINDOW_SIZE);
            ssize_t written = pwrite(fd,
                                     c->data_buf + (size_t)data_slot * IBTF_CHUNK_SIZE,
                                     chunk, (off_t)bytes_written);
            if (written != (ssize_t)chunk) { perror("pwrite"); exit(1); }
            bytes_written += chunk;
            chunk_index++;

            if (verbose)
                fprintf(stderr, "\r  %.1f / %.1f MB",
                        (double)bytes_written / 1e6, (double)file_size / 1e6);

            struct ibtf_msg r = { .type = MSG_READY };
            send_msg(c, &r);

        } else if (wc.opcode == IBV_WC_RECV) {
            /* unexpected control recv during data phase: re-arm */
            conn_post_recv(c, (int)(wc.wr_id & 0xFF));
        }
        /* send completions: ignore */
    }

    if (verbose) fprintf(stderr, "\n");

    fsync(fd);
    close(fd);

    struct ibtf_msg done = { .type = MSG_DONE };
    send_msg(c, &done);
    return 0;
}

int server_recv_session(struct ibtf_conn *c, const char *outdir)
{
    /* send our registered memory info to the client */
    struct ibtf_msg mr_msg = { .type = MSG_MR };
    mr_msg.u.mr.addr     = htobe64((uint64_t)(uintptr_t)c->data_buf);
    mr_msg.u.mr.rkey     = htonl(c->data_mr->rkey);
    mr_msg.u.mr.buf_size = htonl((uint32_t)(IBTF_CHUNK_SIZE * IBTF_WINDOW_SIZE));
    send_msg(c, &mr_msg);

    int slot = wait_msg(c, MSG_SESSION);
    uint32_t file_count = ntohl(c->ctrl_buf[slot].u.session.file_count);
    conn_post_recv(c, slot);

    struct ibtf_msg ready = { .type = MSG_READY };
    send_msg(c, &ready);

    fprintf(stderr, "session: %u file(s)\n", file_count);

    for (uint32_t i = 0; i < file_count; i++)
        server_recv_one_file(c, outdir);

    return 0;
}

/* ------------------------------------------------------------------ */
/* CLIENT                                                               */
/* ------------------------------------------------------------------ */

static int client_send_one_file(struct ibtf_conn *c,
                                const char *filepath,
                                const char *relpath)
{
    int fd = open(filepath, O_RDONLY);
    if (fd < 0) { perror(filepath); return -1; }

    struct stat st;
    if (fstat(fd, &st)) { perror("fstat"); close(fd); return -1; }
    uint64_t file_size = (uint64_t)st.st_size;

    struct ibtf_msg meta = { .type = MSG_META };
    strncpy(meta.u.meta.relpath, relpath, IBTF_MAX_RELPATH - 1);
    meta.u.meta.file_size = htobe64(file_size);
    send_msg(c, &meta);

    int slot = wait_msg(c, MSG_READY);
    conn_post_recv(c, slot);

    if (verbose)
        fprintf(stderr, "sending %s (%lu bytes)\n", relpath,
                (unsigned long)file_size);

    uint64_t bytes_remaining = file_size;
    uint64_t offset          = 0;
    int      next_slot       = 0;

    c->outstanding = 0;
    c->credits     = IBTF_WINDOW_SIZE;

    struct ibv_wc wc;

    while (bytes_remaining > 0 || c->outstanding > 0) {
        /* drain if window full or nothing left to post */
        while (c->outstanding >= IBTF_WINDOW_SIZE ||
               (bytes_remaining == 0 && c->outstanding > 0)) {

            for (;;) {
                int n = conn_poll(c, &wc);
                if (n < 0) { perror("conn_poll"); exit(1); }
                if (n > 0) break;
            }
            check_wc(&wc);

            if (wc.opcode == IBV_WC_RDMA_WRITE) {
                c->outstanding--;
            } else if (wc.opcode == IBV_WC_RECV) {
                slot = (int)(wc.wr_id & 0xFF);
                if (ntohl(c->ctrl_buf[slot].type) == MSG_READY)
                    c->credits++;
                conn_post_recv(c, slot);
            }
            /* WR_CTRL_SEND completions: ignore */
        }

        if (bytes_remaining == 0) break;

        if (c->credits > 0) {
            int s = next_slot % IBTF_WINDOW_SIZE;
            uint32_t chunk = (uint32_t)(bytes_remaining < IBTF_CHUNK_SIZE
                                        ? bytes_remaining : IBTF_CHUNK_SIZE);

            ssize_t nr = pread(fd, c->data_buf + (size_t)s * IBTF_CHUNK_SIZE,
                               chunk, (off_t)offset);
            if (nr != (ssize_t)chunk) { perror("pread"); exit(1); }

            uint64_t raddr = c->remote_addr + (uint64_t)s * IBTF_CHUNK_SIZE;
            if (conn_post_write(c, s, chunk, raddr, c->remote_rkey, htonl(chunk))) {
                perror("conn_post_write"); exit(1);
            }
            c->outstanding++;
            c->credits--;
            offset += chunk;
            bytes_remaining -= chunk;
            next_slot++;

            if (verbose)
                fprintf(stderr, "\r  %.1f / %.1f MB",
                        (double)offset / 1e6, (double)file_size / 1e6);
        }
    }

    if (verbose) fprintf(stderr, "\n");

    /* send EOF sentinel: zero-length RDMA write with imm=0 */
    if (conn_post_write(c, 0, 0, c->remote_addr, c->remote_rkey, 0)) {
        perror("conn_post_write EOF"); exit(1);
    }
    /* drain EOF send completion; re-arm any recv completions seen */
    for (;;) {
        for (;;) {
            int n = conn_poll(c, &wc);
            if (n < 0) { perror("conn_poll"); exit(1); }
            if (n > 0) break;
        }
        check_wc(&wc);
        if (wc.opcode == IBV_WC_RDMA_WRITE) break;
        if (wc.opcode == IBV_WC_RECV) {
            slot = (int)(wc.wr_id & 0xFF);
            conn_post_recv(c, slot);
        }
    }

    /* wait for MSG_DONE; drain any stale MSG_READY recvs along the way */
    slot = wait_msg(c, MSG_DONE);
    conn_post_recv(c, slot);

    close(fd);
    return 0;
}

int client_send_session(struct ibtf_conn *c,
                        const char **paths,
                        const char **relpaths,
                        int nfiles)
{
    int slot = wait_msg(c, MSG_MR);
    c->remote_addr     = be64toh(c->ctrl_buf[slot].u.mr.addr);
    c->remote_rkey     = ntohl(c->ctrl_buf[slot].u.mr.rkey);
    c->remote_buf_size = ntohl(c->ctrl_buf[slot].u.mr.buf_size);
    conn_post_recv(c, slot);

    struct ibtf_msg sess = { .type = MSG_SESSION };
    sess.u.session.file_count = htonl((uint32_t)nfiles);
    send_msg(c, &sess);

    slot = wait_msg(c, MSG_READY);
    conn_post_recv(c, slot);

    for (int i = 0; i < nfiles; i++) {
        if (client_send_one_file(c, paths[i], relpaths[i])) return -1;
    }

    return 0;
}
