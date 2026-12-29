/* Voice: parec -> energy VAD -> whisper-server (wake word) and piper -> paplay.
 * Audio never leaves the machine. The mic is ignored while Yuki talks. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE             /* pipe2 */
#endif
#include "yuki.h"
#include <arpa/inet.h>
#include <cjson/cJSON.h>
#include <ctype.h>
#include <curl/curl.h>
#include <fcntl.h>
#include <math.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RATE     16000
#define FRAME    480                    /* 30 ms */
#define PREROLL  10                     /* 300 ms before speech starts */
#define END_SIL  27                     /* 800 ms of silence ends a sentence */
#define MAXFR    400                    /* 12 s */

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
static pthread_t listener, talker;
static int running, port;
static pid_t stt = -1, rec = -1, tts[2] = { -1, -1 };
static atomic_int quit_voice, talking, hearing, broken;
static char heard[1024];                /* last transcript, for the main thread */
static char queue[8192];                /* text waiting to be spoken */
int voice_debug;                        /* --mic-test: print what happens */
static atomic_int level;                /* current microphone level */

static double mono(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec + t.tv_nsec / 1e9;
}

/* ---- speech to text ---- */
typedef struct { char *p; size_t n; } Buf;
static size_t to_buf(char *p, size_t s, size_t n, void *u) {
    Buf *b = u;
    if (b->n + s * n > 1 << 18) return 0;
    char *q = realloc(b->p, b->n + s * n + 1);
    if (!q) return 0;
    b->p = q;
    memcpy(q + b->n, p, s * n);
    q[b->n += s * n] = 0;
    return s * n;
}
static int aborted(void *u, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)u; (void)a; (void)b; (void)c; (void)d;
    return atomic_load(&quit_voice);
}

static void transcribe(const int16_t *pcm, size_t samples) {
    uint32_t bytes = samples * 2, riff = bytes + 36, sixteen = 16, rate = RATE, bps = RATE * 2;
    uint16_t one = 1, two = 2, bits = 16;
    unsigned char *wav = malloc(bytes + 44), *w = wav;
    if (!wav) return;
#define PUT(x, n) (memcpy(w, x, n), w += n)
    PUT("RIFF", 4); PUT(&riff, 4); PUT("WAVEfmt ", 8); PUT(&sixteen, 4); PUT(&one, 2); PUT(&one, 2);
    PUT(&rate, 4); PUT(&bps, 4); PUT(&two, 2); PUT(&bits, 2); PUT("data", 4); PUT(&bytes, 4);
    /* amplify quiet microphones before recognition */
    int peak = 1;
    for (size_t i = 0; i < samples; i++)
        if (abs(pcm[i]) > peak) peak = abs(pcm[i]);
    double gain = 22000.0 / peak;
    if (gain > 20) gain = 20;
    if (gain < 1) gain = 1;
    for (size_t i = 0; i < samples; i++) {
        int16_t x = (int16_t)(pcm[i] * gain);
        PUT(&x, 2);
    }
    double t0 = mono();

    CURL *c = curl_easy_init();
    if (!c) { free(wav); return; }
    curl_mime *m = curl_mime_init(c);
    curl_mimepart *part = curl_mime_addpart(m);
    curl_mime_name(part, "file");
    curl_mime_filename(part, "a.wav");
    curl_mime_data(part, (char *)wav, bytes + 44);
    part = curl_mime_addpart(m);
    curl_mime_name(part, "response_format");
    curl_mime_data(part, "json", CURL_ZERO_TERMINATED);
    char url[64];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/inference", port);
    Buf b = {0};
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_PROXY, "");
    curl_easy_setopt(c, CURLOPT_MIMEPOST, m);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, to_buf);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 60L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, aborted);
    CURLcode rc = curl_easy_perform(c);
    if (voice_debug && rc != CURLE_OK) printf("\nErkennung nicht erreichbar: %s\n", curl_easy_strerror(rc));
    if (rc == CURLE_OK && b.p) {
        cJSON *j = cJSON_Parse(b.p);
        const char *t = cJSON_GetStringValue(cJSON_GetObjectItem(j, "text"));
        if (voice_debug) printf("\n%.1f s Aufnahme, %.1f s Erkennung: \"%s\"\n",
                                samples / (double)RATE, mono() - t0, t ? t : b.p);
        if (t && !atomic_load(&talking)) {
            while (*t == ' ' || *t == '\n') t++;
            pthread_mutex_lock(&lock);
            snprintf(heard, sizeof heard, "%s", t);
            heard[strcspn(heard, "\n")] = 0;
            pthread_mutex_unlock(&lock);
        }
        cJSON_Delete(j);
    }
    curl_mime_free(m);
    curl_easy_cleanup(c);
    free(b.p);
    free(wav);
}

