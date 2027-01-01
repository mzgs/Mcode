#if !defined(_WIN32) && !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "mcode_android_grpc.h"
#include "mcode_net.h"
#include "mcode_types.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <dirent.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

enum {
    H2_FRAME_DATA          = 0x00,
    H2_FRAME_HEADERS       = 0x01,
    H2_FRAME_RST_STREAM    = 0x03,
    H2_FRAME_SETTINGS      = 0x04,
    H2_FRAME_PING          = 0x06,
    H2_FRAME_GOAWAY        = 0x07,
    H2_FRAME_WINDOW_UPDATE = 0x08,
    H2_FRAME_CONTINUATION  = 0x09,

    H2_FLAG_END_STREAM     = 0x01,
    H2_FLAG_ACK            = 0x01,
    H2_FLAG_END_HEADERS    = 0x04,
    H2_FLAG_PADDED         = 0x08,
    H2_FLAG_PRIORITY       = 0x20,

    H2_INITIAL_WINDOW      = 16 * 1024 * 1024,
    H2_MAX_FRAME_SIZE      = 1024 * 1024,
    H2_WINDOW_REFILL_AT    = 512 * 1024,
    H2_MAX_GRPC_MSG        = 32 * 1024 * 1024,
};

struct mcode_android_grpc_conn {
    mcode_sock fd;
    int port;
    char token[256];
    uint32_t next_stream_id;
    uint32_t active_stream_id;
    bool stream_ended;
    bool closed;

    uint32_t conn_consumed;
    uint32_t stream_consumed;

    /* Buffered gRPC DATA bytes for the active stream */
    unsigned char *rx_buf;
    size_t rx_len;
    size_t rx_cap;

    /* Reusable frame read scratch buffer */
    unsigned char *frame_buf;
    size_t frame_cap;
};

/* ---- Discovery Helpers ---- */

int mcode_android_grpc_pick_port(void) {
    if (!mcode_net_init()) return 0;
    int actual = 0;
    mcode_sock fd = mcode_net_listen("127.0.0.1", 0, &actual, NULL, 0);
    if (fd == MCODE_SOCK_INVALID) return 0;
    mcode_net_close(fd);
    return actual;
}

static bool pid_is_alive(long pid) {
    if (pid <= 0) return true;
#ifdef _WIN32
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) return GetLastError() != ERROR_INVALID_PARAMETER;
    DWORD code = 0;
    bool alive = GetExitCodeProcess(h, &code) && code == STILL_ACTIVE;
    CloseHandle(h);
    return alive;
#else
    if (kill((pid_t)pid, 0) == 0) return true;
    return errno != ESRCH;
#endif
}

static int read_skin_corner_radius(const char *skin_path) {
    if (!skin_path || !skin_path[0]) return 0;
    char lay[4096];
    int n = snprintf(lay, sizeof lay, "%s/layout", skin_path);
    if (n <= 0 || (size_t)n >= sizeof lay) return 0;
    FILE *f = fopen(lay, "rb");
    if (!f) return 0;
    char line[512];
    int r = 0;
    while (fgets(line, (int)sizeof line, f)) {
        const char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (strncmp(p, "corner_radius", 13) == 0 &&
            (p[13] == ' ' || p[13] == '\t')) {
            int v = atoi(p + 14);
            if (v > 0 && v <= 2048) { r = v; break; }
        }
    }
    fclose(f);
    return r;
}

static void read_avd_lcd_size(const char *avd_dir, int *out_w, int *out_h, int *out_skin_r) {
    if (!avd_dir || !avd_dir[0]) return;
    char cfg[4096];
    int n = snprintf(cfg, sizeof cfg, "%s/config.ini", avd_dir);
    if (n <= 0 || (size_t)n >= sizeof cfg) return;
    FILE *f = fopen(cfg, "rb");
    if (!f) return;
    char line[512];
    char skin_path[1024] = "";
    int w = 0, h = 0;
    while (fgets(line, (int)sizeof line, f)) {
        if (strncmp(line, "hw.lcd.width=", 13) == 0) w = atoi(line + 13);
        else if (strncmp(line, "hw.lcd.height=", 14) == 0) h = atoi(line + 14);
        else if (strncmp(line, "skin.path=", 10) == 0) {
            snprintf(skin_path, sizeof skin_path, "%s", line + 10);
            char *nl = strpbrk(skin_path, "\r\n");
            if (nl) *nl = '\0';
        }
    }
    fclose(f);
    if (w > 0 && h > 0 && w <= 8192 && h <= 8192) {
        if (out_w) *out_w = w;
        if (out_h) *out_h = h;
    }
    if (out_skin_r && skin_path[0] && strcmp(skin_path, "_no_skin") != 0) {
        *out_skin_r = read_skin_corner_radius(skin_path);
    }
}

