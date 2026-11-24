/* Deterministic ALSA boundary; parser, IPC, and threads run in the real helper. */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <signal.h>
#include <pthread.h>
extern int __real_pthread_create(pthread_t *,const pthread_attr_t *,void *(*)(void *),void *);
int __wrap_pthread_create(pthread_t *thread,const pthread_attr_t *attributes,
                          void *(*run)(void *),void *data) {
    int result=__real_pthread_create(thread,attributes,run,data);
    /* Let the new audio thread run first, a legal schedule on the reader. */
    if(!result&&getenv("NLS_ALSA_TEST_CHILD_FIRST"))usleep(20000);
    return result;
}
struct _snd_pcm { unsigned channels; };
static struct _snd_pcm handle;
static int xrun, waited;
static void record(const char *event) {
    char path[4096]; snprintf(path,sizeof path,"%s/events",getenv("NLS_ALSA_TEST_ROOT"));
    FILE *file=fopen(path,"a"); assert(file); fprintf(file,"%s\n",event); fclose(file);
}
static int released(const char *name) {
    char path[4096]; snprintf(path,sizeof path,"%s/%s",getenv("NLS_ALSA_TEST_ROOT"),name);
    return !access(path,F_OK);
}
int snd_pcm_open(snd_pcm_t **pcm,const char *name,snd_pcm_stream_t stream,int mode) {
    assert(!strcmp(name,"nls_headphones")&&stream==SND_PCM_STREAM_PLAYBACK&&(mode&SND_PCM_NONBLOCK));
    record("OPEN nls_headphones"); *pcm=&handle; return 0;
}
int snd_pcm_close(snd_pcm_t *pcm) {(void)pcm;record("CLOSE");return 0;}
int snd_pcm_hw_free(snd_pcm_t *pcm) {(void)pcm;return 0;}
int snd_pcm_set_params(snd_pcm_t *pcm,snd_pcm_format_t format,snd_pcm_access_t access,
                       unsigned channels,unsigned rate,int resample,unsigned latency) {
    assert(format==SND_PCM_FORMAT_S16_LE&&access==SND_PCM_ACCESS_RW_INTERLEAVED&&resample&&latency<=50000);
    pcm->channels=channels; char line[100];snprintf(line,sizeof line,"FORMAT %u %u",rate,channels);record(line);return 0;
}
int snd_pcm_prepare(snd_pcm_t *pcm) {(void)pcm;record("PREPARE");return 0;}
int snd_pcm_drop(snd_pcm_t *pcm) {(void)pcm;record("DROP");return 0;}
snd_pcm_sframes_t snd_pcm_writei(snd_pcm_t *pcm,const void *bytes,snd_pcm_uframes_t frames) {
    static int stalled_write;
    if(getenv("NLS_ALSA_TEST_STALL_WRITE")&&!stalled_write++) {
        record("WRITE_BLOCKED"); assert(poll(NULL,0,-1)<0&&errno==EINTR);return -EINTR;
    }
    if(getenv("NLS_ALSA_TEST_XRUN")&&!xrun++){record("XRUN");return -EPIPE;}
    if(getenv("NLS_ALSA_TEST_BACKPRESSURE")&&!released("release-write")){
        if(!waited++){record("WRITE_WAIT");}return -EAGAIN;
    }
    if(getenv("NLS_ALSA_TEST_SHORT_WRITE")&&frames>37)frames=37;
    char path[4096];snprintf(path,sizeof path,"%s/pcm",getenv("NLS_ALSA_TEST_ROOT"));
    FILE *file=fopen(path,"ab");assert(file);assert(fwrite(bytes,pcm->channels*2,frames,file)==frames);fclose(file);
    return (snd_pcm_sframes_t)frames;
}
int snd_pcm_drain(snd_pcm_t *pcm) {
    (void)pcm;
    static int stalled;
    if(getenv("NLS_ALSA_TEST_STALL_DRAIN")&&!stalled++) {
        record("DRAIN_WAIT");
        do { assert(poll(NULL,0,-1)<0&&errno==EINTR); }
        while(getenv("NLS_ALSA_TEST_IGNORE_INTERRUPT")||
              (getenv("NLS_ALSA_TEST_SLOW_CANCEL")&&!released("release-reset")));
        record("DRAIN_INTERRUPTED");return -EINTR;
    }
    record("DRAIN");return 0;
}
