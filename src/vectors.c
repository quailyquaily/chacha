#include "services.h"
#include <math.h>

static int embeddings(service *s,size_t count) {
    chacha_output *out=s->out;
    J *rows=GET(s->root,"embeddings") ?: GET(s->root,"data");
    if (EQ(s->provider,"cloudflare")) {
        rows=s->root;
        while (yyjson_is_obj(rows)) rows=GET(rows,"data") ?: GET(rows,"embedding");
        if (count==1 && yyjson_is_num(yyjson_arr_get_first(rows))) {
            size_t dim=yyjson_arr_size(rows),i,n;
            J *v;
            CHECK((out->vectors=calloc(dim,sizeof(float))));
            out->dimensions=dim;
            out->embedding_count=1;
            EACH(rows) {
                out->vectors[i]=yyjson_get_num(v);
                if (!yyjson_is_num(v) || !isfinite(out->vectors[i])) BAD("invalid embedding number");
            }
            return 0;
        }
    }
    if (!count || yyjson_arr_size(rows)!=count) BAD("embedding count mismatch");
    size_t i,n;
    J *v;
    // Track indices separately because providers may return rows out of order.
    unsigned char *seen=calloc(count,1);
    CHECK(seen);
    s->upload.data=(char *)seen;
    EACH(rows) {
        J *row=GET(v,"embedding") ?: GET(v,"values") ?: v;
        size_t index=GET(v,"index") ? NUM(v,"index"):i;
        if ((GET(v,"index") && !yyjson_is_uint(GET(v,"index"))) || index>=count || seen[index]++)
            BAD("invalid embedding index");
        size_t dim=yyjson_arr_size(row),bytes=0;
        if (yyjson_is_str(row)) {
            s->audio.data=(char *)svc_decode(yyjson_get_str(row),&bytes);
            if (!s->audio.data || bytes%4) BAD("invalid embedding encoding");
            dim=bytes/4;
        }
        if (!dim || dim>LIMIT/4/count || (i && dim!=out->dimensions)) BAD("invalid embedding size");
        if (!i) {
            out->dimensions=dim;
            out->embedding_count=count;
            CHECK((out->vectors=malloc(count*dim*sizeof(float))));
        }
        float *dst=out->vectors+index*dim;
        if (bytes) {
            for (size_t j=0;j<dim;j++) {
                unsigned char *p=(unsigned char *)s->audio.data+j*4;
                uint32_t bits=p[0]|p[1]<<8|p[2]<<16|(uint32_t)p[3]<<24;
                memcpy(dst+j,&bits,4);
            }
            free(s->audio.data);
            s->audio.data=NULL;
        } else {
            size_t j,m;
            J *x;
            yyjson_arr_foreach(row,j,m,x) {
                if (!yyjson_is_num(x)) BAD("non-numeric embedding");
                dst[j]=yyjson_get_num(x);
            }
        }
        for (size_t j=0;j<dim;j++) if (!isfinite(dst[j])) BAD("invalid embedding number");
    }
    return 0;
}

