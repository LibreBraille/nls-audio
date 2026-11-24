/* Deterministic asynchronous Pulse boundary for the real playback state machine.
 * No audio server is needed; operations complete only when the test advances them. */
#define main pulse_unused_program_main
#include "../pulse.c"
#undef main
#include <assert.h>
#include <poll.h>

/* Pulse 15 made these getters take const pointers; older headers do not. */
#if PA_MAJOR >= 15
#define PA_GETTER_ARG const
#else
#define PA_GETTER_ARG
#endif

struct pa_stream { pa_sample_spec spec; pa_buffer_attr attr; unsigned char bytes[262144]; size_t used; pa_stream_notify_cb_t state_cb; void *state_data; };
struct pa_operation { int cancelled, kind; pa_stream *stream; pa_stream_success_cb_t callback; void *data; };
struct event { int fd, alive; pa_io_event_flags_t flags; pa_io_event_cb_t callback; void *data; };
static struct event events[1024]; static unsigned event_count;
static struct pa_operation operations[1024]; static unsigned op_count, op_cursor;
static size_t writable_bytes=65536, played_size; static unsigned char played[262144];
static unsigned streams_created, flushes; static int quit_called;
static pa_mainloop_api table;

static pa_io_event *new_event(pa_mainloop_api *a,int fd,pa_io_event_flags_t flags,pa_io_event_cb_t cb,void *data){(void)a;assert(event_count<1024);struct event *e=events+event_count++;*e=(struct event){fd,1,flags,cb,data};return (pa_io_event*)e;}
static void enable_event(pa_io_event *e,pa_io_event_flags_t flags){((struct event*)e)->flags=flags;}
static void free_event(pa_io_event *e){assert(((struct event*)e)->alive);((struct event*)e)->alive=0;}
static unsigned dispatch(void){unsigned calls=0,limit=event_count;for(unsigned i=0;i<limit;i++){struct event*e=events+i;if(!e->alive)continue;struct pollfd p={e->fd,(short)((e->flags&PA_IO_EVENT_INPUT)?POLLIN:0),0};if(poll(&p,1,0)>0){e->callback(api,(pa_io_event*)e,e->fd,PA_IO_EVENT_INPUT|PA_IO_EVENT_HANGUP,e->data);calls++;}}return calls;}
static pa_operation *queue(int kind,pa_stream*s,pa_stream_success_cb_t cb,void*d){assert(op_count<1024);pa_operation*o=operations+op_count++;*o=(pa_operation){0,kind,s,cb,d};return o;}
static void complete(void){while(op_cursor<op_count){pa_operation*o=operations+op_cursor++;if(o->cancelled)continue;if(o->kind==2){flushes++;o->stream->used=0;}if(o->kind==4){played_size=o->stream->used;memcpy(played,o->stream->bytes,played_size);o->stream->used=0;}if(o->callback)o->callback(o->stream,1,o->data);}}
void pa_mainloop_quit(pa_mainloop *m,int result){(void)m;assert(result==0);quit_called=1;}
int pa_context_errno(PA_GETTER_ARG pa_context*c){(void)c;return 0;}
const char *pa_strerror(int e){(void)e;return "fixture";}
void pa_operation_unref(pa_operation*o){(void)o;}
void pa_operation_cancel(pa_operation*o){o->cancelled=1;}
pa_operation *pa_stream_cork(pa_stream*s,int b,pa_stream_success_cb_t cb,void*d){(void)b;return queue(1,s,cb,d);}
pa_operation *pa_stream_flush(pa_stream*s,pa_stream_success_cb_t cb,void*d){return queue(2,s,cb,d);}
pa_operation *pa_stream_prebuf(pa_stream*s,pa_stream_success_cb_t cb,void*d){return queue(3,s,cb,d);}
pa_operation *pa_stream_drain(pa_stream*s,pa_stream_success_cb_t cb,void*d){return queue(4,s,cb,d);}
int pa_stream_disconnect(pa_stream*s){(void)s;return 0;}
void pa_stream_unref(pa_stream*s){free(s);}
void pa_stream_set_state_callback(pa_stream*s,pa_stream_notify_cb_t cb,void*d){s->state_cb=cb;s->state_data=d;}
void pa_stream_set_write_callback(pa_stream*s,pa_stream_request_cb_t cb,void*d){(void)s;(void)cb;(void)d;}
size_t pa_stream_writable_size(PA_GETTER_ARG pa_stream*s){(void)s;return writable_bytes;}
int pa_stream_write(pa_stream*s,const void*p,size_t n,pa_free_cb_t cb,int64_t off,pa_seek_mode_t mode){(void)cb;assert(!off&&mode==PA_SEEK_RELATIVE);assert(s->used+n<=sizeof s->bytes);memcpy(s->bytes+s->used,p,n);s->used+=n;return 0;}
pa_stream_state_t pa_stream_get_state(PA_GETTER_ARG pa_stream*s){(void)s;return PA_STREAM_READY;}
const pa_buffer_attr *pa_stream_get_buffer_attr(pa_stream*s){return &s->attr;}
pa_stream *pa_stream_new(pa_context*c,const char*name,const pa_sample_spec*ss,const pa_channel_map*map){(void)c;(void)name;(void)map;pa_stream*s=calloc(1,sizeof*s);assert(s);s->spec=*ss;streams_created++;return s;}
size_t pa_usec_to_bytes(pa_usec_t usec,const pa_sample_spec*ss){return (size_t)(usec*ss->rate*ss->channels*2/1000000);}
int pa_stream_connect_playback(pa_stream*s,const char*dev,const pa_buffer_attr*b,pa_stream_flags_t flags,const pa_cvolume*v,pa_stream*sync){(void)dev;(void)v;(void)sync;assert(flags==(PA_STREAM_START_CORKED|PA_STREAM_ADJUST_LATENCY));assert(b->prebuf==(uint32_t)-1);s->attr=*b;s->attr.prebuf=b->tlength;s->attr.minreq=b->tlength/4;s->state_cb(s,s->state_data);return 0;}

