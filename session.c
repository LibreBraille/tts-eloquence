/* Managed Eloquence transport. SPDX-License-Identifier: GPL-3.0-or-later */
#define _GNU_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "session.h"
#include <arpa/inet.h>
#include <dirent.h>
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
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define WARM_MAGIC 0x524c5131u
#define WARM_VERSION 2u
#define WARM_HEADER 24u
#define WARM_TEXT 16384u
_Static_assert(ATOMIC_INT_LOCK_FREE==2,"session stop flag must be signal-safe");
static atomic_int serve_stopping;
static void serve_signal(int signo){(void)signo;serve_stopping=1;}
static int64_t warm_ms(void){struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (int64_t)t.tv_sec*1000+t.tv_nsec/1000000;}
static int wait_ready(int fd,short events,int64_t deadline)
{
 for(;;){if(serve_stopping)return 0;int64_t left=deadline-warm_ms();if(left<=0)return 0;
  struct pollfd p={fd,events,0};int n=poll(&p,1,(int)(left>100?100:left));
  if(n>0)return 1;if(n==0)continue;if(errno!=EINTR||serve_stopping)return 0;
 }
}
static int read_exact(int fd,void *data,size_t bytes,int64_t deadline)
{
 unsigned char *p=data;
 while(bytes){
  if(!wait_ready(fd,POLLIN,deadline))return 0;
  unsigned char probe;ssize_t available=recv(fd,&probe,1,MSG_PEEK|MSG_DONTWAIT);
  if(available==0)return 0;if(available<0){if(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK)continue;return 0;}
  unsigned char ancillary[CMSG_SPACE(sizeof(int)*253)];struct iovec io={p,bytes};
  struct msghdr message={0};message.msg_iov=&io;message.msg_iovlen=1;message.msg_control=ancillary;message.msg_controllen=sizeof ancillary;
  ssize_t n=recvmsg(fd,&message,MSG_DONTWAIT|MSG_CMSG_CLOEXEC);
  if(n<=0){if(n<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))continue;return 0;}
  int invalid=(message.msg_flags&MSG_CTRUNC)!=0;
  for(struct cmsghdr *c=CMSG_FIRSTHDR(&message);c;c=CMSG_NXTHDR(&message,c)){
   invalid=1;if(c->cmsg_level==SOL_SOCKET&&c->cmsg_type==SCM_RIGHTS&&c->cmsg_len>=CMSG_LEN(0)){
    int *fds=(int *)CMSG_DATA(c);size_t count=(c->cmsg_len-CMSG_LEN(0))/sizeof(int);for(size_t i=0;i<count;i++)close(fds[i]);
   }
  }
  if(invalid)return 0;
  if(n>0){p+=n;bytes-=(size_t)n;}else if(n==0)return 0;
  else if(errno!=EINTR&&errno!=EAGAIN&&errno!=EWOULDBLOCK)return 0;
 }return 1;
}
static int send_exact(int fd,const void *data,size_t bytes)
{
 const unsigned char *p=data;int64_t deadline=warm_ms()+3000;
 while(bytes){if(!wait_ready(fd,POLLOUT,deadline))return 0;
  ssize_t n=send(fd,p,bytes,MSG_NOSIGNAL|MSG_DONTWAIT);
  if(n>0){p+=n;bytes-=(size_t)n;}else if(n<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))continue;else return 0;
 }return 1;
}
static void reply(int fd,int status,int reused)
{
 uint32_t response[4]={htonl(WARM_MAGIC),htonl((uint32_t)status),htonl((uint32_t)reused),htonl((uint32_t)getpid())};
 (void)send_exact(fd,response,sizeof response);
}

