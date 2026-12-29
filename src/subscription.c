#include "services.h"
#include <chacha/subscription.h>
#include <mbedtls/base64.h>
#include <mbedtls/constant_time.h>
#include <mbedtls/sha256.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <time.h>
#include <errno.h>
#include <ctype.h>

#define REDIRECT "https://platform.claude.com/oauth/code/callback"
#define DEVICE_GRANT "urn:ietf:params:oauth:grant-type:device_code"
#define TOKEN_LIMIT (1u<<20)
enum backend { CODEX, GROK, CLAUDE };
static const struct {
    const char *name,*issuer,*api,*provider,*id;
} backends[]={
    {"codex","https://auth.openai.com","https://chatgpt.com/backend-api/codex","openai_codex","app_EMoamEEZ73f0CkXaXp7hrann"},
    {"grok","https://auth.x.ai","https://api.x.ai/v1","openai_resp","b1a00492-073a-47ea-816f-4c329264a828"},
    {"claude","https://platform.claude.com","https://api.anthropic.com/v1","anthropic","9d1c250a-e61b-44d9-88ed-5944d1962f5e"}
};

typedef struct {
    const chacha_subscription *cfg;
    enum backend backend;
    const char *id,*issuer;
    chacha_request request;
    call c;
    yyjson_doc *token,*response;
    char endpoint[1024],device[1024],revoke[1024];
    int lock;
} session;

static bool init(session *a,const chacha_subscription *cfg,chacha_error *err,int timeout) {
    *err=(chacha_error){0};
    *a=(session){.cfg=cfg,.lock=-1};
    a->c=(call){.err=err,.req=&a->request};
    if (!cfg || !cfg->backend || !cfg->token_file || !*cfg->token_file || strlen(cfg->token_file)>4000 ||
        cfg->timeout_ms<0) goto invalid;
    if (EQ(cfg->backend,"codex")) a->backend=CODEX;
    else if (EQ(cfg->backend,"grok") || EQ(cfg->backend,"xai")) a->backend=GROK;
    else if (EQ(cfg->backend,"claude")) a->backend=CLAUDE;
    else goto invalid;
    a->request.cancel_fd=cfg->cancel_fd;
    a->c.deadline=cc_now()+(cfg->timeout_ms ?: timeout);
    a->id=cfg->client_id && *cfg->client_id ? cfg->client_id:backends[a->backend].id;
    a->issuer=cfg->issuer ?: backends[a->backend].issuer;
    if (!svc_safe(a->id) || strncmp(a->issuer,"https://",8) || strlen(a->issuer)>512 ||
        strpbrk(a->issuer+8,"/?#@ \r\n")) goto invalid;
    strcpy(a->endpoint,a->backend==CLAUDE ? "/v1/oauth/token":"/oauth/token");
    return cc_check(&a->c)==0;
invalid:
    cc_fail(&a->c,CHACHA_CONFIG,"invalid subscription configuration");
    return false;
}

static void cleanup(session *a) {
    if (a->lock>=0) close(a->lock);
    yyjson_doc_free(a->token);
    yyjson_doc_free(a->response);
}

static int pause_ms(session *a,int ms) {
    long until=cc_now()+ms;
    if (until>a->c.deadline) until=a->c.deadline;
    struct pollfd fd={a->request.cancel_fd ? *a->request.cancel_fd:-1,POLLIN,0};
    long left;
    while ((left=until-cc_now())>0) {
        int rc=poll(&fd,1,left);
        if (rc>0) return cc_fail(&a->c,CHACHA_CANCELLED,"subscription cancelled");
        if (rc<0 && errno!=EINTR) return cc_fail(&a->c,CHACHA_NETWORK,"poll failed");
    }
    return cc_check(&a->c);
}

static int lock_file(session *a) {
    char path[4096];
    snprintf(path,sizeof(path),"%s.lock",a->cfg->token_file);
    a->lock=open(path,O_CREAT|O_RDWR|O_CLOEXEC|O_NOFOLLOW,0600);
    if (a->lock<0) return cc_fail(&a->c,CHACHA_CONFIG,"cannot open token lock");
    while (flock(a->lock,LOCK_EX|LOCK_NB)) {
        if (errno!=EWOULDBLOCK && errno!=EINTR) return cc_fail(&a->c,CHACHA_CONFIG,"cannot lock token file");
        if (pause_ms(a,20)) return -1;
    }
    return 0;
}

