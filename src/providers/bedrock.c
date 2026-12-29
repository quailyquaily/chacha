#include "openai_internal.h"
#include <mbedtls/base64.h>
#include <mbedtls/md.h>
#include <mbedtls/sha256.h>
#include <mbedtls/platform_util.h>
#include <time.h>

static void hex32(char out[65],const unsigned char in[32]) {
    static const char digits[]="0123456789abcdef";
    for (int i=0;i<32;i++) {
        out[2*i]=digits[in[i]>>4];
        out[2*i+1]=digits[in[i]&15];
    }
    out[64]=0;
}

static bool digest(char out[65],const char *s,size_t n) {
    unsigned char hash[32];
    if (mbedtls_sha256((const unsigned char *)s,n,hash,0)) return false;
    hex32(out,hash);
    return true;
}

// Encode the model ID as a single path segment. SigV4 escapes the wire path again.
static void escape(char *dst,const char *src,bool path) {
    for (const unsigned char *p=(const unsigned char *)src;*p;p++) {
        if (strchr("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-._~",*p) || (path && *p=='/'))
            *dst++=*p;
        else dst+=sprintf(dst,"%%%02X",*p);
    }
    *dst=0;
}

static bool sign(const chacha_client *cl,const char *date,const char *string,char out[65]) {
    unsigned char key[260], mac[32];
    size_t n=strlen(cl->secret)+4;
    if (n>sizeof(key)) return false;
    memcpy(key,"AWS4",4);
    memcpy(key+4,cl->secret,n-4);
    const char *parts[]={date,cl->region,"bedrock","aws4_request",string};
    bool ok=true;
    for (int i=0;i<5;i++) {
        if (mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),key,n,
                             (const unsigned char *)parts[i],strlen(parts[i]),mac)) {
            ok=false;
            break;
        }
        memcpy(key,mac,32);
        n=32;
    }
    if (ok) hex32(out,mac);
    mbedtls_platform_zeroize(key,sizeof(key));
    mbedtls_platform_zeroize(mac,sizeof(mac));
    return ok;
}

int cc_bedrock_send(call *c,const char *data,size_t len) {
    const chacha_client *cl=c->client;
    const char *model=c->req->model;
    if (strlen(model)>2048 || !strcmp(model,".") || !strcmp(model,".."))
        return cc_fail(c,CHACHA_CONFIG,"invalid Bedrock model");
    time_t now=time(NULL);
    struct tm tm;
    if (!gmtime_r(&now,&tm)) return cc_fail(c,CHACHA_CONFIG,"invalid clock");
    char stamp[96],date[40],scope[160],host[280];
    snprintf(date,sizeof(date),"%04d%02d%02d",tm.tm_year+1900,tm.tm_mon+1,tm.tm_mday);
    snprintf(stamp,sizeof(stamp),"%sT%02d%02d%02dZ",date,tm.tm_hour,tm.tm_min,tm.tm_sec);
    snprintf(scope,sizeof(scope),"%s/%s/bedrock/aws4_request",date,cl->region);
    if (cl->port==443) snprintf(host,sizeof(host),"%s",cl->host);
    else snprintf(host,sizeof(host),"%s:%d",cl->host,cl->port);
    const char *op=c->count ? "count-tokens":c->req->on_stream ? "invoke-with-response-stream":"invoke";
    char id[6145],path[10400],canonical_path[31200];
    escape(id,model,false);
    snprintf(path,sizeof(path),"%s/model/%s/%s",cl->path,id,op);
    escape(canonical_path,path,true);
    char *wrapped=NULL, *wire=NULL;
    int rc=-1;
    if (c->count) {
        size_t cap=len*2+128,written;
        wrapped=malloc(cap);
        if (!wrapped) goto memory;
        strcpy(wrapped,"{\"input\":{\"invokeModel\":{\"body\":\"");
        size_t start=strlen(wrapped);
        if (mbedtls_base64_encode((unsigned char *)wrapped+start,cap-start,&written,(const unsigned char *)data,len)) goto memory;
        strcpy(wrapped+start+written,"\"}}}");
        data=wrapped;
        len=strlen(data);
    }
    char payload[65],hash[65],sig[65],string[512];
    const char *names=*cl->token ? "content-type;host;x-amz-date;x-amz-security-token":"content-type;host;x-amz-date";
    size_t cap=len+49152;
    wire=malloc(cap);
    if (!wire) goto memory;
    if (!digest(payload,data,len)) goto signing;
    int n=snprintf(wire,cap,"POST\n%s\n\ncontent-type:application/json\nhost:%s\nx-amz-date:%s\n%s%s%s\n%s\n%s",
                   canonical_path,host,stamp,*cl->token ? "x-amz-security-token:":"",cl->token,*cl->token ? "\n":"",names,payload);
    if (n<0 || (size_t)n>=cap || !digest(hash,wire,n)) goto signing;
    snprintf(string,sizeof(string),"AWS4-HMAC-SHA256\n%s\n%s\n%s",stamp,scope,hash);
    if (!sign(cl,date,string,sig)) goto signing;
    n=snprintf(wire,cap,"POST %s HTTP/1.1\r\nHost: %s\r\nContent-Type: application/json\r\n"
               "X-Amz-Date: %s\r\n%s%s%sAuthorization: AWS4-HMAC-SHA256 Credential=%s/%s, SignedHeaders=%s, Signature=%s\r\n"
               "Accept: %s\r\nConnection: close\r\nContent-Length: %zu\r\n\r\n",
               path,host,stamp,*cl->token ? "X-Amz-Security-Token: ":"",cl->token,*cl->token ? "\r\n":"",
               cl->access,scope,names,sig,c->req->on_stream ? "application/vnd.amazon.eventstream":"application/json",len);
    if (n<0 || (size_t)n+len>=cap) goto signing;
    memcpy(wire+n,data,len+1);
    rc=cl->exchange(c,wire,n+len);
    goto out;
signing:
    cc_fail(c,CHACHA_CONFIG,"Bedrock request signing failed");
    goto out;
memory:
    cc_fail(c,CHACHA_MEMORY,"Bedrock request allocation failed");
out:
    free(wire);
    free(wrapped);
    return rc;
}

