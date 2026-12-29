#include "services.h"
#include <strings.h>
#include <errno.h>

static int protocol(call *c, const char *msg) {
    return cc_fail(c, CHACHA_PROTOCOL, msg);
}

static int complete(call *c) {
    c->http.state = COMPLETE;
    return c->service ? svc_finish(c->service):cc_finish(c);
}

static int header(call *c, char *line) {
    typeof(c->http) *h = &c->http;
    if (h->state == STATUS) {
        if ((strncmp(line, "HTTP/1.1 ", 9) && strncmp(line, "HTTP/1.0 ", 9)) ||
            strspn(line+9, "0123456789") != 3 || (line[12] && line[12] != ' '))
            return protocol(c, "invalid HTTP status");
        c->err->http_status = atoi(line+9);
        h->state = HEADERS;
        return 0;
    }
    if (h->state == CHUNK_SIZE) {
        char *end;
        errno = 0;
        size_t digits = strspn(line, "0123456789abcdefABCDEF");
        unsigned long n = strtoul(line, &end, 16);
        if (!digits || end != line+digits || errno || (*end && *end != ';'))
            return protocol(c, "invalid chunk size");
        h->left = n;
        h->state = n ? CHUNK_DATA : TRAILERS;
        return 0;
    }
    if (!*line) {
        if (h->state == TRAILERS) return complete(c);
        if (h->chunked && h->has_length) return protocol(c, "ambiguous HTTP length");
        if (h->chunked) h->state = CHUNK_SIZE;
        else if (!h->has_length) h->state = UNTIL_CLOSE;
        else if (!h->left) return complete(c);
        else h->state = FIXED;
        return 0;
    }
    char *v = strchr(line, ':');
    if (!v || v == line || strcspn(line, " \t") < (size_t)(v-line))
        return protocol(c, "invalid HTTP header");
    if (h->state == TRAILERS) return 0;
    *v++ = 0;
    v += strspn(v, " \t");
    size_t len = strlen(v);
    while (len && (v[len-1] == ' ' || v[len-1] == '\t')) v[--len] = 0;
    if (c->service) {
        if (!strcasecmp(line,"Content-Type")) snprintf(c->service->mime,sizeof(c->service->mime),"%s",v);
        if (!strcasecmp(line,"X-Api-Status-Code") && !strcmp(c->service->provider,"doubao_speech")) {
            if (len!=8 || strspn(v,"0123456789")!=8 || c->service->out->task_status)
                return protocol(c,"invalid audio task status");
            c->service->out->task_status=atoi(v);
        }
    }
    if (c->responses && !c->count && !c->models && !strcasecmp(line,"Content-Type") &&
        !strncasecmp(v,"text/event-stream",17) && (!v[17] || v[17]==';' || v[17]==' '))
        c->event_stream=true;
    if (!strcasecmp(line, "Content-Length")) {
        errno = 0;
        if (h->has_length || !len || strspn(v, "0123456789") != len)
            return protocol(c, "invalid Content-Length");
        h->left = strtoul(v, NULL, 10);
        if (errno) return protocol(c, "Content-Length overflow");
        h->has_length = true;
    } else if (!strcasecmp(line, "Transfer-Encoding")) {
        if (h->chunked || strcasecmp(v, "chunked")) return protocol(c, "unsupported transfer encoding");
        h->chunked = true;
    } else if (!strcasecmp(line, "Content-Encoding") && strcasecmp(v, "identity")) {
        return protocol(c, "unsupported content encoding");
    }
    return 0;
}

int http_feed(call *c, const char *data, size_t n) {
    typeof(c->http) *h = &c->http;
    while (n) {
        if (h->state == COMPLETE) return 1;
        if (h->state == FIXED || h->state == CHUNK_DATA || h->state == UNTIL_CLOSE) {
            size_t count = h->state == UNTIL_CLOSE || n < h->left ? n : h->left;
            if (count > 64*1024*1024 - h->received) return protocol(c, "response too large");
            h->received += count;
            int rc = c->service ? svc_feed(c->service,data,count):cc_body(c,data,count);
            if (rc) return rc;
            data += count;
            n -= count;
            if (h->state != UNTIL_CLOSE && !(h->left -= count)) {
                if (h->state == FIXED) return complete(c);
                h->state = CHUNK_CR;
            }
            continue;
        }
        char ch = *data++;
        --n;
        if (h->state == CHUNK_CR || h->state == CHUNK_LF) {
            if (ch != (h->state == CHUNK_CR ? '\r' : '\n')) return protocol(c, "invalid chunk delimiter");
            h->state = h->state == CHUNK_CR ? CHUNK_LF : CHUNK_SIZE;
            continue;
        }
        if (h->state != CHUNK_SIZE && ++h->header_size > 65536)
            return protocol(c, "HTTP headers too large");
        if (!ch || h->len >= sizeof(h->line)-1) return protocol(c, "invalid HTTP line");
        if (ch != '\n') {
            h->line[h->len++] = ch;
            continue;
        }
        if (!h->len || h->line[h->len-1] != '\r') return protocol(c, "missing CRLF");
        h->line[h->len-1] = 0;
        h->len = 0;
        if (strchr(h->line, '\r')) return protocol(c, "unexpected CR");
        int rc = header(c, h->line);
        if (rc) return rc;
    }
    return 0;
}

int http_eof(call *c) {
    if (c->http.state == COMPLETE) return 1;
    if (c->http.state == UNTIL_CLOSE) return complete(c);
    return protocol(c, "truncated HTTP response");
}
