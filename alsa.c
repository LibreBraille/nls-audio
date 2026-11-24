/* Persistent playback through the stock ALSA plug; one audio thread uses PCM. */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <sys/socket.h>
#include <pthread.h>
#include <stdatomic.h>
#include <signal.h>
#include <stdint.h>
#include <time.h>
#include "pulse-proto.h"

#define CAP 65536U
#define CANCEL_MS 1000
struct job {
    int input, control, result;
    atomic_int cancel;
    pthread_t thread;
    unsigned char header[CAP], ring[CAP];
    size_t have, need, cursor, used;
    unsigned rate, channels;
    uint32_t remaining;
    uint64_t trailer;
    int format, header_done, streaming, data_done, eof;
};
static snd_pcm_t *pcm;
static unsigned pcm_rate, pcm_channels;
static int completion[2];
static volatile sig_atomic_t stopping;
static void signal_stop(int number) { (void)number; stopping=1; }
static void interrupt_wait(int number) { (void)number; }
static long long milliseconds(void) {
    struct timespec value;
    clock_gettime(CLOCK_MONOTONIC,&value);
    return (long long)value.tv_sec*1000+value.tv_nsec/1000000;
}
static unsigned u16(const unsigned char *p) { return p[0]|(unsigned)p[1]<<8; }
static uint32_t u32(const unsigned char *p) { return u16(p)|(uint32_t)u16(p+2)<<16; }
static void free_job(struct job *job) {
    if (!job) return;
    close(job->input); close(job->control); free(job);
}
/* 0=need bytes, 1=data begins, -1=invalid; never reads PCM as header. */
static int parse_header(struct job *j) {
    if (j->have<j->need) return 0;
    if (!j->cursor) {
        if (memcmp(j->header,"RIFF",4)||memcmp(j->header+8,"WAVE",4)) return -1;
        j->cursor=12; j->need=20; return 0;
    }
    for (;;) {
        if (j->have<j->cursor+8) { j->need=j->cursor+8; return 0; }
        unsigned char *chunk=j->header+j->cursor;
        uint32_t n=u32(chunk+4); size_t start=j->cursor+8;
        if (!memcmp(chunk,"data",4)) {
            if (!j->format) return -1;
            j->remaining=n; j->streaming=n>=0x7fff0000U;
            j->data_done=!n; j->header_done=1; return 1;
        }
        if (n>CAP-start||(n&1U)>CAP-start-n) return -1;
        size_t end=start+n+(n&1U);
        if (j->have<end) { j->need=end; return 0; }
        if (!memcmp(chunk,"fmt ",4)) {
            if (j->format||n<16) return -1;
            unsigned char *f=j->header+start;
            j->channels=u16(f+2); j->rate=u32(f+4);
            if (u16(f)!=1||(j->channels!=1&&j->channels!=2)||j->rate<8000||
                j->rate>192000||u16(f+14)!=16||u16(f+12)!=j->channels*2U||
                u32(f+8)!=j->rate*j->channels*2U) return -1;
            j->format=1;
        }
        j->cursor=end;
        if (j->cursor>CAP-8) return -1;
        j->need=j->cursor+8;
    }
}
static int configure(struct job *j) {
    if (pcm_rate==j->rate&&pcm_channels==j->channels) return 0;
    if (pcm_rate&&snd_pcm_hw_free(pcm)<0) return -1;
    /* Leave conversion to nls_headphones and its configured resampler. */
    if (snd_pcm_set_params(pcm,SND_PCM_FORMAT_S16_LE,SND_PCM_ACCESS_RW_INTERLEAVED,
                           j->channels,j->rate,1,50000)<0) return -1;
    pcm_rate=j->rate; pcm_channels=j->channels; return 0;
}
static int read_input(struct job *j) {
    unsigned char discard[4096]; void *out; size_t n;
    if (!j->header_done) { out=j->header+j->have; n=j->need-j->have; }
    else if (j->data_done) { out=discard; n=sizeof discard; }
    else {
        n=CAP-j->used;
        if (!n) return 0;
        if (!j->streaming&&n>j->remaining) n=j->remaining;
        out=j->ring+j->used;
    }
    if (!n) return -1;
    ssize_t got=read(j->input,out,n);
    if (got<0) return errno==EAGAIN||errno==EWOULDBLOCK||errno==EINTR ? 0 : -1;
    if (!got) {
        if (!j->header_done||(!j->streaming&&!j->data_done)||
            j->used%(j->channels*2U)) return -1;
        j->eof=1; return 1;
    }
    if (!j->header_done) {
        j->have+=(size_t)got;
        int parsed=parse_header(j);
        if (parsed<0||(parsed>0&&configure(j)<0)) return -1;
    } else if (j->data_done) {
        j->trailer+=(size_t)got;
        if (j->trailer>1048576) return -1;
    } else {
        j->used+=(size_t)got;
        if (!j->streaming) { j->remaining-=(uint32_t)got; j->data_done=!j->remaining; }
    }
    return 1;
}
static int write_pcm(struct job *j) {
    size_t frame=j->channels*2U;
    if (!frame||j->used<frame) return 0;
    snd_pcm_sframes_t count=snd_pcm_writei(pcm,j->ring,j->used/frame);
    if (count<0) {
        if (count==-EAGAIN||count==-EINTR) return 0;
        /* prepare avoids the unbounded suspend retry loop in snd_pcm_recover. */
        if ((count==-EPIPE||count==-ESTRPIPE)&&snd_pcm_prepare(pcm)>=0) return 1;
        return -1;
    }
    if ((size_t)count>j->used/frame) return -1;
    size_t n=(size_t)count*frame;
    j->used-=n; memmove(j->ring,j->ring+n,j->used); return n?1:0;
}
static void *play_job(void *data) {
    struct job *j=data; int failed=0;
    while (!atomic_load(&j->cancel)) {
        int progress=0;
        if (!j->eof) { int n=read_input(j); if(n<0){failed=1;break;} progress=n; }
        if (atomic_load(&j->cancel)) break;
        if (j->header_done) {
            int n=write_pcm(j); if(n<0){failed=1;break;} progress|=n;
        }
        if (j->eof&&!j->used) {
            /* The1.2.1 rate plugin can wait inside drain even in NONBLOCK mode.
             * Main interrupts that wait on cancellation and joins before reuse. */
            int n=snd_pcm_drain(pcm);
            if (atomic_load(&j->cancel)) break;
            if (!n) { j->result=0; goto finished; }
            if (n!=-EAGAIN&&n!=-EINTR) { failed=1; break; }
            progress=0;
        }
        if (!progress) {
            struct pollfd input={j->input,POLLIN,0};
            /* A full ring excludes HUP input to avoid spinning on producer EOF. */
            if (j->eof||j->used==CAP) (void)poll(NULL,0,5);
            else (void)poll(&input,1,5);
        }
    }
    j->result=-1;
    if (failed) fputs("alsa-child rejected or failed job\n",stderr);
    if (pcm_rate&&snd_pcm_drop(pcm)<0) j->result=-2;
finished:
    if (pcm_rate&&snd_pcm_prepare(pcm)<0) j->result=-2;
    /* The notification precedes join; only main can release job descriptors. */
    (void)write(completion[1],"F",1); return NULL;
}
static struct job *receive_job(int channel,int *closed) {
    struct pp_request request; struct iovec io={&request,sizeof request};
    union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(8*sizeof(int))]; } ancillary;
    struct msghdr message={.msg_iov=&io,.msg_iovlen=1,
        .msg_control=ancillary.bytes,.msg_controllen=sizeof ancillary.bytes};
    ssize_t n=recvmsg(channel,&message,MSG_DONTWAIT|MSG_CMSG_CLOEXEC);
    if (!n) { *closed=1; return NULL; }
    if (n<0) { if(errno!=EAGAIN&&errno!=EINTR)*closed=1; return NULL; }
    int descriptors[8],count=0,bad=0;
    for(struct cmsghdr *c=CMSG_FIRSTHDR(&message);c;c=CMSG_NXTHDR(&message,c)) {
        if(c->cmsg_level!=SOL_SOCKET||c->cmsg_type!=SCM_RIGHTS||c->cmsg_len<CMSG_LEN(0)){bad=1;continue;}
        size_t bytes=c->cmsg_len-CMSG_LEN(0);
        if(bytes%sizeof(int))bad=1;
        for(size_t i=0;i<bytes/sizeof(int);i++) {
            int fd;memcpy(&fd,(unsigned char*)CMSG_DATA(c)+i*sizeof(int),sizeof fd);
            if(count<8)descriptors[count++]=fd;else{close(fd);bad=1;}
        }
    }
    if(n!=(ssize_t)sizeof request||(message.msg_flags&(MSG_TRUNC|MSG_CTRUNC))||bad||
       count!=2||request.magic!=PP_MAGIC||request.version!=1) {
        for(int i=0;i<count;i++)close(descriptors[i]);
        return NULL;
    }
    struct job *j=calloc(1,sizeof *j);
    if(!j){close(descriptors[0]);close(descriptors[1]);*closed=1;return NULL;}
    j->input=descriptors[0];j->control=descriptors[1];j->need=12;
    atomic_init(&j->cancel,0);
    int flags=fcntl(j->input,F_GETFL);
    if(flags<0||fcntl(j->input,F_SETFL,flags|O_NONBLOCK)<0){free_job(j);return NULL;}
    return j;
}
static int cancelled(int fd) {
    unsigned char byte; ssize_t n=recv(fd,&byte,1,MSG_DONTWAIT);
    return n>=0||(errno!=EAGAIN&&errno!=EWOULDBLOCK&&errno!=EINTR);
}
int main(int argc,char **argv) {
    if(argc!=2)return 2;
    uint64_t value=0;
    if(!*argv[1])return 2;
    for(const unsigned char *p=(unsigned char*)argv[1];*p;p++) {
        if(*p<'0'||*p>'9')return 2;
        value=value*10+*p-'0';if(value>INT32_MAX)return 2;
    }
    if(value<3)return 2;
    int channel=(int)value;
    struct sigaction action={.sa_handler=interrupt_wait};sigemptyset(&action.sa_mask);
    if(sigaction(SIGUSR1,&action,NULL)<0)return 1;
    action.sa_handler=signal_stop;
    sigaction(SIGTERM,&action,NULL);sigaction(SIGINT,&action,NULL);signal(SIGPIPE,SIG_IGN);
    if(pipe2(completion,O_CLOEXEC|O_NONBLOCK)<0)return 1;
    if(snd_pcm_open(&pcm,"nls_headphones",SND_PCM_STREAM_PLAYBACK,SND_PCM_NONBLOCK)<0)return 1;
    if(send(channel,"R",1,MSG_NOSIGNAL)!=1){snd_pcm_close(pcm);return 1;}
    struct job *active=NULL,*pending=NULL;long long cancel_deadline=0;int closed=0,result=0;
    while(!closed||active) {
        struct pollfd fds[4]={{channel,closed?0:POLLIN,0},{completion[0],POLLIN,0},
            {active?active->control:-1,active&&!atomic_load(&active->cancel)?POLLIN:0,0},
            {pending?pending->control:-1,POLLIN,0}};
        /* Remove canceled control descriptors: poll reports HUP with events=0. */
        if(active&&atomic_load(&active->cancel))fds[2].fd=-1;
        if(closed)fds[0].fd=-1;
        if(poll(fds,4,active&&atomic_load(&active->cancel)?10:100)<0&&errno!=EINTR){closed=1;result=1;}
        if(stopping)closed=1;
        if(fds[3].revents&&pending&&cancelled(pending->control)){free_job(pending);pending=NULL;}
        if(fds[2].revents&&active&&cancelled(active->control))atomic_store(&active->cancel,1);
        if(!closed&&fds[0].revents) {
            struct job *next=receive_job(channel,&closed);
            if(next){free_job(pending);pending=next;if(active)atomic_store(&active->cancel,1);}
        }
        if(closed){free_job(pending);pending=NULL;if(active)atomic_store(&active->cancel,1);}
        if(active&&atomic_load(&active->cancel)) {
            if(!cancel_deadline)cancel_deadline=milliseconds()+CANCEL_MS;
            if(milliseconds()>=cancel_deadline)_exit(1);
            (void)pthread_kill(active->thread,SIGUSR1);
        }
        if(active&&(fds[1].revents&POLLIN)) {
            char byte;(void)read(completion[0],&byte,1);
            pthread_join(active->thread,NULL);
            if(active->result==0&&!atomic_load(&active->cancel))
                (void)send(active->control,"D",1,MSG_NOSIGNAL|MSG_DONTWAIT);
            if(active->result==-2){closed=1;result=1;free_job(pending);pending=NULL;}
            free_job(active);active=NULL;cancel_deadline=0;
        }
        if(!active&&pending) {
            /* This request may already have been canceled before receipt, or
             * while a previous job reset. Check before the audio thread runs. */
            if(cancelled(pending->control)){free_job(pending);pending=NULL;continue;}
            active=pending;pending=NULL;
            if(pthread_create(&active->thread,NULL,play_job,active)) {
                free_job(active);active=NULL;closed=1;result=1;
            }
        }
    }
    snd_pcm_close(pcm);close(completion[0]);close(completion[1]);close(channel);return result;
}
