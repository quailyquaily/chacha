#include "services.h"
#include <arpa/inet.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/ssl.h>
#include <psa/crypto.h>

int mbedtls_hardware_poll(void *ctx, unsigned char *out, size_t len, size_t *used) {
    (void)ctx;
    *used = 0;
    while (*used < len) {
        ssize_t n = getrandom(out + *used, len - *used, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return MBEDTLS_ERR_ENTROPY_SOURCE_FAILED;
        *used += n;
    }
    return 0;
}


static int wait_io(call *c, int fd, short events) {
    int cancel = c->req->cancel_fd ? *c->req->cancel_fd : -1;
    struct pollfd p[] = {{fd, events, 0}, {cancel, POLLIN, 0}};
    for (;;) {
        long left = c->deadline - cc_now();
        if (left <= 0) return cc_fail(c, CHACHA_TIMEOUT, "request timed out");
        int rc = poll(p, 2, (int)left);
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) return cc_fail(c, CHACHA_NETWORK, "poll failed");
        if (p[1].revents) return cc_fail(c, CHACHA_CANCELLED, "request cancelled");
        if (p[0].revents) return 0;
    }
}

// one IPv4 resolver, one bounded UDP query. No search suffixes or TCP fallback.
static unsigned u16(const unsigned char *p) {
    return (unsigned)p[0] * 256 + p[1];
}

static int resolve(call *c, const char *host, struct in_addr *addr) {
    if (inet_pton(AF_INET, host, addr) == 1) return 0;
    if (!strcmp(host, "localhost")) {
        addr->s_addr = htonl(INADDR_LOOPBACK);
        return 0;
    }
    struct sockaddr_in ns = {.sin_family = AF_INET, .sin_port = htons(53)};
    {
        FILE *fp = fopen("/etc/resolv.conf", "r");
        if (!fp) return cc_fail(c, CHACHA_NETWORK, "resolv.conf");
        char line[512], ip[64];
        while (fgets(line, sizeof(line), fp)) {
            if (sscanf(line, " nameserver %63s", ip) == 1 &&
                inet_pton(AF_INET, ip, &ns.sin_addr) == 1) break;
        }
        fclose(fp);
        if (!ns.sin_addr.s_addr) return cc_fail(c, CHACHA_NETWORK, "no IPv4 resolver");
    }
    unsigned char q[272] = {[2]=1, [5]=1}, response[512];
    size_t used;
    if (mbedtls_hardware_poll(NULL, q, 2, &used)) return cc_fail(c, CHACHA_NETWORK, "random");
    if (strlen(host) > 253) return cc_fail(c, CHACHA_NETWORK, "name too long");
    size_t len = 12;
    for (const char *s = host; *s;) {
        size_t n = strcspn(s, ".");
        if (!n || n > 63) return cc_fail(c, CHACHA_NETWORK, "label");
        q[len++] = n;
        memcpy(q + len, s, n);
        len += n;
        s += n;
        if (*s) ++s;
    }
    q[len+2] = q[len+4] = 1;
    len += 5;
    int sock = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK, 0);
    if (sock < 0 || connect(sock, (struct sockaddr *)&ns, sizeof(ns)) ||
        send(sock, q, len, 0) != (ssize_t)len) {
        if (sock >= 0) close(sock);
        return cc_fail(c, CHACHA_NETWORK, "DNS query failed");
    }
    if (wait_io(c, sock, POLLIN)) {
        close(sock);
        return -1;
    }
    ssize_t size = recv(sock, response, sizeof(response), 0);
    close(sock);
    if (size < (ssize_t)len || u16(response) != u16(q) ||
        (u16(response+2) & 0xfa0f) != 0x8000 || u16(response+4) != 1 ||
        memcmp(response+12, q+12, len-12)) return cc_fail(c, CHACHA_NETWORK, "invalid or unsuccessful response");
    const unsigned char *p = response + len, *end = response + size;
    for (unsigned i = 0; i < u16(response+6); i++) {
        while (p < end && *p && *p < 64) {
            if (end - p <= *p) return cc_fail(c, CHACHA_NETWORK, "truncated label");
            p += 1 + *p;
        }
        if (p == end || (*p && *p < 192) || end-p < 12) return cc_fail(c, CHACHA_NETWORK, "invalid name");
        p += *p ? 2 : 1;
        unsigned n = u16(p+8);
        if (end - p < 10 + n) return cc_fail(c, CHACHA_NETWORK, "truncated record");
        if (u16(p) == 1 && u16(p+2) == 1 && n == 4) {
            memcpy(addr, p+10, 4);
            return 0;
        }
        p += 10 + n;
    }
    return cc_fail(c, CHACHA_NETWORK, "no IPv4 address");
}

