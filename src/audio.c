#include "services.h"
#include <poll.h>
#include <errno.h>
#include <ctype.h>

static V *audio_data(service *s) {
    const chacha_file *f=s->job->files;
    if (f->size>LIMIT) return NULL;
    if (f->data) return svc_b64(s->doc,f->data,f->size);
    char buf[8192];
    while (s->upload.len<f->size) {
        if (cc_check(&s->c)) return NULL;
        size_t cap=f->size-s->upload.len;
        if (cap>sizeof(buf)) cap=sizeof(buf);
        size_t n=f->read(f->context,buf,cap);
        if (!n || n>cap || cc_append(&s->c,&s->upload,buf,n,LIMIT)) return NULL;
    }
    return svc_b64(s->doc,s->upload.data,f->size);
}

static int doubao_asr(service *s,bool task) {
    const char *url=STR(s->in,"url"),*mode=STR(s->in,"mode");
    bool turbo=!task || EQ(mode,"turbo");
    if ((task && (s->job->file_count || (strncmp(url,"https://",8) && strncmp(url,"http://",7)))) ||
        (!task && (s->job->file_count!=1 || *url)) || (*mode && !EQ(mode,turbo ? "turbo":"standard")))
        INVALID("invalid Doubao audio source or mode");
    if (!*s->model) s->model=turbo ? "volc.bigasr.auc_turbo":"volc.seedasr.auc";
    if (cc_uuid(&s->c,s->out->task_id)) return -1;
    V *audio=OBJ(s->body,"audio"),*req=OBJ(s->body,"request");
    J *options=GET(s->in,"request");
    if ((options && !yyjson_is_obj(options)) || GET(options,"model_name") || GET(options,"show_utterances"))
        INVALID("invalid ASR request options");
    CHECK(svc_fields(s,req,options));
    const char *fields[]={"codec","rate","bits","channel","language"};
    for (size_t i=0;i<sizeof(fields)/sizeof(*fields);i++) {
        const char *name=fields[i];
        if (GET(s->in,name)) CHECK(PUT(audio,name,COPY(GET(s->in,name))));
    }
    if (turbo) {
        const char *fmt=STR(s->in,"format");
        if (*fmt && !EQ(fmt,"mp3") && !EQ(fmt,"ogg") && !EQ(fmt,"wav")) INVALID("unsupported turbo audio format");
        const char *unsupported[]={"callback","callback_data","enable_lid","enable_emotion_detection",
            "enable_gender_detection","show_volume","show_speech_rate"};
        for (size_t i=0;i<sizeof(unsupported)/sizeof(*unsupported);i++)
            if (GET(options,unsupported[i])) UNSUP("unsupported turbo request option");
    }
    CHECK(ADD(req,"model_name","bigmodel"));
    CHECK(yyjson_mut_obj_add_true(s->doc,req,"show_utterances"));
    if (task) CHECK(ADD(audio,"url",url));
    else {
        V *data=audio_data(s);
        if (!data) {
            if (s->c.err->code) return -1;
            INVALID("invalid audio bytes");
        }
        CHECK(PUT(audio,"data",data));
    }
    if (!turbo) {
        const char *fmt=STR(s->in,"format");
        if (!*fmt) {
            const char *dot=strrchr(url,'.');
            if (!dot) INVALID("audio format required");
            size_t len=strcspn(dot+1,"?#");
            if (!len || len>4) INVALID("invalid audio extension");
            memcpy(s->content_type,dot+1,len);
            fmt=s->content_type;
        }
        if (!EQ(fmt,"wav") && !EQ(fmt,"mp3") && !EQ(fmt,"ogg") && !EQ(fmt,"spx") &&
            !EQ(fmt,"amr") && !EQ(fmt,"aac") && !EQ(fmt,"m4a")) INVALID("unsupported standard audio format");
        CHECK(ADD(audio,"format",fmt));
    }
    snprintf(s->extra,sizeof(s->extra),"X-Api-Resource-Id: %s\r\nX-Api-Request-Id: %s\r\nX-Api-Sequence: -1\r\n",s->model,s->out->task_id);
    if (svc_post(s,turbo ? "/api/v3/auc/bigmodel/recognize/flash":"/api/v3/auc/bigmodel/submit")) return -1;
    if (s->out->task_status!=20000000) BAD("Doubao ASR submission failed");
    if (!turbo) {
        *strstr(s->extra,"X-Api-Sequence")=0;
        yyjson_mut_doc_set_root(s->doc,yyjson_mut_obj(s->doc));
        for (;;) {
            long next=cc_now()+(s->job->poll_ms>0 ? s->job->poll_ms:1000);
            if (next>s->c.deadline) next=s->c.deadline;
            struct pollfd p={s->job->cancel_fd ? *s->job->cancel_fd:-1,POLLIN,0};
            long left;
            while ((left=next-cc_now())>0) {
                int rc=poll(&p,1,left);
                if (rc>0) return cc_fail(&s->c,CHACHA_CANCELLED,"task cancelled");
                if (rc<0 && errno!=EINTR) return cc_fail(&s->c,CHACHA_NETWORK,"task wait failed");
            }
            if (svc_post(s,"/api/v3/auc/bigmodel/query")) return -1;
            int status=s->out->task_status;
            if (status==20000000) break;
            if (status!=20000001 && status!=20000002) BAD("Doubao task failed");
        }
    }
    J *result=GET(s->root,"result");
    if (!yyjson_is_obj(result)) BAD("missing transcription");
    s->out->seconds=yyjson_get_num(GET(GET(s->root,"audio_info"),"duration"))/1000;
    CHECK((s->out->text=strdup(STR(result,"text"))));
    V *segments=yyjson_mut_arr(s->doc);
    size_t i,n;
    J *v;
    EACH(GET(result,"utterances")) {
        V *seg=yyjson_mut_arr_add_obj(s->doc,segments);
        CHECK(ADD(seg,"text",STR(v,"text")) &&
              yyjson_mut_obj_add_real(s->doc,seg,"start",yyjson_get_num(GET(v,"start_time"))/1000) &&
              yyjson_mut_obj_add_real(s->doc,seg,"end",yyjson_get_num(GET(v,"end_time"))/1000));
    }
    CHECK((s->out->json=yyjson_mut_val_write(segments,0,NULL)));
    return 0;
}

