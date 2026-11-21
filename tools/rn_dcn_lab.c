// The laboratory switch of the display engine (checkpoint 0.0.118) from user space: one batch of register reads
// and writes, waits and delays, DMCUB mailbox reads and writes, and a retime, through the probe's user client
// (RN_UC_DCN_LAB, RedNavi/rn_uapi.h). Two modes:
//   rn_dcn_lab serve SOCKET UID   root only: a Unix socket that hands each request to the user client, for a
//                                 program that must not hold the connection itself
//   rn_dcn_lab [-s SOCKET]        reads a script on stdin, one operation per line, and sends it as ONE batch:
//                                   r SEG OFF [COUNT]          COUNT consecutive register reads (default 1)
//                                   w SEG OFF VALUE [MASK]     a register write (MASK default 0xffffffff)
//                                   wait SEG OFF VALUE MASK TIMEOUT_US
//                                   delay US
//                                   vr OFFSET [COUNT]          COUNT consecutive dwords of VRAM (default 1)
//                                   vw OFFSET VALUE            a dword of VRAM
//                                   retime
//                                 numbers are strtoull base 0; blank lines and # comments are ignored. With -s
//                                 (or RN_DCN_LAB_SOCK) the batch goes through the socket of serve, otherwise
//                                 straight to the user client. One line per completed operation, the value as
//                                 eight hex digits, in operation order, and nothing else on stdout. A nonzero
//                                 kernel return exits 1, a batch status exits 2.
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>

#include "rn_uapi.h"

typedef struct rn_uc_dcn_lab_op rn_uc_dcn_lab_op;
typedef struct rn_uc_dcn_lab_result rn_uc_dcn_lab_result;

static io_connect_t openProbe(void) {
    io_service_t s = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("RedNaviProbe"));
    if (!s) { fprintf(stderr, "rn_dcn_lab: no RedNaviProbe\n"); exit(1); }
    io_connect_t c = 0;
    if (IOServiceOpen(s, mach_task_self(), 0, &c) != KERN_SUCCESS) { fprintf(stderr, "rn_dcn_lab: cannot open the probe\n"); exit(1); }
    return c;
}

static void callLab(io_connect_t c, const rn_uc_dcn_lab_op *ops, uint32_t n,
                    int32_t *kr, rn_uc_dcn_lab_result *out) {
    memset(out, 0, sizeof(*out));
    size_t outSize = sizeof(*out);
    *kr = (int32_t)IOConnectCallStructMethod(c, RN_UC_DCN_LAB, ops, n * sizeof(*ops), out, &outSize);
}

// Reads exactly len bytes or fails; one request or answer per connection.
static int readFull(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len) {
        ssize_t r = read(fd, p, len);
        if (r <= 0) return 0;
        p += r; len -= (size_t)r;
    }
    return 1;
}

static int writeFull(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len) {
        ssize_t r = write(fd, p, len);
        if (r <= 0) return 0;
        p += r; len -= (size_t)r;
    }
    return 1;
}

static void serve(const char *path, uid_t uid) {
    if (getuid() != 0) { fprintf(stderr, "rn_dcn_lab serve: root only\n"); exit(1); }
    io_connect_t c = openProbe();
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); exit(1); }
    unlink(path);
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) { fprintf(stderr, "rn_dcn_lab serve: socket path too long\n"); exit(1); }
    strcpy(sa.sun_path, path);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { perror("bind"); exit(1); }
    if (chown(path, uid, (gid_t)-1) != 0 || chmod(path, 0600) != 0) { perror("chown/chmod"); exit(1); }
    if (listen(fd, 4) != 0) { perror("listen"); exit(1); }
    signal(SIGPIPE, SIG_IGN);
    for (;;) {
        int conn = accept(fd, NULL, NULL);
        if (conn < 0) continue;
        uid_t peer = (uid_t)-1;
        gid_t pgid = (gid_t)-1;
        if (getpeereid(conn, &peer, &pgid) != 0 || (peer != uid && peer != 0)) { close(conn); continue; }
        uint32_t n = 0;
        if (!readFull(conn, &n, 4) || n < 1 || n > RN_DCN_LAB_MAX) { close(conn); continue; }
        rn_uc_dcn_lab_op *ops = calloc(n, sizeof(*ops));
        rn_uc_dcn_lab_result out;
        int32_t kr = -1;
        if (ops && readFull(conn, ops, n * sizeof(*ops))) {
            callLab(c, ops, n, &kr, &out);
        } else {
            memset(&out, 0, sizeof(out));
        }
        free(ops);
        uint8_t reply[4 + sizeof(out)];
        memcpy(reply, &kr, 4);
        memcpy(reply + 4, &out, sizeof(out));
        writeFull(conn, reply, sizeof(reply));
        close(conn);
    }
}