bool mcode_android_grpc_parse_ini(const char *text, mcode_android_grpc_endpoint *out) {
    if (!text || !out) return false;
    memset(out, 0, sizeof *out);
    char avd_dir[1024] = "";

    const char *p = text;
    while (*p) {
        const char *eol = p;
        while (*eol && *eol != '\n' && *eol != '\r') ++eol;
        size_t len = (size_t)(eol - p);
        while (len > 0 && (*p == ' ' || *p == '\t')) { ++p; --len; }
        while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) --len;

        const char *eq = (const char *)memchr(p, '=', len);
        if (eq && eq > p) {
            size_t klen = (size_t)(eq - p);
            const char *val = eq + 1;
            size_t vlen = len - klen - 1;
            while (klen > 0 && (p[klen - 1] == ' ' || p[klen - 1] == '\t')) --klen;
            while (vlen > 0 && (*val == ' ' || *val == '\t')) { ++val; --vlen; }

            char vbuf[1024];
            size_t take = vlen < sizeof(vbuf) - 1 ? vlen : sizeof(vbuf) - 1;
            memcpy(vbuf, val, take);
            vbuf[take] = '\0';

            if (klen == 9 && strncmp(p, "grpc.port", 9) == 0) {
                out->port = atoi(vbuf);
            } else if (klen == 10 && strncmp(p, "grpc.token", 10) == 0) {
                snprintf(out->token, sizeof out->token, "%s", vbuf);
            } else if (klen == 11 && strncmp(p, "port.serial", 11) == 0) {
                out->serial_port = atoi(vbuf);
                if (out->serial_port > 0) {
                    snprintf(out->serial, sizeof out->serial, "emulator-%d", out->serial_port);
                }
            } else if (klen == 6 && strncmp(p, "avd.id", 6) == 0) {
                snprintf(out->avd_id, sizeof out->avd_id, "%s", vbuf);
            } else if (klen == 8 && strncmp(p, "avd.name", 8) == 0) {
                snprintf(out->avd_name, sizeof out->avd_name, "%s", vbuf);
            } else if (klen == 7 && strncmp(p, "avd.dir", 7) == 0) {
                snprintf(avd_dir, sizeof avd_dir, "%s", vbuf);
            }
        }
        p = eol;
        while (*p == '\r' || *p == '\n') ++p;
    }

    if (avd_dir[0]) {
        read_avd_lcd_size(avd_dir, &out->lcd_width, &out->lcd_height, &out->skin_corner_radius);
    }
    return out->port > 0 && out->port <= 65535;
}

static bool scan_running_dir_for_serial(const char *dir_path, const char *serial,
                                        bool check_pid, mcode_android_grpc_endpoint *out) {
    if (!dir_path || !dir_path[0] || !serial || !serial[0] || !out) return false;
#ifdef _WIN32
    char pattern[4096];
    snprintf(pattern, sizeof pattern, "%s\\pid_*.ini", dir_path);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return false;
    bool found = false;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        long pid = strtol(fd.cFileName + 4, NULL, 10);
        if (check_pid && pid > 0 && !pid_is_alive(pid)) continue;
        char fpath[4096];
        snprintf(fpath, sizeof fpath, "%s\\%s", dir_path, fd.cFileName);
        FILE *f = fopen(fpath, "rb");
        if (!f) continue;
        char buf[8192];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = '\0';
        fclose(f);
        mcode_android_grpc_endpoint ep;
        if (mcode_android_grpc_parse_ini(buf, &ep) && strcmp(ep.serial, serial) == 0) {
            *out = ep;
            found = true;
            break;
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return found;
#else
    DIR *d = opendir(dir_path);
    if (!d) return false;
    bool found = false;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        size_t nlen = strlen(name);
        if (nlen < 9 || strncmp(name, "pid_", 4) != 0 || strcmp(name + nlen - 4, ".ini") != 0) {
            continue;
        }
        long pid = strtol(name + 4, NULL, 10);
        if (check_pid && pid > 0 && !pid_is_alive(pid)) continue;

        char fpath[4096];
        int fn = snprintf(fpath, sizeof fpath, "%s/%s", dir_path, name);
        if (fn <= 0 || (size_t)fn >= sizeof fpath) continue;
        FILE *f = fopen(fpath, "rb");
        if (!f) continue;
        char buf[8192];
        size_t n = fread(buf, 1, sizeof(buf) - 1, f);
        buf[n] = '\0';
        fclose(f);

        mcode_android_grpc_endpoint ep;
        if (mcode_android_grpc_parse_ini(buf, &ep) && strcmp(ep.serial, serial) == 0) {
            *out = ep;
            found = true;
            break;
        }
    }
    closedir(d);
    return found;
#endif
}

bool mcode_android_grpc_find_endpoint(const char *serial, mcode_android_grpc_endpoint *out) {
    if (!serial || !serial[0] || !out) return false;
    memset(out, 0, sizeof *out);

    const char *ov = getenv("MCODE_ANDROID_GRPC_DIR");
    if (ov && ov[0]) {
        if (strcmp(ov, "__disabled__") == 0) return false;
        return scan_running_dir_for_serial(ov, serial, false, out);
    }

    char cand[4096];
#ifdef _WIN32
    const char *la = getenv("LOCALAPPDATA");
    if (la && la[0]) {
        snprintf(cand, sizeof cand, "%s\\Temp\\avd\\running", la);
        if (scan_running_dir_for_serial(cand, serial, true, out)) return true;
    }
    const char *tmp = getenv("TEMP");
    if (tmp && tmp[0]) {
        snprintf(cand, sizeof cand, "%s\\avd\\running", tmp);
        if (scan_running_dir_for_serial(cand, serial, true, out)) return true;
    }
#elif defined(__APPLE__)
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(cand, sizeof cand, "%s/Library/Caches/TemporaryItems/avd/running", home);
        if (scan_running_dir_for_serial(cand, serial, true, out)) return true;
        snprintf(cand, sizeof cand, "%s/.android/avd/running", home);
        if (scan_running_dir_for_serial(cand, serial, true, out)) return true;
    }
#else
    const char *xdg = getenv("XDG_RUNTIME_DIR");
    if (xdg && xdg[0]) {
        snprintf(cand, sizeof cand, "%s/avd/running", xdg);
        if (scan_running_dir_for_serial(cand, serial, true, out)) return true;
    }
    snprintf(cand, sizeof cand, "/run/user/%u/avd/running", (unsigned)getuid());
    if (scan_running_dir_for_serial(cand, serial, true, out)) return true;
    const char *tmp = getenv("TMPDIR");
    if (tmp && tmp[0]) {
        snprintf(cand, sizeof cand, "%s/avd/running", tmp);
        if (scan_running_dir_for_serial(cand, serial, true, out)) return true;
    }
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(cand, sizeof cand, "%s/.android/avd/running", home);
        if (scan_running_dir_for_serial(cand, serial, true, out)) return true;
    }
#endif
    return false;
}

