#ifndef APP_NET_SAFETY_H
#define APP_NET_SAFETY_H

#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

static bool net_ip4_is_blocked(uint32_t ip) {
    unsigned a = (ip >> 24) & 0xffu;
    unsigned b = (ip >> 16) & 0xffu;
    if (a == 0u) return true;                           /* 0.0.0.0/8 */
    if (a == 10u) return true;                          /* 10.0.0.0/8 */
    if (a == 100u && (b >= 64u && b <= 127u)) return true; /* 100.64.0.0/10 CGNAT */
    if (a == 127u) return true;                         /* 127.0.0.0/8 loopback */
    if (a == 169u && b == 254u) return true;            /* 169.254.0.0/16 link-local / metadata */
    if (a == 172u && (b >= 16u && b <= 31u)) return true;  /* 172.16.0.0/12 */
    if (a == 192u && b == 168u) return true;            /* 192.168.0.0/16 */
    if (a >= 224u) return true;                         /* multicast / reserved / broadcast */
    return false;
}

static bool net_ip6_is_blocked(const uint8_t b[16]) {
    bool all_zero = true;
    for (int i = 0; i < 15; ++i) {
        if (b[i] != 0) { all_zero = false; break; }
    }
    if (all_zero && (b[15] == 0 || b[15] == 1)) return true; /* :: and ::1 */
    if ((b[0] & 0xfeu) == 0xfcu) return true;                /* fc00::/7 ULA */
    if (b[0] == 0xfeu && (b[1] & 0xc0u) == 0x80u) return true; /* fe80::/10 link-local */
    if (b[0] == 0xffu) return true;                          /* ff00::/8 multicast */
    /* IPv4-mapped ::ffff:a.b.c.d */
    bool v4_mapped = true;
    for (int i = 0; i < 10; ++i) {
        if (b[i] != 0) { v4_mapped = false; break; }
    }
    if (v4_mapped && b[10] == 0xffu && b[11] == 0xffu) {
        uint32_t v4 = ((uint32_t)b[12] << 24) | ((uint32_t)b[13] << 16) |
                      ((uint32_t)b[14] << 8) | (uint32_t)b[15];
        return net_ip4_is_blocked(v4);
    }
    return false;
}

static bool net_str_ends_ci(const char *s, size_t len, const char *suf) {
    size_t slen = strlen(suf);
    if (len < slen) return false;
    for (size_t i = 0; i < slen; ++i) {
        if (tolower((unsigned char)s[len - slen + i]) != tolower((unsigned char)suf[i])) {
            return false;
        }
    }
    return true;
}

static bool net_str_eq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

/* Parse strict dotted-quad IPv4 (no leading zeros / octal tricks). */
static bool net_parse_ipv4_literal(const char *s, uint32_t *out_ip) {
    unsigned parts[4] = { 0 };
    const char *p = s;
    for (int i = 0; i < 4; ++i) {
        if (!isdigit((unsigned char)*p)) return false;
        unsigned val = 0;
        int digits = 0;
        while (isdigit((unsigned char)*p)) {
            if (digits > 0 && val == 0) return false; /* reject octal/leading-zero */
            val = val * 10u + (unsigned)(*p - '0');
            if (val > 255u) return false;
            ++digits;
            ++p;
        }
        parts[i] = val;
        if (i < 3) {
            if (*p != '.') return false;
            ++p;
        }
    }
    if (*p != '\0') return false;
    *out_ip = ((uint32_t)parts[0] << 24) | ((uint32_t)parts[1] << 16) |
              ((uint32_t)parts[2] << 8) | (uint32_t)parts[3];
    return true;
}