struct request {int writer,control;};
static int parent_pair[2];
static struct request request(void){int pcm[2],control[2];assert(!pipe(pcm));assert(!socketpair(AF_UNIX,SOCK_STREAM,0,control));struct pp_request r={PP_MAGIC,1};struct iovec io={&r,sizeof r};unsigned char ancillary[CMSG_SPACE(2*sizeof(int))];memset(ancillary,0,sizeof ancillary);struct msghdr m={.msg_iov=&io,.msg_iovlen=1,.msg_control=ancillary,.msg_controllen=sizeof ancillary};struct cmsghdr*c=CMSG_FIRSTHDR(&m);c->cmsg_level=SOL_SOCKET;c->cmsg_type=SCM_RIGHTS;c->cmsg_len=CMSG_LEN(2*sizeof(int));int fds[2]={pcm[0],control[1]};memcpy(CMSG_DATA(c),fds,sizeof fds);assert(sendmsg(parent_pair[0],&m,0)==sizeof r);close(pcm[0]);close(control[1]);parent_io(api,NULL,channel,PA_IO_EVENT_INPUT,NULL);return(struct request){pcm[1],control[0]};}
static void put16(unsigned char*p,unsigned n){p[0]=(unsigned char)n;p[1]=(unsigned char)(n>>8);}
static void put32(unsigned char*p,uint32_t n){put16(p,n);put16(p+2,n>>16);}
static void header(unsigned char*h,unsigned rate,unsigned channels,int streaming,unsigned bytes){memcpy(h,"RIFF",4);put32(h+4,streaming?0x7ffff024U:bytes+36);memcpy(h+8,"WAVEfmt ",8);put32(h+16,16);put16(h+20,1);put16(h+22,channels);put32(h+24,rate);put32(h+28,rate*channels*2);put16(h+32,channels*2);put16(h+34,16);memcpy(h+36,"data",4);put32(h+40,streaming?0x7ffff000U:bytes);}
static void send_piece(struct request r,const void*p,size_t n){assert(write(r.writer,p,n)==(ssize_t)n);dispatch();}
static void eof(struct request r){close(r.writer);dispatch();}
static void expect_done(struct request r){complete();dispatch();unsigned char d=0;assert(recv(r.control,&d,1,MSG_DONTWAIT)==1&&d=='D');close(r.control);assert(!current);}
static void assert_no_closed_watchers(void){for(unsigned i=0;i<event_count;i++)if(events[i].alive){assert(fcntl(events[i].fd,F_GETFD)>=0);}}
static void setup(void){table.io_new=new_event;table.io_enable=enable_event;table.io_free=free_event;api=&table;context_ready=1;assert(!socketpair(AF_UNIX,SOCK_SEQPACKET,0,parent_pair));channel=parent_pair[1];}
static void teardown(void){free_job(current);free_job(pending);if(stream)pa_stream_unref(stream);close(parent_pair[0]);close(parent_pair[1]);}