int svc_vectors(service *s) {
    chacha_operation op=s->job->operation;
    bool rank=op==CHACHA_RERANK,cls=op==CHACHA_CLASSIFY,jina=EQ(s->provider,"jina");
    bool gem=EQ(s->provider,"gemini"),cf=EQ(s->provider,"cloudflare");
    if (gem && !*s->model) s->model="gemini-embedding-001";
    if (!jina && (rank || cls || !(gem || cf || EQ(s->provider,"openai")))) UNSUP("unsupported vector provider");
    const char *key=rank ? "documents":"input";
    J *items=GET(s->in,key);
    size_t count=yyjson_arr_size(items),i,n;
    if (!count || !*s->model || s->job->file_count) INVALID("model and inputs required");
    bool objects=jina && (rank ? !EQ(s->model,"jina-reranker-v2-base-multilingual"):
        cls ? !EQ(s->model,"jina-embeddings-v3") && !EQ(s->model,"jina-embeddings-v5-text-small") &&
        !EQ(s->model,"jina-embeddings-v5-text-nano"):EQ(s->model,"jina-clip-v2"));
    V *arr=yyjson_mut_arr(s->doc);
    CHECK(arr);
    char full[530];
    snprintf(full,sizeof(full),"models/%s",s->model);
    J *v;
    EACH(items) {
        const char *text=yyjson_is_str(v) ? yyjson_get_str(v):STR(v,"text");
        const char *image=STR(v,"image");
        if ((!*text==!*image) || (*image && !objects)) INVALID("invalid vector input");
        if (gem) {
            V *req=yyjson_mut_arr_add_obj(s->doc,arr);
            V *content=OBJ(req,"content"),*parts=ARR(content,"parts");
            CHECK(ADD(req,"model",full) && ADD(yyjson_mut_arr_add_obj(s->doc,parts),"text",text));
            if (GET(s->in,"task_type")) CHECK(ADD(req,"task_type",STR(s->in,"task_type")));
            J *dim=GET(s->in,"output_dimensionality") ?: GET(s->in,"dimensions");
            if (dim) CHECK(PUT(req,"output_dimensionality",COPY(dim)));
        } else if (objects) {
            V *input=yyjson_mut_arr_add_obj(s->doc,arr);
            if (cls) CHECK(ADD(input,*image ? "image":"text",*image ? image:text));
            else CHECK(ADD(input,"Text",text) && ADD(input,"Image",image));
        } else CHECK(yyjson_mut_arr_add_str(s->doc,arr,text));
    }
    if (cf) {
        CHECK(PUT(s->body,"text",count==1 ? yyjson_mut_arr_get_first(arr):arr));
        if (svc_cf(s)) return -1;
    } else if (gem) {
        CHECK(PUT(s->body,"requests",arr));
        snprintf(s->path,sizeof(s->path),"/v1beta/%s:batchEmbedContents",full);
        if (svc_post(s,s->path)) return -1;
    } else {
        CHECK(ADD(s->body,"model",s->model) && PUT(s->body,key,arr));
        const char *path=jina ? "/v1/embeddings":"/embeddings";
        if (rank) {
            path="/v1/rerank";
            if (!*STR(s->in,"query")) INVALID("missing query");
            CHECK(ADD(s->body,"query",STR(s->in,"query")) &&
                  yyjson_mut_obj_add_uint(s->doc,s->body,"top_n",NUM(s->in,"top_n")) &&
                  yyjson_mut_obj_add_bool(s->doc,s->body,"return_documents",yyjson_is_true(GET(s->in,"return_documents"))));
        } else if (cls) {
            path="/v1/classify";
            J *labels=GET(s->in,"labels");
            if (!yyjson_arr_size(labels)) INVALID("missing labels");
            EACH(labels) if (!yyjson_is_str(v) || !yyjson_get_len(v)) INVALID("invalid label");
            CHECK(PUT(s->body,"labels",COPY(labels)));
        } else {
            CHECK(ADD(s->body,jina ? "embedding_type":"encoding_format","base64"));
            if (jina || NUM(s->in,"dimensions"))
                CHECK(yyjson_mut_obj_add_uint(s->doc,s->body,"dimensions",NUM(s->in,"dimensions") ?: 1024));
            if (jina) {
                CHECK(ADD(s->body,"task",*STR(s->in,"task") ? STR(s->in,"task"):"text-matching"));
                const char *flags[]={"truncate","late_chunking","normalized"};
                for (i=0;i<3;i++) if (objects==(i==2) && yyjson_is_true(GET(s->in,flags[i]))) CHECK(yyjson_mut_obj_add_true(s->doc,s->body,flags[i]));
            }
        }
        if (svc_post(s,path)) return -1;
    }
    svc_usage(s,GET(s->root,"usage"));
    if (!rank && !cls) return embeddings(s,count);
    J *results=GET(s->root,rank ? "results":"data");
    if (!yyjson_is_arr(results) || (cls && yyjson_arr_size(results)!=count)) BAD("invalid Jina result");
    EACH(results) if (!yyjson_is_obj(v) || (rank && (!yyjson_is_uint(GET(v,"index")) ||
        NUM(v,"index")>=count || !yyjson_is_num(GET(v,"relevance_score"))))) BAD("invalid Jina row");
    CHECK((s->out->json=yyjson_val_write(results,0,NULL)));
    return 0;
}