int svc_sound(service *s,const void *bytes,size_t n) {
    if (cc_check(&s->c)) return -1;
    if (n>LIMIT-s->sound_size) BAD("speech too large");
    s->sound_size+=n;
    if (!s->job->on_audio) return cc_append(&s->c,&s->audio,bytes,n,LIMIT);
    int rc=s->job->on_audio(s->job->context,bytes,n);
    if (rc) {
        s->c.err->callback_code=rc;
        return cc_fail(&s->c,CHACHA_CALLBACK,"speech callback stopped");
    }
    return cc_check(&s->c);
}

static int speech_event(service *s,J *event) {
    if (!yyjson_is_obj(event) || !svc_unique(event,0)) BAD("invalid speech event");
    if (EQ(s->provider,"doubao_speech")) {
        const char *kind=STR(event,"event"),*reason=STR(event,"reason");
        if (EQ(kind,"ready")) return 0;
        if (EQ(kind,"final")) {
            if (!yyjson_is_true(GET(event,"is_final")) || (*reason && !EQ(reason,"TTS_STREAM_FINAL_REASON_CLOSED")))
                BAD("abnormal speech termination");
            s->terminal=true;
            return 0;
        }
        if (!EQ(kind,"audio")) BAD("Doubao speech error");
        size_t n;
        unsigned char *bytes=svc_decode(STR(event,"audio"),&n);
        if (!bytes) BAD("invalid speech audio");
        int rc=svc_sound(s,bytes,n);
        free(bytes);
        return rc;
    }
    J *base=GET(event,"base_resp"),*data=GET(event,"data"),*info=GET(event,"extra_info");
    if (!yyjson_is_uint(GET(base,"status_code")) || NUM(base,"status_code")) BAD("MiniMax speech error");
    if (info) {
        s->out->characters=NUM(info,"usage_characters");
        s->out->seconds=yyjson_get_num(GET(info,"audio_length"))/1000;
    }
    s->terminal=NUM(data,"status")==2;
    const char *hex=STR(data,"audio");
    size_t n=strlen(hex);
    if (!n) return 0;
    if (n%2 || strspn(hex,"0123456789abcdefABCDEF")!=n) BAD("invalid hex audio");
    unsigned char *bytes=malloc(n/2);
    CHECK(bytes);
    for (size_t i=0;i<n;i++) {
        int value=isdigit(hex[i]) ? hex[i]-'0':tolower(hex[i])-'a'+10;
        if (i%2) bytes[i/2]|=value;
        else bytes[i/2]=value<<4;
    }
    int rc=svc_sound(s,bytes,n/2);
    free(bytes);
    return rc;
}