static int send_tls(void *ctx, const unsigned char *buf, size_t n) {
    int fd = *(int *)ctx;
    ssize_t r = send(fd, buf, n, MSG_NOSIGNAL);
    if (r < 0 && (errno == EAGAIN || errno == EINTR)) return MBEDTLS_ERR_SSL_WANT_WRITE;
    return r > 0 ? (int)r : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int recv_tls(void *ctx, unsigned char *buf, size_t n) {
    int fd = *(int *)ctx;
    ssize_t r = recv(fd, buf, n, 0);
    if (r < 0 && (errno == EAGAIN || errno == EINTR)) return MBEDTLS_ERR_SSL_WANT_READ;
    return r >= 0 ? (int)r : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int tls_error(call *c, int rc) {
    c->err->code = CHACHA_TLS;
    mbedtls_strerror(rc, c->err->message, sizeof(c->err->message));
    return -1;
}

int cc_tls_io(call *c,int fd,void *tls,void *buf,size_t len,bool write) {
    while (!cc_check(c)) {
        int rc=write ? mbedtls_ssl_write(tls,buf,len):mbedtls_ssl_read(tls,buf,len);
        if (rc==MBEDTLS_ERR_SSL_WANT_READ || rc==MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (wait_io(c,fd,rc==MBEDTLS_ERR_SSL_WANT_READ ? POLLIN:POLLOUT)) return -1;
        } else if (rc<=0) return cc_fail(c,CHACHA_NETWORK,"WebSocket connection closed");
        else return rc;
    }
    return -1;
}

static int transfer(call *c, int fd, mbedtls_ssl_context *ssl, const char *wire, size_t len) {
    unsigned char buf[8192];
    enum { HANDSHAKE, WRITE, READ } stage = HANDSHAKE;
    mbedtls_ssl_set_bio(ssl, &fd, send_tls, recv_tls, NULL);
    while (!cc_check(c)) {
        int rc;
        if (stage == HANDSHAKE) rc = mbedtls_ssl_handshake(ssl);
        else if (stage == WRITE) rc = mbedtls_ssl_write(ssl, (const unsigned char *)wire, len);
        else rc = mbedtls_ssl_read(ssl, buf, sizeof(buf));
        if (rc == MBEDTLS_ERR_SSL_WANT_READ || rc == MBEDTLS_ERR_SSL_WANT_WRITE) {
            if (wait_io(c, fd, rc == MBEDTLS_ERR_SSL_WANT_READ ? POLLIN : POLLOUT)) return -1;
            continue;
        }
        if (stage == READ && rc == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY) return http_eof(c);
        if (rc < 0) return tls_error(c, rc);
        if (stage == HANDSHAKE) {
            if (mbedtls_ssl_get_verify_result(ssl)) return cc_fail(c, CHACHA_TLS, "untrusted peer");
            if (c->service && c->service->websocket) return svc_ws(c->service,fd,ssl);
            stage = WRITE;
        } else if (stage == WRITE) {
            if (!rc) return cc_fail(c, CHACHA_NETWORK, "zero write");
            wire += rc;
            len -= rc;
            if (!len && c->service && c->service->multipart) {
                if (svc_next(c->service,(char *)buf,sizeof(buf),&len)) return -1;
                wire=(char *)buf;
            }
            if (!len) stage = READ;
        } else {
            if (!rc) return cc_fail(c, CHACHA_PROTOCOL, "TLS closed without complete response");
            int result = http_feed(c, (const char *)buf, rc);
            if (result) return result;
        }
    }
    return -1;
}

static int secure(call *c, int fd, const char *wire, size_t len) {
    mbedtls_x509_crt ca;
    mbedtls_ssl_context ssl;
    mbedtls_ssl_config conf;
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context rng;
    mbedtls_x509_crt_init(&ca);
    mbedtls_ssl_init(&ssl);
    mbedtls_ssl_config_init(&conf);
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&rng);
    int result = -1;
    int rc = mbedtls_x509_crt_parse_file(&ca, c->client->ca_file);
    if (rc || !ca.raw.p) {
        cc_fail(c, CHACHA_TLS, "cannot load complete CA bundle");
        goto cleanup;
    }
    if (psa_crypto_init() != PSA_SUCCESS) {
        cc_fail(c, CHACHA_TLS, "PSA initialization failed");
        goto cleanup;
    }
    rc = mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &entropy, NULL, 0);
    if (!rc) rc = mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                             MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT);
    if (!rc) {
        mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_ca_chain(&conf, &ca, NULL);
        mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &rng);
        rc = mbedtls_ssl_setup(&ssl, &conf);
    }
    if (!rc) rc = mbedtls_ssl_set_hostname(&ssl, c->client->host);
    if (rc) tls_error(c, rc);
    else result = transfer(c, fd, &ssl, wire, len);
cleanup:
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&conf);
    mbedtls_ctr_drbg_free(&rng);
    mbedtls_entropy_free(&entropy);
    mbedtls_x509_crt_free(&ca);
    return result;
}

int cc_https(call *c, const char *wire, size_t len) {
    struct sockaddr_in peer = {.sin_family=AF_INET, .sin_port=htons(c->client->port)};
    if (resolve(c, c->client->host, &peer.sin_addr) || cc_check(c)) return -1;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) return cc_fail(c, CHACHA_NETWORK, "socket failed");
    int result = -1;
    if (connect(fd, (struct sockaddr *)&peer, sizeof(peer))) {
        int err = 0;
        socklen_t size = sizeof(err);
        if (errno != EINPROGRESS) goto failed;
        if (wait_io(c, fd, POLLOUT)) goto out;
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &size) || err) goto failed;
    }
    result = secure(c, fd, wire, len);
    goto out;
failed:
    cc_fail(c, CHACHA_NETWORK, "connection failed");
out:
    close(fd);
    return result;
}
