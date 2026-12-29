#include "internal.h"
#include "yyjson.h"

void chacha_models_free(chacha_models *list) {
    if (!list) return;
    for (size_t i=0; i<list->count; i++) {
        chacha_model *m=list->items+i;
        free(m->id);
        free(m->display_name);
        free(m->description);
        free(m->owned_by);
        free(m->raw_json);
    }
    free(list->items);
    free(list);
}

int cc_models(call *c) {
    yyjson_doc *doc=yyjson_read(c->json.data,c->json.len,0);
    yyjson_val *root=yyjson_doc_get_root(doc);
    yyjson_val *error=yyjson_obj_get(root,"error");
    yyjson_val *data=yyjson_obj_get(root,c->gemini ? "models":c->cloudflare ? "result":"data");
    chacha_models *list=c->models;
    int rc=-1;
    if (!yyjson_is_obj(root) || (error && !yyjson_is_null(error)) ||
        (!yyjson_is_arr(data) && !(c->gemini && !data))) goto invalid;
    if (c->cloudflare && !yyjson_get_bool(yyjson_obj_get(root,"success"))) goto invalid;
    size_t count=yyjson_arr_size(data);
    size_t start=list->count;
    if (count) {
        if (count>SIZE_MAX/sizeof(*list->items)-start) goto memory;
        chacha_model *items=realloc(list->items,(start+count)*sizeof(*items));
        if (!items) goto memory;
        list->items=items;
        memset(items+start,0,count*sizeof(*items));
        list->count+=count;
    }
    size_t i,n;
    yyjson_val *item;
    yyjson_arr_foreach(data,i,n,item) {
        chacha_model *m=list->items+start+i;
        char **out[]={&m->id,&m->display_name,&m->description,&m->owned_by};
        const char *keys[]={c->gemini || c->cloudflare ? "name":"id",c->gemini ? "displayName":"display_name","description","owned_by"};
        for (size_t j=0;j<4;++j) {
            yyjson_val *v=yyjson_obj_get(item,keys[j]);
            if (!v || yyjson_is_null(v)) continue;
            const char *s=yyjson_get_str(v);
            if (!s || strlen(s)!=yyjson_get_len(v)) goto invalid;
            if (!j && c->gemini && !strncmp(s,"models/",7)) s+=7;
            if (!(*out[j]=strdup(s))) goto memory;
        }
        if (!m->id || !m->id[strspn(m->id," \t\r\n")]) goto invalid;
        bool ark=!strcmp(c->provider,"ark");
        yyjson_val *limits=ark ? yyjson_obj_get(item,"token_limits") : item;
        if (limits && !yyjson_is_null(limits) && !yyjson_is_obj(limits)) goto invalid;
        yyjson_val *input=yyjson_obj_get(limits,c->gemini ? "inputTokenLimit":ark ? "max_input_token_length":c->anthropic ? "max_input_tokens":"input_token_limit");
        yyjson_val *output=yyjson_obj_get(limits,c->gemini ? "outputTokenLimit":ark ? "max_output_token_length":c->anthropic ? "max_tokens":"output_token_limit");
        if ((input && !yyjson_is_null(input) && !yyjson_is_uint(input)) ||
            (output && !yyjson_is_null(output) && !yyjson_is_uint(output))) goto invalid;
        m->input_token_limit=yyjson_get_uint(input);
        m->output_token_limit=yyjson_get_uint(output);
        m->raw_json=yyjson_val_write(item,0,NULL);
        if (!m->raw_json) goto memory;
    }
    yyjson_val *last=yyjson_obj_get(root,c->gemini ? "nextPageToken":"last_id");
    uint64_t pages=yyjson_get_uint(yyjson_obj_get(yyjson_obj_get(root,"result_info"),"total_pages"));
    if ((c->anthropic && yyjson_get_bool(yyjson_obj_get(root,"has_more"))) ||
        (c->gemini && yyjson_get_len(last)) ||
        (c->cloudflare && count && (!pages || c->pages+1<pages))) {
        const char *id=c->cloudflare ? list->items[start].id:yyjson_get_str(last);
        if ((!count && c->anthropic) || !id || !*id || (!c->cloudflare && strlen(id)!=yyjson_get_len(last)) || strlen(id)>1024) goto invalid;
        // Encode the cursor as one query value, even if it contains delimiters.
        char encoded[3073], *p=encoded;
        for (const unsigned char *s=(const unsigned char *)id;*s;s++) {
            if (strchr("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-._~",*s)) *p++=*s;
            else p+=sprintf(p,"%%%02X",*s);
        }
        *p=0;
        for (size_t j=0;j<c->pages;j++) if (!strcmp(encoded,c->cursors[j])) goto invalid;
        char **next=realloc(c->cursors,(c->pages+1)*sizeof(*next));
        if (!next) goto memory;
        c->cursors=next;
        if (!(next[c->pages]=strdup(encoded))) goto memory;
        c->pages++;
        c->more=true;
    }
    rc=1;
    goto out;
invalid:
    cc_fail(c,CHACHA_PROTOCOL,"invalid model list, id or pagination cursor");
    goto out;
memory:
    cc_fail(c,CHACHA_MEMORY,"model metadata allocation failed");
out:
    yyjson_doc_free(doc);
    return rc;
}
