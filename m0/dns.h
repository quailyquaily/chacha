// M0: one IPv4 resolver, one bounded UDP query. No search suffixes or TCP fallback.
static unsigned u16(const unsigned char *p) {
    return (unsigned)p[0] * 256 + p[1];
}

static void resolve(const char *host, struct in_addr *addr) {
    if (inet_pton(AF_INET, host, addr) == 1) return;
    if (!strcmp(host, "localhost")) {
        addr->s_addr = htonl(INADDR_LOOPBACK);
        return;
    }
    struct sockaddr_in ns = {.sin_family = AF_INET, .sin_port = htons(53)};
    if (getenv("DNS_PORT")) {
        ns.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        ns.sin_port = htons(atoi(getenv("DNS_PORT")));
    } else {
        FILE *fp = fopen("/etc/resolv.conf", "r");
        if (!fp) fail("resolv.conf");
        char line[512], ip[64];
        while (fgets(line, sizeof(line), fp)) {
            if (sscanf(line, " nameserver %63s", ip) == 1 &&
                inet_pton(AF_INET, ip, &ns.sin_addr) == 1) break;
        }
        fclose(fp);
        if (!ns.sin_addr.s_addr) fail("no IPv4 resolver");
    }
    unsigned char q[272] = {[2]=1, [5]=1}, response[512];
    size_t used;
    if (mbedtls_hardware_poll(NULL, q, 2, &used)) fail("random");
    if (strlen(host) > 253) fail("name too long");
    size_t len = 12;
    for (const char *s = host; *s;) {
        size_t n = strcspn(s, ".");
        if (!n || n > 63) fail("label");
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
        send(sock, q, len, 0) != (ssize_t)len) fail("send");
    wait_io(sock, POLLIN);
    ssize_t size = recv(sock, response, sizeof(response), 0);
    close(sock);
    if (size < (ssize_t)len || u16(response) != u16(q) ||
        (u16(response+2) & 0xfa0f) != 0x8000 || u16(response+4) != 1 ||
        memcmp(response+12, q+12, len-12)) fail("invalid or unsuccessful response");
    const unsigned char *p = response + len, *end = response + size;
    for (unsigned i = 0; i < u16(response+6); i++) {
        while (p < end && *p && *p < 64) {
            if (end - p <= *p) fail("truncated label");
            p += 1 + *p;
        }
        if (p == end || (*p && *p < 192) || end-p < 12) fail("invalid name");
        p += *p ? 2 : 1;
        unsigned n = u16(p+8);
        if (end - p < 10 + n) fail("truncated record");
        if (u16(p) == 1 && u16(p+2) == 1 && n == 4) {
            memcpy(addr, p+10, 4);
            return;
        }
        p += 10 + n;
    }
    fail("no IPv4 address");
}
