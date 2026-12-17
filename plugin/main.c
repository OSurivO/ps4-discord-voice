/* Discord PS4 audio plugin v11 SPLIT-THREADS+UDP-DIAG on proven v7 base - exact v4 GoldHEN template contract
   (plugin_load only, module_start weak+hidden return 0, NotifyStatic fields)
   + audio bridge. Based on v2 libc-safe audio - libc-safe: no printf-family, no pthread,
   no libm, no mutex. Manual formatting, scePthreadCreate, single audio
   thread. Every risky call is logged BEFORE it runs. */
#include <stdint.h>
#include <stddef.h>

/* libkernel */
int32_t sceKernelOpen(const char*,int32_t,int32_t);
int32_t sceKernelWrite(int32_t,const void*,size_t);
int32_t sceKernelClose(int32_t);
int32_t sceKernelMkdir(const char*,int32_t);
int32_t sceKernelUsleep(uint32_t);
int32_t scePthreadCreate(void*,const void*,void*(*)(void*),void*,const char*);
int32_t getpid(void);
typedef struct{int32_t type,req_id,priority,msg_id,target_id,user_id,unk1,unk2,app_id,error_num,unk3;unsigned char use_icon;char message[1024];char icon_uri[1024];char unk[1024];} NotifReq;
int32_t sceKernelSendNotificationRequest(int32_t,NotifReq*,size_t,int32_t);
typedef struct { int32_t AppId; int32_t Unk; char unk0x8[0x4]; int32_t AppType; char TitleId[10]; char unk0x1A[0x2E]; } OrbisAppInfo;
int32_t sceKernelGetAppInfo(int32_t,OrbisAppInfo*);

/* sockets (libc internal, already initialized in game process) */
struct sockaddr{unsigned char sa_len;unsigned char sa_family;char sa_data[14];};
struct in_addr{uint32_t s_addr;};
struct sockaddr_in{unsigned char sin_len;unsigned char sin_family;uint16_t sin_port;struct in_addr sin_addr;char sin_zero[8];};
int socket(int,int,int);
int bind(int,const struct sockaddr*,uint32_t);
long recvfrom(int,void*,size_t,int,struct sockaddr*,uint32_t*);
long sendto(int,const void*,size_t,int,const struct sockaddr*,uint32_t);
int setsockopt(int,int,int,const void*,uint32_t);
struct timeval{long tv_sec;long tv_usec;};
#define AF_INET 2
#define SOCK_DGRAM 2
#define SOL_SOCKET 0xffff
#define SO_RCVTIMEO 0x1006
#define MSG_DONTWAIT 0x80
static uint16_t bswap16(uint16_t v){return (uint16_t)((v<<8)|(v>>8));}
static uint32_t bswap32(uint32_t v){return ((v&0xff)<<24)|((v&0xff00)<<8)|((v>>8)&0xff00)|(v>>24);}

/* --- manual string helpers --- */
static size_t slen(const char*s){size_t n=0;while(s[n])n++;return n;}
static void mzero(void*p,size_t n){unsigned char*c=p;for(size_t i=0;i<n;i++)c[i]=0;}
static char*app(char*dst,const char*s){while(*s)*dst++=*s++;return dst;}
static char*app_hex(char*dst,uint32_t v){const char*h="0123456789abcdef";dst=app(dst,"0x");for(int i=28;i>=0;i-=4)*dst++=h[(v>>i)&0xf];return dst;}
static char*app_dec(char*dst,uint64_t v){char t[24];int n=0;if(!v){*dst++='0';return dst;}while(v){t[n++]='0'+(v%10);v/=10;}while(n)*dst++=t[--n];return dst;}
static char*app_sdec(char*dst,int64_t v){if(v<0){*dst++='-';v=-v;}return app_dec(dst,(uint64_t)v);}

static const char*log_paths[]={"/data/discord-ps4/plugin.log","/data/GoldHEN/discord-plugin.log"};
/* UDP diagnostics to daemon 127.0.0.1:8096 (thread only, never plugin_load).
   File log may be blocked by game sandbox (v7: notification ok, no
   plugin.log), so every plog line is also sent as "[seq] line" and the
   last 32 lines are resent periodically: daemon may start after game. */
