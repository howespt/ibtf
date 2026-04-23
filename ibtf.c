#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/stat.h>
#include <ftw.h>
#include <libgen.h>

#include "conn.h"

int verbose = 0;

/* ------------------------------------------------------------------ */
/* Directory walk                                                        */
/* ------------------------------------------------------------------ */

static const char  *walk_root;
static size_t       walk_root_len;
static char       **walk_paths;
static char       **walk_relpaths;
static int          walk_count;
static int          walk_cap;

static int walk_fn(const char *fpath, const struct stat *sb,
                   int typeflag, struct FTW *ftwbuf)
{
    (void)sb; (void)ftwbuf;
    if (typeflag != FTW_F) return 0;

    if (walk_count >= walk_cap) {
        walk_cap = walk_cap ? walk_cap * 2 : 64;
        walk_paths    = realloc(walk_paths,    (size_t)walk_cap * sizeof(char *));
        walk_relpaths = realloc(walk_relpaths, (size_t)walk_cap * sizeof(char *));
        if (!walk_paths || !walk_relpaths) { perror("realloc"); exit(1); }
    }

    walk_paths[walk_count]    = strdup(fpath);
    walk_relpaths[walk_count] = strdup(fpath + walk_root_len);
    walk_count++;
    return 0;
}

static void enumerate_dir(const char *dir)
{
    walk_root     = dir;
    walk_root_len = strlen(dir);
    /* ensure we strip the leading slash from relpaths */
    if (walk_root_len > 0 && dir[walk_root_len - 1] != '/')
        walk_root_len++; /* skip the slash that nftw prepends after root */

    if (nftw(dir, walk_fn, 32, FTW_PHYS)) {
        perror("nftw"); exit(1);
    }
}

/* ------------------------------------------------------------------ */
/* main                                                                  */
/* ------------------------------------------------------------------ */

static void usage(const char *prog)
{
    fprintf(stderr,
        "Usage:\n"
        "  Receiver:  %s -l [-p <port>] [-o <outdir>]\n"
        "  Sender:    %s [-p <port>] [-v] <receiver-ip> <file-or-dir>\n"
        "\n"
        "Defaults: port=%s  outdir=.\n",
        prog, prog, IBTF_DEFAULT_PORT);
    exit(1);
}

int main(int argc, char *argv[])
{
    int listen_mode = 0;
    const char *port    = IBTF_DEFAULT_PORT;
    const char *outdir  = ".";
    const char *host    = NULL;
    const char *src     = NULL;

    int opt;
    while ((opt = getopt(argc, argv, "lp:o:v")) != -1) {
        switch (opt) {
        case 'l': listen_mode = 1; break;
        case 'p': port   = optarg; break;
        case 'o': outdir = optarg; break;
        case 'v': verbose = 1;    break;
        default:  usage(argv[0]);
        }
    }

    if (listen_mode) {
        struct ibtf_conn *c = conn_server(port);
        int ret = server_recv_session(c, outdir);
        conn_destroy(c);
        return ret;
    }

    /* sender mode */
    if (optind + 2 != argc) usage(argv[0]);
    host = argv[optind];
    src  = argv[optind + 1];

    /* build file list */
    struct stat st;
    if (stat(src, &st)) { perror(src); return 1; }

    if (S_ISDIR(st.st_mode)) {
        enumerate_dir(src);
    } else {
        walk_paths    = malloc(sizeof(char *));
        walk_relpaths = malloc(sizeof(char *));
        if (!walk_paths || !walk_relpaths) { perror("malloc"); return 1; }
        walk_paths[0]    = strdup(src);
        /* basename may modify its argument — use a copy */
        char *tmp = strdup(src);
        walk_relpaths[0] = strdup(basename(tmp));
        free(tmp);
        walk_count = 1;
    }

    if (walk_count == 0) {
        fprintf(stderr, "nothing to send\n");
        return 1;
    }

    fprintf(stderr, "sending %d file(s) to %s:%s\n", walk_count, host, port);

    struct ibtf_conn *c = conn_client(host, port);
    int ret = client_send_session(c,
                                   (const char **)walk_paths,
                                   (const char **)walk_relpaths,
                                   walk_count);
    conn_destroy(c);

    for (int i = 0; i < walk_count; i++) {
        free(walk_paths[i]);
        free(walk_relpaths[i]);
    }
    free(walk_paths);
    free(walk_relpaths);

    return ret;
}
