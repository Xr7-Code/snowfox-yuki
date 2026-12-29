#ifndef YUKI_H
#define YUKI_H
#include <cairo.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <sys/types.h>

/* ---- config.c ---- */
typedef struct {
    int  use_api;            /* 0 = offline (llama.cpp), 1 = API */
    int  model;              /* index into MODELS */
    int  provider;           /* index into PROVIDERS */
    char api_url[256], api_model[128], api_key[512];
    char city[128];
    int  voice;              /* wake word + spoken answers */
    int  stt;                /* index into STT_MODELS */
    char wake[32];
    int  tts;                /* TTS_* */
} Config;
enum { TTS_BRIGHT, TTS_RETRO, TTS_PIPER, TTS_COUNT };
extern Config cfg;
void cfg_load(void);
int  cfg_save(void);
const char *cfg_path(void);
const char *data_dir(void);
int  mkdirs(const char *path);

/* ---- setup.c ---- */
typedef struct { const char *name, *file, *url, *sha256, *size; } Model;
extern const Model MODELS[];
extern const int MODEL_COUNT;
void model_path(int i, char *out, size_t n);
void server_bin(char *out, size_t n);
int  local_ready(void);      /* engine and selected model present */
extern const Model STT_MODELS[];
extern const int STT_COUNT;
int  voice_ready(void);      /* whisper, piper and both voice files present */
int  setup_needed(void);
void stt_bin(char *out, size_t n);
void stt_model(char *out, size_t n);
void piper_bin(char *out, size_t n);
void voice_path(char *out, size_t n);
typedef struct {
    pthread_mutex_t lock;
    char status[256];
    double progress;         /* 0..1, <0 = unknown */
    int running, done, failed;
    atomic_int cancel;
} Setup;
extern Setup setup;
void setup_start(int model);

/* ---- ai.c ---- */
typedef struct { const char *name, *url, *model; } Provider;
extern const Provider PROVIDERS[];
extern const int PROVIDER_COUNT;
int  server_start(void);
void server_stop(void);
int  server_alive(void);
int  server_healthy(void);

enum { JOB_IDLE, JOB_RUNNING, JOB_DONE };
typedef struct {
    pthread_mutex_t lock;
    char text[8192];
    int state, error;
    atomic_int cancel;
} Job;
extern Job job;
void chat_start(const char *user);
void chat_remember(const char *answer);
void chat_reset(void);
void weather_start(const char *city, int day);

/* ---- actions.c ---- */
typedef enum { EMO_NEUTRAL, EMO_HAPPY, EMO_SAD, EMO_ANGRY, EMO_SURPRISED,
               EMO_THINK, EMO_LOVE, EMO_SLEEP } Emotion;
typedef enum { ACT_NONE, ACT_SAY, ACT_SETTINGS, ACT_WEATHER, ACT_RESET, ACT_QUIT } ActKind;
typedef struct { ActKind kind; char text[1024]; char city[128]; int day; } Action;
Action actions_handle(const char *input);
int    actions_tag(const char *reply, Action *out);  /* [[...]] from the model */
int    actions_poll(char *out, size_t n);            /* finished timers/downloads */
int    music_playing(void);
void   actions_shutdown(void);
Emotion emotion_guess(const char *text);

/* ---- voice.c ---- */
int  voice_start(void);
void voice_stop(void);
int  voice_active(void);
void voice_say(const char *s, size_t n);
void voice_hush(void);
int  voice_talking(void);
int  voice_hearing(void);
int  voice_level(void);
extern int voice_debug;
int  voice_poll(char *out, size_t n);
const char *wake_find(const char *text, const char *wake);

/* ---- face.c ---- */
void face_set(Emotion e);
void face_wake(void);
void face_blink(void);
void face_draw(cairo_t *cr, double w, double h, double dt, int typing, int bounce);
#endif
