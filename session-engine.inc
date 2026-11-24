/* One retained engine; shares only the provider's existing private helpers.
 * Included once by provider.c. SPDX-License-Identifier: GPL-3.0-or-later */
struct source_metadata {int exists;dev_t device;ino_t inode;mode_t mode;off_t size;struct timespec modified,changed;};
struct warm_snapshot {char values[OPTIONS][VALUE+1];int custom[3];struct source_metadata files[6];char directory[64];const struct language *lang;int preset,rate;};
static void reset_values(void)
{
 memset(values,0,sizeof values);memset(custom_eq,0,sizeof custom_eq);
 for(size_t i=0;i<count;i++)strcpy(values[i],options[i].initial);
}
static int metadata(const char *path,int optional,struct source_metadata *out)
{
 struct stat st;if(lstat(path,&st)){return optional&&errno==ENOENT;}
 if(!S_ISREG(st.st_mode))return 0;out->exists=1;out->device=st.st_dev;out->inode=st.st_ino;out->mode=st.st_mode;out->size=st.st_size;
 out->modified=st.st_mtim;out->changed=st.st_ctim;return 1;
}
static int make_snapshot(const struct eloq_request *r,struct warm_snapshot *snapshot)
{
 memset(snapshot,0,sizeof *snapshot);reset_values();
 char directory[PATH_MAX],path[PATH_MAX];int lock=config_lock(0,directory,path);
 if(lock<0)return 0;int ok=read_config(path);close(lock);if(!ok)return 0;
 memcpy(snapshot->values,values,sizeof values);memcpy(snapshot->custom,custom_eq,sizeof custom_eq);
 snapshot->lang=r->lang;snapshot->preset=r->preset;snapshot->rate=r->rate;
 static const char *keys[]={"dictionary_main","dictionary_root","dictionary_abbreviations"};
 static const char *suffix[]={"main.dic","Root.dic","abbr.dic"};
 int community=number("community_dictionaries"),personal=0;for(int i=0;i<3;i++)personal|=!!*value(keys[i]);
 if(!community&&!personal)return 1;
 strcpy(snapshot->directory,"/tmp/reloq-warm-dict-XXXXXX");
 if(!mkdtemp(snapshot->directory)){snapshot->directory[0]=0;return 0;}
 for(int i=0;i<3;i++){
  char target[PATH_MAX],relative[128];
  snprintf(target,sizeof target,"%s/%s%s",snapshot->directory,r->lang->prefix,suffix[i]);
  FILE *f=fopen(target,"wb");if(!f)return 0;ok=1;
  if(community){snprintf(relative,sizeof relative,"/opt/share/tts-eloquence/dictionaries/%s%s",r->lang->prefix,suffix[i]);
   ok=rooted(path,relative)&&metadata(path,1,&snapshot->files[i])&&file_copy(f,path,1);}
  if(ok&&*value(keys[i]))ok=rooted(path,value(keys[i]))&&metadata(path,0,&snapshot->files[i+3])&&file_copy(f,path,0);
  if(fclose(f))ok=0;if(!ok)return 0;
 }return 1;
}
static int same_metadata(const struct source_metadata *a,const struct source_metadata *b)
{
 return a->exists==b->exists&&(!a->exists||(a->device==b->device&&a->inode==b->inode&&a->mode==b->mode&&a->size==b->size&&
 a->modified.tv_sec==b->modified.tv_sec&&a->modified.tv_nsec==b->modified.tv_nsec&&a->changed.tv_sec==b->changed.tv_sec&&a->changed.tv_nsec==b->changed.tv_nsec));
}
static int same_file(const char *a,const char *b)
{
 FILE *x=fopen(a,"rb"),*y=fopen(b,"rb");if(!x||!y){if(x)fclose(x);if(y)fclose(y);return 0;}
 unsigned char xb[8192],yb[8192];int same=1;
 for(;;){size_t nx=fread(xb,1,sizeof xb,x),ny=fread(yb,1,sizeof yb,y);if(nx!=ny||memcmp(xb,yb,nx)){same=0;break;}if(!nx){if(ferror(x)||ferror(y))same=0;break;}}
 fclose(x);fclose(y);return same;
}
static int same_snapshot(const struct warm_snapshot *a,const struct warm_snapshot *b)
{
 if(a->lang!=b->lang||a->preset!=b->preset||a->rate!=b->rate||memcmp(a->values,b->values,sizeof a->values)||memcmp(a->custom,b->custom,sizeof a->custom))return 0;
 for(int i=0;i<6;i++)if(!same_metadata(a->files+i,b->files+i))return 0;
 if(!*a->directory||!*b->directory)return !*a->directory&&!*b->directory;
 static const char *suffix[]={"main.dic","Root.dic","abbr.dic"};
 for(int i=0;i<3;i++){char x[PATH_MAX],y[PATH_MAX];snprintf(x,sizeof x,"%s/%s%s",a->directory,a->lang->prefix,suffix[i]);snprintf(y,sizeof y,"%s/%s%s",b->directory,b->lang->prefix,suffix[i]);if(!same_file(x,y))return 0;}
 return 1;
}