/* ---- Low-level Socket I/O ---- */

static bool sock_write_all(mcode_sock fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t sent = 0;
    while (sent < len) {
#ifdef _WIN32
        int n = send((SOCKET)fd, (const char *)(p + sent),
                     (int)((len - sent) > 65536 ? 65536 : (len - sent)), 0);
        if (n <= 0) return false;
#else
        int flags = 0;
#ifdef MSG_NOSIGNAL
        flags = MSG_NOSIGNAL;
#endif
        ssize_t n = send(fd, p + sent, len - sent, flags);
        if (n < 0) {
            if (errno == EINTR) continue;
            return false;
        }
        if (n == 0) return false;
#endif
        sent += (size_t)n;
    }
    return true;
}

/* Returns 1 if readable, 0 on timeout, -1 on error. */
static int sock_wait_read(mcode_sock fd, int timeout_ms) {
#ifdef _WIN32
    WSAPOLLFD pfd;
    pfd.fd = (SOCKET)fd;
    pfd.events = POLLRDNORM;
    pfd.revents = 0;
    int r = WSAPoll(&pfd, 1, timeout_ms);
    if (r < 0) return -1;
    if (r == 0) return 0;
    if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
    return 1;
#else
    struct pollfd pfd;
    pfd.fd = fd;
    pfd.events = POLLIN;
    pfd.revents = 0;
    int r;
    do {
        r = poll(&pfd, 1, timeout_ms);
    } while (r < 0 && errno == EINTR);
    if (r < 0) return -1;
    if (r == 0) return 0;
    if (pfd.revents & (POLLERR | POLLNVAL)) return -1;
    return 1;
#endif
}

/* Reads exactly `len` bytes. Returns 1 on success, 0 if timed out before byte 0, -1 on error/EOF. */
static int sock_read_exact(mcode_sock fd, void *buf, size_t len, int first_byte_timeout_ms) {
    unsigned char *p = (unsigned char *)buf;
    size_t got = 0;
    while (got < len) {
        int wait_ms = (got == 0) ? first_byte_timeout_ms : 3000;
        int wr = sock_wait_read(fd, wait_ms);
        if (wr < 0) return -1;
        if (wr == 0) return (got == 0) ? 0 : -1;
#ifdef _WIN32
        int n = recv((SOCKET)fd, (char *)(p + got),
                     (int)((len - got) > 65536 ? 65536 : (len - got)), 0);
        if (n <= 0) return -1;
#else
        ssize_t n = recv(fd, p + got, len - got, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
#endif
        got += (size_t)n;
    }
    return 1;
}

/* ---- HTTP/2 Framing & HPACK ---- */

static void put_be24(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)((v >> 16) & 0xFFu);
    p[1] = (unsigned char)((v >> 8) & 0xFFu);
    p[2] = (unsigned char)(v & 0xFFu);
}

static void put_be32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)((v >> 24) & 0xFFu);
    p[1] = (unsigned char)((v >> 16) & 0xFFu);
    p[2] = (unsigned char)((v >> 8) & 0xFFu);
    p[3] = (unsigned char)(v & 0xFFu);
}

static uint32_t get_be24(const unsigned char *p) {
    return ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
}

static uint32_t get_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static bool h2_send_frame(mcode_android_grpc_conn *c, uint8_t type, uint8_t flags,
                          uint32_t stream_id, const void *payload, uint32_t len) {
    unsigned char hdr[9];
    put_be24(hdr + 0, len);
    hdr[3] = type;
    hdr[4] = flags;
    put_be32(hdr + 5, stream_id & 0x7FFFFFFFu);
    if (!sock_write_all(c->fd, hdr, 9)) return false;
    if (len > 0 && payload) {
        if (!sock_write_all(c->fd, payload, len)) return false;
    }
    return true;
}

static bool h2_send_window_update(mcode_android_grpc_conn *c, uint32_t stream_id, uint32_t inc) {
    unsigned char buf[4];
    put_be32(buf, inc & 0x7FFFFFFFu);
    return h2_send_frame(c, H2_FRAME_WINDOW_UPDATE, 0, stream_id, buf, 4);
}

static bool hpack_put_str(unsigned char *dst, size_t cap, size_t *pos, const char *s) {
    size_t len = strlen(s);
    if (len < 127) {
        if (*pos + 1 + len > cap) return false;
        dst[(*pos)++] = (unsigned char)len;
    } else {
        if (*pos + 1 > cap) return false;
        dst[(*pos)++] = 0x7Fu;
        size_t rem = len - 127;
        while (rem >= 128) {
            if (*pos + 1 > cap) return false;
            dst[(*pos)++] = (unsigned char)((rem & 0x7Fu) | 0x80u);
            rem >>= 7;
        }
        if (*pos + 1 + len > cap) return false;
        dst[(*pos)++] = (unsigned char)rem;
    }
    memcpy(dst + *pos, s, len);
    *pos += len;
    return true;
}

static bool hpack_put_literal(unsigned char *dst, size_t cap, size_t *pos,
                              uint8_t static_idx, const char *name, const char *val) {
    if (*pos + 1 > cap) return false;
    dst[(*pos)++] = static_idx; /* 0x00 = new name, 0x01..0x0E = static index without indexing */
    if (static_idx == 0) {
        if (!hpack_put_str(dst, cap, pos, name)) return false;
    }
    return hpack_put_str(dst, cap, pos, val);
}

