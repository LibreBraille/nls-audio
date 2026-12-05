/* Asynchronous worker Pulse playback; one stream is reused per PCM format. */
#define _GNU_SOURCE
#include <pulse/pulseaudio.h>
#include <pulse/mainloop-signal.h>
#include <sys/socket.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <signal.h>
#include "pulse-proto.h"
#define CAP 65536U
struct job {
 int pcm,control;pa_io_event *input_event,*control_event;
 unsigned char header[CAP],ring[CAP];size_t have,need,cursor,used;
 unsigned rate,channels;uint32_t remaining;uint64_t total,trailer;
 int format,header_done,streaming,data_done,eof;
};
static pa_mainloop *loop;static pa_mainloop_api *api;static pa_context *context;static pa_stream *stream;static pa_operation *drain_op;
static struct job *current,*pending;static int channel,context_ready,stream_ready,resetting,normal_done,playing,draining;
static uint64_t epoch;static unsigned stream_rate,stream_channels;
static unsigned u16(const unsigned char *p){return p[0]|(unsigned)p[1]<<8;}
static uint32_t u32(const unsigned char *p){return u16(p)|(uint32_t)u16(p+2)<<16;}
static void pump(void);static void ensure_stream(void);static void begin_reset(int normal);static void input_io(pa_mainloop_api*,pa_io_event*,int,pa_io_event_flags_t,void*);
static void die(const char *s){fprintf(stderr,"pulse-child ERROR %s (%s)\n",s,context?pa_strerror(pa_context_errno(context)):strerror(errno));pa_mainloop_quit(loop,1);}
static int operation(pa_operation *o){if(!o){die("operation");return 0;}pa_operation_unref(o);return 1;}
static void free_job(struct job *j){if(!j)return;if(j->input_event)api->io_free(j->input_event);if(j->control_event)api->io_free(j->control_event);if(j->pcm>=0)close(j->pcm);if(j->control>=0)close(j->control);free(j);}
static void watch_input(struct job *j,int on){
 if(!j)return;
 /* poll() still reports HUP/NVAL with events=0: remove paused/closed watchers. */
 if(!on||j->pcm<0){if(j->input_event){api->io_free(j->input_event);j->input_event=NULL;}return;}
 if(!j->input_event)j->input_event=api->io_new(api,j->pcm,PA_IO_EVENT_INPUT|PA_IO_EVENT_HANGUP|PA_IO_EVENT_ERROR,input_io,j);
}
static void fail_job(const char *why){fprintf(stderr,"pulse-child rejected job: %s\n",why);begin_reset(0);}
/* 0=need bytes, 1=data begins, -1=invalid. Never reads beyond data header. */
static int parse_header(struct job *j){
 if(j->have<j->need)return 0;
 if(!j->cursor){if(memcmp(j->header,"RIFF",4)||memcmp(j->header+8,"WAVE",4))return -1;j->cursor=12;j->need=20;return 0;}
 for(;;){
  if(j->have<j->cursor+8){j->need=j->cursor+8;return 0;}
  unsigned char *chunk=j->header+j->cursor;uint32_t n=u32(chunk+4);size_t start=j->cursor+8;
  if(!memcmp(chunk,"data",4)){
   if(!j->format)return -1;j->remaining=n;j->streaming=n>=0x7fff0000U;j->data_done=!n;j->header_done=1;return 1;
  }
  if(n>CAP-start||(n&1U)>CAP-start-n)return -1;size_t end=start+n+(n&1U);
  if(j->have<end){j->need=end;return 0;}
  if(!memcmp(chunk,"fmt ",4)){
   if(j->format||n<16)return -1;unsigned char *f=j->header+start;
   j->channels=u16(f+2);j->rate=u32(f+4);
   if(u16(f)!=1||(j->channels!=1&&j->channels!=2)||j->rate<8000||j->rate>192000||u16(f+14)!=16||u16(f+12)!=j->channels*2U||u32(f+8)!=j->rate*j->channels*2U)return -1;j->format=1;
  }
  j->cursor=end;if(j->cursor>CAP-8)return -1;j->need=j->cursor+8;
 }
}
static void finish_reset(void){
 struct job *old=current;current=NULL;
 if(normal_done&&old){unsigned char d='D';(void)send(old->control,&d,1,MSG_NOSIGNAL);}
 free_job(old);resetting=0;normal_done=0;playing=0;draining=0;
 if(pending){current=pending;pending=NULL;epoch++;watch_input(current,1);}
}
static void prebuffered(pa_stream *s,int ok,void *token){(void)s;if((uint64_t)(uintptr_t)token!=epoch)return;if(!ok){die("prebuf");return;}finish_reset();}
static void flushed(pa_stream *s,int ok,void *token){if((uint64_t)(uintptr_t)token!=epoch)return;if(!ok){die("flush");return;}operation(pa_stream_prebuf(s,prebuffered,token));}
static void corked(pa_stream *s,int ok,void *token){if((uint64_t)(uintptr_t)token!=epoch)return;if(!ok){die("cork");return;}operation(pa_stream_flush(s,flushed,token));}
static void begin_reset(int normal){
 if(!current)return;
 if(!normal&&current->control_event){api->io_free(current->control_event);current->control_event=NULL;}
 if(resetting){if(!normal)normal_done=0;return;}
 resetting=1;normal_done=normal;playing=0;epoch++;
 watch_input(current,0);if(current->pcm>=0){close(current->pcm);current->pcm=-1;}
 if(drain_op){pa_operation_cancel(drain_op);pa_operation_unref(drain_op);drain_op=NULL;}draining=0;
 if(stream&&stream_ready){operation(pa_stream_cork(stream,1,corked,(void*)(uintptr_t)epoch));return;}
 /* A stream still creating cannot be reused safely after cancellation. */
 if(stream){pa_stream_set_state_callback(stream,NULL,NULL);pa_stream_set_write_callback(stream,NULL,NULL);pa_stream_disconnect(stream);pa_stream_unref(stream);stream=NULL;stream_ready=0;}
 finish_reset();
}
static void drained_cb(pa_stream *s,int ok,void *token){(void)s;if((uint64_t)(uintptr_t)token!=epoch)return;if(drain_op){pa_operation_unref(drain_op);drain_op=NULL;}draining=0;if(!ok){die("drain");return;}begin_reset(1);}
static void pump(void){
 if(!current||resetting||!stream_ready||!current->header_done)return;struct job *j=current;
 size_t frame=j->channels*2U,writable=pa_stream_writable_size(stream);if(writable==(size_t)-1){die("writable");return;}
 size_t n=j->used;if(n>writable)n=writable;n-=n%frame;
 if(n){if(pa_stream_write(stream,j->ring,n,NULL,0,PA_SEEK_RELATIVE)<0){die("write");return;}j->used-=n;memmove(j->ring,j->ring+n,j->used);if(!playing){playing=1;if(!operation(pa_stream_cork(stream,0,NULL,NULL)))return;}}
 if(j->pcm>=0&&j->used<CAP)watch_input(j,1);
 if(j->eof&&!j->used&&!draining){draining=1;drain_op=pa_stream_drain(stream,drained_cb,(void*)(uintptr_t)epoch);if(!drain_op)die("start drain");}
}
static void write_cb(pa_stream *s,size_t n,void *unused){(void)s;(void)n;(void)unused;pump();}
static void state_cb(pa_stream *s,void *unused){(void)unused;switch(pa_stream_get_state(s)){
 case PA_STREAM_READY:{stream_ready=1;pump();break;}
 case PA_STREAM_FAILED:case PA_STREAM_TERMINATED:die("stream state");break;default:break;}}