/* fork with stdin/stdout redirected (-1 keeps /dev/null); pipes are O_CLOEXEC */
static pid_t child(char *const argv[], int in, int out, const char *libdir, const char *logfile) {
    pid_t p = fork();
    if (p == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        int null = open("/dev/null", O_RDWR);
        dup2(in >= 0 ? in : null, 0);
        dup2(out >= 0 ? out : null, 1);
        int err = logfile ? open(logfile, O_WRONLY | O_CREAT | O_TRUNC, 0600) : -1;
        dup2(err >= 0 ? err : null, 2);
        if (libdir) setenv("LD_LIBRARY_PATH", libdir, 1);
        execvp(argv[0], argv);
        _exit(127);
    }
    return p;
}

static void *listen_thread(void *u) {
    (void)u;
    int fd[2];
    if (pipe2(fd, O_CLOEXEC)) { atomic_store(&broken, 1); return NULL; }
    char *a[] = { "parec", "--raw", "--rate=16000", "--channels=1", "--format=s16le", "--latency-msec=30", NULL };
    pid_t p = child(a, -1, fd[1], NULL, NULL);
    pthread_mutex_lock(&lock);
    rec = p;
    pthread_mutex_unlock(&lock);
    close(fd[1]);

    static int16_t buf[MAXFR * FRAME], ring[PREROLL][FRAME], f[FRAME];
    double floor_rms = 80, quiet_until = 0, shown = 0;
    int in_speech = 0, frames = 0, silent = 0, loud = 0, voiced = 0, r = 0;
    size_t have = 0;
    while (!atomic_load(&quit_voice)) {
        ssize_t n = read(fd[0], (char *)f + have, sizeof f - have);
        if (n <= 0) break;
        if ((have += n) < sizeof f) continue;
        have = 0;
        if (atomic_load(&talking)) quiet_until = mono() + 0.5;      /* don't hear ourselves */
        if (mono() < quiet_until) {
            in_speech = loud = 0;
            atomic_store(&hearing, 0);
            memset(ring, 0, sizeof ring);
            continue;
        }
        double sum = 0;
        for (int i = 0; i < FRAME; i++) sum += (double)f[i] * f[i];
        double rms = sqrt(sum / FRAME);
        int speech = rms > floor_rms * 2.2 && rms > 110;
        atomic_store(&level, (int)rms);
        if (voice_debug && mono() - shown > 0.25) {
            shown = mono();
            printf("\rPegel %5.0f  Schwelle %5.0f  %s   ", rms, fmax(floor_rms * 2.2, 110), in_speech ? "hört zu" : "wartet ");
            fflush(stdout);
        }
        if (!in_speech) {
            floor_rms += (rms - floor_rms) * (speech ? 0.005 : 0.05);
            memcpy(ring[r], f, sizeof f);
            r = (r + 1) % PREROLL;
            loud = speech ? loud + 1 : 0;
            if (loud >= 3) {
                for (int i = 0; i < PREROLL; i++)
                    memcpy(buf + i * FRAME, ring[(r + i) % PREROLL], sizeof f);
                frames = PREROLL;
                voiced = loud;
                silent = 0;
                in_speech = 1;
                atomic_store(&hearing, 1);
            }
        } else {
            memcpy(buf + frames++ * FRAME, f, sizeof f);
            floor_rms *= 1.002;                 /* steady noise (music, fan) ends itself */
            silent = speech ? 0 : silent + 1;
            voiced += speech;
            if (silent >= END_SIL || frames >= MAXFR) {
                if (voiced >= 6) transcribe(buf, (size_t)frames * FRAME);
                in_speech = loud = 0;
                atomic_store(&hearing, 0);
                memset(ring, 0, sizeof ring);
            }
        }
    }
    close(fd[0]);
    pthread_mutex_lock(&lock);
    if (rec > 0) { kill(rec, SIGKILL); waitpid(rec, NULL, 0); rec = -1; }
    pthread_mutex_unlock(&lock);
    if (!atomic_load(&quit_voice)) atomic_store(&broken, 1);
    return NULL;
}