static volatile int diag_enabled;
static int diag_sock=-1;
static uint32_t diag_seq;
static char diag_ring[32][192];
static uint32_t diag_ring_n;
static void diag_send(const char*buf,size_t n){
 if(diag_sock<0)diag_sock=socket(AF_INET,SOCK_DGRAM,0);
 if(diag_sock<0)return;
 struct sockaddr_in d;mzero(&d,sizeof(d));
 d.sin_family=AF_INET;d.sin_port=bswap16(8096);d.sin_addr.s_addr=bswap32(0x7f000001);
 sendto(diag_sock,buf,n,0,(struct sockaddr*)&d,sizeof(d));
}
static void diag_resend(void){
 uint32_t n=diag_ring_n<32?diag_ring_n:32;
 uint32_t start=diag_ring_n-n;
 for(uint32_t i=0;i<n;i++){const char*l=diag_ring[(start+i)%32];diag_send(l,slen(l));}
}
static void plog_raw(const char*buf,size_t n){
 sceKernelMkdir("/data/discord-ps4",0777);
 for(int i=0;i<2;i++){int32_t fd=sceKernelOpen(log_paths[i],0x200|0x001|0x008,0777);
  if(fd>=0){sceKernelWrite(fd,buf,n);sceKernelClose(fd);}}
 if(diag_enabled){
  char line[192];char*q=app(line,"[");q=app_dec(q,++diag_seq);q=app(q,"] ");
  size_t room=sizeof(line)-1-(size_t)(q-line);
  size_t c=n<room?n:room;
  for(size_t i=0;i<c;i++)q[i]=buf[i];
  q+=c;*q=0;
  char*slot=diag_ring[diag_ring_n%32];
  for(size_t i=0;i<sizeof(diag_ring[0]);i++){slot[i]=line[i];if(!line[i])break;}
  diag_ring_n++;
  diag_send(line,(size_t)(q-line));
 }
}
static void plog(const char*msg){plog_raw(msg,slen(msg));}
/* log "prefix <hex>\n" */
static void plog_hex(const char*pre,uint32_t v){char b[256];char*p=app(b,pre);p=app_hex(p,v);p=app(p,"\n");plog_raw(b,p-b);}
static void plog2hex(const char*pre,uint32_t a,const char*mid,uint32_t v){char b[320];char*p=app(b,pre);p=app_hex(p,a);p=app(p,mid);p=app_hex(p,v);p=app(p,"\n");plog_raw(b,p-b);}

static int32_t notify_rc(const char*msg){
 static NotifReq r; mzero(&r,sizeof(r));
 r.type=0; r.unk3=0; r.use_icon=1; r.target_id=-1;
 for(size_t i=0;msg[i]&&i<sizeof(r.message)-1;i++)r.message[i]=msg[i];
 const char*icon="cxml://psnotification/tex_icon_system";
 for(size_t i=0;icon[i]&&i<sizeof(r.icon_uri)-1;i++)r.icon_uri[i]=icon[i];
 return sceKernelSendNotificationRequest(0,&r,sizeof(r),0);
}

/* --- directly linked audio/user functions (v10) ---
   v9 hardware: sceKernelLoadStartModule("/system/common/lib/libSce*.sprx")
   returned 0x80020002 (ENOENT) for every module inside the game
   sandbox, where /system/common/lib is not visible. Working GoldHEN
   plugins instead link the system stubs directly
   (-lSceAudioOut -lSceAudioIn -lSceUserService -lSceSysmodule), so
   the loader resolves them by name from already-loaded modules. */