static void ensure_stream(void){
 if(!current||!current->header_done||!context_ready||resetting)return;
 if(stream&&stream_rate==current->rate&&stream_channels==current->channels){pump();return;}
 if(stream){pa_stream_set_state_callback(stream,NULL,NULL);pa_stream_set_write_callback(stream,NULL,NULL);pa_stream_disconnect(stream);pa_stream_unref(stream);stream=NULL;}
 stream_ready=0;stream_rate=current->rate;stream_channels=current->channels;
 pa_sample_spec ss={.format=PA_SAMPLE_S16LE,.rate=stream_rate,.channels=(uint8_t)stream_channels};
 stream=pa_stream_new(context,"private worker speech",&ss,NULL);if(!stream){die("stream new");return;}
 pa_stream_set_state_callback(stream,state_cb,NULL);pa_stream_set_write_callback(stream,write_cb,NULL);
 pa_buffer_attr b={.maxlength=(uint32_t)-1,.tlength=(uint32_t)pa_usec_to_bytes(20000,&ss),.prebuf=(uint32_t)-1,.minreq=(uint32_t)-1,.fragsize=(uint32_t)-1};
 /* The default sink follows the audio server: headset or Bluetooth. */
 if(pa_stream_connect_playback(stream,NULL,&b,PA_STREAM_START_CORKED|PA_STREAM_ADJUST_LATENCY,NULL,NULL)<0)die("stream connect");
}
static void input_io(pa_mainloop_api *a,pa_io_event *e,int fd,pa_io_event_flags_t flags,void *userdata){
 (void)a;(void)e;(void)flags;struct job *j=userdata;if(j!=current||resetting||j->pcm<0||fd!=j->pcm||j->eof)return;
 size_t budget=CAP;
 while(budget&&j==current&&!resetting){
  unsigned char scratch[4096];void *out;size_t n;
  if(!j->header_done){out=j->header+j->have;n=j->need-j->have;if(!n){fail_job("header made no progress");return;}}
  else if(j->data_done){out=scratch;n=sizeof scratch;}
  else{n=CAP-j->used;if(!n){watch_input(j,0);pump();return;}if(!j->streaming&&n>j->remaining)n=j->remaining;out=j->ring+j->used;}
  if(n>budget)n=budget;ssize_t got=read(fd,out,n);
  if(got<0){if(errno==EINTR)continue;if(errno==EAGAIN||errno==EWOULDBLOCK)break;int saved=errno;fprintf(stderr,"pulse-child READ ERROR fd=%d input=%d errno=%d(%s) eof=%d resetting=%d epoch=%llu\n",fd,j->pcm,saved,strerror(saved),j->eof,resetting,(unsigned long long)epoch);fail_job("input read");return;}
  if(!got){
   if(!j->header_done||(!j->streaming&&!j->data_done)||j->used%(j->channels*2U)){fail_job("truncated WAV");return;}
   j->eof=1;watch_input(j,0);close(j->pcm);j->pcm=-1;pump();return;
  }
  budget-=(size_t)got;
  if(!j->header_done){j->have+=(size_t)got;int parsed=parse_header(j);if(parsed<0){fail_job("malformed header");return;}if(parsed>0)ensure_stream();}
  else if(j->data_done){j->trailer+=(size_t)got;if(j->trailer>1048576){fail_job("oversized trailer");return;}}
  else{j->used+=(size_t)got;j->total+=(size_t)got;if(!j->streaming){j->remaining-=(uint32_t)got;if(!j->remaining)j->data_done=1;}pump();}
 }
 pump();
}
static void control_io(pa_mainloop_api *a,pa_io_event *e,int fd,pa_io_event_flags_t flags,void *userdata){
 (void)a;(void)e;(void)flags;struct job *j=userdata;unsigned char c;ssize_t n=recv(fd,&c,1,MSG_DONTWAIT);
 if(n<0&&(errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR))return;
 /* Control is lifetime only: EOF or any unexpected bytes cancel. */
 if(j==pending){pending=NULL;free_job(j);}else if(j==current)begin_reset(0);
}
static struct job *receive_job(void){
 struct pp_request request;struct iovec iov={&request,sizeof request};
 union{struct cmsghdr align;unsigned char bytes[CMSG_SPACE(8*sizeof(int))];} ancillary;
 struct msghdr m={.msg_iov=&iov,.msg_iovlen=1,.msg_control=ancillary.bytes,.msg_controllen=sizeof ancillary.bytes};
 ssize_t n=recvmsg(channel,&m,MSG_DONTWAIT|MSG_CMSG_CLOEXEC);
 if(n<0){if(errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR)die("parent recv");return NULL;}
 if(!n){pa_mainloop_quit(loop,0);return NULL;}
 int descriptors[8],count=0,bad=0;
 for(struct cmsghdr *c=CMSG_FIRSTHDR(&m);c;c=CMSG_NXTHDR(&m,c)){
  if(c->cmsg_level!=SOL_SOCKET||c->cmsg_type!=SCM_RIGHTS||c->cmsg_len<CMSG_LEN(0)){bad=1;continue;}
  size_t bytes=c->cmsg_len-CMSG_LEN(0);if(bytes%sizeof(int))bad=1;
  for(size_t i=0;i<bytes/sizeof(int);i++){int fd;memcpy(&fd,(unsigned char*)CMSG_DATA(c)+i*sizeof(int),sizeof fd);if(count<8)descriptors[count++]=fd;else{close(fd);bad=1;}}
 }
 if(n!=(ssize_t)sizeof request||(m.msg_flags&(MSG_TRUNC|MSG_CTRUNC))||bad||count!=2||request.magic!=PP_MAGIC||request.version!=1){for(int i=0;i<count;i++)close(descriptors[i]);fprintf(stderr,"pulse-child rejected protocol frame\n");return NULL;}
 struct job *j=calloc(1,sizeof *j);if(!j){close(descriptors[0]);close(descriptors[1]);die("allocate job");return NULL;}
 j->pcm=descriptors[0];j->control=descriptors[1];j->need=12;
 int f=fcntl(j->pcm,F_GETFL);if(f<0||fcntl(j->pcm,F_SETFL,f|O_NONBLOCK)<0){free_job(j);return NULL;}
 f=fcntl(j->control,F_GETFL);if(f<0||fcntl(j->control,F_SETFL,f|O_NONBLOCK)<0){free_job(j);return NULL;}
 j->control_event=api->io_new(api,j->control,PA_IO_EVENT_INPUT|PA_IO_EVENT_HANGUP|PA_IO_EVENT_ERROR,control_io,j);return j;
}
static void parent_io(pa_mainloop_api *a,pa_io_event *e,int fd,pa_io_event_flags_t flags,void *unused){
 (void)a;(void)e;(void)fd;(void)flags;(void)unused;
 /* One request per dispatch keeps input/control/Pulse events responsive. */
 struct job *j=receive_job();if(!j)return;
 if(!current){current=j;epoch++;watch_input(j,1);return;}
 free_job(pending);pending=j;begin_reset(0);
}
static void context_cb(pa_context *c,void *unused){(void)unused;switch(pa_context_get_state(c)){
 case PA_CONTEXT_READY:context_ready=1;if(send(channel,"R",1,MSG_NOSIGNAL|MSG_DONTWAIT)!=1){die("ready ack");break;}ensure_stream();break;
 case PA_CONTEXT_FAILED:case PA_CONTEXT_TERMINATED:die("context state");break;default:break;}}