static void streamed(void){struct request r=request();unsigned char h[44],body[1000];header(h,11025,1,1,sizeof body);for(unsigned i=0;i<sizeof body;i++)body[i]=(unsigned char)i;for(unsigned i=0;i<44;i++)send_piece(r,h+i,1);for(unsigned i=0;i<sizeof body;i+=3){size_t n=sizeof body-i;if(n>3)n=3;send_piece(r,body+i,n);}eof(r);assert(current&&current->eof&&!current->input_event);assert_no_closed_watchers();for(unsigned i=0;i<5;i++)dispatch();expect_done(r);assert(played_size==sizeof body&&!memcmp(played,body,sizeof body));assert(streams_created==1);}
static void formats(void){unsigned char h[44],pcm[1000];memset(pcm,77,sizeof pcm);for(unsigned i=0;i<3;i++){struct request r=request();header(h,i==1?44100:11025,i==1?2:1,0,sizeof pcm);send_piece(r,h,44);send_piece(r,pcm,sizeof pcm);eof(r);expect_done(r);assert(played_size==sizeof pcm);}assert(streams_created==3);}
static void reuse(void){unsigned char h[44],pcm[1000];memset(pcm,55,sizeof pcm);for(unsigned i=0;i<3;i++){struct request r=request();header(h,11025,1,0,sizeof pcm);send_piece(r,h,44);send_piece(r,pcm,sizeof pcm);eof(r);expect_done(r);}assert(streams_created==1);}
static void cancel_replace(void){unsigned char h[44],old[1000],next[1200];memset(old,11,sizeof old);memset(next,99,sizeof next);struct request a=request();header(h,11025,1,1,sizeof old);send_piece(a,h,44);send_piece(a,old,sizeof old);close(a.control);a.control=-1;dispatch();assert(resetting&&!current->control_event);struct request b=request();assert(resetting&&pending);struct request c=request();assert(resetting&&pending);unsigned char d;assert(recv(b.control,&d,1,MSG_DONTWAIT)==0);close(b.control);close(b.writer);header(h,11025,1,1,sizeof next);assert(write(c.writer,h,44)==44);assert(write(c.writer,next,sizeof next)==sizeof next);close(c.writer);close(a.writer);if(a.control>=0)close(a.control);complete();assert(current&&!pending);dispatch();expect_done(c);assert(played_size==sizeof next&&!memcmp(played,next,sizeof next));assert(flushes>=2);}
static void cancel_drain(void){unsigned char h[44],body[1000];memset(body,33,sizeof body);struct request a=request();header(h,11025,1,0,sizeof body);send_piece(a,h,44);send_piece(a,body,sizeof body);eof(a);assert(drain_op);pa_operation *old=drain_op;struct request b=request();assert(resetting&&pending);assert(write(b.writer,h,44)==44);assert(write(b.writer,body,sizeof body)==sizeof body);close(b.writer);complete();dispatch();assert(current&&drain_op);pa_operation *replacement=drain_op;old->callback(old->stream,1,old->data);assert(current&&drain_op==replacement);expect_done(b);close(a.control);assert(played_size==sizeof body);}
static void malformed(void){struct request r=request();unsigned char h[44];header(h,11025,257,0,4);send_piece(r,h,44);assert(!current);unsigned char d;assert(recv(r.control,&d,1,MSG_DONTWAIT)==0);close(r.control);close(r.writer);}
static void truncated_data(int partial){struct request r=request();unsigned char h[44],pcm[3]={1,0,2};header(h,11025,1,partial,4);send_piece(r,h,44);send_piece(r,pcm,partial?3:2);eof(r);complete();unsigned char d;assert(recv(r.control,&d,1,MSG_DONTWAIT)==0);close(r.control);assert(!current&&!played_size);assert_no_closed_watchers();}
static void oversized_header(void){struct request r=request();unsigned char h[20];memcpy(h,"RIFF",4);put32(h+4,0x7ffff024U);memcpy(h+8,"WAVEJUNK",8);put32(h+16,CAP);send_piece(r,h,sizeof h);assert(!current);unsigned char d;assert(recv(r.control,&d,1,MSG_DONTWAIT)==0);close(r.control);close(r.writer);}
static void partial_cancel(void){struct request r=request();send_piece(r,"RIF",3);assert(current&&current->have==3);close(r.control);dispatch();assert(!current);close(r.writer);assert_no_closed_watchers();}
static void backpressure(void){writable_bytes=0;struct request r=request();unsigned char h[44],pcm[4096];memset(pcm,44,sizeof pcm);header(h,11025,1,1,0);send_piece(r,h,44);for(unsigned i=0;i<16;i++)send_piece(r,pcm,sizeof pcm);assert(current&&current->used==CAP&&!current->input_event);close(r.writer);for(unsigned i=0;i<5;i++)dispatch();assert(current&&current->used==CAP);writable_bytes=4096;for(unsigned i=0;i<32&&current&&!current->eof;i++){pump();dispatch();}while(current&&current->used)pump();assert_no_closed_watchers();expect_done(r);assert(played_size==CAP);}
static void long_stream(void){struct request r=request();unsigned char h[44],pcm[4]={3,0,4,0};header(h,11025,1,1,0);send_piece(r,h,44);assert(current);current->total=11025ULL*2*601;send_piece(r,pcm,sizeof pcm);assert(current&&!resetting);eof(r);expect_done(r);assert(played_size==sizeof pcm);}
static void parent_eof(void){close(parent_pair[0]);parent_pair[0]=-1;parent_io(api,NULL,channel,PA_IO_EVENT_HANGUP,NULL);assert(quit_called);}
int main(int argc,char**argv){assert(argc==2);setup();if(!strcmp(argv[1],"streamed"))streamed();else if(!strcmp(argv[1],"formats"))formats();else if(!strcmp(argv[1],"reuse"))reuse();else if(!strcmp(argv[1],"cancel-replace"))cancel_replace();else if(!strcmp(argv[1],"cancel-drain"))cancel_drain();else if(!strcmp(argv[1],"malformed"))malformed();else if(!strcmp(argv[1],"truncated-data"))truncated_data(0);else if(!strcmp(argv[1],"partial-frame"))truncated_data(1);else if(!strcmp(argv[1],"oversized-header"))oversized_header();else if(!strcmp(argv[1],"partial-cancel"))partial_cancel();else if(!strcmp(argv[1],"backpressure"))backpressure();else if(!strcmp(argv[1],"long-stream"))long_stream();else if(!strcmp(argv[1],"parent-eof"))parent_eof();else return 2;teardown();puts("PASS");return 0;}
