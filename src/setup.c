/* First-run setup: llama.cpp engine + GGUF model into ~/.local/share (no root),
 * missing system packages through pkexec (graphical password dialog). */
#include "yuki.h"
#include <curl/curl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#define ENGINE_TAG "b12939"
#define ENGINE_URL "https://github.com/ggml-org/llama.cpp/releases/download/" ENGINE_TAG \
                   "/llama-" ENGINE_TAG "-bin-ubuntu-x64.tar.gz"
#define ENGINE_SHA "eebe8be35ecdb31d4c34ee1c80bcc3e8b197c5373874a37818e170d60679cdd6"
#define HF "https://huggingface.co/unsloth/"

const Model MODELS[] = {
    { "Qwen3.5 0.8B (sehr schnell)", "Qwen3.5-0.8B-Q4_K_M.gguf",
      HF "Qwen3.5-0.8B-GGUF/resolve/main/Qwen3.5-0.8B-Q4_K_M.gguf",
      "bd258782e35f7f458f8aced1adc053e6e92e89bc735ba3be89d38a06121dc517", "0,5 GB" },
    { "Qwen3.5 2B (empfohlen)", "Qwen3.5-2B-Q4_K_M.gguf",
      HF "Qwen3.5-2B-GGUF/resolve/main/Qwen3.5-2B-Q4_K_M.gguf",
      "aaf42c8b7c3cab2bf3d69c355048d4a0ee9973d48f16c731c0520ee914699223", "1,3 GB" },
    { "Qwen3.5 4B (genauer, langsam)", "Qwen3.5-4B-Q4_K_M.gguf",
      HF "Qwen3.5-4B-GGUF/resolve/main/Qwen3.5-4B-Q4_K_M.gguf",
      "00fe7986ff5f6b463e62455821146049db6f9313603938a70800d1fb69ef11a4", "2,7 GB" },
};
const int MODEL_COUNT = sizeof MODELS / sizeof *MODELS;

#define WHISPER_URL "https://github.com/ggml-org/whisper.cpp/releases/download/v1.9.1/whisper-bin-ubuntu-x64.tar.gz"
#define WHISPER_SHA "f3bf3b4369a99b54665b0f19b88483b30de27f25963b0414235dea03198515c5"
#define PIPER_URL "https://github.com/rhasspy/piper/releases/download/2023.11.14-2/piper_linux_x86_64.tar.gz"
#define PIPER_SHA "a50cb45f355b7af1f6d758c1b360717877ba0a398cc8cbe6d2a7a3a26e225992"
#define WHISPER_HF "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/"
#define VOICE_HF "https://huggingface.co/Thorsten-Voice/Piper/resolve/main/de_DE-thorsten-medium.onnx"
#define VOICE_SHA "7e64762d8e5118bb578f2eea6207e1a35a8e0c30595010b666f983fc87bb7819"

const Model STT_MODELS[] = {
    { "base (schneller)", "ggml-base-q5_1.bin", WHISPER_HF "ggml-base-q5_1.bin",
      "422f1ae452ade6f30a004d7e5c6a43195e4433bc370bf23fac9cc591f01a8898", "60 MB" },
    { "small (genauer)", "ggml-small-q5_1.bin", WHISPER_HF "ggml-small-q5_1.bin",
      "ae85e4a935d7a567bd102fe55afc16bb595bdb618e11b2fc7591bc08120411bb", "190 MB" },
};
const int STT_COUNT = sizeof STT_MODELS / sizeof *STT_MODELS;

static void in_data(char *out, size_t n, const char *rel) { snprintf(out, n, "%s/%s", data_dir(), rel); }
void stt_bin(char *out, size_t n)    { in_data(out, n, "engine/whisper-bin-ubuntu-x64/whisper-server"); }
void piper_bin(char *out, size_t n)  { in_data(out, n, "engine/piper/piper"); }
void voice_path(char *out, size_t n) { in_data(out, n, "models/de_DE-thorsten-medium.onnx"); }
void stt_model(char *out, size_t n)  { snprintf(out, n, "%s/models/%s", data_dir(), STT_MODELS[cfg.stt].file); }