int svc_audio_line(service *s,char *line) {
    line+=strspn(line," \t\r");
    if (!strncmp(line,"data:",5)) line+=5;
    else if (*line==':' || !strncmp(line,"event:",6)) return 0;
    size_t len=strlen(line);
    while (len && !s->terminal) {
        size_t ws=strspn(line," \t\r");
        line+=ws;
        len-=ws;
        if (!len) break;
        yyjson_doc *doc=yyjson_read(line,len,YYJSON_READ_STOP_WHEN_DONE);
        if (!doc) BAD("invalid speech stream");
        size_t used=yyjson_doc_get_read_size(doc);
        int rc=speech_event(s,yyjson_doc_get_root(doc));
        yyjson_doc_free(doc);
        if (rc) return -1;
        len-=used;
        line+=used;
    }
    return 0;
}

static int speech(service *s,bool mini,bool doubao) {
    const char *input=STR(s->in,"input"),*voice=STR(s->in,"voice"),*fmt=STR(s->in,"format");
    if (!*input || s->job->file_count || !*s->route.key) INVALID("missing speech input or key");
    bool oa=EQ(s->provider,"openai");
    if (!oa && !mini && !doubao) UNSUP("unsupported speech provider");
    if (!*fmt) fmt=oa ? "wav":"mp3";
    s->format=fmt;
    J *speed=GET(s->in,"speed");
    if (speed && (yyjson_get_num(speed)<(oa ? .25:.5) || yyjson_get_num(speed)>(oa ? 1.5:2))) INVALID("invalid speech speed");
    if (oa) {
        if (!*s->model || !(EQ(fmt,"wav") || EQ(fmt,"pcm") || EQ(fmt,"pcma") || EQ(fmt,"pcmu")))
            INVALID("invalid realtime model or format");
        s->websocket=true;
        if (s->route.exchange(&s->c,NULL,0)!=1) return -1;
    } else {
        if (!(EQ(fmt,"pcm") || EQ(fmt,"mp3") || (doubao ? EQ(fmt,"ogg_opus"):EQ(fmt,"wav") || EQ(fmt,"flac"))))
            INVALID("unsupported speech format");
        if (!*s->model) s->model=mini ? "speech-2.8-hd":"doubao-seed-tts-3.0";
        CHECK(ADD(s->body,mini ? "model":"model_id",s->model) && ADD(s->body,"text",input));
        V *audio=OBJ(s->body,mini ? "audio_setting":"output_format");
        CHECK(ADD(audio,"format",fmt));
        if (mini || GET(s->in,"sample_rate"))
            CHECK(yyjson_mut_obj_add_uint(s->doc,audio,"sample_rate",NUM(s->in,"sample_rate") ?: 32000));
        const char *inst=STR(s->in,"instructions");
        if ((mini && *voice) || speed || *inst) {
            V *settings=OBJ(s->body,mini ? "voice_setting":"voice_settings");
            if (mini && *voice) CHECK(ADD(settings,"voice_id",voice));
            if (speed) CHECK(PUT(settings,"speed",COPY(speed)));
            if (*inst && mini) UNSUP("MiniMax speech instructions");
            if (*inst) CHECK(yyjson_mut_arr_add_str(s->doc,ARR(settings,"instructions"),inst));
        }
        if (mini) {
            CHECK(yyjson_mut_obj_add_true(s->doc,s->body,"stream") &&
                  yyjson_mut_obj_add_true(s->doc,OBJ(s->body,"stream_options"),"exclude_aggregated_audio"));
        } else {
            if (!svc_safe(voice) || strchr(voice,'/')) INVALID("missing or invalid voice");
            if (!s->route.custom_base) s->route.host="voice.cn-beijing.volces.com";
            if (cc_uuid(&s->c,s->out->task_id)) return -1;
            snprintf(s->extra,sizeof(s->extra),"X-Request-Id: %s\r\n",s->out->task_id);
            snprintf(s->path,sizeof(s->path),"/api/v3/text-to-speech/%s/streaming",voice);
        }
        s->stream=true;
        if (svc_post(s,mini ? "/v1/t2a_v2":s->path)) return -1;
    }
    if (!s->terminal || !s->sound_size) BAD("incomplete speech stream");
    if (s->job->on_audio) return 0;
    const char *mime=EQ(fmt,"wav") ? "audio/wav":EQ(fmt,"mp3") ? "audio/mpeg":
        EQ(fmt,"ogg_opus") ? "audio/ogg":EQ(fmt,"flac") ? "audio/flac":
        EQ(fmt,"pcma") ? "audio/pcma":EQ(fmt,"pcmu") ? "audio/pcmu":"audio/pcm";
    return svc_asset(s,mime,NULL,NULL);
}

