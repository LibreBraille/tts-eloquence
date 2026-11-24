/* Streaming UTF-8 provider for pinned ReLoq C. SPDX-License-Identifier: GPL-3.0-or-later */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include "reloq_eci.h"
#include "session.h"

#define OPTIONS 64
#define VALUE 4096
#define CONFIG_LIMIT 65536
struct option {const char *key,*type,*label,*initial; int min,max,step,param;};
static struct option options[OPTIONS]={
 {"gender","int","Gender (0 male, 1 female; empty uses voice)","",0,1,1,RELOQ_ECI_GENDER},
 {"head_size","int","Head size (empty uses voice)","",0,100,1,RELOQ_ECI_HEAD_SIZE},
 {"pitch","int","Pitch (empty uses voice)","",0,100,1,RELOQ_ECI_NATIVE_PITCH},
 {"inflection","int","Inflection (empty uses voice)","",0,100,1,RELOQ_ECI_NATIVE_INFLECTION},
 {"roughness","int","Roughness (empty uses voice)","",0,100,1,RELOQ_ECI_ROUGHNESS},
 {"breathiness","int","Breathiness (empty uses voice)","",0,100,1,RELOQ_ECI_BREATHINESS},
 {"volume","int","Volume (empty uses voice)","",0,100,1,RELOQ_ECI_NATIVE_VOLUME},
 {"rate_mode","choice","Speech rate source","common",0,0,0,-1},
 {"native_speed","int","Native speed (empty uses voice)","",0,250,1,-1},
 {"exact_wpm","int","Override words per minute","190",1,6000,1,-1},
 {"pitch_hz","int","Exact pitch in Hz (empty uses voice scale)","",1,24000,1,-1},
 {"sample_rate","choice","Sample rate","11025",0,0,0,-1},
 {"pause_mode","choice","Shorten pauses","0",0,0,0,RELOQ_ECI_PAUSE_MODE},
 {"process_tags","bool","Process inline ECI tags","0",0,1,1,RELOQ_ECI_PROCESS_TAGS},
 {"abbreviations","bool","Use abbreviation dictionary","1",0,1,1,-1},
 {"phrase_prediction","bool","Phrase prediction","0",0,1,1,RELOQ_ECI_PHRASE_PREDICTION},
 {"original_questions","bool","Original German and US question contour","0",0,1,1,RELOQ_ECI_ORIGINAL_QUESTIONS},
 {"mellow","bool","Mellow mode (16 kHz and above)","0",0,1,1,RELOQ_ECI_MELLOW_MODE},
 {"acoustic_clock","choice","Acoustic clock","0",0,0,0,RELOQ_ECI_ORIGINAL_ACOUSTIC_CLOCK},
 {"word_segmentation","bool","Split unfamiliar English words","0",0,1,1,RELOQ_ECI_WORD_SEGMENTATION},
 {"camel_case","bool","Split camel-case words","0",0,1,1,RELOQ_ECI_CAMEL_CASE},
 {"german_glide_opening","int","German glide opening","85",0,100,1,RELOQ_ECI_GERMAN_GLIDE_OPENING},
 {"german_glide_backness","int","German glide backness","45",0,100,1,RELOQ_ECI_GERMAN_GLIDE_BACKNESS},
 {"german_glide_softness","int","German glide softness","45",0,100,1,RELOQ_ECI_GERMAN_GLIDE_SOFTNESS},
 {"eq_enabled","bool","Enable equalizer","0",0,1,1,-1},
 {"eq_preset","choice","Equalizer preset","balanced",0,0,0,-1},
 {"eq_low","int","Bass gain (dB)","0",-12,12,1,RELOQ_ECI_EQ_LOW},
 {"eq_mid","int","Midrange gain (dB)","0",-12,12,1,RELOQ_ECI_EQ_MID},
 {"eq_high","int","Treble gain (dB)","0",-12,12,1,RELOQ_ECI_EQ_HIGH},
 {"community_dictionaries","bool","Use bundled community dictionaries","0",0,1,1,-1},
 {"dictionary_main","file","Personal Main dictionary (native .dic)","",0,0,0,-1},
 {"dictionary_root","file","Personal Root dictionary (native .dic)","",0,0,0,-1},
 {"dictionary_abbreviations","file","Personal Abbreviations dictionary (native .dic)","",0,0,0,-1}
};
static size_t count=33;
static char filter_keys[20][40],filter_labels[20][100],filter_defaults[5][12];
static char values[OPTIONS][VALUE+1];
/* SAPI/NVDA preset values; custom gains survive selecting another preset. */
static const int eq_presets[4][3]={{0,0,0},{4,0,-1},{-1,0,4},{0,-1,-4}};
static const char *eq_names[]={"balanced","warm","bright","smooth","custom"};
static const char *eq_bands[]={"eq_low","eq_mid","eq_high"};
static const char *eq_custom_keys[]={"_eq_custom_low","_eq_custom_mid","_eq_custom_high"};
static int custom_eq[3];
struct language {const char *locale,*label,*prefix;int dialect;};
static const struct language languages[]={
 {"en-US","American English","ENU",0x10000},{"en-GB","British English","ENG",0x10001},
 {"es-ES","Castilian Spanish","ESP",0x20000},{"es-MX","Mexican Spanish","ESM",0x20001},
 {"fr-FR","French","FRA",0x30000},{"fr-CA","Canadian French","FRC",0x30001},
 {"de-DE","German","DEU",0x40000},{"it-IT","Italian","ITA",0x50000},
 {"zh-CN","Mandarin Chinese","CHS",0x60000},{"zh-TW","Taiwanese Mandarin","CHS",0x60001},
 {"pt-BR","Brazilian Portuguese","PTB",0x70000},{"ja-JP","Japanese","JPN",0x80000},
 {"fi-FI","Finnish","FIN",0x90000},{"ko-KR","Korean","KOR",0xa0000},
 {"el-GR","Greek","ELL",0x120000}};