/* ---- text to speech ---- */
static void say_now(const char *text) {
    char bin[1200], voice[1200];
    piper_bin(bin, sizeof bin);
    voice_path(voice, sizeof voice);
    int in[2], audio[2];
    if (pipe2(in, O_CLOEXEC)) return;
    if (pipe2(audio, O_CLOEXEC)) { close(in[0]); close(in[1]); return; }
    char *piper[] = { bin, "--model", voice, "--output_raw", "--quiet", NULL };
    /* espeak-ng: artificial on purpose; its short WAV header passes through paplay unheard */
    char *bright[] = { "espeak-ng", "-v", "de+f3", "-s", "160", "-p", "70", "--stdin", "--stdout", NULL };
    char *retro[]  = { "espeak-ng", "-v", "de+klatt4", "-s", "160", "-p", "75", "--stdin", "--stdout", NULL };
    char **p = cfg.tts == TTS_PIPER ? piper : cfg.tts == TTS_RETRO ? retro : bright;
    char *q[] = { "paplay", "--raw", "--rate=22050", "--channels=1", "--format=s16le", NULL };
    pid_t a = child(p, in[0], audio[1], NULL, NULL), b = child(q, audio[0], -1, NULL, NULL);
    pthread_mutex_lock(&lock);
    tts[0] = a;
    tts[1] = b;
    pthread_mutex_unlock(&lock);
    close(in[0]); close(audio[0]); close(audio[1]);
    if (write(in[1], text, strlen(text)) < 0 || write(in[1], "\n", 1) < 0) perror("yuki: piper");
    close(in[1]);
    /* wait without reaping so hush() can never signal a recycled pid */
    siginfo_t si;
    if (a > 0) waitid(P_PID, a, &si, WEXITED | WNOWAIT);
    if (b > 0) waitid(P_PID, b, &si, WEXITED | WNOWAIT);
    pthread_mutex_lock(&lock);
    tts[0] = tts[1] = -1;
    if (a > 0) waitpid(a, NULL, 0);
    if (b > 0) waitpid(b, NULL, 0);
    pthread_mutex_unlock(&lock);
}

static void *talk_thread(void *u) {
    (void)u;
    char text[sizeof queue];
    pthread_mutex_lock(&lock);
    while (!atomic_load(&quit_voice)) {
        if (!*queue) {
            atomic_store(&talking, 0);      /* also after a hush(): never stay deaf */
            pthread_cond_wait(&cond, &lock);
            continue;
        }
        snprintf(text, sizeof text, "%s", queue);
        queue[0] = 0;
        atomic_store(&talking, 1);
        pthread_mutex_unlock(&lock);
        say_now(text);
        pthread_mutex_lock(&lock);
        if (!*queue) atomic_store(&talking, 0);
    }
    pthread_mutex_unlock(&lock);
    return NULL;
}

/* Keep what a voice can read: no markdown, emojis, or line breaks. */
void voice_say(const char *s, size_t n) {
    if (!running) return;
    pthread_mutex_lock(&lock);
    size_t l = strlen(queue);
    if (l && l < sizeof queue - 1) queue[l++] = ' ';
    for (size_t i = 0; i < n && s[i] && l < sizeof queue - 40; i++) {
        unsigned char c = s[i];
        if (c >= 0xF0) { i += 3; continue; }                 /* emoji */
        if (strchr("*#_`[]\"", c)) continue;
        if (c == '%') l += sprintf(queue + l, " Prozent");
        else if (!strncmp(s + i, "km/h", 4)) { l += sprintf(queue + l, "Kilometer pro Stunde"); i += 3; }
        else queue[l++] = c < 0x20 ? ' ' : c;
    }
    queue[l] = 0;
    if (strspn(queue, " .!?…") == l) queue[0] = 0;
    else { atomic_store(&talking, 1); pthread_cond_signal(&cond); }
    pthread_mutex_unlock(&lock);
}
void voice_hush(void) {
    pthread_mutex_lock(&lock);
    queue[0] = 0;
    for (int i = 0; i < 2; i++)
        if (tts[i] > 0) kill(tts[i], SIGKILL);
    pthread_mutex_unlock(&lock);
}
int voice_talking(void) { return atomic_load(&talking); }
int voice_hearing(void) { return atomic_load(&hearing); }
int voice_level(void)   { return atomic_load(&level); }
int voice_active(void)  { return running && !atomic_load(&broken); }

int voice_poll(char *out, size_t n) {
    pthread_mutex_lock(&lock);
    int got = *heard != 0;
    if (got) { snprintf(out, n, "%s", heard); heard[0] = 0; }
    pthread_mutex_unlock(&lock);
    return got;
}

