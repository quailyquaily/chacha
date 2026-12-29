#include "services.h"
#include <mbedtls/base64.h>
#include <sys/random.h>


bool svc_safe(const char *id) {
    return id && *id && strlen(id)<512 && !strstr(id,"..") &&
        !id[strspn(id,"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_./:@")];
}

bool svc_unique(J *obj,unsigned depth) {
    if (!obj || depth>64) return false;
    size_t i,n;
    J *k,*v;
    if (yyjson_is_str(obj)) return strlen(yyjson_get_str(obj))==yyjson_get_len(obj);
    MEMBERS(obj) {
        if (!svc_unique(k,depth+1) || GET(obj,yyjson_get_str(k))!=v || !svc_unique(v,depth+1)) return false;
    }
    EACH(obj) if (!svc_unique(v,depth+1)) return false;
    return true;
}

bool svc_fields(service *s,V *target,J *obj) {
    size_t i,n;
    J *k,*v;
    MEMBERS(obj) if (!PUT(target,yyjson_get_str(k),COPY(v))) return false;
    return true;
}

V *svc_b64(D *d,const void *src,size_t len) {
    if (!len || len>LIMIT) return NULL;
    size_t cap=(len+2)/3*4+1,n;
    unsigned char *buf=malloc(cap);
    if (!buf) return NULL;
    V *v=mbedtls_base64_encode(buf,cap,&n,src,len) ? NULL:yyjson_mut_strncpy(d,(char *)buf,n);
    free(buf);
    return v;
}

unsigned char *svc_decode(const char *str,size_t *len) {
    size_t n=str ? strlen(str):0;
    if (!n || n%4 || n>LIMIT) return NULL;
    unsigned char *p=malloc(n);
    if (!p || mbedtls_base64_decode(p,n,len,(const unsigned char *)str,n) || !*len) {
        free(p);
        return NULL;
    }
    return p;
}

int svc_asset(service *s,const char *mime,const char *encoded,const char *url) {
    chacha_output *out=s->out;
    if (out->asset_count>=256) BAD("too many assets");
    chacha_asset *a=realloc(out->assets,(out->asset_count+1)*sizeof(*a));
    CHECK(a);
    out->assets=a;
    a+=out->asset_count++;
    *a=(chacha_asset){.mime_type=strdup(mime)};
    CHECK(a->mime_type);
    if (url && *url) CHECK((a->url=strdup(url)));
    if (encoded && *encoded) {
        a->data=svc_decode(encoded,&a->size);
        if (!a->data) BAD("invalid asset base64");
    } else if (s->audio.len) {
        a->size=s->audio.len;
        a->data=(unsigned char *)s->audio.data;
        s->audio=(buffer){0};
    } else if (!a->url) BAD("empty asset");
    return 0;
}

int svc_multipart(service *s,const char *field) {
    unsigned long long nonce[2];
    if (getrandom(nonce,sizeof(nonce),0)!=sizeof(nonce)) BAD("boundary generation failed");
    snprintf(s->boundary,sizeof(s->boundary),"chacha%016llx%016llx",nonce[0],nonce[1]);
    snprintf(s->content_type,sizeof(s->content_type),"multipart/form-data; boundary=%s",s->boundary);
    size_t i,n;
    V *k,*v;
    char buf[1024];
    yyjson_mut_obj_foreach(s->body,i,n,k,v) {
        const char *name=yyjson_mut_get_str(k);
        if (!svc_safe(name)) INVALID("invalid form name");
        int count=snprintf(buf,sizeof(buf),"--%s\r\nContent-Disposition: form-data; name=\"%s\"\r\n\r\n",s->boundary,name);
        if (cc_append(&s->c,&s->upload,buf,count,LIMIT)) return -1;
        char *json=yyjson_mut_is_str(v) ? NULL:yyjson_mut_val_write(v,0,NULL);
        const char *val=json ? json:yyjson_mut_get_str(v);
        CHECK(val);
        int rc=cc_append(&s->c,&s->upload,val,strlen(val),LIMIT);
        free(json);
        if (rc || cc_append(&s->c,&s->upload,"\r\n",2,LIMIT)) return -1;
    }
    n=s->job->file_count;
    CHECK((s->headers=calloc(n+1,sizeof(char *))));
    s->wire_size=s->upload.len;
    for (i=0;i<=n;i++) {
        if (i==n) snprintf(buf,sizeof(buf),"\r\n--%s--\r\n",s->boundary);
        else {
            const chacha_file *f=s->job->files+i;
            const char *name=f->filename ? f->filename:"upload";
            const char *mime=f->mime_type ? f->mime_type:"application/octet-stream";
            if (strlen(name)>255 || strpbrk(name,"\"\\\r\n") || strlen(mime)>128 || strpbrk(mime,"\r\n"))
                INVALID("invalid file metadata");
            snprintf(buf,sizeof(buf),"%s--%s\r\nContent-Disposition: form-data; name=\"%s\"; filename=\"%s\"\r\nContent-Type: %s\r\n\r\n",
                     i ? "\r\n":"",s->boundary,field,name,mime);
            s->wire_size+=f->size;
        }
        CHECK((s->headers[i]=strdup(buf)));
        s->wire_size+=strlen(buf);
    }
    s->multipart=true;
    return 0;
}