// Sends the batch through the serve socket and answers like the direct path.
static int callLabSocket(const char *path, const rn_uc_dcn_lab_op *ops, uint32_t n,
                         int32_t *kr, rn_uc_dcn_lab_result *out) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) { perror("socket"); return -1; }
    struct sockaddr_un sa;
    memset(&sa, 0, sizeof(sa));
    sa.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(sa.sun_path)) { close(fd); fprintf(stderr, "rn_dcn_lab: socket path too long\n"); return -1; }
    strcpy(sa.sun_path, path);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0) { close(fd); perror("connect"); return -1; }
    uint8_t head[4];
    memcpy(head, &n, 4);
    int ok = writeFull(fd, head, 4) && writeFull(fd, ops, n * sizeof(*ops));
    memset(out, 0, sizeof(*out));
    if (ok) ok = readFull(fd, kr, 4) && readFull(fd, out, sizeof(*out));
    close(fd);
    return ok ? 0 : -1;
}

static int parseU64(const char *s, uint64_t *out) {
    if (!s || !*s) return 0;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (end == s || *end != '\0') return 0;
    *out = v;
    return 1;
}

static void usage(void) {
    fprintf(stderr, "usage: rn_dcn_lab [-s SOCKET] < script      or   rn_dcn_lab serve SOCKET UID\n");
    exit(1);
}

