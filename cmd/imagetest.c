#include "args.h"
#include "services.h"
#include <sys/stat.h>
#include <errno.h>

static bool sample(chacha_file *file,const char *path) {
    FILE *f=fopen(path,"rb");
    if (!f) return false;
    bool ok=false;
    if (!fseek(f,0,SEEK_END)) {
        long n=ftell(f);
        rewind(f);
        if (n>0 && n<=LIMIT) {
            void *buf=malloc(n);
            const char *ext=strrchr(path,'.');
            *file=(chacha_file){.size=n,.data=buf,.filename=strrchr(path,'/') ? strrchr(path,'/')+1:path,
                .mime_type=ext && EQ(ext,".png") ? "image/png":ext && EQ(ext,".webp") ? "image/webp":"image/jpeg"};
            ok=buf && fread(buf,1,n,f)==(size_t)n;
        }
    }
    fclose(f);
    return ok;
}

static int generate(arguments a,const char *dir,const char *provider,bool edit) {
    bool gem=EQ(provider,"gemini");
    const char *model=option(a,gem ? "gemini-model":"openai-model",gem ? "gemini-3.1-flash-image":"gpt-image-2");
    const char *prompt=edit ? option(a,"edit-prompt","Redraw the first two subjects in the style of the third image."):
        option(a,"prompt","A compact desk lamp on a plain background, product photo, soft natural light");
    chacha_error err;
    chacha_client *cl=chacha_client_from_env(provider,&err);
    chacha_file files[3]={0};
    chacha_output out={0};
    D *d=yyjson_mut_doc_new(NULL);
    V *body=yyjson_mut_obj(d);
    yyjson_mut_doc_set_root(d,body);
    yyjson_mut_obj_add_str(d,body,"prompt",prompt);
    char *input=yyjson_mut_write(d,0,NULL);
    yyjson_mut_doc_free(d);
    int rc=1;
    if (!cl || !input) goto done;
    if (edit) {
        const char *paths[]={option(a,"sample1","../uniai/cmd/imagetest/sample-1.jpg"),
            option(a,"sample2","../uniai/cmd/imagetest/sample-2.jpg"),option(a,"sample3","../uniai/cmd/imagetest/sample-3.png")};
        for (int i=0;i<3;i++) if (!sample(files+i,paths[i])) { fprintf(stderr,"missing sample %d\n",i+1); goto done; }
    }
    chacha_job job={.operation=edit ? CHACHA_EDIT_IMAGE:CHACHA_IMAGE,.model=model,.input_json=input,.files=files,.file_count=edit ? 3:0};
    if (!chacha_run(cl,&job,&out,&err)) {
        fprintf(stderr,"%s failed code=%d http=%d\n",provider,err.code,err.http_status);
        goto done;
    }
    for (size_t i=0;i<out.asset_count;i++) {
        chacha_asset *asset=out.assets+i;
        const char *ext=!asset->data ? "url":EQ(asset->mime_type,"image/jpeg") ? "jpg":
            EQ(asset->mime_type,"image/webp") ? "webp":"png";
        char path[4096];
        if (snprintf(path,sizeof(path),"%s/%s-%s-%zu.%s",dir,provider,edit ? "edit":"generate",i+1,ext)>=(int)sizeof(path)) goto done;
        FILE *f=fopen(path,"wbx");
        if (!f) { perror("image output"); goto done; }
        bool ok=asset->data ? fwrite(asset->data,1,asset->size,f)==asset->size:fputs(asset->url,f)>=0;
        if (fclose(f) || !ok) goto done;
        puts(path);
    }
    if (out.usage.currency) printf("cost=%.10g %s\n",out.usage.cost,out.usage.currency);
    rc=0;
done:
    for (int i=0;i<3;i++) free((void *)files[i].data);
    chacha_output_free(&out);
    chacha_client_free(cl);
    free(input);
    return rc;
}

int main(int argc,char **argv) {
    arguments a={argc,argv};
    if (flag(a,"help")) {
        puts("imagetest --provider openai|gemini|all --mode generate|edit|all --out DIR [--prompt TEXT] [--sample1 FILE --sample2 FILE --sample3 FILE]");
        return 0;
    }
    if (!valid_options(a,1,argc,
        "gemini-model= openai-model= edit-prompt= prompt= sample1= sample2= sample3= out= mode= "
        "provider=")) return 2;
    const char *dir=option(a,"out","out"),*mode=option(a,"mode","all"),*p=option(a,"provider","all");
    if ((!EQ(mode,"all") && !EQ(mode,"generate") && !EQ(mode,"edit")) ||
        (!EQ(p,"all") && !EQ(p,"openai") && !EQ(p,"gemini"))) return 2;
    if (mkdir(dir,0700) && errno!=EEXIST) return 2;
    int rc=0;
    const char *providers[]={"openai","gemini"};
    for (int i=0;i<2;i++) if (EQ(p,"all") || EQ(p,providers[i])) {
        if (!EQ(mode,"edit")) rc|=generate(a,dir,providers[i],false);
        if (!EQ(mode,"generate")) rc|=generate(a,dir,providers[i],true);
    }
    return rc;
}
