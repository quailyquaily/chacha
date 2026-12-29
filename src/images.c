#include "services.h"

static int gemini(service *s,const char *prompt,size_t count) {
    bool predict=!strncmp(s->model,"imagen-",7);
    const char *ratio=STR(s->in,"aspect_ratio");
    if (!*ratio) ratio="1:1";
    if (predict) {
        if (s->job->file_count) UNSUP("Imagen edit unsupported");
        V *instances=ARR(s->body,"instances"),*params=OBJ(s->body,"parameters");
        CHECK(ADD(yyjson_mut_arr_add_obj(s->doc,instances),"prompt",prompt) &&
              ADD(params,"aspectRatio",ratio) && yyjson_mut_obj_add_uint(s->doc,params,"sampleCount",count));
        const char *safety=STR(s->in,"safety_filter_level"),*person=STR(s->in,"person_generation");
        CHECK(ADD(params,"safetyFilterLevel",*safety ? safety:"BLOCK_ONLY_HIGH") &&
              ADD(params,"personGeneration",*person ? person:"ALLOW_ADULT"));
        count=1;
    } else {
        V *contents=ARR(s->body,"contents"),*msg=yyjson_mut_arr_add_obj(s->doc,contents);
        V *parts=ARR(msg,"parts"),*config=OBJ(s->body,"generationConfig");
        CHECK(ADD(yyjson_mut_arr_add_obj(s->doc,parts),"text",prompt));
        for (size_t i=0;i<s->job->file_count;i++) {
            const chacha_file *f=s->job->files+i;
            if (!f->data || !f->mime_type) INVALID("inline image requires bytes and MIME type");
            V *part=yyjson_mut_arr_add_obj(s->doc,parts),*data=OBJ(part,"inlineData");
            CHECK(ADD(data,"mimeType",f->mime_type) && PUT(data,"data",svc_b64(s->doc,f->data,f->size)));
        }
        if (GET(s->in,"response_modalities")) CHECK(PUT(config,"responseModalities",COPY(GET(s->in,"response_modalities"))));
        else {
            V *m=ARR(config,"responseModalities");
            CHECK(yyjson_mut_arr_add_str(s->doc,m,"TEXT") && yyjson_mut_arr_add_str(s->doc,m,"IMAGE"));
        }
        V *cfg=OBJ(config,"imageConfig");
        CHECK(ADD(cfg,"aspectRatio",ratio));
        if (*STR(s->in,"image_size")) CHECK(ADD(cfg,"imageSize",STR(s->in,"image_size")));
    }
    snprintf(s->path,sizeof(s->path),"/v1beta/models/%s:%s",s->model,predict ? "predict":"generateContent");
    chacha_usage total={0};
    for (size_t j=0;j<count;j++) {
        if (svc_post(s,s->path)) return -1;
        s->out->usage=(chacha_usage){0};
        svc_usage(s,GET(s->root,"usageMetadata"));
        svc_price(s);
        cc_merge_usage(&total,&s->out->usage);
        size_t i,n;
        J *v;
        EACH(GET(s->root,"predictions")) {
            if (svc_asset(s,STR(v,"mimeType"),STR(v,"bytesBase64Encoded"),NULL)) return -1;
        }
        EACH(GET(s->root,"candidates")) {
            size_t k,m;
            J *part;
            yyjson_arr_foreach(GET(GET(v,"content"),"parts"),k,m,part) {
                J *data=GET(part,"inlineData") ?: GET(part,"inline_data");
                J *file=GET(part,"fileData");
                if (file && svc_asset(s,STR(file,"mimeType"),NULL,STR(file,"fileUri"))) return -1;
                if (data && svc_asset(s,STR(data,"mimeType"),STR(data,"data"),NULL)) return -1;
                if (*STR(part,"text") && cc_append(&s->c,&s->upload,STR(part,"text"),strlen(STR(part,"text")),LIMIT)) return -1;
            }
        }
    }
    s->out->usage=total;
    s->out->text=s->upload.data;
    s->upload.data=NULL;
    if (!s->out->asset_count) BAD("missing Gemini image");
    return 0;
}

