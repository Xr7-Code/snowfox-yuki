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
        if (sha_ok(part, sha)) return rename(part, dest);
        unlink(part);                                   /* corrupt: start over once */
    }
    return -1;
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

    server_bin(bin, sizeof bin);
    if (!err && access(bin, X_OK)) {
        snprintf(dir, sizeof dir, "%s/engine", data_dir());
        mkdirs(dir);
        snprintf(path, sizeof path, "%s/llama.tar.gz", dir);
        if (download("Lade KI-Engine (llama.cpp)", ENGINE_URL, path, ENGINE_SHA))
            err = "Download der Engine fehlgeschlagen.";
        else {
            char *a[] = { "tar", "-xzf", path, "-C", dir, NULL };
            if (run(a)) err = "Entpacken fehlgeschlagen.";
            unlink(path);
        }
    }
    if (!err) {
        model_path(m, path, sizeof path);
        if (access(path, R_OK)) {
            char label[200];
            snprintf(label, sizeof label, "Lade %s", MODELS[m].name);
            if (download(label, MODELS[m].url, path, MODELS[m].sha256))
                err = "Download des Modells fehlgeschlagen.";
        }
    }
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
