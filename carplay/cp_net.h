#ifndef CP_NET_H
#define CP_NET_H

#include <arpa/inet.h>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

static inline int cp_resolve_addr(const char *host, uint16_t port,
                                  struct sockaddr_storage *out, socklen_t *outlen) {
    if (!host || !out || !outlen) return -1;
    char portbuf[16];
    snprintf(portbuf, sizeof portbuf, "%u", (unsigned)port);
    struct addrinfo hints, *res = NULL;
    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICHOST;
    if (getaddrinfo(host, portbuf, &hints, &res) != 0 || !res) {
        hints.ai_flags = 0;
        if (getaddrinfo(host, portbuf, &hints, &res) != 0 || !res) return -1;
    }
    memset(out, 0, sizeof *out);
    memcpy(out, res->ai_addr, res->ai_addrlen);
    *outlen = (socklen_t)res->ai_addrlen;
    freeaddrinfo(res);
    return 0;
}

static inline int cp_tcp_connect(const char *host, uint16_t port, int timeout_sec) {
    struct sockaddr_storage ss;
    socklen_t sl = 0;
    if (cp_resolve_addr(host, port, &ss, &sl) != 0) return -1;
    int fd = socket(ss.ss_family, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    if (timeout_sec > 0) {
        struct timeval tv = { timeout_sec, 0 };
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    if (connect(fd, (struct sockaddr *)&ss, sl) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static inline int cp_udp_connect(const char *host, uint16_t port) {
    struct sockaddr_storage ss;
    socklen_t sl = 0;
    if (cp_resolve_addr(host, port, &ss, &sl) != 0) return -1;
    int fd = socket(ss.ss_family, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&ss, sl) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static inline int cp_udp_bind_dual(uint16_t *out_port) {
    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd >= 0) {
        int zero = 0;
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof a6);
        a6.sin6_family = AF_INET6;
        a6.sin6_addr = in6addr_any;
        if (bind(fd, (struct sockaddr *)&a6, sizeof a6) == 0) {
            socklen_t l = sizeof a6;
            getsockname(fd, (struct sockaddr *)&a6, &l);
            if (out_port) *out_port = ntohs(a6.sin6_port);
            return fd;
        }
        close(fd);
    }
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    struct sockaddr_in a4;
    memset(&a4, 0, sizeof a4);
    a4.sin_family = AF_INET;
    a4.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(fd, (struct sockaddr *)&a4, sizeof a4) != 0) { close(fd); return -1; }
    socklen_t l = sizeof a4;
    getsockname(fd, (struct sockaddr *)&a4, &l);
    if (out_port) *out_port = ntohs(a4.sin_port);
    return fd;
}

static inline int cp_tcp_listen_dual(uint16_t port) {
    int one = 1, zero = 0;
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd >= 0) {
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
        struct sockaddr_in6 a6;
        memset(&a6, 0, sizeof a6);
        a6.sin6_family = AF_INET6;
        a6.sin6_addr = in6addr_any;
        a6.sin6_port = htons(port);
        if (bind(fd, (struct sockaddr *)&a6, sizeof a6) == 0 && listen(fd, 4) == 0) {
            return fd;
        }
        close(fd);
    }
    fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in a4;
    memset(&a4, 0, sizeof a4);
    a4.sin_family = AF_INET;
    a4.sin_addr.s_addr = htonl(INADDR_ANY);
    a4.sin_port = htons(port);
    if (bind(fd, (struct sockaddr *)&a4, sizeof a4) != 0 || listen(fd, 4) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static inline void cp_uri_host(const char *host, char *out, size_t cap) {
    if (!host || !out || cap < 4) return;
    if (strchr(host, ':')) {
        const char *pct = strchr(host, '%');
        size_t len = pct ? (size_t)(pct - host) : strlen(host);
        if (len + 3 > cap) len = cap - 3;
        out[0] = '[';
        memcpy(out + 1, host, len);
        out[1 + len] = ']';
        out[2 + len] = '\0';
    } else {
        snprintf(out, cap, "%s", host);
    }
}

#endif