static const char *voice_names[]={"Reed","Shelly","Bobby","Rocko","Glen","Sandy","Grandma","Grandpa"};
static atomic_int cancelled;

static int utf8(const unsigned char *s,size_t n,int singleline)
{
 for(size_t i=0;i<n;){uint32_t c=s[i++],minimum=0;unsigned more=0;
  if(!c||(singleline&&(c<32||c==127)))return 0;
  if(c<128)continue;
  if(c>=0xc2&&c<=0xdf){more=1;minimum=128;c&=31;}
  else if(c>=0xe0&&c<=0xef){more=2;minimum=2048;c&=15;}
  else if(c>=0xf0&&c<=0xf4){more=3;minimum=65536;c&=7;}else return 0;
  while(more--){if(i==n||(s[i]&0xc0)!=0x80)return 0;c=(c<<6)|(s[i++]&63);}
  if(c<minimum||c>0x10ffff||(c>=0xd800&&c<=0xdfff)||(singleline&&c>=128&&c<=159))return 0;
 }return 1;
}
static void initialize(void)
{
 static const int freq[]={125,500,1200,3000,6000};
 static const char *fields[]={"enabled","frequency","gain","width"};
 static const char *labels[]={"enabled","frequency (Hz)","gain (dB)","bandwidth (% octave)"};
 for(int f=0;f<5;f++){snprintf(filter_defaults[f],12,"%d",freq[f]);
  for(int j=0;j<4;j++){int k=f*4+j;
   snprintf(filter_keys[k],40,"eq_filter%d_%s",f+1,fields[j]);
   snprintf(filter_labels[k],100,"EQ filter %d %s",f+1,labels[j]);
   options[count++]=(struct option){filter_keys[k],j==0?"bool":"int",filter_labels[k],
    j==1?filter_defaults[f]:j==3?"100":"0",j==1?1:j==2?-12:j==3?10:0,
    j==1?24000:j==2?12:j==3?400:1,1,RELOQ_ECI_EQ_FILTER_BASE+k};
  }
 }
 for(size_t i=0;i<count;i++)strcpy(values[i],options[i].initial);
}
static int index_of(const char *key){for(size_t i=0;i<count;i++)if(!strcmp(key,options[i].key))return (int)i;return -1;}
static const char *value(const char *key){return values[index_of(key)];}
static int number(const char *key){return atoi(value(key));}
static int integer(const char *s,int64_t *out)
{
 if(!*s||*s=='+'||(*s=='-'&&!s[1]))return 0;
 for(const char *p=s+(*s=='-');*p;p++)if(*p<'0'||*p>'9')return 0;
 errno=0;char *end;int64_t n=strtoimax(s,&end,10);if(errno||*end)return 0;*out=n;return 1;
}
static int rooted(char out[PATH_MAX],const char *path)
{
 const char *root=getenv("NLS_AUDIO_ROOT");if(!root)root="";
 if(*path!='/'||(*root&&*root!='/'))return 0;
 return snprintf(out,PATH_MAX,"%s%s",root,path)<PATH_MAX;
}
static int safe_path(const char *path)
{
 if(!*path)return 1;if(*path!='/')return 0;
 for(const char *p=path;*p;p++)if(*p=='/'&&p[1]=='.'&&(p[2]=='/'||!p[2]||(p[2]=='.'&&(p[3]=='/'||!p[3]))))return 0;
 return 1;
}
static int valid_value(size_t i,const char *s)
{
 const struct option *o=options+i;size_t n=strlen(s);int64_t v;
 if(n>VALUE||!utf8((const unsigned char *)s,n,1))return 0;
 if(!strcmp(o->type,"file"))return safe_path(s);
 if(!strcmp(o->type,"bool"))return !strcmp(s,"0")||!strcmp(s,"1");
 if(!strcmp(o->type,"choice")){
  if(!strcmp(o->key,"eq_preset")){for(int preset=0;preset<5;preset++)if(!strcmp(s,eq_names[preset]))return 1;return 0;}
  if(!strcmp(o->key,"rate_mode"))return !strcmp(s,"common")||!strcmp(s,"native")||!strcmp(s,"wpm");
  if(!strcmp(o->key,"sample_rate"))return !strcmp(s,"8000")||!strcmp(s,"11025")||!strcmp(s,"16000")||!strcmp(s,"22050")||!strcmp(s,"32000")||!strcmp(s,"44100")||!strcmp(s,"48000");
  return !strcmp(s,"0")||!strcmp(s,"1")||!strcmp(s,"2");
 }
 if(!n&&!*o->initial&&!strcmp(o->type,"int"))return 1;
 return integer(s,&v)&&v>=o->min&&v<=o->max&&(v-o->min)%o->step==0;
}
static int valid_combination(void){return !*value("pitch_hz")||number("sample_rate")>2*number("pitch_hz");}
static int equalizer_preset(void){for(int i=0;i<5;i++)if(!strcmp(value("eq_preset"),eq_names[i]))return i;return -1;}
static void select_equalizer_preset(void)
{
 int preset=equalizer_preset();
 for(int band=0;band<3;band++)snprintf(values[index_of(eq_bands[band])],VALUE+1,"%d",preset==4?custom_eq[band]:eq_presets[preset][band]);
}
static int directories(char *path,const char *allowed_prefix)
{
 for(char *p=path+1;;p++){if(*p=='/'||!*p){char c=*p;*p=0;
   if(mkdir(path,0755)&&errno!=EEXIST){*p=c;return 0;}
   /* Entware may link /opt to its data partition; managed directories may not. */
   struct stat st;int status=!strcmp(path,allowed_prefix)?stat(path,&st):lstat(path,&st);
   int ok=!status&&S_ISDIR(st.st_mode);*p=c;if(!ok)return 0;
   if(!c)return 1;
  }}
}
/* The separate stable lock inode covers reads and atomic file replacement. */
static int config_lock(int exclusive,char directory[PATH_MAX],char path[PATH_MAX])
{
 char lockpath[PATH_MAX],prefix[PATH_MAX];if(!rooted(prefix,"/opt")||!rooted(directory,"/opt/etc/bread-speech/engines")||!directories(directory,prefix))return -1;
 if(snprintf(path,PATH_MAX,"%s/openevv.conf",directory)>=PATH_MAX||snprintf(lockpath,PATH_MAX,"%s/openevv.lock",directory)>=PATH_MAX)return -1;
 int fd=open(lockpath,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);if(fd<0)return -1;
 struct stat st;if(fstat(fd,&st)||!S_ISREG(st.st_mode)||flock(fd,exclusive?LOCK_EX:LOCK_SH)){close(fd);return -1;}return fd;
}
static int read_config(const char *path)
{
 int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);if(fd<0)return errno==ENOENT;
 struct stat st;if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size>CONFIG_LIMIT){close(fd);return 0;}
 FILE *f=fdopen(fd,"r");if(!f){close(fd);return 0;}
 char line[VALUE+80];size_t bytes=0;uint64_t seen=0;int ok=1;
 while(fgets(line,sizeof line,f)){
  size_t n=strlen(line);bytes+=n;if(bytes>CONFIG_LIMIT||!n||line[n-1]!='\n'||!utf8((unsigned char *)line,n-1,1)){ok=0;break;}
  line[--n]=0;char *eq=strchr(line,'=');if(!eq){ok=0;break;}*eq++=0;int i=index_of(line);
  if(i<0)for(int band=0;band<3;band++)if(!strcmp(line,eq_custom_keys[band]))i=(int)count+band;
  if(i<0||(seen&((uint64_t)1<<i))){ok=0;break;}
  seen|=(uint64_t)1<<i;
  if((size_t)i<count){if(!valid_value((size_t)i,eq)){ok=0;break;}strcpy(values[i],eq);}
  else {int64_t gain;if(!integer(eq,&gain)||gain< -12||gain>12){ok=0;break;}custom_eq[(size_t)i-count]=(int)gain;}
 }
 if(ferror(f))ok=0;fclose(f);if(!ok||!valid_combination())return 0;
 /* Existing settings written before presets retain their audible gains. */
 if(!(seen&((uint64_t)1<<index_of("eq_preset")))&&(number("eq_low")||number("eq_mid")||number("eq_high")))strcpy(values[index_of("eq_preset")],"custom");
 uint64_t custom_mask=(uint64_t)7<<count;
 if(!(seen&custom_mask)){for(int band=0;band<3;band++)custom_eq[band]=number(eq_bands[band]);}
 else if((seen&custom_mask)!=custom_mask)return 0;
 int preset=equalizer_preset();if(preset<0)return 0;
 for(int band=0;band<3;band++)if(number(eq_bands[band])!=(preset==4?custom_eq[band]:eq_presets[preset][band]))return 0;
 return 1;
}
static int write_config(const char *directory,const char *path)
{
 char temporary[PATH_MAX];if(snprintf(temporary,sizeof temporary,"%s/openevv.tmp.XXXXXX",directory)>=PATH_MAX)return 0;
 int fd=mkstemp(temporary);if(fd<0)return 0;FILE *f=fdopen(fd,"w");if(!f){close(fd);unlink(temporary);return 0;}
 int ok=1;for(size_t i=0;i<count;i++)if(fprintf(f,"%s=%s\n",options[i].key,values[i])<0)ok=0;
 for(int band=0;band<3;band++)if(fprintf(f,"%s=%d\n",eq_custom_keys[band],custom_eq[band])<0)ok=0;
 if(fflush(f)||fsync(fd))ok=0;if(fclose(f))ok=0;
 if(ok&&rename(temporary,path))ok=0;
 if(ok){int d=open(directory,O_RDONLY|O_DIRECTORY|O_CLOEXEC);if(d<0||fsync(d))ok=0;if(d>=0)close(d);}
 if(!ok)unlink(temporary);return ok;
}
static void schema(void)
{
 puts("settings\t1");for(size_t i=0;i<count;i++){const struct option *o=options+i;
  if(!strcmp(o->type,"int"))printf("setting\t%s\t%s\t%s\t%s\t%d\t%d\t%d\t\n",o->key,o->type,o->label,o->initial,o->min,o->max,o->step);
  else if(!strcmp(o->type,"file"))printf("setting\t%s\t%s\t%s\t%s\t\t\t\t%d\n",o->key,o->type,o->label,o->initial,VALUE);
  else printf("setting\t%s\t%s\t%s\t%s\t\t\t\t\n",o->key,o->type,o->label,o->initial);
 }
 puts("choice\trate_mode\tcommon\tUse common speech rate (WPM)\nchoice\trate_mode\tnative\tNative speed or voice preset\nchoice\trate_mode\twpm\tExact WPM override");
 static const char *eq_labels[]={"Balanced","Warm","Bright","Smooth","Custom"};
 for(int preset=0;preset<5;preset++)printf("choice\teq_preset\t%s\t%s\n",eq_names[preset],eq_labels[preset]);
 const char *rates[]={"8000","11025","16000","22050","32000","44100","48000"};
 for(size_t i=0;i<7;i++)printf("choice\tsample_rate\t%s\t%s Hz\n",rates[i],rates[i]);
 puts("choice\tpause_mode\t0\tNever\nchoice\tpause_mode\t1\tOnly at text end\nchoice\tpause_mode\t2\tAlways\nchoice\tacoustic_clock\t0\t1 millisecond\nchoice\tacoustic_clock\t1\t5 milliseconds\nchoice\tacoustic_clock\t2\tAutomatic by language");
}
static int file_copy(FILE *out,const char *path,int optional)
{
 int fd=open(path,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);if(fd<0)return optional&&errno==ENOENT;
 struct stat st;if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size>8*1024*1024){close(fd);return 0;}
 char block[8192];ssize_t n;int ok=1;while((n=read(fd,block,sizeof block))>0){if(fwrite(block,1,(size_t)n,out)!=(size_t)n){ok=0;break;}}
 if(n<0)ok=0;close(fd);if(ok&&fputc('\n',out)==EOF)ok=0;return ok;
}
static void remove_dictionary(const char *dir,const struct language *lang)
{
 if(!*dir)return;static const char *suffix[]={"main.dic","Root.dic","abbr.dic"};
 for(int i=0;i<3;i++){char path[PATH_MAX];snprintf(path,sizeof path,"%s/%s%s",dir,lang->prefix,suffix[i]);unlink(path);}rmdir(dir);
}
static int dictionaries(ECIHand e,const struct language *lang,char temporary[PATH_MAX])
{
 static const char *keys[]={"dictionary_main","dictionary_root","dictionary_abbreviations"};
 static const char *suffix[]={"main.dic","Root.dic","abbr.dic"};
 int community=number("community_dictionaries"),personal=0;
 for(int i=0;i<3;i++)personal|=!!*value(keys[i]);if(!community&&!personal)return 1;
 strcpy(temporary,"/tmp/reloq-dict-XXXXXX");if(!mkdtemp(temporary)){*temporary=0;return 0;}
 for(int i=0;i<3;i++){
  char target[PATH_MAX],path[PATH_MAX],relative[128];
  snprintf(target,sizeof target,"%s/%s%s",temporary,lang->prefix,suffix[i]);
  FILE *f=fopen(target,"wb");if(!f)return 0;int ok=1;
  if(community){snprintf(relative,sizeof relative,"/opt/share/tts-eloquence/dictionaries/%s%s",lang->prefix,suffix[i]);ok=rooted(path,relative)&&file_copy(f,path,1);}
  if(ok&&*value(keys[i]))ok=rooted(path,value(keys[i]))&&file_copy(f,path,0);
  if(fclose(f))ok=0;if(!ok)return 0;
 }
 return eciSetDictionaryPath(e,temporary)==1;
}
static int set(ECIHand e,int param,int v){return eciSetParam(e,param,v)>=0;}
static int apply(ECIHand e,int preset,int rate)
{
 static const int hz[]={8000,11025,22050,16000,32000,44100,48000};int code=0;
 while(code<7&&hz[code]!=number("sample_rate"))code++;
 if(code==7||!set(e,RELOQ_ECI_SAMPLE_RATE,code)||!eciCopyVoice(e,preset,0))return 0;
 for(size_t i=0;i<count;i++){
  int p=options[i].param;if(p<0||!*values[i])continue;int v=atoi(values[i]);
  if(p>=RELOQ_ECI_EQ_LOW&&p<=RELOQ_ECI_EQ_HIGH){if(!number("eq_enabled"))continue;v+=12;}
  if(p>=RELOQ_ECI_EQ_FILTER_BASE){if(!number("eq_enabled"))continue;if((p-RELOQ_ECI_EQ_FILTER_BASE)%4==2)v+=12;}
  if(!set(e,p,v))return 0;
 }
 if(!set(e,RELOQ_ECI_DICTIONARY,!number("abbreviations")))return 0;
 if(!strcmp(value("rate_mode"),"common")){if(!set(e,RELOQ_ECI_NATIVE_WPM,rate))return 0;}
 else if(!strcmp(value("rate_mode"),"wpm")){if(!set(e,RELOQ_ECI_NATIVE_WPM,number("exact_wpm")))return 0;}
 else if(*value("native_speed")&&!set(e,RELOQ_ECI_NATIVE_SPEED,number("native_speed")))return 0;
 if(*value("pitch_hz")){
  if(!set(e,RELOQ_ECI_REAL_WORLD_UNITS,1)||eciSetVoiceParam(e,0,eciPitchBaseline,number("pitch_hz"))<0||!set(e,RELOQ_ECI_REAL_WORLD_UNITS,0))return 0;
 }return 1;
}
struct output {short pcm[1024];int failed,fd;};
static int write_audio(int descriptor,const void *data,size_t bytes)
{
 const unsigned char *p=data;
 while(bytes){
  if(atomic_load(&cancelled))return 0;
  ssize_t n=write(descriptor,p,bytes);
  if(n>0){p+=n;bytes-=(size_t)n;continue;}
  if(n<0&&errno==EINTR)continue;
  if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK)){
   struct pollfd wait={descriptor,POLLOUT,0};int status=poll(&wait,1,50);
   if(status<0&&errno!=EINTR)return 0;continue;
  }return 0;
 }return 1;
}
static int callback(ECIHand e,int message,int samples,void *context)
{
 (void)e;struct output *out=context;if(atomic_load(&cancelled))return eciDataAbort;
 if(message==eciWaveformBuffer){if(samples<0||samples>1024||!write_audio(out->fd,out->pcm,2*(size_t)samples)){out->failed=1;return eciDataAbort;}}
 return eciDataProcessed;
}
struct cancellation {ECIHand engine;sigset_t signals;atomic_int done;};
static void *watch_cancellation(void *context)
{
 struct cancellation *c=context;int signo;
 if(!sigwait(&c->signals,&signo)&&!atomic_load(&c->done)){
  atomic_store(&cancelled,1);eciStop(c->engine);
 }return NULL;
}
static int wav(int rate,int descriptor)
{
 unsigned char header[44]={'R','I','F','F',0x24,0xf0,0xff,0x7f,'W','A','V','E','f','m','t',' ',16,0,0,0,1,0,1,0,0,0,0,0,0,0,0,0,2,0,16,0,'d','a','t','a',0,0xf0,0xff,0x7f};
 for(int i=0;i<4;i++){header[24+i]=(unsigned char)((unsigned)rate>>(i*8));header[28+i]=(unsigned char)((unsigned)(rate*2)>>(i*8));}
 return write_audio(descriptor,header,sizeof header);
}
static int synthesize(const char *id,const char *rate_text)
{
 int64_t rate;if(!integer(rate_text,&rate)||rate<80||rate>450)return 2;
 int preset=0;const struct language *lang=NULL;
 for(size_t i=0;i<sizeof languages/sizeof *languages;i++)for(int v=1;v<=8;v++){
  char candidate[40];if(i)snprintf(candidate,sizeof candidate,"%s-v%d",languages[i].locale,v);else snprintf(candidate,sizeof candidate,"v%d",v);
  if(!strcmp(id,candidate)){lang=languages+i;preset=v;}
 }
 if(!lang)return 2;
 unsigned char text[16385];size_t bytes=fread(text,1,sizeof text,stdin);
 if(!bytes||bytes>=sizeof text||ferror(stdin)||!utf8(text,bytes,0))return 2;
 struct eloq_request request={.bytes=bytes,.rate=(int)rate,.preset=preset,.lang=lang};
 strcpy(request.voice,id);memcpy(request.text,text,bytes);
 int session=eloq_session_client(&request);if(session!=ELOQ_SESSION_FALLBACK)return session;
 ECIHand e=eciNewEx(lang->dialect);if(!e)return 1;
 char temporary[PATH_MAX]="";struct output out={.fd=STDOUT_FILENO};int ok=apply(e,preset,(int)rate)&&dictionaries(e,lang,temporary);
 if(ok){eciRegisterCallback(e,callback,&out);ok=eciSetOutputBuffer(e,1024,out.pcm)&&eciAddTextUtf8(e,text,bytes,0);}
 if(ok){
  struct cancellation cancellation={.engine=e};atomic_init(&cancellation.done,0);
  sigset_t previous;sigemptyset(&cancellation.signals);sigaddset(&cancellation.signals,SIGINT);
  sigaddset(&cancellation.signals,SIGTERM);sigaddset(&cancellation.signals,SIGUSR1);
  pthread_t watcher;int blocked=!pthread_sigmask(SIG_BLOCK,&cancellation.signals,&previous);
  int started=blocked&&!pthread_create(&watcher,NULL,watch_cancellation,&cancellation);
  int flags=fcntl(STDOUT_FILENO,F_GETFL);signal(SIGPIPE,SIG_IGN);
  ok=started&&flags>=0&&fcntl(STDOUT_FILENO,F_SETFL,flags|O_NONBLOCK)==0;
  if(ok)ok=wav(number("sample_rate"),STDOUT_FILENO)&&eciSynthesize(e)&&eciSynchronize(e)&&!atomic_load(&cancelled)&&!out.failed;
  if(started){atomic_store(&cancellation.done,1);pthread_kill(watcher,SIGUSR1);pthread_join(watcher,NULL);}
  if(flags>=0)fcntl(STDOUT_FILENO,F_SETFL,flags);
  if(blocked)pthread_sigmask(SIG_SETMASK,&previous,NULL);
 }
 if(!ok)fprintf(stderr,"Eloquence synthesis failed (error %d, stage %d).\n",eciGetParam(e,RELOQ_ECI_LAST_ERROR),eciGetParam(e,RELOQ_ECI_FAILURE_STAGE));
 eciDelete(e);remove_dictionary(temporary,lang);return ok?0:1;
}
#include "session-engine.inc"
int main(int argc,char **argv)
{
 initialize();int session_command=eloq_session_command(argc,argv);
 if(session_command!=ELOQ_SESSION_FALLBACK)return session_command;if(argc==2&&!strcmp(argv[1],"schema")){schema();return ferror(stdout)?1:0;}
 if(argc==2&&!strcmp(argv[1],"voices")){
  for(size_t l=0;l<sizeof languages/sizeof *languages;l++)for(int v=1;v<=8;v++){
   if(l)printf("%s-v%d",languages[l].locale,v);else printf("v%d",v);
   printf("\t%s - %s\t%s\n",languages[l].label,voice_names[v-1],languages[l].locale);
  }return ferror(stdout)?1:0;
 }
 int getting=argc==3&&!strcmp(argv[1],"option-get"),setting=argc==4&&!strcmp(argv[1],"option-set");
 int speaking=argc==4&&!strcmp(argv[1],"synthesize"),bulk=argc==2&&!strcmp(argv[1],"option-values");if(!getting&&!setting&&!speaking&&!bulk)return 2;
 int i=-1;if(getting||setting){i=index_of(argv[2]);if(i<0||(setting&&!valid_value((size_t)i,argv[3])))return 2;}
 char directory[PATH_MAX],path[PATH_MAX];int lock=config_lock(setting,directory,path);
 if(lock<0){perror("Eloquence configuration lock");return 1;}
 int ok=read_config(path),result=1;
 if(ok&&setting){
  int band=-1;for(int candidate=0;candidate<3;candidate++)if(!strcmp(options[i].key,eq_bands[candidate]))band=candidate;
  if(band>=0&&strcmp(values[i],argv[3])){
   for(int candidate=0;candidate<3;candidate++)custom_eq[candidate]=number(eq_bands[candidate]);
   custom_eq[band]=atoi(argv[3]);strcpy(values[index_of("eq_preset")],"custom");
  }
  strcpy(values[i],argv[3]);if(!strcmp(options[i].key,"eq_preset"))select_equalizer_preset();
  ok=valid_combination();
  if(ok&&!strcmp(options[i].type,"file")&&*values[i]){char resolved[PATH_MAX];struct stat st;ok=rooted(resolved,values[i])&&!lstat(resolved,&st)&&S_ISREG(st.st_mode)&&st.st_size<=8*1024*1024;}
  if(ok)ok=write_config(directory,path);result=ok?0:2;
 }else if(ok&&getting){result=printf("%s\n",values[i])<0?1:0;}
 else if(ok&&bulk){puts("values\t1");for(size_t j=0;j<count;j++)printf("value\t%s\t%s\n",options[j].key,values[j]);result=ferror(stdout)?1:0;}
 close(lock);if(ok&&speaking)return synthesize(argv[2],argv[3]);
 if(!ok)fprintf(stderr,"Invalid or inaccessible Eloquence configuration.\n");return result;
}