static uint32_t be32(const unsigned char *p) {
    return ((uint32_t)p[0]<<24) | ((uint32_t)p[1]<<16) | ((uint32_t)p[2]<<8) | p[3];
}

static uint32_t crc32(const unsigned char *p,size_t len) {
    uint32_t crc=UINT32_MAX;
    while (len--) {
        crc^=*p++;
        for (int i=0;i<8;i++) crc=(crc>>1) ^ (crc&1 ? 0xedb88320U:0);
    }
    return ~crc;
}

static int frame(call *c,const unsigned char *p,size_t n) {
    size_t end=12+be32(p+4);
    if (end>n-4 || crc32(p,n-4)!=be32(p+n-4)) goto invalid;
    bool chunk=false,event=false;
    for (size_t i=12;i<end;) {
        size_t k=p[i++];
        if (i+k+3>end || p[i+k]!=7) goto invalid;
        const unsigned char *key=p+i;
        i+=k+1;
        size_t len=p[i]*256+p[i+1];
        i+=2;
        if (len>end-i) goto invalid;
        if (k==13 && !memcmp(key,":message-type",13)) event=len==5 && !memcmp(p+i,"event",5);
        if (k==11 && !memcmp(key,":event-type",11)) chunk=len==5 && !memcmp(p+i,"chunk",5);
        i+=len;
    }
    if (!event || !chunk) return cc_fail(c,CHACHA_PROTOCOL,"Bedrock stream exception or unexpected event");
    yyjson_doc *doc=yyjson_read((const char *)p+end,n-4-end,0);
    yyjson_val *value=yyjson_obj_get(yyjson_doc_get_root(doc),"bytes");
    const unsigned char *encoded=(const unsigned char *)yyjson_get_str(value);
    size_t len=yyjson_get_len(value);
    buffer decoded={.data=malloc(len+1),.cap=len+1};
    if (!decoded.data) {
        yyjson_doc_free(doc);
        return cc_fail(c,CHACHA_MEMORY,"Bedrock chunk allocation failed");
    }
    int rc;
    if (!encoded || mbedtls_base64_decode((unsigned char *)decoded.data,len,&decoded.len,encoded,len))
        rc=cc_fail(c,CHACHA_PROTOCOL,"invalid Bedrock chunk");
    else rc=cc_parse(c,&decoded);
    free(decoded.data);
    yyjson_doc_free(doc);
    return rc;
invalid:
    return cc_fail(c,CHACHA_PROTOCOL,"invalid Bedrock event frame");
}

int cc_bedrock_stream(call *c,const char *data,size_t len) {
    buffer *b=&c->frame;
    while (len) {
        size_t target=b->len<12 ? 12:be32((unsigned char *)b->data);
        size_t take=target-b->len;
        if (take>len) take=len;
        if (cc_append(c,b,data,take,16777216)) return -1;
        data+=take;
        len-=take;
        if (b->len<target) break;
        const unsigned char *p=(const unsigned char *)b->data;
        if (target==12) {
            if (be32(p)<16 || be32(p)>16777216 || crc32(p,8)!=be32(p+8))
                return cc_fail(c,CHACHA_PROTOCOL,"invalid Bedrock event prelude");
        } else {
            if (frame(c,p,target)) return -1;
            b->len=0;
            if (c->done) return cc_finish(c);
        }
    }
    return 0;
}