static int64_t expiration(J *token) {
    const char *str=STR(token,"expires_at");
    if (!*str) return NUM(token,"expires_at");
    struct tm t={0};
    if (sscanf(str,"%4d-%2d-%2dT%2d:%2d:%2d",&t.tm_year,&t.tm_mon,&t.tm_mday,&t.tm_hour,&t.tm_min,&t.tm_sec)!=6) return -1;
    t.tm_year-=1900;
    t.tm_mon--;
    return timegm(&t);
}

static int load_token(session *a) {
    struct stat st;
    int fd=open(a->cfg->token_file,O_RDONLY|O_CLOEXEC|O_NOFOLLOW|O_NONBLOCK);
    if (fd<0) goto bad;
    if (fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_uid!=geteuid() || (st.st_mode&077) ||
        st.st_size<=0 || st.st_size>TOKEN_LIMIT) { close(fd); goto bad; }
    char *data=malloc(st.st_size);
    if (!data) { close(fd); return cc_fail(&a->c,CHACHA_MEMORY,"token allocation"); }
    ssize_t len=read(fd,data,st.st_size);
    close(fd);
    yyjson_doc_free(a->token);
    a->token=len==st.st_size ? yyjson_read(data,len,0):NULL;
    free(data);
    J *token=yyjson_doc_get_root(a->token);
    if (svc_unique(token,0) && (*STR(token,"access_token") || *STR(token,"refresh_token")) &&
        (!*STR(token,"backend") || EQ(STR(token,"backend"),backends[a->backend].name))) return 0;
bad:
    return cc_fail(&a->c,CHACHA_CONFIG,"missing, invalid or non-private token file");
}

static int save_token(session *a,D *doc) {
    size_t len;
    char *json=yyjson_mut_write(doc,0,&len);
    char tmp[4096];
    snprintf(tmp,sizeof(tmp),"%s.tmp.XXXXXX",a->cfg->token_file);
    int fd=json && len<=TOKEN_LIMIT ? mkstemp(tmp):-1;
    bool ok=fd>=0 && !fchmod(fd,0600) && write(fd,json,len)==(ssize_t)len && !fsync(fd);
    free(json);
    if (fd>=0) {
        if (close(fd)) ok=false;
        if (ok && !rename(tmp,a->cfg->token_file)) return 0;
        unlink(tmp);
    }
    return cc_fail(&a->c,CHACHA_CONFIG,"cannot save private token file");
}

static char *encode(const char **pairs,bool json) {
    D *doc=yyjson_mut_doc_new(NULL);
    V *obj=yyjson_mut_obj(doc);
    if (!obj) { yyjson_mut_doc_free(doc); return NULL; }
    yyjson_mut_doc_set_root(doc,obj);
    size_t cap=1;
    for (int i=0;pairs[i];i+=2) {
        if (!pairs[i+1] || strlen(pairs[i+1])>TOKEN_LIMIT || !yyjson_mut_obj_add_str(doc,obj,pairs[i],pairs[i+1])) {
            yyjson_mut_doc_free(doc);
            return NULL;
        }
        cap+=strlen(pairs[i])+3*strlen(pairs[i+1])+2;
    }
    char *result=json ? yyjson_mut_write(doc,0,NULL):malloc(cap);
    yyjson_mut_doc_free(doc);
    if (json || !result) return result;
    char *p=result;
    for (int i=0;pairs[i];i+=2) {
        if (i) *p++='&';
        p+=sprintf(p,"%s=",pairs[i]);
        for (const unsigned char *q=(const unsigned char *)pairs[i+1];*q;q++) {
            if (isalnum(*q) || strchr("-_.~",*q)) *p++=*q;
            else p+=sprintf(p,"%%%02X",*q);
        }
    }
    *p=0;
    return result;
}