// Each part header is followed by exactly the declared bytes, even for short reads.
int svc_next(service *s,char *dst,size_t cap,size_t *n) {
    *n=0;
    if (cc_check(&s->c)) return -1;
    if (s->remaining) {
        const chacha_file *f=s->job->files+s->file_index-1;
        if (cap>s->remaining) cap=s->remaining;
        if (f->read) *n=f->read(f->context,dst,cap);
        else {
            memcpy(dst,(const char *)f->data+f->size-s->remaining,cap);
            *n=cap;
        }
        if (!*n || *n>cap) INVALID("file length mismatch");
        s->remaining-=*n;
    } else if (s->file_index<=s->job->file_count) {
        const char *line=s->headers[s->file_index];
        *n=strlen(line);
        if (*n>cap) INVALID("form header too long");
        memcpy(dst,line,*n);
        if (s->file_index<s->job->file_count) s->remaining=s->job->files[s->file_index].size;
        s->file_index++;
    }
    return 0;
}

int svc_feed(service *s,const char *data,size_t len) {
    call *c=&s->c;
    if (!s->stream || c->err->http_status/100!=2) return cc_append(c,&c->json,data,len,LIMIT);
    while (len) {
        const char *end=memchr(data,'\n',len);
        size_t count=end ? (size_t)(end-data):len;
        if (cc_append(c,&c->line,data,count,LIMIT)) return -1;
        if (!end) break;
        if (svc_audio_line(s,c->line.data)) return -1;
        c->line.len=0;
        data=end+1;
        len-=count+1;
    }
    return 0;
}

int svc_finish(service *s) {
    if (s->c.line.len && svc_audio_line(s,s->c.line.data)) return -1;
    return 1;
}

int svc_post(service *s,const char *path) {
    call *c=&s->c;
    chacha_client *cl=&s->route;
    if (!*cl->key) INVALID("missing API key");
    if (cc_check(c)) return -1;
    memset(&c->http,0,sizeof(c->http));
    s->mime[0]=0;
    s->out->task_status=0;
    yyjson_doc_free(s->response);
    s->response=NULL;
    s->root=NULL;
    free(s->out->raw);
    s->out->raw=NULL;
    const char *auth=EQ(s->provider,"gemini") ? "x-goog-api-key: ":
        EQ(s->provider,"doubao_speech") ? "X-Api-Key: ":"Authorization: Bearer ";
    char port[16]="",head[20000];
    if (cl->port!=443) snprintf(port,sizeof(port),":%d",cl->port);
    size_t len=s->upload.len;
    char *data=s->multipart ? s->upload.data:yyjson_mut_write(s->doc,0,&len);
    CHECK(data || s->multipart);
    int h=snprintf(head,sizeof(head),"POST %s%s HTTP/1.1\r\nHost: %s%s\r\n%s%s\r\n%sContent-Type: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
        cl->path,path,cl->host,port,auth,cl->key,s->extra,s->multipart ? s->content_type:"application/json",
        s->multipart ? s->wire_size:len);
    buffer wire={0};
    int rc=h<0 || (size_t)h>=sizeof(head) ? cc_fail(c,CHACHA_CONFIG,"header too large"):
        cc_append(c,&wire,head,h,LIMIT) || cc_append(c,&wire,data,len,LIMIT);
    if (!s->multipart) free(data);
    if (!rc) rc=cl->exchange(c,wire.data,wire.len)==1 ? 0:-1;
    free(wire.data);
    if (rc || cc_check(c)) return -1;
    s->out->raw=c->json.data;
    c->json=(buffer){0};
    if (c->err->http_status/100!=2) return cc_fail(c,CHACHA_HTTP,"service HTTP error");
    if (s->stream) return 0;
    if (!strncmp(s->mime,"image/",6) && s->job->operation==CHACHA_IMAGE) {
        s->audio=(buffer){.data=s->out->raw,.len=c->http.received};
        s->out->raw=NULL;
        return svc_asset(s,s->mime,NULL,NULL);
    }
    if (s->job->operation==CHACHA_AUDIO && EQ(s->provider,"openai")) {
        const char *fmt=STR(s->in,"response_format");
        if (EQ(fmt,"text") || EQ(fmt,"srt") || EQ(fmt,"vtt")) {
            if (!s->out->raw) BAD("empty transcript");
            CHECK((s->out->text=strdup(s->out->raw)));
            return 0;
        }
    }
    if (!s->out->raw && s->out->task_status) return 0;
    s->response=yyjson_read(s->out->raw,c->http.received,0);
    s->root=yyjson_doc_get_root(s->response);
    if (!yyjson_is_obj(s->root) || !svc_unique(s->root,0)) BAD("invalid service response");
    if (EQ(s->provider,"cloudflare")) {
        if (!yyjson_is_true(GET(s->root,"success")) || yyjson_arr_size(GET(s->root,"errors"))) BAD("Cloudflare error");
        s->root=GET(s->root,"result");
    }
    if ((GET(s->root,"base_resp") && (!yyjson_is_uint(GET(GET(s->root,"base_resp"),"status_code")) || NUM(GET(s->root,"base_resp"),"status_code"))) || yyjson_is_obj(GET(s->root,"error"))) BAD("provider error");
    return 0;
}