static int receive_request(int fd,struct eloq_request *r,int *output)
{
 uint32_t header[6];size_t got=0;int rights=0,invalid=0;int64_t deadline=warm_ms()+3000;*output=-1;
 while(got<sizeof header){
  if(!wait_ready(fd,POLLIN,deadline))goto fail;
  unsigned char probe;ssize_t available=recv(fd,&probe,1,MSG_PEEK|MSG_DONTWAIT);
  if(available==0)goto fail;if(available<0){if(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK)continue;goto fail;}
  unsigned char control[CMSG_SPACE(sizeof(int)*253)];struct iovec io={(unsigned char *)header+got,sizeof header-got};
  struct msghdr message={0};message.msg_iov=&io;message.msg_iovlen=1;message.msg_control=control;message.msg_controllen=sizeof control;
  ssize_t n=recvmsg(fd,&message,MSG_DONTWAIT|MSG_CMSG_CLOEXEC);
  if(n<=0){if(n<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK))continue;goto fail;}
  for(struct cmsghdr *c=CMSG_FIRSTHDR(&message);c;c=CMSG_NXTHDR(&message,c)){
   if(c->cmsg_level!=SOL_SOCKET||c->cmsg_type!=SCM_RIGHTS||c->cmsg_len<CMSG_LEN(0)){invalid=1;continue;}
   size_t count=(c->cmsg_len-CMSG_LEN(0))/sizeof(int);int *fds=(int *)CMSG_DATA(c);
   for(size_t i=0;i<count;i++){if(rights++==0)*output=fds[i];else{close(fds[i]);invalid=1;}}
  }
  if(message.msg_flags&MSG_CTRUNC)invalid=1;got+=(size_t)n;
 }
 if(invalid||rights!=1)goto fail;
 for(size_t i=0;i<6;i++)header[i]=ntohl(header[i]);
 if(header[0]!=WARM_MAGIC||header[1]!=WARM_VERSION||!header[2]||header[2]>=sizeof r->voice||
    header[3]<80||header[3]>450||!header[4]||header[4]>WARM_TEXT||header[5]>=PATH_MAX)goto fail;
 char prefix[PATH_MAX];memset(r->voice,0,sizeof r->voice);memset(prefix,0,sizeof prefix);
 if(!read_exact(fd,r->voice,header[2],deadline)||!read_exact(fd,prefix,header[5],deadline)||
    !read_exact(fd,r->text,header[4],deadline))goto fail;
 if(memchr(r->voice,0,header[2])||memchr(prefix,0,header[5])||memchr(r->text,0,header[4])!=NULL)goto fail;
 const char *expected=getenv("NLS_AUDIO_ROOT");if(!expected)expected="";
 if(strcmp(prefix,expected))goto fail;
 int flags=fcntl(*output,F_GETFL);if(flags<0||(flags&O_ACCMODE)==O_RDONLY)goto fail;
 r->bytes=header[4];r->text[r->bytes]=0;r->rate=(int)header[3];
 if(!eloq_request_check(r))goto fail;
 return 1;
fail:
 if(*output>=0){close(*output);*output=-1;}return 0;
}

static int session_serve(int,const char *,int,int,int);
static int receive_greeting(int);
static int connect_bounded(int,const struct sockaddr_un *);
#include "session-runtime.inc"