static bool h2_send_grpc_headers(mcode_android_grpc_conn *c, uint32_t stream_id, const char *path) {
    unsigned char blk[1024];
    size_t pos = 0;
    blk[pos++] = 0x83; /* :method: POST */
    blk[pos++] = 0x86; /* :scheme: http */
    if (!hpack_put_literal(blk, sizeof blk, &pos, 0x04, NULL, path)) return false; /* :path */
    char auth_host[64];
    snprintf(auth_host, sizeof auth_host, "127.0.0.1:%d", c->port);
    if (!hpack_put_literal(blk, sizeof blk, &pos, 0x01, NULL, auth_host)) return false; /* :authority */
    if (!hpack_put_literal(blk, sizeof blk, &pos, 0x00, "content-type", "application/grpc")) return false;
    if (!hpack_put_literal(blk, sizeof blk, &pos, 0x00, "te", "trailers")) return false;
    if (c->token[0]) {
        char bearer[320];
        snprintf(bearer, sizeof bearer, "Bearer %s", c->token);
        if (!hpack_put_literal(blk, sizeof blk, &pos, 0x00, "authorization", bearer)) return false;
    }
    return h2_send_frame(c, H2_FRAME_HEADERS, H2_FLAG_END_HEADERS, stream_id, blk, (uint32_t)pos);
}

static bool h2_send_grpc_data(mcode_android_grpc_conn *c, uint32_t stream_id,
                              const unsigned char *pb, size_t pb_len, bool end_stream) {
    size_t total = 5 + pb_len;
    unsigned char stack_buf[512];
    unsigned char *msg = (total <= sizeof stack_buf) ? stack_buf : (unsigned char *)malloc(total);
    if (!msg) return false;
    msg[0] = 0x00; /* uncompressed */
    put_be32(msg + 1, (uint32_t)pb_len);
    if (pb_len > 0 && pb) memcpy(msg + 5, pb, pb_len);

    bool ok = true;
    size_t off = 0;
    while (off < total) {
        size_t chunk = total - off;
        if (chunk > 16384) chunk = 16384;
        uint8_t flags = (end_stream && off + chunk == total) ? H2_FLAG_END_STREAM : 0;
        if (!h2_send_frame(c, H2_FRAME_DATA, flags, stream_id, msg + off, (uint32_t)chunk)) {
            ok = false;
            break;
        }
        off += chunk;
    }
    if (msg != stack_buf) free(msg);
    return ok;
}

static bool rx_append(mcode_android_grpc_conn *c, const unsigned char *data, size_t len) {
    if (len == 0) return true;
    if (c->rx_len + len > H2_MAX_GRPC_MSG + 16) return false;
    if (c->rx_len + len > c->rx_cap) {
        size_t ncap = c->rx_cap ? c->rx_cap * 2 : 65536;
        while (ncap < c->rx_len + len) ncap *= 2;
        unsigned char *nb = (unsigned char *)realloc(c->rx_buf, ncap);
        if (!nb) return false;
        c->rx_buf = nb;
        c->rx_cap = ncap;
    }
    memcpy(c->rx_buf + c->rx_len, data, len);
    c->rx_len += len;
    return true;
}

/* Read and process one HTTP/2 frame.
 * Returns 1 if a frame was processed, 0 on timeout, -1 on EOF/error. */
static int h2_pump_one_frame(mcode_android_grpc_conn *c, int timeout_ms) {
    unsigned char hdr[9];
    int rr = sock_read_exact(c->fd, hdr, 9, timeout_ms);
    if (rr <= 0) return rr;

    uint32_t flen = get_be24(hdr + 0);
    uint8_t ftype = hdr[3];
    uint8_t flags = hdr[4];
    uint32_t sid = get_be32(hdr + 5) & 0x7FFFFFFFu;

    if (flen > H2_MAX_FRAME_SIZE * 2) return -1;
    if (flen > c->frame_cap) {
        size_t ncap = flen < 65536 ? 65536 : flen;
        unsigned char *nb = (unsigned char *)realloc(c->frame_buf, ncap);
        if (!nb) return -1;
        c->frame_buf = nb;
        c->frame_cap = ncap;
    }
    if (flen > 0) {
        if (sock_read_exact(c->fd, c->frame_buf, flen, 3000) != 1) return -1;
    }

    if (ftype == H2_FRAME_SETTINGS) {
        if ((flags & H2_FLAG_ACK) == 0) {
            if (!h2_send_frame(c, H2_FRAME_SETTINGS, H2_FLAG_ACK, 0, NULL, 0)) return -1;
        }
    } else if (ftype == H2_FRAME_PING) {
        if ((flags & H2_FLAG_ACK) == 0 && flen == 8) {
            if (!h2_send_frame(c, H2_FRAME_PING, H2_FLAG_ACK, 0, c->frame_buf, 8)) return -1;
        }
    } else if (ftype == H2_FRAME_GOAWAY) {
        c->closed = true;
        return -1;
    } else if (ftype == H2_FRAME_RST_STREAM) {
        if (sid == c->active_stream_id) {
            c->stream_ended = true;
            return -1;
        }
    } else if (ftype == H2_FRAME_HEADERS) {
        if (sid == c->active_stream_id && (flags & H2_FLAG_END_STREAM)) {
            c->stream_ended = true;
        }
    } else if (ftype == H2_FRAME_DATA) {
        c->conn_consumed += flen;
        if (sid == c->active_stream_id) {
            c->stream_consumed += flen;
            const unsigned char *pay = c->frame_buf;
            size_t plen = flen;
            if (flags & H2_FLAG_PADDED) {
                if (plen < 1) return -1;
                size_t pad = pay[0];
                if (1 + pad > plen) return -1;
                pay += 1;
                plen -= (1 + pad);
            }
            if (!rx_append(c, pay, plen)) return -1;
            if (flags & H2_FLAG_END_STREAM) {
                c->stream_ended = true;
            }
        }
        if (c->conn_consumed >= H2_WINDOW_REFILL_AT) {
            uint32_t inc = c->conn_consumed;
            c->conn_consumed = 0;
            if (!h2_send_window_update(c, 0, inc)) return -1;
        }
        if (sid == c->active_stream_id && !c->stream_ended &&
            c->stream_consumed >= H2_WINDOW_REFILL_AT) {
            uint32_t inc = c->stream_consumed;
            c->stream_consumed = 0;
            if (!h2_send_window_update(c, sid, inc)) return -1;
        }
    }
    return 1;
}