static int validate_openai(service *s,const char *fmt,size_t count) {
    J *in=s->in;
    const char *q=STR(in,"quality"),*bg=STR(in,"background"),*mod=STR(in,"moderation");
    const char *size=STR(in,"size"),*complexity=STR(in,"complexity");
    bool latest=!strncmp(s->model,"gpt-image-2.6",13);
    bool extended=latest || !strncmp(s->model,"gpt-image-2.5",13);
    bool custom=extended || !strncmp(s->model,"gpt-image-2",11);
    bool gif=EQ(fmt,"gif"),svg=EQ(fmt,"svg");
    if (*q && !EQ(q,"auto") && !EQ(q,"low") && !EQ(q,"medium") && !EQ(q,"high") &&
        !(extended && (EQ(q,"xhigh") || EQ(q,"max")))) INVALID("invalid image quality");
    if (*fmt && !EQ(fmt,"png") && !EQ(fmt,"jpeg") && !EQ(fmt,"webp") && !(latest && (gif || svg)))
        INVALID("invalid output format");
    if (*bg && !EQ(bg,"auto") && !EQ(bg,"transparent") && !EQ(bg,"opaque")) INVALID("invalid background");
    if (EQ(bg,"transparent") && ((custom && !extended) || (*fmt && !EQ(fmt,"png") && !EQ(fmt,"webp"))))
        INVALID("unsupported transparency");
    if (*mod && !EQ(mod,"auto") && !EQ(mod,"low")) INVALID("invalid moderation");
    if (*complexity && (!latest || !(EQ(complexity,"low") || EQ(complexity,"medium") || EQ(complexity,"high"))))
        INVALID("invalid image complexity");
    if (svg && (count!=1 || s->job->file_count)) INVALID("SVG requires single image generation");
    if (GET(in,"output_compression") && (!yyjson_is_uint(GET(in,"output_compression")) ||
        NUM(in,"output_compression")>100 || !(EQ(fmt,"jpeg") || EQ(fmt,"webp")))) INVALID("invalid image compression");
    if (GET(in,"frame_count") && (!gif || NUM(in,"frame_count")<2 || NUM(in,"frame_count")>16))
        INVALID("invalid frame count");
    if (GET(in,"frame_duration_ms") && (!gif || NUM(in,"frame_duration_ms")<20 || NUM(in,"frame_duration_ms")>2000))
        INVALID("invalid frame duration");
    if (*size && !EQ(size,"auto")) {
        if (!custom && !EQ(size,"1024x1024") && !EQ(size,"1024x1536") && !EQ(size,"1536x1024")) INVALID("invalid size");
        unsigned w,h;
        char extra;
        if (sscanf(size,"%5ux%5u%c",&w,&h,&extra)!=2 || !w || !h || w%16 || h%16 ||
            (!gif && (w>3840 || h>3840 || w>3*h || h>3*w || w*h<655360 || w*h>8294400)))
            INVALID("invalid dimensions");
    }
    for (size_t i=0;i<s->job->file_count;i++) {
        const char *mime=s->job->files[i].mime_type;
        if (!mime || (!EQ(mime,"image/png") && !EQ(mime,"image/jpeg") && !EQ(mime,"image/webp")))
            INVALID("image edit requires PNG, JPEG or WebP");
    }
    return 0;
}

int svc_images(service *s) {
    const char *prompt=STR(s->in,"prompt"),*fmt=STR(s->in,"output_format");
    size_t count=NUM(s->in,"n") ?: NUM(s->in,"count") ?: 1;
    bool edit=s->job->operation==CHACHA_EDIT_IMAGE;
    if (!*s->model && EQ(s->provider,"gemini")) s->model=edit ? "gemini-3.1-flash-image":"imagen-3.0-generate-002";
    if (!*prompt || !*s->model || count>256 || edit!=!!s->job->file_count) INVALID("invalid image request");
    if (EQ(s->provider,"gemini")) return gemini(s,prompt,count);
    bool cf=EQ(s->provider,"cloudflare");
    if (!cf && !EQ(s->provider,"openai")) UNSUP("unsupported image provider");
    if (cf && edit) UNSUP("Cloudflare image edit unsupported");
    CHECK(svc_fields(s,s->body,s->in));
    yyjson_mut_obj_remove_key(s->body,"count");
    yyjson_mut_obj_remove_key(s->body,"n");
    if (cf) {
        yyjson_mut_obj_remove_key(s->body,"multipart");
        if (count>1) CHECK(yyjson_mut_obj_add_uint(s->doc,s->body,"num_images",count));
        if (yyjson_is_true(GET(s->in,"multipart")) && svc_multipart(s,"image")) return -1;
        if (svc_cf(s)) return -1;
        if (s->out->asset_count) return 0;
    } else {
        if (validate_openai(s,fmt,count)) return -1;
        if (count>10 || s->job->file_count>16 || GET(s->in,"image")) INVALID("invalid image count or input");
        CHECK(ADD(s->body,"model",s->model) && yyjson_mut_obj_add_uint(s->doc,s->body,"n",count));
        if (!GET(s->in,"quality")) CHECK(ADD(s->body,"quality","medium"));
        if (!GET(s->in,"size")) CHECK(ADD(s->body,"size","1024x1024"));
        if (!GET(s->in,"background")) CHECK(ADD(s->body,"background","auto"));
        if (edit && svc_multipart(s,"image[]")) return -1;
        if (svc_post(s,edit ? "/images/edits":"/images/generations")) return -1;
    }
    svc_usage(s,GET(s->root,"usage"));
    const char *mime=EQ(fmt,"jpeg") || EQ(fmt,"jpg") ? "image/jpeg":EQ(fmt,"webp") ? "image/webp":
        EQ(fmt,"gif") ? "image/gif":EQ(fmt,"svg") ? "image/svg+xml":"image/png";
    if (*STR(s->root,"mime_type")) mime=STR(s->root,"mime_type");
    J *rows=GET(s->root,"images") ?: GET(s->root,"data");
    if (cf && (yyjson_is_str(s->root) || *STR(s->root,"image")))
        return svc_asset(s,mime,yyjson_is_str(s->root) ? yyjson_get_str(s->root):STR(s->root,"image"),NULL);
    size_t i,n;
    J *v;
    EACH(rows) {
        const char *data=yyjson_is_str(v) ? yyjson_get_str(v):STR(v,"b64_json");
        if (!*data) data=STR(v,"image");
        if (svc_asset(s,mime,data,STR(v,"url"))) return -1;
        if (*STR(v,"revised_prompt") && !s->out->text) CHECK((s->out->text=strdup(STR(v,"revised_prompt"))));
    }
    if (!s->out->asset_count) BAD("empty image result");
    return 0;
}