// Never follow redirects or copy an OAuth response body into diagnostics.
static int oauth(session *a,const char *path,const char **pairs,bool json) {
    if (cc_check(&a->c)) return -1;
    chacha_config cfg={.base_url=a->issuer,.ca_file=a->cfg->ca_file};
    chacha_client *cl=chacha_client_new(&cfg,a->c.err);
    if (!cl) return -1;
    service s={.provider="oauth"};
    s.c=a->c;
    s.c.client=cl;
    s.c.service=&s;
    char *body=pairs ? encode(pairs,json):strdup("");
    buffer wire={0};
    char head[2048];
    int n=snprintf(head,sizeof(head),"%s %s HTTP/1.1\r\nHost: %s\r\nAccept: application/json\r\n"
        "Content-Type: %s\r\nConnection: close\r\nContent-Length: %zu\r\n\r\n",
        pairs ? "POST":"GET",path,a->issuer+8,json ? "application/json":"application/x-www-form-urlencoded",body ? strlen(body):0);
    int rc=-1;
    if (!body || n<0 || (size_t)n>=sizeof(head)) cc_fail(&a->c,CHACHA_CONFIG,"invalid OAuth parameters");
    else if (!cc_append(&s.c,&wire,head,n,TOKEN_LIMIT) && !cc_append(&s.c,&wire,body,strlen(body),TOKEN_LIMIT))
        rc=cl->exchange(&s.c,wire.data,wire.len);
    free(wire.data);
    free(body);
    chacha_client_free(cl);
    yyjson_doc_free(a->response);
    a->response=s.c.json.len && s.c.json.len<=TOKEN_LIMIT ? yyjson_read(s.c.json.data,s.c.json.len,0):NULL;
    free(s.c.json.data);
    if (rc!=1) return -1;
    J *root=yyjson_doc_get_root(a->response);
    if (root && !svc_unique(root,0)) return cc_fail(&a->c,CHACHA_PROTOCOL,"invalid OAuth JSON");
    int status=a->c.err->http_status;
    if (status/100!=2) return cc_fail(&a->c,CHACHA_HTTP,"OAuth request rejected");
    return 0;
}

static int discover(session *a) {
    if (a->backend!=GROK) return 0;
    if (oauth(a,"/.well-known/openid-configuration",NULL,false)) return -1;
    J *obj=yyjson_doc_get_root(a->response);
    if (!EQ(STR(obj,"issuer"),a->issuer)) goto bad;
    const char *names[]={"device_authorization_endpoint","token_endpoint","revocation_endpoint"};
    char *dst[]={a->device,a->endpoint,a->revoke};
    for (int i=0;i<3;i++) {
        const char *url=STR(obj,names[i]);
        if (!*url && i==2) continue;
        size_t n=strlen(a->issuer);
        if (strncmp(url,a->issuer,n) || url[n]!='/' || strlen(url+n)>=1024 || strpbrk(url," \t\r\n#")) goto bad;
        strcpy(dst[i],url+n);
    }
    return 0;
bad:
    return cc_fail(&a->c,CHACHA_PROTOCOL,"invalid xAI issuer or endpoint");
}

static long seconds(J *obj,const char *key,long fallback) {
    long n=yyjson_is_str(GET(obj,key)) ? strtol(STR(obj,key),NULL,10):yyjson_get_sint(GET(obj,key));
    return n>0 && n<INT32_MAX ? n:fallback;
}

// JWT claims here are routing and expiry hints only.
static yyjson_doc *claims(const char *jwt) {
    const char *p=strchr(jwt,'.');
    if (!p) return NULL;
    const char *end=strchr(++p,'.');
    if (!end || end-p>65536) return NULL;
    size_t n=end-p;
    char *b64=malloc(n+4);
    if (!b64) return NULL;
    for (size_t i=0;i<n;i++) b64[i]=p[i]=='-' ? '+':p[i]=='_' ? '/':p[i];
    while (n%4) b64[n++]='=';
    b64[n]=0;
    size_t len;
    unsigned char *bytes=svc_decode(b64,&len);
    yyjson_doc *doc=bytes ? yyjson_read((char *)bytes,len,0):NULL;
    free(bytes);
    free(b64);
    return doc;
}

