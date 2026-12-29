// Linux M0 probe. One request per process, IPv4, HTTP/1.1 only.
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

static long deadline;
static int short_io;
static int cancel_fd = -1, fd = -1;
static const char *phase;
static mbedtls_ssl_context ssl;

static void fail(const char *reason) {
    fprintf(stderr, "%s: %s\n", phase, reason);
    exit(1);
}

static long now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts)) fail("clock");
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void wait_io(int sock, short events) {
    struct pollfd p[] = {{sock, events, 0}, {cancel_fd, POLLIN, 0}};
    for (;;) {
        long left = deadline - now_ms();
        if (left <= 0) fail("timeout");
        int ret = poll(p, 2, (int)left);
        if (ret < 0 && errno == EINTR) continue;
        if (ret < 0) fail("poll");
        if (!ret) fail("timeout");
        if (p[1].revents) fail("cancelled");
        if (p[0].revents) return;
    }
}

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

#include "dns.h"

static int send_tls(void *ctx, const unsigned char *buf, size_t n) {
    (void)ctx;
    ssize_t r = send(fd, buf, short_io && n > 19 ? 19 : n, MSG_NOSIGNAL);
    if (r < 0 && (errno == EAGAIN || errno == EINTR)) return MBEDTLS_ERR_SSL_WANT_WRITE;
    return r > 0 ? (int)r : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static int recv_tls(void *ctx, unsigned char *buf, size_t n) {
    (void)ctx;
    ssize_t r = recv(fd, buf, short_io && n > 23 ? 23 : n, 0);
    if (r < 0 && (errno == EAGAIN || errno == EINTR)) return MBEDTLS_ERR_SSL_WANT_READ;
    return r >= 0 ? (int)r : MBEDTLS_ERR_SSL_INTERNAL_ERROR;
}

static void check(int rc) {
    if (!rc) return;
    char msg[256];
    mbedtls_strerror(rc, msg, sizeof(msg));
    fprintf(stderr, "%s: %s (%d), verify=%08x\n", phase, msg, rc,
            (unsigned)mbedtls_ssl_get_verify_result(&ssl));
    exit(1);
}

static int retry(int rc) {
    if (rc == MBEDTLS_ERR_SSL_WANT_READ) wait_io(fd, POLLIN);
    else if (rc == MBEDTLS_ERR_SSL_WANT_WRITE) wait_io(fd, POLLOUT);
    else return 0;
    return 1;
}

static void request(const char *host, int head) {
    char buf[1024];
    int len = snprintf(buf, sizeof(buf), "%s / HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n",
                       head ? "HEAD" : "GET", host);
    if (len < 0 || (size_t)len >= sizeof(buf)) fail("host too long");
    phase = "write";
    for (int off = 0; off < len;) {
        int n = mbedtls_ssl_write(&ssl, (unsigned char *)buf + off, len - off);
        if (retry(n)) continue;
        if (n < 0) check(n);
        if (!n) fail("zero write");
        off += n;
    }
    phase = "read";
    // Preserve HTTP framing for the independent test decoder.
    for (;;) {
        if (now_ms() >= deadline) fail("timeout");
        int n = mbedtls_ssl_read(&ssl, (unsigned char *)buf, sizeof(buf));
        if (retry(n)) continue;
        if (n == MBEDTLS_ERR_SSL_PEER_CLOSE_NOTIFY || n == 0) return;
        if (n < 0) check(n);
        if (fwrite(buf, 1, n, stdout) != (size_t)n || fflush(stdout)) fail("stdout");
    }
}

int main(int argc, char **argv) {
    if (argc < 3 || argc > 4 || (argc == 4 && strcmp(argv[3], "HEAD"))) {
        fprintf(stderr, "usage: probe HOST PORT [HEAD]\n");
        return 2;
    }
    phase = "config";
    short_io = getenv("SHORT_IO") != NULL;
    const char *host = argv[1];
    int port = atoi(argv[2]);
    if (!*host || strspn(host, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789.-") != strlen(host)
        || port < 1 || port > 65535) fail("invalid address");
    int timeout = getenv("TIMEOUT_MS") ? atoi(getenv("TIMEOUT_MS")) : 10000;
    deadline = now_ms() + timeout;
    if (getenv("CANCEL_FD")) cancel_fd = atoi(getenv("CANCEL_FD"));
    phase = "dns";
    struct sockaddr_in peer = {.sin_family = AF_INET, .sin_port = htons(port)};
    resolve(host, &peer.sin_addr);
    phase = "connect";
    fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (fd < 0) fail("socket");
    if (connect(fd, (struct sockaddr *)&peer, sizeof(peer))) {
        if (errno != EINPROGRESS) fail("connect");
        wait_io(fd, POLLOUT);
        int err = 0;
        socklen_t size = sizeof(err);
        if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &size) || err) fail("connect failed");
    }
    phase = "trust";
    mbedtls_x509_crt ca;
    mbedtls_x509_crt_init(&ca);
    const char *path = getenv("SSL_CERT_FILE");
    int skipped = mbedtls_x509_crt_parse_file(&ca, path ? path : "/etc/ssl/certs/ca-certificates.crt");
    if (skipped < 0) check(skipped);
    if (!ca.raw.p) fail("empty trust store");
    if (skipped) fail("incomplete CA bundle");
    phase = "tls";
    mbedtls_entropy_context entropy;
    mbedtls_ctr_drbg_context rng;
    mbedtls_ssl_config conf;
    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&rng);
    mbedtls_ssl_config_init(&conf);
    mbedtls_ssl_init(&ssl);
    check(psa_crypto_init());
    check(mbedtls_ctr_drbg_seed(&rng, mbedtls_entropy_func, &entropy, NULL, 0));
    check(mbedtls_ssl_config_defaults(&conf, MBEDTLS_SSL_IS_CLIENT,
                                      MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT));
    mbedtls_ssl_conf_authmode(&conf, MBEDTLS_SSL_VERIFY_REQUIRED);
    mbedtls_ssl_conf_ca_chain(&conf, &ca, NULL);
    mbedtls_ssl_conf_rng(&conf, mbedtls_ctr_drbg_random, &rng);
    check(mbedtls_ssl_setup(&ssl, &conf));
    check(mbedtls_ssl_set_hostname(&ssl, host));
    mbedtls_ssl_set_bio(&ssl, NULL, send_tls, recv_tls, NULL);
    int rc;
    do { rc = mbedtls_ssl_handshake(&ssl); } while (retry(rc));
    check(rc);
    if (mbedtls_ssl_get_verify_result(&ssl)) fail("verification");
    fprintf(stderr, "%s verified\n", mbedtls_ssl_get_version(&ssl));
    request(host, argc == 4);
    close(fd);
    mbedtls_ssl_free(&ssl);
    mbedtls_ssl_config_free(&conf);
    mbedtls_x509_crt_free(&ca);
    mbedtls_ctr_drbg_free(&rng);
    mbedtls_entropy_free(&entropy);
    mbedtls_psa_crypto_free();
    return 0;
}