int voice_ready(void) {
    char a[1200], b[1200], c[1200], d[1200], j[1300];
    stt_bin(a, sizeof a); piper_bin(b, sizeof b); stt_model(c, sizeof c); voice_path(d, sizeof d);
    snprintf(j, sizeof j, "%s.json", d);
    if (access(a, X_OK) || access(c, R_OK)) return 0;
    if (cfg.tts != TTS_PIPER) return !access("/usr/bin/espeak-ng", X_OK);
    return !access(b, X_OK) && !access(d, R_OK) && !access(j, R_OK);
}
Setup setup = { .lock = PTHREAD_MUTEX_INITIALIZER };

void model_path(int i, char *out, size_t n) {
    snprintf(out, n, "%s/models/%s", data_dir(), MODELS[i].file);
}
void server_bin(char *out, size_t n) {
    snprintf(out, n, "%s/engine/llama-" ENGINE_TAG "/llama-server", data_dir());
}
int local_ready(void) {
    char m[1200], s[1200];
    model_path(cfg.model, m, sizeof m);
    server_bin(s, sizeof s);
    return !access(m, R_OK) && !access(s, X_OK);
}
int setup_needed(void) { return (!cfg.use_api && !local_ready()) || (cfg.voice && !voice_ready()); }

static void status(const char *s, double p) {
    pthread_mutex_lock(&setup.lock);
    snprintf(setup.status, sizeof setup.status, "%s", s);
    setup.progress = p;
    pthread_mutex_unlock(&setup.lock);
}

static int run(char *const argv[]) {
    pid_t p = fork();
    if (p == 0) { execvp(argv[0], argv); _exit(127); }
    int st;
    if (p < 0 || waitpid(p, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static int sha_ok(const char *path, const char *want) {
    int fd[2];
    if (pipe(fd)) return 0;
    pid_t p = fork();
    if (p == 0) {
        dup2(fd[1], 1); close(fd[0]); close(fd[1]);
        execlp("sha256sum", "sha256sum", "--", path, (char *)NULL);
        _exit(127);
    }
    close(fd[1]);
    char got[65] = {0};
    size_t n = 0;
    ssize_t r;
    while (n < 64 && (r = read(fd[0], got + n, 64 - n)) > 0) n += r;
    close(fd[0]);
    if (p > 0) waitpid(p, NULL, 0);
    return !strcmp(got, want);
}

typedef struct { const char *label; curl_off_t offset; } Dl;

static int on_progress(void *u, curl_off_t total, curl_off_t now, curl_off_t ut, curl_off_t un) {
    (void)ut; (void)un;
    Dl *d = u;
    char s[256];
    double done = (double)(d->offset + now), all = (double)(d->offset + total);
    snprintf(s, sizeof s, "%s  %.0f MB", d->label, done / 1e6);
    status(s, total > 0 ? done / all : -1);
    return atomic_load(&setup.cancel);
}

/* Resumable download into <dest>.part, verified before it gets its final name. */
static int download(const char *label, const char *url, const char *dest, const char *sha) {
    char part[1300];
    snprintf(part, sizeof part, "%s.part", dest);
    for (int attempt = 0; attempt < 2; attempt++) {
        struct stat st;
        Dl d = { label, stat(part, &st) ? 0 : st.st_size };
        FILE *f = fopen(part, "ab");
        CURL *c = curl_easy_init();
        if (!f || !c) { if (f) fclose(f); if (c) curl_easy_cleanup(c); return -1; }
        curl_easy_setopt(c, CURLOPT_URL, url);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, f);
        curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
        curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 20L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_LIMIT, 1000L);
        curl_easy_setopt(c, CURLOPT_LOW_SPEED_TIME, 60L);
        curl_easy_setopt(c, CURLOPT_RESUME_FROM_LARGE, d.offset);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, on_progress);
        curl_easy_setopt(c, CURLOPT_XFERINFODATA, &d);
        CURLcode rc = curl_easy_perform(c);
        long http = 0;
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &http);
        curl_easy_cleanup(c);
        fclose(f);
        if (atomic_load(&setup.cancel)) return -1;
        if (rc != CURLE_OK && http != 416) return -1;   /* keep .part for resume */
        status("Prüfe Prüfsumme …", -1);
        if (!sha || sha_ok(part, sha)) return rename(part, dest);
        unlink(part);                                   /* corrupt: start over once */
    }
    return -1;
}

