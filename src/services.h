#pragma once
#include "internal.h"
#include <chacha/services.h>
#include "yyjson.h"

typedef yyjson_val J;
typedef yyjson_mut_val V;
typedef yyjson_mut_doc D;
#define GET yyjson_obj_get
#define STR cc_string
#define EQ(a,b) (!strcmp((a),(b)))
#define CHECK(x) do { if (!(x)) return cc_fail(&s->c,CHACHA_MEMORY,"service allocation failed"); } while (0)
#define INVALID(x) return cc_fail(&s->c,CHACHA_CONFIG,x)
#define BAD(x) return cc_fail(&s->c,CHACHA_PROTOCOL,x)
#define UNSUP(x) return cc_fail(&s->c,CHACHA_UNSUPPORTED,x)
#define LIMIT (64u*1024*1024)

typedef struct service {
    call c;
    chacha_request request;
    chacha_client route;
    const chacha_job *job;
    chacha_output *out;
    const char *model,*provider;
    yyjson_doc *input,*response;
    J *in,*root;
    D *doc;
    V *body;
    char path[4096],extra[1024],content_type[128],mime[128];
    buffer upload,audio;
    size_t file_index,remaining;
    char **headers;
    size_t wire_size;
    bool multipart,stream,terminal,websocket;
    char boundary[64];
    uint64_t text_in,media_in,text_out,media_out,cached_text,cached_media;
    size_t sound_size;
    const char *format;
} service;

const char *cc_string(J *obj,const char *key);
int svc_post(service *s,const char *path);
int svc_finish(service *s);
int svc_feed(service *s,const char *data,size_t len);
int svc_next(service *s,char *dst,size_t cap,size_t *n);
int svc_multipart(service *s,const char *field);
int svc_evaluate(service *s);
int svc_vectors(service *s);
int svc_images(service *s);
int svc_audio(service *s);
int svc_sound(service *s,const void *bytes,size_t n);
int svc_ws(service *s,int fd,void *tls);
int cc_tls_io(call *c,int fd,void *tls,void *buf,size_t len,bool write);
void svc_price(service *s);
void svc_usage(service *s,J *usage);
bool svc_safe(const char *id);
bool svc_fields(service *s,V *target,J *obj);
V *svc_b64(D *d,const void *src,size_t len);
unsigned char *svc_decode(const char *str,size_t *len);
bool svc_unique(J *obj,unsigned depth);

#define ADD(obj,key,value) yyjson_mut_obj_add_str(s->doc,obj,key,value)
#define PUT(obj,key,value) yyjson_mut_obj_add_val(s->doc,obj,key,value)
#define OBJ(obj,key) yyjson_mut_obj_add_obj(s->doc,obj,key)
#define ARR(obj,key) yyjson_mut_obj_add_arr(s->doc,obj,key)
#define COPY(value) yyjson_val_mut_copy(s->doc,value)
#define NUM(obj,key) yyjson_get_uint(GET(obj,key))
#define EACH(array) yyjson_arr_foreach(array,i,n,v)
#define MEMBERS(obj) yyjson_obj_foreach(obj,i,n,k,v)
int svc_audio_line(service *s,char *line);
int svc_asset(service *s,const char *mime,const char *encoded,const char *url);
int svc_cf(service *s);
