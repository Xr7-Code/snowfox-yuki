#include "yuki.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

Config cfg = { .model = 1, .stt = 1, .wake = "yuki" };

static const char *home(void) { const char *h = getenv("HOME"); return h ? h : "/tmp"; }

const char *cfg_path(void) {
    static char p[1024];
    snprintf(p, sizeof p, "%s/.config/snowfox/yuki.conf", home());
    return p;
}
const char *data_dir(void) {
    static char p[1024];
    snprintf(p, sizeof p, "%s/.local/share/snowfox-yuki", home());
    return p;
}
int mkdirs(const char *path) {
    char p[1024];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(p, 0700); *s = '/'; }
    return mkdir(p, 0700) && errno != EEXIST ? -1 : 0;
}

static void set(char *dst, size_t n, const char *v) { snprintf(dst, n, "%s", v); }

void cfg_load(void) {
    set(cfg.api_url, sizeof cfg.api_url, PROVIDERS[0].url);
    set(cfg.api_model, sizeof cfg.api_model, PROVIDERS[0].model);
    FILE *f = fopen(cfg_path(), "r");
    if (!f) return;
    char line[800];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *v = strchr(line, '=');
        if (line[0] == '#' || !v) continue;
        *v++ = 0;
        if      (!strcmp(line, "use_api"))   cfg.use_api = atoi(v) != 0;
        else if (!strcmp(line, "model"))     cfg.model = atoi(v);
        else if (!strcmp(line, "provider"))  cfg.provider = atoi(v);
        else if (!strcmp(line, "api_url"))   set(cfg.api_url, sizeof cfg.api_url, v);
        else if (!strcmp(line, "api_model")) set(cfg.api_model, sizeof cfg.api_model, v);
        else if (!strcmp(line, "api_key"))   set(cfg.api_key, sizeof cfg.api_key, v);
        else if (!strcmp(line, "voice"))     cfg.voice = atoi(v) != 0;
        else if (!strcmp(line, "stt"))       cfg.stt = atoi(v);
        else if (!strcmp(line, "wake") && *v) set(cfg.wake, sizeof cfg.wake, v);
        else if (!strcmp(line, "tts"))       cfg.tts = atoi(v);
        else if (!strcmp(line, "city"))      set(cfg.city, sizeof cfg.city, v);
    }
    fclose(f);
    if (cfg.model < 0 || cfg.model >= MODEL_COUNT) cfg.model = 1;
    if (cfg.stt < 0 || cfg.stt >= STT_COUNT) cfg.stt = 1;
    if (cfg.tts < 0 || cfg.tts >= TTS_COUNT) cfg.tts = TTS_BRIGHT;
    if (cfg.provider < 0 || cfg.provider >= PROVIDER_COUNT) cfg.provider = 0;
}

/* The file holds the API key: create it 0600 and replace atomically. */
int cfg_save(void) {
    char dir[1024], tmp[1100];
    snprintf(dir, sizeof dir, "%s", cfg_path());
    *strrchr(dir, '/') = 0;
    mkdirs(dir);
    snprintf(tmp, sizeof tmp, "%s.tmp", cfg_path());
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return -1;
    dprintf(fd, "use_api=%d\nmodel=%d\nprovider=%d\napi_url=%s\napi_model=%s\napi_key=%s\ncity=%s\nvoice=%d\nstt=%d\nwake=%s\ntts=%d\n",
            cfg.use_api, cfg.model, cfg.provider, cfg.api_url, cfg.api_model, cfg.api_key, cfg.city, cfg.voice, cfg.stt, cfg.wake, cfg.tts);
    if (close(fd)) return -1;
    return rename(tmp, cfg_path());
}