static int persist(session *a) {
    J *obj=yyjson_doc_get_root(a->response),*old=yyjson_doc_get_root(a->token);
    const char *access=STR(obj,"access_token"),*refresh=STR(obj,"refresh_token"),*id=STR(obj,"id_token");
    if (!*refresh) refresh=STR(old,"refresh_token");
    if (!*id) id=STR(old,"id_token");
    if (!*access || !*refresh || strlen(access)>8192 || strpbrk(access," \t\r\n"))
        return cc_fail(&a->c,CHACHA_PROTOCOL,"invalid OAuth token");
    yyjson_doc *at=claims(access),*it=claims(id);
    J *aj=yyjson_doc_get_root(at),*ij=yyjson_doc_get_root(it);
    const char *account=STR(GET(obj,"account"),"uuid");
    if (!*account) account=STR(obj,"account_id");
    J *sources[]={GET(ij,"https://api.openai.com/auth"),ij,GET(aj,"https://api.openai.com/auth"),aj};
    for (int i=0;i<4 && !*account;i++) account=STR(sources[i],"chatgpt_account_id");
    if (!*account) account=STR(aj,"account_id");
    if (!*account) account=STR(old,"account_id");
    long now=time(NULL),ttl=seconds(obj,"expires_in",0);
    time_t expires=ttl ? now+ttl:(time_t)NUM(aj,"exp");
    char date[48];
    struct tm t;
    D *doc=yyjson_mut_doc_new(NULL);
    V *root=yyjson_mut_obj(doc);
    if (doc) yyjson_mut_doc_set_root(doc,root);
    bool ok=root && expires>now && gmtime_r(&expires,&t) && strftime(date,sizeof(date),"%Y-%m-%dT%H:%M:%SZ",&t) &&
        (a->backend==GROK || *account) &&
        yyjson_mut_obj_add_str(doc,root,"backend",backends[a->backend].name) &&
        yyjson_mut_obj_add_str(doc,root,"access_token",access) &&
        yyjson_mut_obj_add_str(doc,root,"refresh_token",refresh) &&
        yyjson_mut_obj_add_str(doc,root,"expires_at",date) &&
        (!*account || yyjson_mut_obj_add_str(doc,root,"account_id",account)) &&
        (!*id || yyjson_mut_obj_add_str(doc,root,"id_token",id));
    int rc=ok ? save_token(a,doc):cc_fail(&a->c,CHACHA_PROTOCOL,"missing account or expiry");
    yyjson_mut_doc_free(doc);
    yyjson_doc_free(at);
    yyjson_doc_free(it);
    return rc;
}

static int credential(session *a,const char *rejected,bool force) {
    if (lock_file(a) || load_token(a)) return -1;
    J *token=yyjson_doc_get_root(a->token);
    const char *access=STR(token,"access_token");
    if (!force && *access && (!rejected || !EQ(access,rejected)) && expiration(token)>time(NULL)+60) return 0;
    const char *refresh=STR(token,"refresh_token");
    if (!*refresh) return cc_fail(&a->c,CHACHA_CONFIG,"login required");
    const char *form[]={"client_id",a->id,"grant_type","refresh_token","refresh_token",refresh,NULL};
    if (discover(a) || oauth(a,a->endpoint,form,a->backend==CLAUDE)) return -1;
    if (persist(a)) return -1;
    if (rejected && EQ(rejected,STR(yyjson_doc_get_root(a->response),"access_token")))
        return cc_fail(&a->c,CHACHA_HTTP,"rejected credential unchanged");
    return load_token(a);
}

static void base64url(char *out,const unsigned char *bytes) {
    size_t size;
    mbedtls_base64_encode((unsigned char *)out,45,&size,bytes,32);
    out[43]=0;
    for (;*out;out++) {
        if (*out=='+') *out='-';
        else if (*out=='/') *out='_';
    }
}

static char *query_value(char *query,const char *key) {
    size_t n=strlen(key);
    for (char *p=query; p;) {
        if (!strncmp(p,key,n) && p[n]=='=') return p+n+1;
        p=strchr(p,'&');
        if (p) p++;
    }
    return NULL;
}