int svc_cf(service *s) {
    if (!svc_safe(s->route.account) || strchr(s->route.account,'/')) INVALID("missing or invalid account");
    snprintf(s->path,sizeof(s->path),"/accounts/%s/ai/run/%s",s->route.account,s->model);
    return svc_post(s,s->path);
}

static int run(service *s) {
    const chacha_job *q=s->job;
    if (q && ((q->on_audio && q->operation!=CHACHA_SPEECH) ||
        (q->emulation!=CHACHA_OFF && q->operation!=CHACHA_EVALUATE))) INVALID("option not valid for operation");
    if (!q || !s->c.client || !q->input_json || q->file_count>64 || (q->file_count && !q->files))
        INVALID("invalid service request");
    s->request.cancel_fd=q->cancel_fd;
    if (cc_check(&s->c)) return -1;
    s->provider=s->route.provider;
    s->model=q->model && *q->model ? q->model:s->route.model;
    if (q->operation!=CHACHA_EVALUATE && EQ(s->provider,"gemini") && !strncmp(s->model,"models/",7)) s->model+=7;
    if (EQ(s->provider,"cloudflare") && *s->model=='/') s->model++;
    if (*s->model && !svc_safe(s->model)) INVALID("invalid model");
    for (size_t i=0;i<q->file_count;i++) {
        const chacha_file *f=q->files+i;
        if (!f->size || f->size>UINT32_MAX || (!!f->data==!!f->read)) INVALID("invalid file source");
    }
    s->input=yyjson_read(q->input_json,strlen(q->input_json),0);
    s->in=yyjson_doc_get_root(s->input);
    if (!yyjson_is_obj(s->in) || !svc_unique(s->in,0) || GET(s->in,"model")) INVALID("invalid input object");
    CHECK((s->doc=yyjson_mut_doc_new(NULL)) && (s->body=yyjson_mut_obj(s->doc)));
    yyjson_mut_doc_set_root(s->doc,s->body);
    switch (q->operation) {
    case CHACHA_EVALUATE: return svc_evaluate(s);
    case CHACHA_EMBEDDING: case CHACHA_RERANK: case CHACHA_CLASSIFY: return svc_vectors(s);
    case CHACHA_IMAGE: case CHACHA_EDIT_IMAGE: return svc_images(s);
    case CHACHA_AUDIO: case CHACHA_AUDIO_TASK: case CHACHA_SPEECH: return svc_audio(s);
    default: INVALID("invalid operation");
    }
}

bool chacha_run(const chacha_client *cl,const chacha_job *job,chacha_output *out,chacha_error *err) {
    chacha_error local;
    if (!err) err=&local;
    *err=(chacha_error){0};
    service s={.job=job,.out=out};
    s.c=(call){.service=&s,.req=&s.request,.err=err};
    if (!out) {
        cc_fail(&s.c,CHACHA_CONFIG,"missing output");
        return false;
    }
    *out=(chacha_output){0};
    if (cl) {
        s.route=*cl;
        s.c.client=&s.route;
        s.c.deadline=cc_now()+cl->timeout;
    }
    int rc=run(&s);
    if (!rc) {
        if (!out->model) out->model=strdup(s.model);
        if (!out->model) rc=cc_fail(&s.c,CHACHA_MEMORY,"model allocation");
        if (!out->emulated && !out->usage.currency) svc_price(&s);
        if (!rc) rc=cc_check(&s.c);
    }
    yyjson_doc_free(s.input);
    yyjson_doc_free(s.response);
    yyjson_mut_doc_free(s.doc);
    free(s.c.json.data);
    free(s.c.line.data);
    free(s.upload.data);
    free(s.audio.data);
    if (s.headers) for (size_t i=0;i<=job->file_count;i++) free(s.headers[i]);
    free(s.headers);
    return !rc;
}

void chacha_output_free(chacha_output *o) {
    if (!o) return;
    for (size_t i=0;i<o->asset_count;i++) {
        free(o->assets[i].data);
        free(o->assets[i].mime_type);
        free(o->assets[i].url);
    }
    free(o->assets);
    free(o->vectors);
    free(o->json);
    free(o->raw);
    free(o->text);
    free(o->model);
    *o=(chacha_output){0};
}