/* Reject non-standard numeric/hex/octal IPv4 shorthand hosts (e.g. 2130706433, 0x7f000001, 0177.0.0.1). */
static bool net_looks_like_numeric_host(const char *s) {
    if (!s || !s[0]) return true;
    const char *p = s;
    bool all_num_or_hex = true;
    while (*p) {
        unsigned char c = (unsigned char)*p;
        if (!(isdigit(c) || c == '.' || c == 'x' || c == 'X' ||
              (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) {
            all_num_or_hex = false;
            break;
        }
        ++p;
    }
    if (!all_num_or_hex) return false;
    /* A dotted label with pure hex/digits might still be a valid TLD-less numeric IP;
     * real public DNS names have an alphabetic TLD (never all digits/0x...). */
    const char *last_dot = strrchr(s, '.');
    const char *tld = last_dot ? last_dot + 1 : s;
    if (!tld[0]) return true;
    if (tld[0] == '0' && (tld[1] == 'x' || tld[1] == 'X')) return true;
    for (const char *q = tld; *q; ++q) {
        if (!isdigit((unsigned char)*q)) return false;
    }
    return true;
}

static bool app_host_is_public_network(const char *raw_host) {
    if (!raw_host || !raw_host[0]) return false;
    char host[256];
    const char *start = raw_host;
    size_t len = strlen(start);
    if (len >= 2 && start[0] == '[' && start[len - 1] == ']') {
        start++;
        len -= 2;
    }
    while (len > 0 && start[len - 1] == '.') --len;
    if (len == 0 || len >= sizeof host) return false;
    memcpy(host, start, len);
    host[len] = '\0';

    if (net_str_eq_ci(host, "localhost") ||
        net_str_ends_ci(host, len, ".localhost") ||
        net_str_ends_ci(host, len, ".local") ||
        net_str_ends_ci(host, len, ".internal")) {
        return false;
    }

    uint32_t v4 = 0;
    if (net_parse_ipv4_literal(host, &v4)) {
        return !net_ip4_is_blocked(v4);
    }
    if (net_looks_like_numeric_host(host)) {
        return false;
    }

#ifdef _WIN32
    /* On Windows without Winsock init, block IPv6 literals targeting local/private prefixes. */
    if (strchr(host, ':') != NULL) {
        if (strcmp(host, "::") == 0 || strcmp(host, "::1") == 0) return false;
        char c0 = (char)tolower((unsigned char)host[0]);
        char c1 = (char)tolower((unsigned char)host[1]);
        char c2 = (char)tolower((unsigned char)host[2]);
        if ((c0 == 'f' && (c1 == 'c' || c1 == 'd' || c1 == 'f')) ||
            (c0 == 'f' && c1 == 'e' && (c2 == '8' || c2 == '9' || c2 == 'a' || c2 == 'b')) ||
            strncmp(host, "::ffff:", 7) == 0 || strncmp(host, "::FFFF:", 7) == 0 ||
            strncmp(host, "0:0:0:0:0:0:0:", 14) == 0) {
            return false;
        }
    }
    return true;
#else
    struct in6_addr a6;
    if (inet_pton(AF_INET6, host, &a6) == 1) {
        return !net_ip6_is_blocked(a6.s6_addr);
    }
    if (strchr(host, ':') != NULL) {
        return false;
    }
    struct addrinfo hints;
    memset(&hints, 0, sizeof hints);
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_family = AF_UNSPEC;
    struct addrinfo *res = NULL;
    if (getaddrinfo(host, NULL, &hints, &res) != 0 || !res) {
        return false;
    }
    bool ok = false;
    for (struct addrinfo *ai = res; ai; ai = ai->ai_next) {
        if (ai->ai_family == AF_INET) {
            const struct sockaddr_in *sin = (const struct sockaddr_in *)ai->ai_addr;
            uint32_t ip = ntohl(sin->sin_addr.s_addr);
            if (net_ip4_is_blocked(ip)) {
                freeaddrinfo(res);
                return false;
            }
            ok = true;
        } else if (ai->ai_family == AF_INET6) {
            const struct sockaddr_in6 *sin6 = (const struct sockaddr_in6 *)ai->ai_addr;
            if (net_ip6_is_blocked(sin6->sin6_addr.s6_addr)) {
                freeaddrinfo(res);
                return false;
            }
            ok = true;
        }
    }
    freeaddrinfo(res);
    return ok;
#endif
}

static bool net_has_prefix_ci(const char *s, const char *pre) {
    while (*pre) {
        if (tolower((unsigned char)*s) != tolower((unsigned char)*pre)) return false;
        ++s;
        ++pre;
    }
    return true;
}

static bool app_url_is_public_http(const char *url) {
    if (!url || !url[0]) return false;
    const char *p = NULL;
    if (net_has_prefix_ci(url, "https://")) p = url + 8;
    else if (net_has_prefix_ci(url, "http://")) p = url + 7;
    else return false;

    const char *end = p;
    while (*end && *end != '/' && *end != '?' && *end != '#') ++end;
    /* Strip optional userinfo@ */
    const char *at = NULL;
    for (const char *q = p; q < end; ++q) {
        if (*q == '@') at = q;
    }
    if (at) p = at + 1;
    if (p >= end) return false;

    const char *host_end = end;
    if (*p == '[') {
        const char *rb = memchr(p, ']', (size_t)(end - p));
        if (!rb) return false;
        host_end = rb + 1;
    } else {
        const char *colon = memchr(p, ':', (size_t)(end - p));
        if (colon) host_end = colon;
    }
    size_t hlen = (size_t)(host_end - p);
    if (hlen == 0 || hlen >= 256) return false;
    char host[256];
    memcpy(host, p, hlen);
    host[hlen] = '\0';
    return app_host_is_public_network(host);
}

static bool app_http_header_value_safe(const char *s) {
    if (!s) return true;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p < 0x20 || *p == 0x7f) return false;
    }
    return true;
}

static bool app_http_token_safe(const char *s) {
    if (!s || !s[0]) return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        if (*p < 0x21 || *p >= 0x7f || *p == '"' || *p == '\\') return false;
    }
    return true;
}

#endif