static int claude_login(session *a,chacha_authorize prompt,void *ctx) {
    unsigned char nonce[64],hash[32];
    char verifier[45],challenge[45],state[45],callback[4096]={0};
    if (getrandom(nonce,sizeof(nonce),0)!=sizeof(nonce)) return cc_fail(&a->c,CHACHA_NETWORK,"random source failed");
    base64url(verifier,nonce);
    base64url(state,nonce+32);
    if (mbedtls_sha256((unsigned char *)verifier,43,hash,0)) return cc_fail(&a->c,CHACHA_NETWORK,"PKCE failed");
    base64url(challenge,hash);
    const char *params[]={"code","true","client_id",a->id,"response_type","code","redirect_uri",REDIRECT,
        "scope",a->cfg->scope ?: "user:profile user:inference user:sessions:claude_code user:mcp_servers user:file_upload",
        "state",state,"code_challenge",challenge,"code_challenge_method","S256",NULL};
    char *query=encode(params,false);
    if (!query) return cc_fail(&a->c,CHACHA_MEMORY,"authorization URL");
    char url[8192];
    int len=snprintf(url,sizeof(url),"%s/cai/oauth/authorize?%s",a->cfg->issuer ?: "https://claude.com",query);
    free(query);
    if (len<0 || (size_t)len>=sizeof(url)) return cc_fail(&a->c,CHACHA_CONFIG,"authorization URL too long");
    if (prompt(ctx,url,NULL,callback,sizeof(callback))) return cc_fail(&a->c,CHACHA_CANCELLED,"login cancelled");
    callback[sizeof(callback)-1]=0;
    callback[strcspn(callback,"\r\n")]=0;
    char *code=callback,*received=strchr(callback,'#'),*q=strchr(callback,'?');
    if (q) {
        code=query_value(q+1,"code");
        received=query_value(q+1,"state");
        if (code) code[strcspn(code,"&#")]=0;
        if (received) received[strcspn(received,"&#")]=0;
    } else if (received) *received++=0;
    if (!code || !*code || !received || strlen(received)!=43) goto bad;
    if (mbedtls_ct_memcmp(received,state,43)) goto bad;
    if (q) {
        char *p=code;
        for (char *r=code;*r;r++) {
            if (*r=='%') {
                if (!isxdigit(r[1]) || !isxdigit(r[2])) goto bad;
                char hex[]={r[1],r[2],0};
                *p=strtol(hex,NULL,16);
                if (!*p++) goto bad;
                r+=2;
            } else *p++=*r=='+' ? ' ':*r;
        }
        *p=0;
    }
    const char *form[]={"grant_type","authorization_code","client_id",a->id,"code",code,
        "redirect_uri",REDIRECT,"code_verifier",verifier,"state",state,NULL};
    return oauth(a,a->endpoint,form,true);
bad:
    return cc_fail(&a->c,CHACHA_CONFIG,"invalid OAuth callback or state");
}