/* Non-blockingly drain any server SETTINGS/PING/GOAWAY frames on write-mostly streams. */
static bool h2_drain_control_nonblock(mcode_android_grpc_conn *c) {
    for (int i = 0; i < 8; ++i) {
        int r = h2_pump_one_frame(c, 0);
        if (r == 0) return true;
        if (r < 0) return false;
    }
    return true;
}

/* Read next complete gRPC message from active stream.
 * Returns 1 if message returned (caller frees *out_pb), 0 on timeout, -1 on EOF/error. */
static int h2_read_grpc_msg(mcode_android_grpc_conn *c, int timeout_ms,
                            unsigned char **out_pb, size_t *out_len) {
    *out_pb = NULL;
    *out_len = 0;
    double deadline = mcode_now_mono() + (double)timeout_ms * 1e-3;

    for (;;) {
        if (c->rx_len >= 5) {
            uint8_t compressed = c->rx_buf[0];
            uint32_t mlen = get_be32(c->rx_buf + 1);
            if (compressed != 0 || mlen > H2_MAX_GRPC_MSG) return -1;
            if (c->rx_len >= 5 + (size_t)mlen) {
                unsigned char *msg = (unsigned char *)malloc(mlen > 0 ? mlen : 1);
                if (!msg) return -1;
                if (mlen > 0) memcpy(msg, c->rx_buf + 5, mlen);
                size_t rem = c->rx_len - (5 + (size_t)mlen);
                if (rem > 0) memmove(c->rx_buf, c->rx_buf + 5 + mlen, rem);
                c->rx_len = rem;
                *out_pb = msg;
                *out_len = mlen;
                return 1;
            }
        }
        if (c->stream_ended || c->closed) return -1;

        double rem_s = deadline - mcode_now_mono();
        int wms = (int)(rem_s * 1000.0);
        if (wms < 0) wms = 0;
        int pr = h2_pump_one_frame(c, wms);
        if (pr < 0) return -1;
        if (pr == 0) return 0;
    }
}

/* ---- Protobuf Wire Codec ---- */

typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
    bool oom;
} pb_writer;

static void pb_reserve(pb_writer *w, size_t add) {
    if (w->oom || w->len + add <= w->cap) return;
    size_t ncap = w->cap ? w->cap * 2 : 128;
    while (ncap < w->len + add) ncap *= 2;
    unsigned char *nb = (unsigned char *)realloc(w->data, ncap);
    if (!nb) { w->oom = true; return; }
    w->data = nb;
    w->cap = ncap;
}

static void pb_put_varint(pb_writer *w, uint64_t v) {
    pb_reserve(w, 10);
    if (w->oom) return;
    while (v >= 0x80u) {
        w->data[w->len++] = (unsigned char)((v & 0x7Fu) | 0x80u);
        v >>= 7;
    }
    w->data[w->len++] = (unsigned char)v;
}

static void pb_put_tag(pb_writer *w, uint32_t field, uint32_t wire) {
    pb_put_varint(w, ((uint64_t)field << 3) | (uint64_t)(wire & 7u));
}

static void pb_put_int32(pb_writer *w, uint32_t field, int32_t v) {
    if (v == 0) return;
    pb_put_tag(w, field, 0);
    pb_put_varint(w, (uint64_t)(int64_t)v);
}

static void pb_put_uint32(pb_writer *w, uint32_t field, uint32_t v) {
    if (v == 0) return;
    pb_put_tag(w, field, 0);
    pb_put_varint(w, (uint64_t)v);
}

static void pb_put_bytes(pb_writer *w, uint32_t field, const void *buf, size_t len) {
    if (len == 0) return;
    pb_put_tag(w, field, 2);
    pb_put_varint(w, (uint64_t)len);
    pb_reserve(w, len);
    if (w->oom) return;
    memcpy(w->data + w->len, buf, len);
    w->len += len;
}

static void pb_put_str(pb_writer *w, uint32_t field, const char *s) {
    if (!s || !s[0]) return;
    pb_put_bytes(w, field, s, strlen(s));
}

static bool pb_get_varint(const unsigned char *buf, size_t len, size_t *pos, uint64_t *out) {
    uint64_t res = 0;
    int shift = 0;
    while (*pos < len && shift < 64) {
        unsigned char b = buf[(*pos)++];
        res |= (uint64_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            *out = res;
            return true;
        }
        shift += 7;
    }
    return false;
}

static bool pb_skip_field(const unsigned char *buf, size_t len, size_t *pos, uint32_t wire) {
    uint64_t v = 0;
    if (wire == 0) return pb_get_varint(buf, len, pos, &v);
    if (wire == 1) { if (*pos + 8 > len) return false; *pos += 8; return true; }
    if (wire == 2) {
        if (!pb_get_varint(buf, len, pos, &v)) return false;
        if (v > len - *pos) return false;
        *pos += (size_t)v;
        return true;
    }
    if (wire == 5) { if (*pos + 4 > len) return false; *pos += 4; return true; }
    return false;
}

static void decode_rotation_pb(const unsigned char *buf, size_t len, int *out_rot) {
    size_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pb_get_varint(buf, len, &pos, &tag)) break;
        uint32_t field = (uint32_t)(tag >> 3);
        uint32_t wire = (uint32_t)(tag & 7u);
        if (field == 1 && wire == 0) {
            uint64_t v = 0;
            if (pb_get_varint(buf, len, &pos, &v)) *out_rot = (int)v;
        } else {
            if (!pb_skip_field(buf, len, &pos, wire)) break;
        }
    }
}