static void signal_cb(pa_mainloop_api *a,pa_signal_event *e,int s,void *u){(void)a;(void)e;(void)s;(void)u;pa_mainloop_quit(loop,0);}
int main(int argc,char **argv){
 if(argc!=2||strcmp(argv[1],"3"))return 2;channel=3;
 loop=pa_mainloop_new();if(!loop)return 1;api=pa_mainloop_get_api(loop);
 int f=fcntl(channel,F_GETFL);if(f<0||fcntl(channel,F_SETFL,f|O_NONBLOCK)<0)return 1;
 api->io_new(api,channel,PA_IO_EVENT_INPUT|PA_IO_EVENT_HANGUP|PA_IO_EVENT_ERROR,parent_io,NULL);
 pa_signal_init(api);pa_signal_new(SIGTERM,signal_cb,NULL);pa_signal_new(SIGINT,signal_cb,NULL);signal(SIGPIPE,SIG_IGN);
 context=pa_context_new(api,"NLS headset audio");if(!context)return 1;pa_context_set_state_callback(context,context_cb,NULL);
 const char *root=getenv("NLS_AUDIO_ROOT");if(!root)root="";char server[4096];if(snprintf(server,sizeof server,"unix:%s/tmp/pulse-socket",root)>=(int)sizeof server)return 2;
 if(pa_context_connect(context,server,PA_CONTEXT_NOAUTOSPAWN,NULL)<0)die("context connect");
 int result=1;pa_mainloop_run(loop,&result);
 if(drain_op){pa_operation_cancel(drain_op);pa_operation_unref(drain_op);}free_job(current);free_job(pending);
 if(stream){pa_stream_set_state_callback(stream,NULL,NULL);pa_stream_set_write_callback(stream,NULL,NULL);pa_stream_disconnect(stream);pa_stream_unref(stream);}
 pa_context_set_state_callback(context,NULL,NULL);pa_context_disconnect(context);pa_context_unref(context);pa_signal_done();pa_mainloop_free(loop);close(channel);return result;
}