static int device_login(session *a,chacha_authorize prompt,void *ctx) {
    bool codex=a->backend==CODEX;
    if (discover(a)) return -1;
    const char *request[]={"client_id",a->id,"scope",a->cfg->scope ?: "openid profile offline_access grok-cli:access api:access",NULL};
    if (codex) request[2]=NULL;
    if (oauth(a,codex ? "/api/accounts/deviceauth/usercode":a->device,request,codex)) return -1;
    J *obj=yyjson_doc_get_root(a->response);
    const char *id=STR(obj,codex ? "device_auth_id":"device_code"),*user=STR(obj,"user_code");
    if (!*user && codex) user=STR(obj,"usercode");
    const char *url=STR(obj,"verification_uri_complete");
    if (!*url) url=STR(obj,"verification_uri");
    char verify[600];
    if (codex) {
        snprintf(verify,sizeof(verify),"%s/codex/device",a->issuer);
        url=verify;
    }
    if (!*id || !*user || strlen(id)>4096 || strlen(user)>128 || !svc_safe(user) ||
        ((strncmp(url,a->issuer,strlen(a->issuer)) || url[strlen(a->issuer)]!='/') &&
        (codex || strncmp(url,"https://accounts.x.ai/",22))) ||
        url[strcspn(url," \r\n\t\033")]) return cc_fail(&a->c,CHACHA_PROTOCOL,"invalid device authorization response");
    int interval=seconds(obj,"interval",5);
    if (interval>600) return cc_fail(&a->c,CHACHA_PROTOCOL,"invalid poll interval");
    long expires=cc_now()+1000L*seconds(obj,"expires_in",900);
    if (expires<a->c.deadline) a->c.deadline=expires;
    if (prompt(ctx,url,user,NULL,0)) return cc_fail(&a->c,CHACHA_CANCELLED,"login cancelled");
    yyjson_doc *device=a->response;
    a->response=NULL;
    const char *poll_code[]={"device_auth_id",id,"user_code",user,NULL};
    const char *grant[]={"grant_type",DEVICE_GRANT,"client_id",a->id,"device_code",id,NULL};
    int rc=-1;
    while (!pause_ms(a,interval*1000)) {
        rc=oauth(a,codex ? "/api/accounts/deviceauth/token":a->endpoint,codex ? poll_code:grant,codex);
        int status=a->c.err->http_status;
        const char *error=STR(yyjson_doc_get_root(a->response),"error");
        if (rc && a->c.err->code!=CHACHA_HTTP) break;
        if ((codex && (status==403 || status==404 || status==425 || status==202)) ||
            (status==400 && (EQ(error,"authorization_pending") || EQ(error,"slow_down")))) {
            if (EQ(error,"slow_down") && interval<600) interval+=5;
            rc=-1;
            continue;
        }
        break;
    }
    yyjson_doc_free(device);
    if (rc || !codex) return rc;
    obj=yyjson_doc_get_root(a->response);
    char redirect[600];
    snprintf(redirect,sizeof(redirect),"%s/deviceauth/callback",a->issuer);
    const char *code=STR(obj,"authorization_code"),*verifier=STR(obj,"code_verifier");
    if (!*code || !*verifier) return cc_fail(&a->c,CHACHA_PROTOCOL,"missing device grant");
    const char *form[]={"grant_type","authorization_code","client_id",a->id,"code",code,
        "code_verifier",verifier,"redirect_uri",redirect,NULL};
    return oauth(a,a->endpoint,form,false);
}

bool chacha_login(const chacha_subscription *cfg,chacha_authorize prompt,void *ctx,chacha_error *err) {
    session a;
    chacha_error local;
    if (!init(&a,cfg,err ?: &local,900000)) return false;
    if (!prompt) {
        cc_fail(&a.c,CHACHA_CONFIG,"authorization callback required");
        return false;
    }
    int rc=a.backend==CLAUDE ? claude_login(&a,prompt,ctx):device_login(&a,prompt,ctx);
    bool ok=!rc && !lock_file(&a) && !persist(&a);
    cleanup(&a);
    return ok;
}

bool chacha_status(const chacha_subscription *cfg,chacha_token_status *out,chacha_error *err) {
    session a;
    chacha_error local;
    if (!init(&a,cfg,err ?: &local,60000)) return false;
    if (!out) {
        cc_fail(&a.c,CHACHA_CONFIG,"missing status output");
        return false;
    }
    bool ok=!load_token(&a);
    if (ok) {
        J *t=yyjson_doc_get_root(a.token);
        out->expires_at=expiration(t);
        out->expired=out->expires_at<=time(NULL) || !*STR(t,"access_token");
        out->refreshable=*STR(t,"refresh_token")!=0;
    }
    cleanup(&a);
    return ok;
}

bool chacha_refresh(const chacha_subscription *cfg,bool force,chacha_error *err) {
    session a;
    chacha_error local;
    if (!init(&a,cfg,err ?: &local,60000)) return false;
    bool ok=!credential(&a,NULL,force);
    cleanup(&a);
    return ok;
}