int main(int argc, char **argv) {
    if (argc >= 2 && !strcmp(argv[1], "serve")) {
        if (argc != 4) usage();
        uint64_t uid;
        if (!parseU64(argv[3], &uid) || uid > 0xffffffffull) usage();
        serve(argv[2], (uid_t)uid);
        return 0;
    }

    const char *sock = NULL;
    if (argc == 3 && !strcmp(argv[1], "-s")) sock = argv[2];
    else if (argc == 2 && !strcmp(argv[1], "-s")) sock = getenv("RN_DCN_LAB_SOCK");
    else if (argc != 1) usage();
    if (!sock) sock = getenv("RN_DCN_LAB_SOCK");

    rn_uc_dcn_lab_op ops[RN_DCN_LAB_MAX];
    uint32_t n = 0;
    char line[512];
    uint32_t lineNo = 0;
    while (fgets(line, sizeof(line), stdin)) {
        lineNo++;
        char *hash = strchr(line, '#');
        if (hash) *hash = '\0';
        char *tok[16];
        unsigned nt = 0;
        char *p = line;
        while (nt < 16) {
            while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
            if (!*p) break;
            tok[nt++] = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\r' && *p != '\n') p++;
            if (*p) *p++ = '\0';
        }
        if (!nt) continue;
        if (nt > 8) { fprintf(stderr, "rn_dcn_lab: line %u: too many fields\n", lineNo); return 1; }
        const char *cmd = tok[0];
        uint64_t a = 0, b = 0, c = 0, d = 0;
        #define NEED(k) do { if (nt != (k)) { fprintf(stderr, "rn_dcn_lab: line %u: %s takes %d fields\n", lineNo, cmd, (k) - 1); return 1; } } while (0)
        #define NUM(i, v) do { if (!parseU64(tok[i], &(v))) { fprintf(stderr, "rn_dcn_lab: line %u: bad number %s\n", lineNo, tok[i]); return 1; } } while (0)
        #define ADD() do { if (n >= RN_DCN_LAB_MAX) { fprintf(stderr, "rn_dcn_lab: line %u: more than %d operations\n", lineNo, RN_DCN_LAB_MAX); return 1; } } while (0)
        #define FIT32(v) ((v) <= 0xffffffffull)
        if (!strcmp(cmd, "r")) {
            if (nt < 3 || nt > 4) { fprintf(stderr, "rn_dcn_lab: line %u: r SEG OFF [COUNT]\n", lineNo); return 1; }
            uint64_t cnt = 1, sg, of;
            NUM(1, sg); NUM(2, of);
            if (nt == 4) { NUM(3, cnt); if (!cnt) { fprintf(stderr, "rn_dcn_lab: line %u: count must be at least 1\n", lineNo); return 1; } }
            if (cnt > RN_DCN_LAB_MAX || n + cnt > RN_DCN_LAB_MAX) { fprintf(stderr, "rn_dcn_lab: line %u: more than %d operations\n", lineNo, RN_DCN_LAB_MAX); return 1; }
            if (sg > 0xffff || of > 0xffff || of + cnt - 1 > 0xffff) { fprintf(stderr, "rn_dcn_lab: line %u: register does not fit\n", lineNo); return 1; }
            for (uint64_t i = 0; i < cnt; i++) {
                memset(&ops[n], 0, sizeof(ops[n]));
                ops[n].op = RN_DCN_LAB_READ;
                ops[n].reg = (uint32_t)(((sg & 0xffff) << 16) | ((of + i) & 0xffff));
                n++;
            }
        } else if (!strcmp(cmd, "w")) {
            if (nt < 4 || nt > 5) { fprintf(stderr, "rn_dcn_lab: line %u: w SEG OFF VALUE [MASK]\n", lineNo); return 1; }
            uint64_t mask = 0xffffffffull;
            NUM(1, a); NUM(2, b); NUM(3, c);
            if (nt == 5) NUM(4, mask);
            if (a > 0xffff || b > 0xffff || !FIT32(c) || !FIT32(mask)) { fprintf(stderr, "rn_dcn_lab: line %u: field does not fit\n", lineNo); return 1; }
            ADD();
            memset(&ops[n], 0, sizeof(ops[n]));
            ops[n].op = RN_DCN_LAB_WRITE;
            ops[n].reg = (uint32_t)(((a & 0xffff) << 16) | (b & 0xffff));
            ops[n].value = (uint32_t)c; ops[n].mask = (uint32_t)mask;
            n++;
        } else if (!strcmp(cmd, "wait")) {
            if (nt != 6) { fprintf(stderr, "rn_dcn_lab: line %u: wait SEG OFF VALUE MASK TIMEOUT_US\n", lineNo); return 1; }
            uint64_t te;
            NUM(1, a); NUM(2, b); NUM(3, c); NUM(4, d); NUM(5, te);
            if (a > 0xffff || b > 0xffff || !FIT32(c) || !FIT32(d) || !FIT32(te)) { fprintf(stderr, "rn_dcn_lab: line %u: field does not fit\n", lineNo); return 1; }
            ADD();
            memset(&ops[n], 0, sizeof(ops[n]));
            ops[n].op = RN_DCN_LAB_WAIT;
            ops[n].reg = (uint32_t)(((a & 0xffff) << 16) | (b & 0xffff));
            ops[n].value = (uint32_t)c; ops[n].mask = (uint32_t)d; ops[n].timeout_us = (uint32_t)te;
            n++;
        } else if (!strcmp(cmd, "delay")) {
            NEED(2);
            NUM(1, a);
            if (!FIT32(a)) { fprintf(stderr, "rn_dcn_lab: line %u: field does not fit\n", lineNo); return 1; }
            ADD();
            memset(&ops[n], 0, sizeof(ops[n]));
            ops[n].op = RN_DCN_LAB_DELAY; ops[n].value = (uint32_t)a;
            n++;
        } else if (!strcmp(cmd, "vr")) {
            if (nt < 2 || nt > 3) { fprintf(stderr, "rn_dcn_lab: line %u: vr OFFSET [COUNT]\n", lineNo); return 1; }
            uint64_t cnt = 1;
            NUM(1, a);
            if (nt == 3) { NUM(2, cnt); if (!cnt) { fprintf(stderr, "rn_dcn_lab: line %u: count must be at least 1\n", lineNo); return 1; } }
            if (cnt > RN_DCN_LAB_MAX || n + cnt > RN_DCN_LAB_MAX) { fprintf(stderr, "rn_dcn_lab: line %u: more than %d operations\n", lineNo, RN_DCN_LAB_MAX); return 1; }
            if (a % 4 || a > UINT64_MAX - (cnt - 1) * 4) { fprintf(stderr, "rn_dcn_lab: line %u: bad VRAM offset\n", lineNo); return 1; }
            for (uint64_t i = 0; i < cnt; i++) {
                const uint64_t off = a + i * 4;
                memset(&ops[n], 0, sizeof(ops[n]));
                ops[n].op = RN_DCN_LAB_VRAM_READ;
                ops[n].reg = (uint32_t)off; ops[n].hi = (uint32_t)(off >> 32);
                n++;
            }
        } else if (!strcmp(cmd, "vw")) {
            NEED(3);
            NUM(1, a); NUM(2, b);
            if (a % 4 || !FIT32(b)) { fprintf(stderr, "rn_dcn_lab: line %u: bad VRAM write\n", lineNo); return 1; }
            ADD();
            memset(&ops[n], 0, sizeof(ops[n]));
            ops[n].op = RN_DCN_LAB_VRAM_WRITE;
            ops[n].reg = (uint32_t)a; ops[n].hi = (uint32_t)(a >> 32); ops[n].value = (uint32_t)b;
            n++;
        } else if (!strcmp(cmd, "retime")) {
            NEED(1);
            ADD();
            memset(&ops[n], 0, sizeof(ops[n]));
            ops[n].op = RN_DCN_LAB_RETIME;
            n++;
        } else {
            fprintf(stderr, "rn_dcn_lab: line %u: unknown operation %s\n", lineNo, cmd);
            return 1;
        }
        #undef NEED
        #undef NUM
        #undef ADD
        #undef FIT32
    }
    if (!n) { fprintf(stderr, "rn_dcn_lab: no operations\n"); return 1; }

    int32_t kr = 0;
    rn_uc_dcn_lab_result out;
    if (sock) {
        if (callLabSocket(sock, ops, n, &kr, &out) != 0) return 1;
    } else {
        io_connect_t c = openProbe();
        callLab(c, ops, n, &kr, &out);
        IOServiceClose(c);
    }
    if (kr != 0) { fprintf(stderr, "rn_dcn_lab: kernel return 0x%x\n", (unsigned)kr); return 1; }
    for (uint32_t i = 0; i < out.done; i++) printf("%08x\n", out.v[i]);
    if (out.status) { fprintf(stderr, "status %u at op %u\n", out.status, out.done); return 2; }
    return 0;
}