struct disconnect_monitor {int fd;struct eloq_engine *engine;atomic_int done;};
static void *monitor_disconnect(void *context)
{
 struct disconnect_monitor *m=context;int64_t checked=0;
 while(!atomic_load(&m->done)){
  struct pollfd p={m->fd,POLLIN,0};int n=poll(&p,1,10);
  int expired=0;int64_t now=warm_ms();
  if(now-checked>=100){expired=!runtime_alive();checked=now;if(expired)serve_stopping=1;}
  if(serve_stopping||(n>0&&(p.revents&(POLLIN|POLLHUP|POLLERR|POLLNVAL)))){
   if(!atomic_load(&m->done))eloq_engine_cancel(m->engine);break;
  }if(n<0&&errno!=EINTR)break;
 }return NULL;
}
static int send_greeting(int fd)
{
 const char *prefix=getenv("NLS_AUDIO_ROOT");if(!prefix)prefix="";
 if(strlen(prefix)>=PATH_MAX)return 0;
 uint32_t hello[4]={htonl(WARM_MAGIC),htonl(WARM_VERSION),htonl((uint32_t)strlen(ELOQ_BUILD_ID)),htonl((uint32_t)strlen(prefix))};
 return send_exact(fd,hello,sizeof hello)&&send_exact(fd,ELOQ_BUILD_ID,strlen(ELOQ_BUILD_ID))&&send_exact(fd,prefix,strlen(prefix));
}
static int receive_greeting(int fd)
{
 uint32_t hello[4];int64_t deadline=warm_ms()+3000;
 if(!read_exact(fd,hello,sizeof hello,deadline))return 0;
 for(int i=0;i<4;i++)hello[i]=ntohl(hello[i]);
 if(hello[0]!=WARM_MAGIC||hello[1]!=WARM_VERSION||hello[2]!=strlen(ELOQ_BUILD_ID)||hello[2]>64||hello[3]>=PATH_MAX)return 0;
 char build[65]={0},prefix[PATH_MAX]={0};
 if(!read_exact(fd,build,hello[2],deadline)||!read_exact(fd,prefix,hello[3],deadline))return 0;
 const char *expected=getenv("NLS_AUDIO_ROOT");if(!expected)expected="";
 return !strcmp(build,ELOQ_BUILD_ID)&&!strcmp(prefix,expected);
}
static int server_job(int control,struct eloq_request *request,int output,struct eloq_engine *engine)
{
 int reused=0,result=1;
 if(!eloq_engine_prepare(engine,request,&reused))goto finished;
 struct disconnect_monitor monitor={.fd=control,.engine=engine};atomic_init(&monitor.done,0);
 pthread_t watcher;if(pthread_create(&watcher,NULL,monitor_disconnect,&monitor))goto finished;
 result=eloq_engine_render(engine,request,output);
 atomic_store(&monitor.done,1);pthread_join(watcher,NULL);
 if(result&&!eloq_engine_cancelled())eloq_engine_drop(engine);
finished:
 close(output);reply(control,result,reused);return result;
}
static int session_serve(int directory,const char *name,int idle,int ready,int managed)
{
 static struct runtime_endpoint endpoint;
 if(!runtime_server_open(&endpoint,directory,name,managed))return 1;
 int listener=runtime_listen(&endpoint);
 if(listener<0){runtime_endpoint_close(&endpoint);return 1;}
 if(ready>=0){unsigned char ok=0;(void)write(ready,&ok,1);close(ready);}
 struct eloq_engine *engine=eloq_engine_new();if(!engine){runtime_cleanup(&endpoint);close(listener);runtime_endpoint_close(&endpoint);return 1;}
 int64_t idle_deadline=warm_ms()+idle*1000;
 while(!serve_stopping&&runtime_accepting()){
  int64_t left=idle_deadline-warm_ms();if(left<=0)break;
  struct pollfd pending={listener,POLLIN,0};int n=poll(&pending,1,(int)(left>100?100:left));
  if(n==0)continue;if(n<0){if(errno==EINTR)continue;break;}
  int client=accept4(listener,NULL,NULL,SOCK_CLOEXEC);if(client<0)continue;
  if(!runtime_accepting()){close(client);break;}
  struct ucred peer;socklen_t length=sizeof peer;
  if(getsockopt(client,SOL_SOCKET,SO_PEERCRED,&peer,&length)||peer.uid!=geteuid()){close(client);continue;}
  struct eloq_request request={0};int output=-1;
  if(send_greeting(client)){
   if(receive_request(client,&request,&output))server_job(client,&request,output,engine);else reply(client,2,0);
  }
  close(client);idle_deadline=warm_ms()+idle*1000;
 }
 eloq_engine_free(engine);runtime_cleanup(&endpoint);close(listener);runtime_endpoint_close(&endpoint);return 0;
}
static int connect_bounded(int fd,const struct sockaddr_un *address)
{
 int64_t deadline=warm_ms()+3000;
 for(;;){
  if(connect(fd,(const struct sockaddr *)address,sizeof *address)==0||errno==EISCONN)return 1;
  if(errno==EINTR)continue;
  if(errno==EINPROGRESS){
   if(!wait_ready(fd,POLLOUT,deadline))return 0;
   int error=0;socklen_t length=sizeof error;
   if(getsockopt(fd,SOL_SOCKET,SO_ERROR,&error,&length))return 0;
   if(!error)return 1;errno=error;return 0;
  }
  if(errno!=EAGAIN&&errno!=EWOULDBLOCK)return 0;
  if(warm_ms()>=deadline){errno=ETIMEDOUT;return 0;}(void)poll(NULL,0,10);
 }
}
int eloq_session_command(int argc,char **argv)
{
 if((argc>=3&&argc<=5)&&!strcmp(argv[1],"serve")){
  int idle=argc>=4?atoi(argv[3]):SESSION_IDLE_SECONDS;if(idle<1||idle>300)return 2;
  runtime_manual_age_seconds=argc==5?atoi(argv[4]):900;
  if(runtime_manual_age_seconds<1||runtime_manual_age_seconds>900)return 2;
  struct runtime_endpoint endpoint;if(!runtime_manual_endpoint(&endpoint,argv[2]))return 2;
  int fd=endpoint.directory;endpoint.directory=-1;runtime_endpoint_close(&endpoint);
  return session_serve(fd,runtime_manual_name,idle,-1,0);
 }
 if(argc==5&&!strcmp(argv[1],"--session-child")){
  int directory=runtime_parse_fd(argv[2]),ready=runtime_parse_fd(argv[3]);
  if(directory<3||ready<3||directory==ready)return 2;
  return session_serve(directory,argv[4],SESSION_IDLE_SECONDS,ready,1);
 }
 return ELOQ_SESSION_FALLBACK;
}
int eloq_session_client(const struct eloq_request *request)
{
 const char *disabled=getenv("RELOQ_WARM_DISABLE");if(disabled&&!strcmp(disabled,"1"))return ELOQ_SESSION_FALLBACK;
 struct runtime_endpoint endpoint;
 int automatic=0;
 const char *explicit_path=getenv("RELOQ_WARM_SOCKET");
 if(explicit_path&&*explicit_path){if(!runtime_manual_endpoint(&endpoint,explicit_path))return ELOQ_SESSION_FALLBACK;}
 else {
  const char *run=getenv("BREAD_SPEECH_RUN");if(!run||!*run)run=getenv("NLS_SPEECH_RUN");
  if(!run||!*run||geteuid()!=0)return ELOQ_SESSION_FALLBACK;
  if(!runtime_managed_endpoint(&endpoint,run))return ELOQ_SESSION_FALLBACK;automatic=1;
 }
 int fd=runtime_admit(&endpoint,automatic);runtime_endpoint_close(&endpoint);
 if(fd<0)return ELOQ_SESSION_FALLBACK;
 const char *prefix=getenv("NLS_AUDIO_ROOT");if(!prefix)prefix="";
 uint32_t header[6]={htonl(WARM_MAGIC),htonl(WARM_VERSION),htonl((uint32_t)strlen(request->voice)),htonl((uint32_t)request->rate),htonl((uint32_t)request->bytes),htonl((uint32_t)strlen(prefix))};
 unsigned char control[CMSG_SPACE(sizeof(int))];memset(control,0,sizeof control);struct iovec io={header,sizeof header};
 struct msghdr message={0};message.msg_iov=&io;message.msg_iovlen=1;message.msg_control=control;message.msg_controllen=sizeof control;
 struct cmsghdr *c=CMSG_FIRSTHDR(&message);c->cmsg_level=SOL_SOCKET;c->cmsg_type=SCM_RIGHTS;c->cmsg_len=CMSG_LEN(sizeof(int));int output=STDOUT_FILENO;memcpy(CMSG_DATA(c),&output,sizeof output);
 ssize_t n=-1;int64_t deadline=warm_ms()+3000;
 do{if(!wait_ready(fd,POLLOUT,deadline))break;n=sendmsg(fd,&message,MSG_NOSIGNAL|MSG_DONTWAIT);}
 while(n<0&&(errno==EINTR||errno==EAGAIN||errno==EWOULDBLOCK));
 if(n<=0){close(fd);return ELOQ_SESSION_FALLBACK;}
 /* A positive sendmsg transferred the stdout descriptor, even with a short header.
    From this point every failure is final: never replay partial audio. */
 int ok=(size_t)n<=sizeof header&&send_exact(fd,(unsigned char *)header+(size_t)n,sizeof header-(size_t)n)&&
  send_exact(fd,request->voice,strlen(request->voice))&&send_exact(fd,prefix,strlen(prefix))&&send_exact(fd,request->text,request->bytes);
 uint32_t response[4];if(ok)ok=read_exact(fd,response,sizeof response,warm_ms()+600000);
 close(fd);if(!ok||ntohl(response[0])!=WARM_MAGIC)return 1;
 if(getenv("RELOQ_WARM_TRACE"))fprintf(stderr,"warm reused=%u helper=%u status=%u\n",ntohl(response[2]),ntohl(response[3]),ntohl(response[1]));
 uint32_t status=ntohl(response[1]);return status<=2?(int)status:1;
}
