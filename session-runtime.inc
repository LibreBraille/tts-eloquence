/* Private session lifecycle and bootstrap; included once by session.c.
 * SPDX-License-Identifier: GPL-3.0-or-later */
#define SESSION_IDLE_SECONDS 120
#define SESSION_MAX_AGE_MS (15*60*1000)
struct runtime_image {struct stat stat;char path[PATH_MAX];};
struct runtime_endpoint {
 int directory,lifetime_lock,managed;
 char name[64],lock_name[80];
 struct runtime_image image;
 struct stat bound;
 int bound_valid;
 int64_t born,max_age;
};
static struct runtime_endpoint *runtime_server;
static char runtime_manual_name[64];
static int runtime_manual_age_seconds=900;
static int runtime_image_equal(const struct stat *a,const struct stat *b)
{
 return a->st_dev==b->st_dev&&a->st_ino==b->st_ino&&a->st_size==b->st_size&&a->st_mode==b->st_mode&&a->st_uid==b->st_uid&&
  a->st_mtim.tv_sec==b->st_mtim.tv_sec&&a->st_mtim.tv_nsec==b->st_mtim.tv_nsec&&a->st_ctim.tv_sec==b->st_ctim.tv_sec&&a->st_ctim.tv_nsec==b->st_ctim.tv_nsec;
}
static int runtime_image_capture(struct runtime_image *image)
{
 memset(image,0,sizeof *image);
 ssize_t n=readlink("/proc/self/exe",image->path,sizeof image->path-1);
 if(n<=0||(size_t)n>=sizeof image->path-1||stat("/proc/self/exe",&image->stat)||!S_ISREG(image->stat.st_mode)||(image->stat.st_mode&0022))return 0;
 image->path[n]=0;return image->stat.st_uid==0||image->stat.st_uid==geteuid();
}
static int runtime_image_current(const struct runtime_image *image)
{
 struct stat current;return !stat(image->path,&current)&&runtime_image_equal(&current,&image->stat);
}
static uint64_t runtime_hash(uint64_t value,const void *data,size_t bytes)
{
 const unsigned char *p=data;for(size_t i=0;i<bytes;i++){value^=p[i];value*=UINT64_C(1099511628211);}return value;
}
static void runtime_name(const struct runtime_image *image,char name[64])
{
 uint64_t fields[]={(uint64_t)image->stat.st_dev,(uint64_t)image->stat.st_ino,(uint64_t)image->stat.st_size,
  (uint64_t)image->stat.st_mtim.tv_sec,(uint64_t)image->stat.st_mtim.tv_nsec,(uint64_t)image->stat.st_ctim.tv_sec,(uint64_t)image->stat.st_ctim.tv_nsec};
 uint64_t key=runtime_hash(UINT64_C(1469598103934665603),fields,sizeof fields);
 key=runtime_hash(key,ELOQ_PACKAGE_VERSION,strlen(ELOQ_PACKAGE_VERSION));key=runtime_hash(key,ELOQ_BUILD_ID,strlen(ELOQ_BUILD_ID));
 const char *prefix=getenv("NLS_AUDIO_ROOT");if(prefix)key=runtime_hash(key,prefix,strlen(prefix));
 snprintf(name,64,"s-%016" PRIx64 ".sock",key);
}
static int runtime_parse_fd(const char *text)
{
 if(!text||!*text)return -1;errno=0;char *end;long fd=strtol(text,&end,10);
 return errno||*end||fd<0||fd>INT_MAX?-1:(int)fd;
}
static int runtime_trusted_directory(const struct stat *st,uid_t user_id,int final)
{
 if(!S_ISDIR(st->st_mode)||(st->st_uid!=0&&st->st_uid!=user_id))return 0;
 if(final)return st->st_uid==user_id&&(st->st_mode&0777)==0700;
 return !(st->st_mode&0022)||(st->st_uid==0&&(st->st_mode&S_ISVTX));
}
static int runtime_walk(const char *path,uid_t user_id,int final_private)
{
 if(!path||*path!='/'||strlen(path)>=PATH_MAX)return -1;
 int fd=open("/",O_RDONLY|O_DIRECTORY|O_CLOEXEC);if(fd<0)return -1;
 const char *p=path;
 while(*p){
  while(*p=='/')p++;if(!*p)break;
  const char *end=strchr(p,'/');size_t n=end?(size_t)(end-p):strlen(p);
  if(!n||n>NAME_MAX||(n==1&&p[0]=='.')||(n==2&&p[0]=='.'&&p[1]=='.')){close(fd);return -1;}
  char component[NAME_MAX+1];memcpy(component,p,n);component[n]=0;
  int next=openat(fd,component,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);if(next<0){close(fd);return -1;}
  struct stat st;int last=!end||!end[1];
  if(fstat(next,&st)||!runtime_trusted_directory(&st,user_id,final_private&&last)){close(next);close(fd);return -1;}
  close(fd);fd=next;p+=n;
 }
 struct stat st;if(fstat(fd,&st)||!runtime_trusted_directory(&st,user_id,final_private)){close(fd);return -1;}return fd;
}
static void runtime_endpoint_close(struct runtime_endpoint *endpoint)
{
 if(runtime_server==endpoint)runtime_server=NULL;
 if(endpoint->lifetime_lock>=0)close(endpoint->lifetime_lock);if(endpoint->directory>=0)close(endpoint->directory);
 endpoint->lifetime_lock=endpoint->directory=-1;
}
static void runtime_endpoint_init(struct runtime_endpoint *endpoint)
{memset(endpoint,0,sizeof *endpoint);endpoint->directory=endpoint->lifetime_lock=-1;}
static int runtime_manual_endpoint(struct runtime_endpoint *endpoint,const char *path)
{
 runtime_endpoint_init(endpoint);if(!path||*path!='/'||strlen(path)>=PATH_MAX)return 0;
 char parent[PATH_MAX];strcpy(parent,path);char *slash=strrchr(parent,'/');
 if(!slash||!slash[1]||strlen(slash+1)>=sizeof endpoint->name)return 0;
 strcpy(endpoint->name,slash+1);strcpy(runtime_manual_name,endpoint->name);
 if(slash==parent)slash[1]=0;else *slash=0;
 endpoint->directory=runtime_walk(parent,geteuid(),1);
 if(endpoint->directory<0||!runtime_image_capture(&endpoint->image)){runtime_endpoint_close(endpoint);return 0;}
 snprintf(endpoint->lock_name,sizeof endpoint->lock_name,"lifetime-%s.lock",endpoint->name);return 1;
}
static int runtime_managed_endpoint(struct runtime_endpoint *endpoint,const char *run)
{
 runtime_endpoint_init(endpoint);if(geteuid()!=0)return 0;
 int parent=runtime_walk(run,0,0);if(parent<0)return 0;
 if(mkdirat(parent,"eloquence",0700)&&errno!=EEXIST){close(parent);return 0;}
 int child=openat(parent,"eloquence",O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);close(parent);
 if(child<0)return 0;struct stat st;
 if(fstat(child,&st)||!runtime_trusted_directory(&st,0,1)){close(child);return 0;}
 endpoint->directory=child;endpoint->managed=1;
 if(!runtime_image_capture(&endpoint->image)||endpoint->image.stat.st_uid!=0){runtime_endpoint_close(endpoint);return 0;}
 runtime_name(&endpoint->image,endpoint->name);
 snprintf(endpoint->lock_name,sizeof endpoint->lock_name,"lifetime-%s.lock",endpoint->name);return 1;
}
static int runtime_address(const struct runtime_endpoint *endpoint,struct sockaddr_un *address)
{
 memset(address,0,sizeof *address);address->sun_family=AF_UNIX;
 return snprintf(address->sun_path,sizeof address->sun_path,"/proc/self/fd/%d/%s",endpoint->directory,endpoint->name)<(int)sizeof address->sun_path;
}
static int runtime_lock(int directory,const char *name)
{
 int fd=openat(directory,name,O_RDWR|O_CREAT|O_NOFOLLOW|O_CLOEXEC,0600);if(fd<0)return -1;
 struct stat st;if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_uid!=geteuid()||(st.st_mode&0777)!=0600||st.st_nlink!=1){close(fd);return -1;}return fd;
}
static int runtime_peer(int fd,const struct runtime_image *image)
{
 struct ucred peer;socklen_t length=sizeof peer;
 if(getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&peer,&length)||peer.uid!=geteuid()||peer.pid<=0)return 0;
 char path[80];snprintf(path,sizeof path,"/proc/%ld/exe",(long)peer.pid);struct stat executable;
 return !stat(path,&executable)&&runtime_image_equal(&executable,&image->stat);
}
/* -1 is absent/dead; -2 is live but invalid/unavailable: never unlink it. */
static int runtime_connect(struct runtime_endpoint *endpoint)
{
 struct stat socket_stat;
 if(fstatat(endpoint->directory,endpoint->name,&socket_stat,AT_SYMLINK_NOFOLLOW)){
  return errno==ENOENT?-1:-2;
 }
 if(!S_ISSOCK(socket_stat.st_mode)||socket_stat.st_uid!=geteuid()||(socket_stat.st_mode&0777)!=0700)return -2;
 struct sockaddr_un address;if(!runtime_address(endpoint,&address))return -2;
 int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);if(fd<0)return -2;
 if(!connect_bounded(fd,&address)){int error=errno;close(fd);return error==ENOENT||error==ECONNREFUSED?-1:-2;}
 if(!runtime_peer(fd,&endpoint->image)||!receive_greeting(fd)){close(fd);return -2;}return fd;
}
static int runtime_server_open(struct runtime_endpoint *endpoint,int directory,const char *name,int managed)
{
 runtime_endpoint_init(endpoint);endpoint->directory=directory;endpoint->managed=managed;
 struct stat st;if(directory<3||fstat(directory,&st)||!runtime_trusted_directory(&st,geteuid(),1)||(managed&&geteuid()!=0)||
  !name||!*name||strlen(name)>=sizeof endpoint->name||strchr(name,'/')||!runtime_image_capture(&endpoint->image)){
  runtime_endpoint_close(endpoint);return 0;
 }
 (void)fcntl(directory,F_SETFD,FD_CLOEXEC);strcpy(endpoint->name,name);
 if(managed){char expected[64];runtime_name(&endpoint->image,expected);if(strcmp(expected,name)||!runtime_image_current(&endpoint->image)){runtime_endpoint_close(endpoint);return 0;}}
 snprintf(endpoint->lock_name,sizeof endpoint->lock_name,"lifetime-%s.lock",endpoint->name);
 endpoint->lifetime_lock=runtime_lock(directory,endpoint->lock_name);
 if(endpoint->lifetime_lock<0||flock(endpoint->lifetime_lock,LOCK_EX|LOCK_NB)){runtime_endpoint_close(endpoint);return 0;}
 endpoint->born=warm_ms();endpoint->max_age=managed?SESSION_MAX_AGE_MS:(int64_t)runtime_manual_age_seconds*1000;runtime_server=endpoint;return 1;
}
static int runtime_alive(void)
{
 return runtime_server&&runtime_image_current(&runtime_server->image);
}
static int runtime_accepting(void)
{
 return runtime_alive()&&warm_ms()-runtime_server->born<runtime_server->max_age;
}
static void runtime_cleanup(struct runtime_endpoint *endpoint)
{
 if(!endpoint->bound_valid)return;struct stat current;
 if(!fstatat(endpoint->directory,endpoint->name,&current,AT_SYMLINK_NOFOLLOW)&&S_ISSOCK(current.st_mode)&&
  current.st_dev==endpoint->bound.st_dev&&current.st_ino==endpoint->bound.st_ino)unlinkat(endpoint->directory,endpoint->name,0);
 endpoint->bound_valid=0;
}
static int runtime_listen(struct runtime_endpoint *endpoint)
{
 struct stat before;
 if(!fstatat(endpoint->directory,endpoint->name,&before,AT_SYMLINK_NOFOLLOW)){
  if(!S_ISSOCK(before.st_mode)||before.st_uid!=geteuid()||(before.st_mode&0777)!=0700)return -1;
  int existing=runtime_connect(endpoint);if(existing>=0){close(existing);return -1;}if(existing!=-1)return -1;
  struct stat after;if(fstatat(endpoint->directory,endpoint->name,&after,AT_SYMLINK_NOFOLLOW)||after.st_dev!=before.st_dev||after.st_ino!=before.st_ino||!S_ISSOCK(after.st_mode))return -1;
  if(unlinkat(endpoint->directory,endpoint->name,0))return -1;
 }else if(errno!=ENOENT)return -1;
 struct sockaddr_un address;if(!runtime_address(endpoint,&address))return -1;
 int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC|SOCK_NONBLOCK,0);if(fd<0)return -1;
 struct sigaction action={.sa_handler=serve_signal};sigemptyset(&action.sa_mask);sigaction(SIGTERM,&action,NULL);sigaction(SIGINT,&action,NULL);signal(SIGPIPE,SIG_IGN);
 mode_t previous=umask(0077);int bound=bind(fd,(struct sockaddr *)&address,sizeof address);umask(previous);
 if(bound){close(fd);return -1;}
 if(fstatat(endpoint->directory,endpoint->name,&endpoint->bound,AT_SYMLINK_NOFOLLOW)){close(fd);return -1;}
 endpoint->bound_valid=1;
 if(listen(fd,1)){runtime_cleanup(endpoint);close(fd);return -1;}return fd;
}
static void runtime_close_inherited(int directory,int ready)
{
 DIR *fds=opendir("/proc/self/fd");if(!fds)_exit(126);struct dirent *entry;
 while((entry=readdir(fds))){
  char *end;long fd=strtol(entry->d_name,&end,10);
  if(!*end&&fd>=3&&fd!=directory&&fd!=ready&&fd!=dirfd(fds))close((int)fd);
 }closedir(fds);
}
static int runtime_spawn(struct runtime_endpoint *endpoint)
{
 int channel[2];if(pipe2(channel,O_CLOEXEC))return 0;
 pid_t first=fork();if(first<0){close(channel[0]);close(channel[1]);return 0;}
 if(!first){
  close(channel[0]);if(setsid()<0)_exit(126);
  pid_t second=fork();if(second<0)_exit(126);if(second>0)_exit(0);
  int null=open("/dev/null",O_RDWR|O_CLOEXEC);if(null<0)_exit(126);
  for(int fd=0;fd<3;fd++)if(dup2(null,fd)<0)_exit(126);
  if(null>2)close(null);
  runtime_close_inherited(endpoint->directory,channel[1]);
  if(fcntl(endpoint->directory,F_SETFD,0)||fcntl(channel[1],F_SETFD,0))_exit(126);
  char directory[24],ready[24];snprintf(directory,sizeof directory,"%d",endpoint->directory);snprintf(ready,sizeof ready,"%d",channel[1]);
  char *args[]={(char *)"eloquence-session",(char *)"--session-child",directory,ready,endpoint->name,NULL};
  unsetenv("LD_PRELOAD");unsetenv("LD_LIBRARY_PATH");unsetenv("LD_AUDIT");
  execv("/proc/self/exe",args);_exit(127);
 }
 close(channel[1]);int ok=0;int64_t deadline=warm_ms()+3000;
 while(warm_ms()<deadline){
  struct pollfd p={channel[0],POLLIN,0};int n=poll(&p,1,50);
  if(n>0){unsigned char status;ssize_t got=read(channel[0],&status,1);ok=got==1&&status==0;break;}
  if(n<0&&errno!=EINTR)break;
 }
 close(channel[0]);int status;
 /* This known child performs only setsid/fork/_exit and must not remain a
    zombie while the provider serves a long request. Its grandchild keeps
    helper lifetime; it is never waited for here. */
 while(waitpid(first,&status,0)<0&&errno==EINTR){}
 return ok;
}
static int runtime_admit(struct runtime_endpoint *endpoint,int automatic)
{
 int fd=runtime_connect(endpoint);if(fd>=0||!automatic||fd!=-1)return fd;
 int startup=runtime_lock(endpoint->directory,"startup.lock");if(startup<0)return -1;
 int64_t deadline=warm_ms()+3000;
 while(flock(startup,LOCK_EX|LOCK_NB)){
  if(errno!=EWOULDBLOCK&&errno!=EAGAIN){close(startup);return -1;}
  if(warm_ms()>=deadline){close(startup);return -1;}(void)poll(NULL,0,10);
 }
 fd=runtime_connect(endpoint);
 if(fd==-1&&runtime_spawn(endpoint))fd=runtime_connect(endpoint);
 close(startup);return fd;
}