static void decode_image_format_pb(const unsigned char *buf, size_t len,
                                   int *out_fmt, int *out_rot, int *out_w, int *out_h) {
    size_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pb_get_varint(buf, len, &pos, &tag)) break;
        uint32_t field = (uint32_t)(tag >> 3);
        uint32_t wire = (uint32_t)(tag & 7u);
        if (field == 1 && wire == 0) {
            uint64_t v = 0;
            if (pb_get_varint(buf, len, &pos, &v)) *out_fmt = (int)v;
        } else if (field == 2 && wire == 2) {
            uint64_t slen = 0;
            if (!pb_get_varint(buf, len, &pos, &slen) || slen > len - pos) break;
            decode_rotation_pb(buf + pos, (size_t)slen, out_rot);
            pos += (size_t)slen;
        } else if (field == 3 && wire == 0) {
            uint64_t v = 0;
            if (pb_get_varint(buf, len, &pos, &v)) *out_w = (int)v;
        } else if (field == 4 && wire == 0) {
            uint64_t v = 0;
            if (pb_get_varint(buf, len, &pos, &v)) *out_h = (int)v;
        } else {
            if (!pb_skip_field(buf, len, &pos, wire)) break;
        }
    }
}

bool mcode_android_grpc_decode_image_pb(const unsigned char *pb, size_t len,
                                        mcode_android_grpc_frame *out_frame) {
    if (!pb || !out_frame) return false;
    memset(out_frame, 0, sizeof *out_frame);

    int img_fmt = 0, rot = 0, fw = 0, fh = 0, dep_w = 0, dep_h = 0;
    uint32_t seq = 0;
    const unsigned char *px_ptr = NULL;
    size_t px_len = 0;

    size_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pb_get_varint(pb, len, &pos, &tag)) break;
        uint32_t field = (uint32_t)(tag >> 3);
        uint32_t wire = (uint32_t)(tag & 7u);
        if (field == 1 && wire == 2) {
            uint64_t slen = 0;
            if (!pb_get_varint(pb, len, &pos, &slen) || slen > len - pos) break;
            decode_image_format_pb(pb + pos, (size_t)slen, &img_fmt, &rot, &fw, &fh);
            pos += (size_t)slen;
        } else if (field == 2 && wire == 0) {
            uint64_t v = 0;
            if (pb_get_varint(pb, len, &pos, &v)) dep_w = (int)v;
        } else if (field == 3 && wire == 0) {
            uint64_t v = 0;
            if (pb_get_varint(pb, len, &pos, &v)) dep_h = (int)v;
        } else if (field == 4 && wire == 2) {
            uint64_t slen = 0;
            if (!pb_get_varint(pb, len, &pos, &slen) || slen > len - pos) break;
            px_ptr = pb + pos;
            px_len = (size_t)slen;
            pos += (size_t)slen;
        } else if (field == 5 && wire == 0) {
            uint64_t v = 0;
            if (pb_get_varint(pb, len, &pos, &v)) seq = (uint32_t)v;
        } else {
            if (!pb_skip_field(pb, len, &pos, wire)) break;
        }
    }

    int w = fw > 0 ? fw : dep_w;
    int h = fh > 0 ? fh : dep_h;
    if (!px_ptr || w <= 0 || h <= 0 || w > 4096 || h > 4096) return false;

    size_t npix = (size_t)w * (size_t)h;
    if (img_fmt == 1) { /* RGBA8888 */
        if (px_len < npix * 4u) return false;
        unsigned char *rgba = (unsigned char *)malloc(npix * 4u);
        if (!rgba) return false;
        memcpy(rgba, px_ptr, npix * 4u);
        out_frame->rgba = rgba;
    } else if (img_fmt == 2) { /* RGB888 */
        if (px_len < npix * 3u) return false;
        unsigned char *rgba = (unsigned char *)malloc(npix * 4u);
        if (!rgba) return false;
        const unsigned char *s = px_ptr;
        unsigned char *d = rgba;
        for (size_t i = 0; i < npix; ++i) {
            d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; d[3] = 255;
            s += 3; d += 4;
        }
        out_frame->rgba = rgba;
    } else {
        return false;
    }

    out_frame->width = w;
    out_frame->height = h;
    out_frame->rotation = (rot >= 0 && rot <= 3) ? rot : 0;
    out_frame->seq = seq;
    return true;
}

static void decode_display_config_pb(const unsigned char *buf, size_t len,
                                     int *out_w, int *out_h, int *out_disp) {
    size_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pb_get_varint(buf, len, &pos, &tag)) break;
        uint32_t field = (uint32_t)(tag >> 3);
        uint32_t wire = (uint32_t)(tag & 7u);
        if (field == 1 && wire == 0) {
            uint64_t v = 0; if (pb_get_varint(buf, len, &pos, &v)) *out_w = (int)v;
        } else if (field == 2 && wire == 0) {
            uint64_t v = 0; if (pb_get_varint(buf, len, &pos, &v)) *out_h = (int)v;
        } else if (field == 5 && wire == 0) {
            uint64_t v = 0; if (pb_get_varint(buf, len, &pos, &v)) *out_disp = (int)v;
        } else {
            if (!pb_skip_field(buf, len, &pos, wire)) break;
        }
    }
}

/* ---- Connection Lifecycle & RPCs ---- */