/* ---- lifecycle (main thread only) ---- */
void voice_stop(void) {
    if (!running) return;
    atomic_store(&quit_voice, 1);
    voice_hush();
    pthread_mutex_lock(&lock);
    if (rec > 0) kill(rec, SIGKILL);
    pthread_cond_broadcast(&cond);
    pthread_mutex_unlock(&lock);
    pthread_join(listener, NULL);
    pthread_join(talker, NULL);
    if (stt > 0) { kill(stt, SIGKILL); waitpid(stt, NULL, 0); stt = -1; }
    running = 0;
    heard[0] = queue[0] = 0;
    atomic_store(&talking, 0);
    atomic_store(&hearing, 0);
}

int voice_start(void) {
    voice_stop();
    char bin[1200], model[1200], dir[1200], ps[16], threads[32];
    stt_bin(bin, sizeof bin);
    stt_model(model, sizeof model);
    snprintf(dir, sizeof dir, "%s", bin);
    *strrchr(dir, '/') = 0;
    int s = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t l = sizeof a;
    port = 8643;
    if (s >= 0 && !bind(s, (void *)&a, l) && !getsockname(s, (void *)&a, &l)) port = ntohs(a.sin_port);
    if (s >= 0) close(s);
    snprintf(ps, sizeof ps, "%d", port);
    long cpus = sysconf(_SC_NPROCESSORS_ONLN) / 2;
    snprintf(threads, sizeof threads, "%ld", cpus < 2 ? 2 : cpus);
    /* -ac 768: analyse 15 s instead of 30 s, about twice as fast for short commands */
    char *argv[] = { bin, "-m", model, "--host", "127.0.0.1", "--port", ps, "-l", "de", "-t", threads,
                     "-ac", "768", "-bo", "1", "-nf", "-sns", "--prompt", "Hallo Yuki.", NULL };
    char log[1200];
    snprintf(log, sizeof log, "%s/stt.log", data_dir());
    stt = child(argv, -1, -1, dir, log);
    if (stt < 0) return -1;
    atomic_store(&quit_voice, 0);
    atomic_store(&broken, 0);
    if (pthread_create(&listener, NULL, listen_thread, NULL)) goto fail;
    if (pthread_create(&talker, NULL, talk_thread, NULL)) {
        atomic_store(&quit_voice, 1);
        pthread_mutex_lock(&lock);
        if (rec > 0) kill(rec, SIGKILL);
        pthread_mutex_unlock(&lock);
        pthread_join(listener, NULL);
        goto fail;
    }
    running = 1;
    return 0;
fail:
    kill(stt, SIGKILL);
    waitpid(stt, NULL, 0);
    stt = -1;
    return -1;
}

/* ---- wake word ---- */
/* Spellings whisper produces for one sound: Juki, Yuuki, Jucki -> yuki */
static void sound(const char *w, size_t n, char *out, size_t cap) {
    size_t l = 0;
    for (size_t i = 0; i < n && l < cap - 1; i++) {
        unsigned char c = tolower((unsigned char)w[i]);
        if (c == 'j') c = 'y';
        if (c == 'c' && i + 1 < n && tolower((unsigned char)w[i + 1]) == 'k') continue;
        if (c == 'h' && l && strchr("aeiouy", out[l - 1])) continue;
        if (!(isalpha(c) || c >= 0x80) || (l && out[l - 1] == (char)c)) continue;
        out[l++] = c;
    }
    out[l] = 0;
}
static int distance(const char *a, const char *b) {
    int n = strlen(a), m = strlen(b), row[64];
    if (n > 60 || m > 60) return 99;
    for (int j = 0; j <= m; j++) row[j] = j;
    for (int i = 1; i <= n; i++) {
        int diag = row[0];
        row[0] = i;
        for (int j = 1; j <= m; j++) {
            int keep = row[j], best = diag + (a[i - 1] != b[j - 1]);
            if (row[j] + 1 < best) best = row[j] + 1;
            if (row[j - 1] + 1 < best) best = row[j - 1] + 1;
            row[j] = best;
            diag = keep;
        }
    }
    return row[m];
}
/* If one of the first three words is the wake word, return the text after it. */
const char *wake_find(const char *text, const char *wake) {
    char want[64], got[64];
    sound(wake, strlen(wake), want, sizeof want);
    if (!*want) return NULL;
    const char *p = text;
    for (int word = 0; word < 3 && *p; word++) {
        p += strspn(p, " ,.!?-");
        size_t n = strcspn(p, " ,.!?-");
        sound(p, n, got, sizeof got);
        if (distance(got, want) <= (strlen(want) >= 4 ? 1 : 0)) return p + n + strspn(p + n, " ,.!?-");
        p += n;
    }
    return NULL;
}