int svc_audio(service *s) {
    bool mini=EQ(s->provider,"minimax"),doubao=EQ(s->provider,"doubao_speech");
    bool task=s->job->operation==CHACHA_AUDIO_TASK;
    if (mini && (EQ(s->route.path,"/anthropic") || EQ(s->route.path,"/v1"))) s->route.path="";
    if (s->job->operation==CHACHA_SPEECH) return speech(s,mini,doubao);
    if (doubao) return doubao_asr(s,task);
    if (task && !mini) UNSUP("audio tasks require Doubao or MiniMax");
    if (mini && !*s->model) s->model="asr-1.0";
    if (!*s->model || s->job->file_count!=1 || GET(s->in,"file") || GET(s->in,"url")) INVALID("audio file and model required");
    CHECK(svc_fields(s,s->body,s->in));
    if (EQ(s->provider,"cloudflare")) {
        if (GET(s->in,"audio")) INVALID("conflicting audio sources");
        V *data=audio_data(s);
        if (!data) {
            if (s->c.err->code) return -1;
            INVALID("invalid audio data");
        }
        CHECK(PUT(s->body,"audio",data));
        if (svc_cf(s)) return -1;
        if (yyjson_is_str(s->root)) {
            CHECK((s->out->text=strdup(yyjson_get_str(s->root))));
            return 0;
        }
    } else {
        if (!mini && !EQ(s->provider,"openai")) UNSUP("unsupported audio provider");
        if (!mini && s->job->files->size>25*1024*1024) INVALID("audio exceeds 25 MiB");
        CHECK(ADD(s->body,"model",s->model));
        if (mini) {
            const char *format=STR(s->in,"response_format");
            if (*format && !EQ(format,"json") && !EQ(format,"verbose_json")) INVALID("invalid ASR response format");
            if (yyjson_is_true(GET(s->in,"stream"))) UNSUP("streaming ASR");
            yyjson_mut_obj_remove_key(s->body,"stream");
            CHECK(ADD(s->body,"stream","false"));
        }
        if (mini && !GET(s->in,"response_format")) CHECK(ADD(s->body,"response_format","verbose_json"));
        if (svc_multipart(s,"file") || svc_post(s,mini ? "/v1/speech_to_text":"/audio/transcriptions")) return -1;
        if (s->out->text) return 0;
    }
    if (mini && !yyjson_is_obj(GET(s->root,"base_resp"))) BAD("missing MiniMax status");
    if (!yyjson_is_str(GET(s->root,"text"))) BAD("missing transcription");
    CHECK((s->out->text=strdup(STR(s->root,"text"))));
    J *usage=GET(s->root,"usage"),*segments=GET(s->root,"segments");
    svc_usage(s,usage);
    s->out->seconds=yyjson_get_num(GET(usage,"seconds")) ?: yyjson_get_num(GET(s->root,"duration"));
    if (segments) CHECK((s->out->json=yyjson_val_write(segments,0,NULL)));
    return 0;
}