mcode_android_grpc_conn *mcode_android_grpc_connect(int port, const char *token, int timeout_ms) {
    if (port <= 0 || port > 65535) return NULL;
    if (!mcode_net_init()) return NULL;

    mcode_sock fd = mcode_net_connect("127.0.0.1", port, timeout_ms > 0 ? timeout_ms : 1500, NULL, 0);
    if (fd == MCODE_SOCK_INVALID) return NULL;

    int one = 1;
#ifdef _WIN32
    (void)setsockopt((SOCKET)fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
#else
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
#endif

    mcode_android_grpc_conn *c = (mcode_android_grpc_conn *)calloc(1, sizeof *c);
    if (!c) {
        mcode_net_close(fd);
        return NULL;
    }
    c->fd = fd;
    c->port = port;
    if (token && token[0]) snprintf(c->token, sizeof c->token, "%s", token);
    c->next_stream_id = 1;

    /* HTTP/2 client connection preface + SETTINGS + initial connection WINDOW_UPDATE */
    static const char k_preface[24] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    unsigned char settings[12];
    /* SETTINGS_INITIAL_WINDOW_SIZE (0x04) = H2_INITIAL_WINDOW */
    settings[0] = 0x00; settings[1] = 0x04;
    put_be32(settings + 2, H2_INITIAL_WINDOW);
    /* SETTINGS_MAX_FRAME_SIZE (0x05) = H2_MAX_FRAME_SIZE */
    settings[6] = 0x00; settings[7] = 0x05;
    put_be32(settings + 8, H2_MAX_FRAME_SIZE);

    if (!sock_write_all(c->fd, k_preface, sizeof k_preface) ||
        !h2_send_frame(c, H2_FRAME_SETTINGS, 0, 0, settings, sizeof settings) ||
        !h2_send_window_update(c, 0, H2_INITIAL_WINDOW)) {
        mcode_android_grpc_close(c);
        return NULL;
    }
    return c;
}

void mcode_android_grpc_abort(mcode_android_grpc_conn *conn) {
    if (!conn || conn->fd == MCODE_SOCK_INVALID) return;
    mcode_net_shutdown(conn->fd);
}

void mcode_android_grpc_close(mcode_android_grpc_conn *conn) {
    if (!conn) return;
    if (conn->fd != MCODE_SOCK_INVALID) {
        mcode_net_close(conn->fd);
        conn->fd = MCODE_SOCK_INVALID;
    }
    free(conn->rx_buf);
    free(conn->frame_buf);
    free(conn);
}

bool mcode_android_grpc_get_display_size(mcode_android_grpc_conn *conn, int *out_w, int *out_h) {
    if (!conn || conn->closed) return false;
    uint32_t sid = conn->next_stream_id;
    conn->next_stream_id += 2;
    conn->active_stream_id = sid;
    conn->stream_ended = false;
    conn->rx_len = 0;
    conn->stream_consumed = 0;

    if (!h2_send_grpc_headers(conn, sid,
                              "/android.emulation.control.EmulatorController/getDisplayConfigurations") ||
        !h2_send_grpc_data(conn, sid, NULL, 0, true)) {
        return false;
    }

    unsigned char *pb = NULL;
    size_t len = 0;
    if (h2_read_grpc_msg(conn, 2000, &pb, &len) != 1) {
        free(pb);
        return false;
    }

    int best_w = 0, best_h = 0;
    size_t pos = 0;
    while (pos < len) {
        uint64_t tag = 0;
        if (!pb_get_varint(pb, len, &pos, &tag)) break;
        uint32_t field = (uint32_t)(tag >> 3);
        uint32_t wire = (uint32_t)(tag & 7u);
        if (field == 1 && wire == 2) {
            uint64_t slen = 0;
            if (!pb_get_varint(pb, len, &pos, &slen) || slen > len - pos) break;
            int w = 0, h = 0, disp = 0;
            decode_display_config_pb(pb + pos, (size_t)slen, &w, &h, &disp);
            if (disp == 0 && w > 0 && h > 0) {
                best_w = w;
                best_h = h;
                break;
            }
            pos += (size_t)slen;
        } else {
            if (!pb_skip_field(pb, len, &pos, wire)) break;
        }
    }
    free(pb);

    /* Drain trailing HEADERS/END_STREAM cleanly */
    while (!conn->stream_ended && h2_pump_one_frame(conn, 100) == 1) {}

    if (best_w > 0 && best_h > 0) {
        if (out_w) *out_w = best_w;
        if (out_h) *out_h = best_h;
        return true;
    }
    return false;
}

bool mcode_android_grpc_start_screenshot_stream(mcode_android_grpc_conn *conn, int req_w, int req_h) {
    if (!conn || conn->closed) return false;
    uint32_t sid = conn->next_stream_id;
    conn->next_stream_id += 2;
    conn->active_stream_id = sid;
    conn->stream_ended = false;
    conn->rx_len = 0;
    conn->stream_consumed = 0;

    pb_writer w = { 0 };
    pb_put_uint32(&w, 1, 1); /* ImageFormat.RGBA8888 = 1 */
    if (req_w > 0) pb_put_uint32(&w, 3, (uint32_t)req_w);
    if (req_h > 0) pb_put_uint32(&w, 4, (uint32_t)req_h);
    bool ok = !w.oom &&
              h2_send_grpc_headers(conn, sid,
                                   "/android.emulation.control.EmulatorController/streamScreenshot") &&
              h2_send_grpc_data(conn, sid, w.data, w.len, true);
    free(w.data);
    return ok;
}

int mcode_android_grpc_read_screenshot(mcode_android_grpc_conn *conn, int timeout_ms,
                                       mcode_android_grpc_frame *out_frame) {
    if (!conn || !out_frame || conn->closed) return -1;
    unsigned char *pb = NULL;
    size_t len = 0;
    int r = h2_read_grpc_msg(conn, timeout_ms, &pb, &len);
    if (r <= 0) {
        free(pb);
        return r;
    }
    bool ok = mcode_android_grpc_decode_image_pb(pb, len, out_frame);
    free(pb);
    return ok ? 1 : 0;
}

bool mcode_android_grpc_start_input_stream(mcode_android_grpc_conn *conn) {
    if (!conn || conn->closed) return false;
    uint32_t sid = conn->next_stream_id;
    conn->next_stream_id += 2;
    conn->active_stream_id = sid;
    conn->stream_ended = false;
    conn->rx_len = 0;
    conn->stream_consumed = 0;
    if (!h2_send_grpc_headers(conn, sid,
                              "/android.emulation.control.EmulatorController/streamInputEvent")) {
        return false;
    }
    /* Process server's initial SETTINGS frame cleanly if it arrived immediately. */
    (void)h2_pump_one_frame(conn, 30);
    return !conn->closed && !conn->stream_ended;
}

bool mcode_android_grpc_send_touch(mcode_android_grpc_conn *conn,
                                   int x, int y, int identifier, int pressure) {
    if (!conn || conn->closed || conn->active_stream_id == 0) return false;
    if (!h2_drain_control_nonblock(conn)) return false;

    pb_writer touch = { 0 };
    pb_put_int32(&touch, 1, x);
    pb_put_int32(&touch, 2, y);
    pb_put_int32(&touch, 3, identifier);
    pb_put_int32(&touch, 4, pressure);
    if (pressure > 0) pb_put_int32(&touch, 5, 10); /* touch_major */

    pb_writer te = { 0 };
    /* Field 1 (repeated Touch): always write even if all fields are 0 (x=0,y=0,id=0,pressure=0) */
    pb_put_tag(&te, 1, 2);
    pb_put_varint(&te, (uint64_t)touch.len);
    if (touch.len > 0) {
        pb_reserve(&te, touch.len);
        if (!te.oom) {
            memcpy(te.data + te.len, touch.data, touch.len);
            te.len += touch.len;
        }
    }

    pb_writer ev = { 0 };
    pb_put_bytes(&ev, 2, te.data, te.len); /* InputEvent.touch_event = 2 */

    bool ok = !touch.oom && !te.oom && !ev.oom &&
              h2_send_grpc_data(conn, conn->active_stream_id, ev.data, ev.len, false);
    free(touch.data);
    free(te.data);
    free(ev.data);
    return ok;
}

bool mcode_android_grpc_send_key(mcode_android_grpc_conn *conn, const char *key_name) {
    if (!conn || conn->closed || conn->active_stream_id == 0 || !key_name || !key_name[0]) return false;
    if (!h2_drain_control_nonblock(conn)) return false;

    pb_writer ke = { 0 };
    pb_put_uint32(&ke, 2, 2); /* KeyboardEvent.eventType = keypress (2) */
    pb_put_str(&ke, 4, key_name);

    pb_writer ev = { 0 };
    pb_put_bytes(&ev, 1, ke.data, ke.len); /* InputEvent.key_event = 1 */

    bool ok = !ke.oom && !ev.oom &&
              h2_send_grpc_data(conn, conn->active_stream_id, ev.data, ev.len, false);
    free(ke.data);
    free(ev.data);
    return ok;
}

bool mcode_android_grpc_send_text(mcode_android_grpc_conn *conn, const char *ascii_text) {
    if (!conn || conn->closed || conn->active_stream_id == 0 || !ascii_text || !ascii_text[0]) return false;
    if (!h2_drain_control_nonblock(conn)) return false;

    pb_writer ke = { 0 };
    pb_put_str(&ke, 5, ascii_text); /* KeyboardEvent.text = 5 */

    pb_writer ev = { 0 };
    pb_put_bytes(&ev, 1, ke.data, ke.len); /* InputEvent.key_event = 1 */

    bool ok = !ke.oom && !ev.oom &&
              h2_send_grpc_data(conn, conn->active_stream_id, ev.data, ev.len, false);
    free(ke.data);
    free(ev.data);
    return ok;
}

static bool unary_grpc_call(int port, const char *token, const char *path,
                            const unsigned char *pb, size_t pb_len) {
    mcode_android_grpc_conn *c = mcode_android_grpc_connect(port, token, 1500);
    if (!c) return false;
    uint32_t sid = c->next_stream_id;
    c->next_stream_id += 2;
    c->active_stream_id = sid;
    bool ok = h2_send_grpc_headers(c, sid, path) &&
              h2_send_grpc_data(c, sid, pb, pb_len, true);
    if (ok) {
        double deadline = mcode_now_mono() + 1.5;
        while (!c->stream_ended && mcode_now_mono() < deadline) {
            if (h2_pump_one_frame(c, 250) < 0) break;
        }
    }
    mcode_android_grpc_close(c);
    return ok;
}

bool mcode_android_grpc_set_rotation(int port, const char *token, float z_degrees) {
    /* PhysicalModelValue { target=ROTATION(1), value=ParameterValue{data=[0,0,z]}, interpolation=STEP(1) } */
    float vals[3] = { 0.0f, 0.0f, z_degrees };
    unsigned char raw_f[12];
    memcpy(raw_f, vals, 12);

    pb_writer pv = { 0 };
    pb_put_bytes(&pv, 1, raw_f, 12); /* ParameterValue.data (packed float32) */

    pb_writer pm = { 0 };
    pb_put_uint32(&pm, 1, 1); /* target = ROTATION (1) */
    pb_put_bytes(&pm, 3, pv.data, pv.len);
    pb_put_uint32(&pm, 4, 1); /* interpolation = STEP (1) */

    bool ok = !pv.oom && !pm.oom &&
              unary_grpc_call(port, token,
                              "/android.emulation.control.EmulatorController/setPhysicalModel",
                              pm.data, pm.len);
    free(pv.data);
    free(pm.data);
    return ok;
}

static bool grpc_set_vm_state(int port, const char *token, uint32_t state) {
    pb_writer vm = { 0 };
    pb_put_uint32(&vm, 1, state);
    bool ok = !vm.oom &&
              unary_grpc_call(port, token,
                              "/android.emulation.control.EmulatorController/setVmState",
                              vm.data, vm.len);
    free(vm.data);
    return ok;
}

bool mcode_android_grpc_shutdown_vm(int port, const char *token) {
    return grpc_set_vm_state(port, token, 5); /* VmRunState.SHUTDOWN = 5 */
}

bool mcode_android_grpc_terminate_vm(int port, const char *token) {
    return grpc_set_vm_state(port, token, 7); /* VmRunState.TERMINATE = 7 */
}