/* Download one file unless it is already there. */
static int fetch(const char *label, const char *url, const char *dest, const char *sha) {
    return access(dest, R_OK) ? download(label, url, dest, sha) : 0;
}
/* Download a .tar.gz into engine/ and unpack it unless `bin` already exists. */
static int engine(const char *label, const char *url, const char *sha, const char *bin) {
    if (!access(bin, X_OK)) return 0;
    char dir[1200], tgz[1300];
    snprintf(dir, sizeof dir, "%s/engine", data_dir());
    mkdirs(dir);
    snprintf(tgz, sizeof tgz, "%s/download.tar.gz", dir);
    unlink(tgz);
    if (download(label, url, tgz, sha)) return -1;
    char *a[] = { "tar", "-xzf", tgz, "-C", dir, NULL };
    int rc = run(a);
    unlink(tgz);
    return rc;
}
static const char *voice_setup(void) {
    char bin[1200], path[1200], json[1300];
    stt_bin(bin, sizeof bin);
    if (engine("Lade Spracherkennung (whisper.cpp)", WHISPER_URL, WHISPER_SHA, bin)) return "Spracherkennung fehlgeschlagen.";
    stt_model(path, sizeof path);
    if (fetch("Lade Sprachmodell", STT_MODELS[cfg.stt].url, path, STT_MODELS[cfg.stt].sha256)) return "Download des Sprachmodells fehlgeschlagen.";
    if (cfg.tts != TTS_PIPER) {
        if (access("/usr/bin/espeak-ng", X_OK)) {
            status("Passwortabfrage: Stimme (espeak-ng) installieren …", -1);
            char *a[] = { "pkexec", "/usr/bin/apt-get", "install", "-y", "espeak-ng", NULL };
            if (run(a)) return "espeak-ng wurde nicht installiert.";
        }
        return NULL;
    }
    piper_bin(bin, sizeof bin);
    if (engine("Lade Stimme (Piper)", PIPER_URL, PIPER_SHA, bin)) return "Download von Piper fehlgeschlagen.";
    voice_path(path, sizeof path);
    snprintf(json, sizeof json, "%s.json", path);
    if (fetch("Lade deutsche Stimme", VOICE_HF, path, VOICE_SHA) ||
        fetch("Lade Stimmen-Konfiguration", VOICE_HF ".json", json, NULL)) return "Download der Stimme fehlgeschlagen.";
    return NULL;
}

static void *worker(void *arg) {
    int m = (int)(long)arg;
    const char *err = NULL;
    char dir[1200], path[1300], bin[1200];

    if (access("/usr/bin/mpv", X_OK)) {
        status("Passwortabfrage: fehlende Pakete installieren …", -1);
        char *a[] = { "pkexec", "/usr/bin/apt-get", "install", "-y", "mpv", "libgomp1", NULL };
        run(a);   /* music is optional: continue even if the dialog was cancelled */
    }
    snprintf(dir, sizeof dir, "%s/models", data_dir());
    mkdirs(dir);
    struct statvfs vs;
    if (!statvfs(dir, &vs) && (double)vs.f_bavail * vs.f_frsize < 3.5e9 && m == 2)
        err = "Zu wenig Speicherplatz (ca. 3,5 GB frei nötig).";

    if (!err && !cfg.use_api) {
        server_bin(bin, sizeof bin);
        if (engine("Lade KI-Engine (llama.cpp)", ENGINE_URL, ENGINE_SHA, bin)) err = "Download der Engine fehlgeschlagen.";
        model_path(m, path, sizeof path);
        char label[200];
        snprintf(label, sizeof label, "Lade %s", MODELS[m].name);
        if (!err && fetch(label, MODELS[m].url, path, MODELS[m].sha256)) err = "Download des Modells fehlgeschlagen.";
    }
    if (!err && cfg.voice) err = voice_setup();
    status(err ? err : "Fertig!", err ? 0 : 1);
    pthread_mutex_lock(&setup.lock);
    setup.failed = err != NULL;
    setup.done = 1;
    setup.running = 0;
    pthread_mutex_unlock(&setup.lock);
    return NULL;
}

void setup_start(int model) {
    pthread_mutex_lock(&setup.lock);
    int busy = setup.running;
    if (!busy) { setup.running = 1; setup.done = setup.failed = 0; }
    pthread_mutex_unlock(&setup.lock);
    if (busy) return;
    atomic_store(&setup.cancel, 0);
    pthread_t t;
    if (!pthread_create(&t, NULL, worker, (void *)(long)model)) pthread_detach(t);
}