int32_t sceSysmoduleLoadModuleInternal(uint32_t);
int32_t sceAudioOutInit(void);
int32_t sceAudioInInit(void);
int32_t sceAudioOutOpen(int32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
int32_t sceAudioOutOutput(int32_t,const void*);
int32_t sceAudioOutSetVolume(int32_t,int32_t,int32_t*);
int32_t sceAudioInOpen(int32_t,uint32_t,uint32_t,uint32_t,uint32_t,uint32_t);
int32_t sceAudioInInput(int32_t,void*);
int32_t sceAudioInGetSilentState(int32_t);
int32_t sceUserServiceInitialize(void*);
int32_t sceUserServiceGetLoginUserIdList(int32_t*);

static volatile int run=1;
static int32_t g_out_h=-1,g_in_h=-1;
static int g_sock=-1;
static volatile uint64_t g_mic_blocks;
static volatile int g_mic_peak;
static volatile uint64_t g_grains_dropped;
/* v11: mic and output MUST be separate threads. v10 single loop
   drained up to 8 output grains (8x5.33ms=42ms) per 16ms mic block,
   so mic was delivered at ~24 blocks/s instead of 62.5 (hardware
   log: mic_blocks +312/13s, tx ~19fps) -> growing delay. */
static void*mic_thread(void*arg){(void)arg;
 plog("[plugin] mic thread start\n");
 struct sockaddr_in dst;mzero(&dst,sizeof(dst));
 dst.sin_family=AF_INET;dst.sin_port=bswap16(8097);dst.sin_addr.s_addr=bswap32(0x7f000001);
 static int16_t mic[256];int err_logged=0;
 while(run){
  if(g_in_h<0){sceKernelUsleep(16000);continue;}
  int32_t rc=sceAudioInInput(g_in_h,mic);
  if(rc<0){if(!err_logged){plog_hex("[plugin] AudioInInput rc=",(uint32_t)rc);err_logged=1;}sceKernelUsleep(16000);continue;}
  g_mic_blocks++;
  for(int i=0;i<256;i++){int v=mic[i]<0?-mic[i]:mic[i];if(v>g_mic_peak)g_mic_peak=v;}
  if(g_sock>=0)sendto(g_sock,mic,sizeof(mic),0,(struct sockaddr*)&dst,sizeof(dst));
 }
 return 0;
}
static int is_game_title(const char*);
static void*audio_thread(void*arg){(void)arg;
 diag_enabled=1;
 plog("[plugin] v11 audio thread start (UDP diag 8096, split out/mic)\n");
 {OrbisAppInfo info;mzero(&info,sizeof(info));
  plog("[plugin] BEFORE sceKernelGetAppInfo\n");
  int32_t grc=sceKernelGetAppInfo(getpid(),&info);info.TitleId[9]=0;
  char gb[256];char*gq=app(gb,"[plugin] GetAppInfo rc=");gq=app_hex(gq,(uint32_t)grc);gq=app(gq," title=");gq=app(gq,info.TitleId[0]?info.TitleId:"?");gq=app(gq,"\n");plog_raw(gb,gq-gb);
  if(grc!=0||!is_game_title(info.TitleId)){plog("[plugin] gate REJECTED (not CUSA game), thread exit\n");return 0;}
  plog("[plugin] gate OK\n");}
 plog("[plugin] direct-linked audio libs (no LoadStartModule)\n");
 plog("[plugin] BEFORE sysmodule load AudioOut\n");
 plog_hex("[plugin] sysmodule AudioOut rc=", (uint32_t)sceSysmoduleLoadModuleInternal(0x80000001));
 plog("[plugin] BEFORE sysmodule load AudioIn\n");
 plog_hex("[plugin] sysmodule AudioIn rc=", (uint32_t)sceSysmoduleLoadModuleInternal(0x80000002));
 plog("[plugin] BEFORE AudioOutInit\n");
 plog_hex("[plugin] AudioOutInit rc=", (uint32_t)sceAudioOutInit());
 plog("[plugin] BEFORE AudioInInit\n");
 plog_hex("[plugin] AudioInInit rc=", (uint32_t)sceAudioInInit());
 int32_t ids[4]={-1,-1,-1,-1};
 plog("[plugin] BEFORE UserServiceInitialize\n");plog_hex("[plugin] UserInit rc=",(uint32_t)sceUserServiceInitialize(0));
 plog("[plugin] BEFORE GetLoginUserIdList\n");plog_hex("[plugin] UserList rc=",(uint32_t)sceUserServiceGetLoginUserIdList(ids));
 plog_hex("[plugin] login user id=", (uint32_t)ids[0]);
 int32_t users[3]={ids[0],0x10000000,0xff};
 int32_t out_h=-1,in_h=-1;
 for(int i=0;i<3&&out_h<0;i++){
  plog_hex("[plugin] BEFORE AudioOutOpen user=", (uint32_t)users[i]);
  out_h=sceAudioOutOpen(users[i],0,0,256,48000,1);
  plog2hex("[plugin] AudioOutOpen user=",(uint32_t)users[i]," -> ",(uint32_t)out_h);
 }
 for(int i=0;i<3&&in_h<0;i++)for(int t=1;t>=0&&in_h<0;t--){
  char b[192];char*p=app(b,"[plugin] BEFORE AudioInOpen user=");p=app_hex(p,(uint32_t)users[i]);p=app(p," type=");p=app_sdec(p,t);p=app(p,"\n");plog_raw(b,p-b);
  in_h=sceAudioInOpen(users[i],(uint32_t)t,0,256,16000,0);
  p=app(b,"[plugin] AudioInOpen user=");p=app_hex(p,(uint32_t)users[i]);p=app(p," type=");p=app_sdec(p,t);p=app(p," -> ");p=app_hex(p,(uint32_t)in_h);p=app(p,"\n");plog_raw(b,p-b);
 }
 if(in_h>=0){plog("[plugin] BEFORE GetSilentState\n");char b[128];char*p=app(b,"[plugin] mic silent_state=");p=app_sdec(p,sceAudioInGetSilentState(in_h));p=app(p,"\n");plog_raw(b,p-b);}
 if(out_h>=0){
  {int32_t vol[8];for(int i=0;i<8;i++)vol[i]=32767;
   plog("[plugin] BEFORE AudioOutSetVolume\n");plog_hex("[plugin] SetVolume rc=",(uint32_t)sceAudioOutSetVolume(out_h,3,vol));}
  /* 660Hz triangle tone, integer phase, 1s = 188 grains */
  plog("[plugin] BEFORE tone 660Hz 1s\n");
  static int16_t tone[512];uint32_t phase=0;const uint32_t step=(660u<<16)/48000u;
  for(int g=0;g<188;g++){
   for(int i=0;i<256;i++){phase+=step;uint32_t ph=phase&0xffff;
    int32_t s=ph<0x8000?(int32_t)(ph*4000/0x8000)-2000:2000-(int32_t)((ph-0x8000)*4000/0x8000);
    tone[i*2]=(int16_t)s;tone[i*2+1]=(int16_t)s;}
   sceAudioOutOutput(out_h,tone);
  }
  plog("[plugin] tone done\n");
 }
 /* sockets */
 plog("[plugin] BEFORE socket/bind 8098\n");
 int s=socket(AF_INET,SOCK_DGRAM,0);
 struct sockaddr_in bnd;mzero(&bnd,sizeof(bnd));
 bnd.sin_family=AF_INET;bnd.sin_port=bswap16(8098);bnd.sin_addr.s_addr=bswap32(0x7f000001);
 char b[320];char*p=app(b,"[plugin] bind 8098 sock=");p=app_sdec(p,s);p=app(p," rc=");p=app_sdec(p,bind(s,(struct sockaddr*)&bnd,sizeof(bnd)));p=app(p,"\n");plog_raw(b,p-b);
 struct sockaddr_in dst;mzero(&dst,sizeof(dst));
 dst.sin_family=AF_INET;dst.sin_port=bswap16(8097);dst.sin_addr.s_addr=bswap32(0x7f000001);
 g_out_h=out_h;g_in_h=in_h;g_sock=s;
 {static unsigned char mthr[64];for(int i=0;i<64;i++)mthr[i]=0;
  plog("[plugin] BEFORE mic thread create\n");
  plog_hex("[plugin] mic thread create rc=",(uint32_t)scePthreadCreate(mthr,0,mic_thread,0,"discord_mic"));}
 static int16_t grain[512];
 uint64_t grains_in=0,grains_out=0,last_stats_grain=0;
 plog("[plugin] audio loop start (out thread)\n");
 while(run){
  /* Blocking recv for next grain, then drain queued grains keeping
     only the latest 4 (drop stale -> bounded RX delay). */
  long n=recvfrom(s,grain,sizeof(grain),0,0,0);
  if(n!=(long)sizeof(grain)){sceKernelUsleep(2000);continue;}
  grains_in++;
  static int16_t queue[4][512];int qn=0;
  for(int i=0;i<512;i++)queue[qn][i]=grain[i];qn++;
  for(int k=0;k<16;k++){
   long nn=recvfrom(s,grain,sizeof(grain),MSG_DONTWAIT,0,0);
   if(nn!=(long)sizeof(grain))break;
   grains_in++;
   if(qn==4){g_grains_dropped++;for(int j=0;j<3;j++)for(int i=0;i<512;i++)queue[j][i]=queue[j+1][i];qn=3;}
   for(int i=0;i<512;i++)queue[qn][i]=grain[i];qn++;
  }
  for(int j=0;j<qn;j++)
   if(out_h>=0&&sceAudioOutOutput(out_h,queue[j])>=0)grains_out++;
  if(grains_in-last_stats_grain>=938){ /* ~5 s of grains */
   last_stats_grain=grains_in;
   p=app(b,"[plugin] stats grains_in=");p=app_dec(p,grains_in);p=app(p," grains_out=");p=app_dec(p,grains_out);
   p=app(p," grains_dropped=");p=app_dec(p,g_grains_dropped);
   p=app(p," mic_blocks=");p=app_dec(p,g_mic_blocks);p=app(p," mic_peak=");p=app_sdec(p,g_mic_peak);p=app(p,"\n");plog_raw(b,p-b);
   g_mic_peak=0;diag_resend();
  }
 }
 plog("[plugin] audio thread exit\n");
 return 0;
}

static int is_game_title(const char*s){
 if(s[0]!='C'||s[1]!='U'||s[2]!='S'||s[3]!='A')return 0;
 for(int i=4;i<9;i++)if(s[i]<'0'||s[i]>'9')return 0;
 return 1;
}

#define attr_public __attribute__((visibility("default")))
#define attr_module_hidden __attribute__((weak)) __attribute__((visibility("hidden")))
attr_public const char *g_pluginName = "discord_ps4_audio";
attr_public const char *g_pluginDesc = "Discord PS4 voice audio bridge";
attr_public const char *g_pluginAuth = "the user/Muse";
attr_public uint32_t g_pluginVersion = 0x00000b00;
static volatile int started;
int32_t attr_public plugin_load(int32_t argc,const char*argv[]){
 (void)argc;(void)argv;
 plog("[plugin] BEACON v11 plugin_load\n");
 static NotifReq r;
 for(size_t i=0;i<sizeof(r);i++)((unsigned char*)&r)[i]=0;
 r.type=0; r.unk3=0; r.use_icon=1; r.target_id=-1;
 const char*m="Discord audio plugin loaded";
 for(size_t i=0;m[i]&&i<sizeof(r.message)-1;i++)r.message[i]=m[i];
 const char*icon="cxml://psnotification/tex_icon_system";
 for(size_t i=0;icon[i]&&i<sizeof(r.icon_uri)-1;i++)r.icon_uri[i]=icon[i];
 sceKernelSendNotificationRequest(0,&r,sizeof(r),0);
 if(!started){started=1;static unsigned char thr[64];for(int i=0;i<64;i++)thr[i]=0;
  scePthreadCreate(thr,0,audio_thread,0,"discord_audio");}
 return 0;
}
int32_t attr_public plugin_unload(int32_t argc,const char*argv[]){(void)argc;(void)argv;run=0;diag_enabled=0;plog("[plugin] v11 plugin_unload\n");return 0;}
int32_t attr_module_hidden module_start(int64_t argc,const void*args){(void)argc;(void)args;return 0;}
int32_t attr_module_hidden module_stop(int64_t argc,const void*args){(void)argc;(void)args;return 0;}
void*memset(void*d,int c,size_t n){unsigned char*p=d;for(size_t i=0;i<n;i++)p[i]=(unsigned char)c;return d;}
