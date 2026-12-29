#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <limits.h>
#include <ctype.h>

// The stream CLI uses one list of flat records. Keep pointers into the input
// buffer until all selected requests have returned.
static char *trim(char *s) {
    s+=strspn(s," \r\t");
    size_t n=strlen(s);
    while (n && strchr(" \r\t",s[n-1])) s[--n]=0;
    return s;
}

static char *scalar(char *s) {
    s=trim(s);
    if (*s=='\'' || *s=='"') {
        char quote=*s++, *out=s, *start=s;
        while (*s) {
            if (*s==quote) {
                if (quote=='\'' && s[1]=='\'') s++;
                else {
                    char *tail=trim(s+1);
                    if (*tail && *tail!='#') return NULL;
                    *out=0;
                    return start;
                }
            } else if (quote=='"' && *s=='\\') {
                s++;
                if (*s=='n') { *out++='\n'; s++; continue; }
                if (*s=='t') { *out++='\t'; s++; continue; }
                if (*s!='"' && *s!='\\') return NULL;
            }
            *out++=*s++;
        }
        return NULL;
    }
    if (!*s || strchr("|>&*[{!",*s)) return NULL;
    for (char *p=s;*p;p++) if (*p=='#' && (p==s || p[-1]==' ')) { *p=0; break; }
    return trim(s);
}

static bool set_field(stream_case *t,const char *key,char *value,bool global) {
    if (!strcmp(key,"cloudflare_api_token_ref")) key="api_key_ref";
    if (!strcmp(key,"echo_text")) key="prompt";
    if (!strcmp(key,"cloudflare_account_id_ref")) { t->account_ref=value; return true; }
    if (!strcmp(key,"temperature")) {
        char *end;
        t->temperature=strtod(value,&end);
        return end!=value && !*end && t->temperature>=0 && t->temperature<=2;
    }
    if (!strcmp(key,"prompt")) { t->prompt=value; return true; }
    if (global && !strcmp(key,"model")) { t->model=value; return true; }
    if (!global) {
        const char *keys[]={"name","provider","api_base","api_key_ref","model","reasoning_effort"};
        const char **fields[]={&t->name,&t->provider,&t->base,&t->key_ref,&t->model,&t->effort};
        for (int i=0;i<6;i++) if (!strcmp(key,keys[i])) {
            if (*fields[i]) return false;
            *fields[i]=value;
            return true;
        }
    }
    char *end;
    long n=strtol(value,&end,10);
    if (end==value || *end || n>INT_MAX || n< -1) return false;
    if (!global && !strcmp(key,"reasoning_budget_tokens")) {
        t->budget=n;
        t->has_budget=true;
    } else if (n>=0 && !strcmp(key,"max_tokens")) t->max_tokens=n;
    else if (n>=0 && n<=INT_MAX/1000 && !strcmp(key,"timeout_seconds")) t->timeout=n;
    else if (n>0 && n<=10000 && !strcmp(key,"attempts")) t->attempts=n;
    else return false;
    return true;
}

int run_config(const char *path,const char *name,stream_case defaults,int (*run)(const stream_case *)) {
    FILE *f=fopen(path,"rb");
    if (!f) { perror("config"); return 2; }
    char *buf=malloc(1048577);
    if (!buf) { fclose(f); return 2; }
    size_t n=fread(buf,1,1048577,f);
    bool valid=!ferror(f) && n<=1048576 && !memchr(buf,0,n);
    fclose(f);
    if (!valid) { free(buf); return 2; }
    buf[n]=0;
    stream_case *cases=NULL;
    size_t count=0,line=0;
    bool list=false,found=false;
    int rc=2;
    for (char *p=buf;p && *p;) {
        char *s=p;
        p=strchr(s,'\n');
        if (p) *p++=0;
        line++;
        char *key=trim(s);
        if (!*key || *key=='#') continue;
        if (!list && !strncmp(key,"tests:",6) && (!*trim(key+6) || *trim(key+6)=='#')) {
            list=true;
            continue;
        }
        if (list && !strncmp(key,"- ",2)) {
            stream_case *next=realloc(cases,(count+1)*sizeof(*cases));
            if (!next) goto out;
            cases=next;
            cases[count++]=(stream_case){.temperature=defaults.temperature,.attempts=defaults.attempts};
            key=trim(key+2);
        } else if (list && (!count || key==s)) goto out;
        char *colon=strchr(key,':');
        if (!colon) goto out;
        *colon=0;
        char *v=scalar(colon+1);
        if (!v || !set_field(list ? cases+count-1:&defaults,trim(key),v,!list)) goto out;
    }
    for (size_t i=0;i<count;i++) {
        stream_case *t=cases+i;
        if (!t->model) t->model=defaults.model;
        if (!t->name || !*t->name || !t->model || !*t->model || !t->key_ref || !*t->key_ref ||
            (t->effort && t->has_budget)) goto out;
        for (size_t j=0;j<i;j++) if (!strcmp(t->name,cases[j].name)) goto out;
        if (t->base && !*t->base) t->base=NULL;
        if (!t->provider) t->provider="openai";
        if (!t->prompt) t->prompt=defaults.prompt ? defaults.prompt:
            "Find the smallest positive integer divisible by every integer from 1 through 12. Give the result and a brief verification.";
        if (!t->max_tokens) t->max_tokens=defaults.max_tokens ? defaults.max_tokens:2048;
        if (!t->timeout) t->timeout=defaults.timeout ? defaults.timeout:180;
        if (!name || !strcmp(name,t->name)) found=true;
    }
    if (!found) goto out;
    rc=0;
    for (size_t i=0;i<count;i++) if (!name || !strcmp(name,cases[i].name)) {
        if (run(cases+i)) rc=1;
    }
out:
    if (rc==2) fprintf(stderr,"invalid stream config near line %zu or unknown case\n",line);
    free(cases);
    free(buf);
    return rc;
}