bool chacha_logout(const chacha_subscription *cfg,chacha_error *err) {
    session a;
    chacha_error local;
    if (!init(&a,cfg,err ?: &local,60000)) return false;
    bool ok=!lock_file(&a) && !load_token(&a);
    if (ok && a.backend==GROK) {
        J *token=yyjson_doc_get_root(a.token);
        const char *hint=*STR(token,"refresh_token") ? "refresh_token":"access_token";
        const char *form[]={"client_id",a.id,"token",STR(token,hint),"token_type_hint",hint,NULL};
        ok=!discover(&a);
        if (ok && !*a.revoke) {
            cc_fail(&a.c,CHACHA_UNSUPPORTED,"issuer has no revoke endpoint");
            ok=false;
        }
        if (ok) ok=!oauth(&a,a.revoke,form,false);
    }
    if (ok && unlink(cfg->token_file)) {
        cc_fail(&a.c,CHACHA_CONFIG,"cannot remove token file");
        ok=false;
    }
    cleanup(&a);
    return ok;
}

chacha_result *chacha_subscription_chat(const chacha_subscription *cfg,const chacha_request *req,chacha_error *err) {
    session a;
    chacha_error local;
    if (!err) err=&local;
    if (!init(&a,cfg,err,60000)) return NULL;
    if (!req || (req->message_count && !req->messages) || (req->tool_count && !req->tools) ||
        (req->options.stop_count && !req->options.stop) || req->emulation!=CHACHA_OFF) {
        cc_fail(&a.c,CHACHA_CONFIG,"invalid subscription request");
        return NULL;
    }
    chacha_request q=*req;
    q.provider=backends[a.backend].provider;
    if (!q.cancel_fd) q.cancel_fd=cfg->cancel_fd;
    a.request.cancel_fd=q.cancel_fd;
    chacha_result *result=NULL;
    char *rejected=NULL;
    char session_id[37]={0};
    if (a.backend==CLAUDE && cc_uuid(&a.c,session_id)) return NULL;
    for (int attempt=0;attempt<2;attempt++) {
        if (credential(&a,rejected,false)) break;
        close(a.lock);
        a.lock=-1;
        J *t=yyjson_doc_get_root(a.token);
        const char *key=STR(t,"access_token"),*account=STR(t,"account_id");
        if (a.backend!=GROK && (!svc_safe(account) || strlen(account)>256)) {
            cc_fail(&a.c,CHACHA_CONFIG,"invalid subscription account ID");
            break;
        }
        chacha_config config={.provider=q.provider,.base_url=cfg->api_base ?: backends[a.backend].api,
            .ca_file=cfg->ca_file,.api_key=key};
        chacha_client *cl=chacha_client_new(&config,err);
        if (!cl) break;
        cl->subscription=backends[a.backend].name;
        if (a.backend==CODEX) cl->codex_account=account;
        char user[512];
        if (a.backend==CLAUDE) {
            cl->claude_version=cfg->claude_version ?: "2.1.258";
            if (!svc_safe(cl->claude_version) || strlen(cl->claude_version)>64) {
                cc_fail(&a.c,CHACHA_CONFIG,"invalid Claude account or version");
                chacha_client_free(cl);
                break;
            }
            unsigned char digest[32];
            char seed[300],device[65];
            int n=snprintf(seed,sizeof(seed),"uniai/claudecode/%s",account);
            if (cc_uuid(&a.c,cl->request_id) || mbedtls_sha256((unsigned char *)seed,n,digest,0)) {
                cc_fail(&a.c,CHACHA_NETWORK,"session identity failed");
                chacha_client_free(cl);
                break;
            }
            for (int i=0;i<32;i++) sprintf(device+2*i,"%02x",digest[i]);
            strcpy(cl->session_id,session_id);
            snprintf(user,sizeof(user),"{\"device_id\":\"%s\",\"account_uuid\":\"%s\",\"session_id\":\"%s\"}",
                device,account,session_id);
            cl->claude_user=user;
        }
        result=cc_once(cl,&q,err,a.c.deadline,NULL);
        chacha_client_free(cl);
        if (result) break;
        snprintf(err->message,sizeof(err->message),"subscription request failed");
        if (attempt || err->code!=CHACHA_HTTP || err->http_status!=401) break;
        rejected=strdup(key);
        if (!rejected) break;
    }
    free(rejected);
    cleanup(&a);
    return result;
}
