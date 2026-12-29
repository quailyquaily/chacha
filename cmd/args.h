#pragma once
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdbool.h>
#include <limits.h>

typedef struct { int count; char **items; } arguments;

static inline const char *option(arguments a,const char *name,const char *fallback) {
    size_t n=strlen(name);
    for (int i=1;i<a.count;i++) {
        const char *key=a.items[i];
        if (*key!='-') continue;
        key+=key[1]=='-' ? 2:1;
        if (strncmp(key,name,n)) continue;
        if (key[n]=='=') return key+n+1;
        if (!key[n]) {
            if (i+1<a.count) return a.items[i+1];
            fprintf(stderr,"missing --%s value\n",name);
            exit(2);
        }
    }
    return fallback;
}

static inline bool flag(arguments a,const char *name) {
    for (int i=1;i<a.count;i++) {
        const char *key=a.items[i];
        if (*key=='-' && !strcmp(key+(key[1]=='-' ? 2:1),name)) return true;
    }
    return false;
}

static inline int number(arguments a,const char *key,int fallback) {
    const char *s=option(a,key,NULL);
    if (!s) return fallback;
    char *end;
    long n=strtol(s,&end,10);
    if (!*s || *end || n<0 || n>INT_MAX) { fprintf(stderr,"invalid --%s\n",key); exit(2); }
    return n;
}

static inline const char *env_default(const char *name,const char *def) {
    const char *v=getenv(name);
    return v && *v ? v:def;
}

// A trailing '=' in the specification marks an option that takes a value.
static inline bool valid_options(arguments a,int begin,int end,const char *spec) {
    for (int i=begin;i<end;i++) {
        const char *arg=a.items[i];
        if (*arg!='-') return false;
        const char *key=arg+(arg[1]=='-' ? 2:1);
        size_t n=strcspn(key,"=");
        const char *p=spec;
        while (*p) {
            size_t len=strcspn(p," ");
            bool value=len && p[len-1]=='=';
            if (len==n+value && !strncmp(key,p,n)) {
                if (key[n]) {
                    if (!value || !key[n+1]) return false;
                } else if (value && (++i==end || a.items[i][0]=='-' || !*a.items[i])) return false;
                break;
            }
            p+=len;
            p+=strspn(p," ");
        }
        if (!*p) return false;
    }
    return true;
}