// modelcheck groups models under providers. Resolve the environment variable
// names here, but leave the credentials themselves out of the case list.
int model_config(const char *path,int (*run)(const stream_case *,size_t)) {
    FILE *f=fopen(path,"rb");
    if (!f) return 2;
    char *buf=malloc(1048577);
    if (!buf) { fclose(f); return 2; }
    size_t size=fread(buf,1,1048577,f);
    bool ok=!ferror(f) && size<1048577 && !memchr(buf,0,size);
    fclose(f);
    if (!ok) { free(buf); return 2; }
    buf[size]=0;
    stream_case defaults={.timeout=180,.attempts=3},group={0},*models=NULL;
    size_t n=0;
    int rc=2;
    char *base_env=NULL;
    bool list=false,providers=false;
    for (char *p=buf;p && *p;) {
        char *s=p;
        p=strchr(s,'\n');
        if (p) *p++=0;
        char *key=trim(s);
        if (!*key || *key=='#') continue;
        if (!strcmp(key,"providers:")) { providers=true; continue; }
        if (!strncmp(key,"- name:",7)) {
            if (!providers) goto done;
            group=defaults;
            group.name=scalar(key+7);
            base_env=NULL;
            list=false;
            if (!group.name || !*group.name || strlen(group.name)>100) goto done;
            continue;
        }
        if (!strcmp(key,"models:") && group.name) { list=true; continue; }
        if (list && !strncmp(key,"- ",2)) {
            key=trim(key+2);
            char *model=scalar(!strncmp(key,"model:",6) ? key+6:key);
            if (!model || !*model || strlen(model)>512) goto done;
            stream_case *next=realloc(models,(n+1)*sizeof(*models));
            if (!next) goto done;
            models=next;
            stream_case *t=models+n++;
            *t=group;
            t->model=model;
            const char *routes[]={"openai","openai_resp","anthropic","gemini","deepseek","deepseek_cn",
                                  "xai","groq","meta","sakana","ark","doubao","minimax",NULL};
            bool gateway=true;
            for (int i=0;routes[i];i++) if (!strcasecmp(t->name,routes[i])) {
                gateway=false;
                if (!t->provider) t->provider=routes[i];
            }
            if (!t->provider) t->provider="openai";
            const char *prefix=gateway ? t->name:t->provider;
            if (!strcmp(prefix,"openai_resp")) prefix="openai";
            if (!strcmp(prefix,"doubao")) prefix="ark";
            t->key_ref=NULL;
            if (strlen(prefix)>100) goto done;
            char ref[128];
            snprintf(ref,sizeof(ref),"%s_API_KEY",prefix);
            for (char *q=ref;*q;q++) *q=isalnum((unsigned char)*q) ? toupper((unsigned char)*q):'_';
            const char *key_env=group.key_ref ?: ref;
            if (!group.key_ref && !gateway && !strcmp(prefix,"anthropic")) {
                t->key_options="CLAUDE_API_KEY / ANTHROPIC_API_KEY";
                const char *claude=getenv("CLAUDE_API_KEY");
                if (claude && *claude) key_env="CLAUDE_API_KEY";
            }
            t->key_ref=strdup(key_env);
            if (!t->key_ref) goto done;
            strcpy(ref+strlen(ref)-3,"BASE");
            if (!t->base || !*t->base) {
                if (base_env || gateway || (strcmp(prefix,"deepseek") && strcmp(prefix,"deepseek_cn") &&
                        strcmp(prefix,"xai") && strcmp(prefix,"groq"))) t->base=getenv(base_env ?: ref);
                if (t->base && !*t->base) t->base=NULL;
                if (!t->base && (gateway || base_env)) {
                    t->base_ref=strdup(base_env ?: ref);
                    if (!t->base_ref) goto done;
                }
            }
            continue;
        }
        char *colon=strchr(key,':');
        if (!colon) goto done;
        *colon=0;
        char *v=scalar(colon+1);
        if (!v) goto done;
        if (list && (!n || models[n-1].name!=group.name)) goto done;
        stream_case *target=!providers ? &defaults:list ? models+n-1:&group;
        if (list && !strcmp(key,"name") && strlen(v)<=512) target->label=v;
        else if (!strcmp(key,"api_key_env") && !list) group.key_ref=v;
        else if (!strcmp(key,"api_base_env") && !list) base_env=v;
        else if (!strcmp(key,"json_mode")) {
            if (strcmp(v,"auto") && strcmp(v,"prompt") && strcmp(v,"native")) goto done;
            target->json_mode=v;
        } else if (!strcmp(key,"cache_breakpoint")) {
            if (strcmp(v,"auto") && strcmp(v,"on") && strcmp(v,"off")) goto done;
            target->cache_breakpoint=v;
        } else if (!strcmp(key,"inference_provider")) target->inference_provider=v;
        else if (!strcmp(key,"reasoning_effort")) target->effort=v;
        else if (!strcmp(key,"cache_attempts")) {
            if (!set_field(target,"attempts",v,false)) goto done;
        } else if (!set_field(target,key,v,!providers)) goto done;
    }
    if (n) rc=run(models,n);
done:
    for (size_t i=0;i<n;i++) {
        free((void *)models[i].key_ref);
        free((void *)models[i].base_ref);
    }
    free(models);
    free(buf);
    return rc;
}
