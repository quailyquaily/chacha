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
    yyjson_val *data=yyjson_obj_get(root,"data");
    chacha_models *list=c->models;
    int rc=-1;
    if ((error && !yyjson_is_null(error)) || !yyjson_is_arr(data)) goto invalid;
    size_t count=yyjson_arr_size(data);
    if (count && !(list->items=calloc(count,sizeof(*list->items)))) goto memory;
    list->count=count;
    size_t i,n;
    yyjson_val *item;
    yyjson_arr_foreach(data,i,n,item) {
        chacha_model *m=list->items+i;
        char **out[]={&m->id,&m->display_name,&m->description,&m->owned_by};
        const char *keys[]={"id","display_name","description","owned_by"};
        for (size_t j=0;j<4;++j) {
            yyjson_val *v=yyjson_obj_get(item,keys[j]);
            if (!v || yyjson_is_null(v)) continue;
            const char *s=yyjson_get_str(v);
            if (!s || strlen(s)!=yyjson_get_len(v)) goto invalid;
            if (!(*out[j]=strdup(s))) goto memory;
        }
        if (!m->id || !m->id[strspn(m->id," \t\r\n")]) goto invalid;
        bool ark=!strcmp(c->provider,"ark");
        yyjson_val *limits=ark ? yyjson_obj_get(item,"token_limits") : item;
        if (limits && !yyjson_is_null(limits) && !yyjson_is_obj(limits)) goto invalid;
        yyjson_val *input=yyjson_obj_get(limits,ark ? "max_input_token_length":"input_token_limit");
        yyjson_val *output=yyjson_obj_get(limits,ark ? "max_output_token_length":"output_token_limit");
        if ((input && !yyjson_is_null(input) && !yyjson_is_uint(input)) ||
            (output && !yyjson_is_null(output) && !yyjson_is_uint(output))) goto invalid;
        m->input_token_limit=yyjson_get_uint(input);
        m->output_token_limit=yyjson_get_uint(output);
        m->raw_json=yyjson_val_write(item,0,NULL);
        if (!m->raw_json) goto memory;
    }
    rc=1;
    goto out;
invalid:
    cc_fail(c,CHACHA_PROTOCOL,"invalid model list or missing id");
    goto out;
memory:
    cc_fail(c,CHACHA_MEMORY,"model metadata allocation failed");
out:
    yyjson_doc_free(doc);
    return rc;
}