struct eloq_engine { ECIHand handle;struct warm_snapshot cached; };
int eloq_request_check(struct eloq_request *r)
{
 if(r->rate<80||r->rate>450||!r->bytes||r->bytes>ELOQ_TEXT_LIMIT||!utf8(r->text,r->bytes,0))return 0;
 r->lang=NULL;
 for(size_t i=0;i<sizeof languages/sizeof *languages;i++)for(int v=1;v<=8;v++){
  char candidate[40];if(i)snprintf(candidate,sizeof candidate,"%s-v%d",languages[i].locale,v);else snprintf(candidate,sizeof candidate,"v%d",v);
  if(!strcmp(candidate,r->voice)){r->lang=languages+i;r->preset=v;}
 }
 return r->lang!=NULL;
}
struct eloq_engine *eloq_engine_new(void){return calloc(1,sizeof(struct eloq_engine));}
void eloq_engine_drop(struct eloq_engine *e)
{
 if(!e)return;if(e->handle)eciDelete(e->handle);e->handle=NULL;
 if(e->cached.lang)remove_dictionary(e->cached.directory,e->cached.lang);
 memset(&e->cached,0,sizeof e->cached);
}
void eloq_engine_free(struct eloq_engine *e){if(e){eloq_engine_drop(e);free(e);}}
int eloq_engine_prepare(struct eloq_engine *e,const struct eloq_request *r,int *reused)
{
 struct warm_snapshot next;*reused=0;
 if(!make_snapshot(r,&next)){remove_dictionary(next.directory,r->lang);return 0;}
 *reused=e->handle&&same_snapshot(&e->cached,&next);
 if(*reused)remove_dictionary(next.directory,r->lang);
 else {
  eloq_engine_drop(e);e->cached=next;e->handle=eciNewEx(r->lang->dialect);
  if(!e->handle||!apply(e->handle,r->preset,r->rate)||(*next.directory&&!eciSetDictionaryPath(e->handle,next.directory))){
   eloq_engine_drop(e);return 0;
  }
 }
 atomic_store(&cancelled,0);return 1;
}
void eloq_engine_cancel(struct eloq_engine *e){atomic_store(&cancelled,1);if(e&&e->handle)eciStop(e->handle);}
int eloq_engine_cancelled(void){return atomic_load(&cancelled);}
int eloq_engine_render(struct eloq_engine *e,const struct eloq_request *r,int descriptor)
{
 struct output out={.fd=descriptor};int flags=fcntl(descriptor,F_GETFL);
 if(flags<0||fcntl(descriptor,F_SETFL,flags|O_NONBLOCK)<0)return 1;
 eciRegisterCallback(e->handle,callback,&out);
 int ok=eciSetOutputBuffer(e->handle,1024,out.pcm)&&eciClearInput(e->handle)&&eciAddTextUtf8(e->handle,r->text,r->bytes,0)&&
  wav(number("sample_rate"),descriptor)&&eciSynthesize(e->handle)&&eciSynchronize(e->handle)&&!atomic_load(&cancelled)&&!out.failed;
 eciRegisterCallback(e->handle,NULL,NULL);(void)eciSetOutputBuffer(e->handle,0,NULL);
 (void)fcntl(descriptor,F_SETFL,flags);return ok?0:1;
}
