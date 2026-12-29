/* llama-server process, OpenAI-compatible streaming chat, weather. */
#include "yuki.h"
#include <arpa/inet.h>
#include <cjson/cJSON.h>
#include <curl/curl.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef GEO_URL
#define GEO_URL "https://geocoding-api.open-meteo.com/v1/search"
#define WEATHER_URL "https://api.open-meteo.com/v1/forecast"
#endif

const Provider PROVIDERS[] = {
    { "OpenAI",     "https://api.openai.com/v1",    "gpt-4o-mini" },
    { "Anthropic",  "https://api.anthropic.com/v1", "claude-haiku-5-5" },
    { "Gemini",     "https://generativelanguage.googleapis.com/v1beta/openai", "gemini-flash-latest" },
    { "Groq",       "https://api.groq.com/openai/v1", "llama-3.1-8b-instant" },
    { "OpenRouter", "https://openrouter.ai/api/v1", "openrouter/auto" },
    { "Eigene URL", "http://127.0.0.1:11434/v1",    "" },
};
const int PROVIDER_COUNT = sizeof PROVIDERS / sizeof *PROVIDERS;
Job job = { .lock = PTHREAD_MUTEX_INITIALIZER };

/* ---- local server ---- */
static pid_t server = -1;
static int port;
static char local_key[33];

static int free_port(void) {
    int s = socket(AF_INET, SOCK_STREAM, 0), p = 8642;
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t l = sizeof a;
    if (s >= 0 && !bind(s, (void *)&a, l) && !getsockname(s, (void *)&a, &l)) p = ntohs(a.sin_port);
    if (s >= 0) close(s);
    return p;
}

/* Called from the main thread only (PR_SET_PDEATHSIG follows the forking thread). */
int server_start(void) {
    server_stop();
    char bin[1200], model[1200], dir[1200], ps[16], threads[32], log[1200];
    server_bin(bin, sizeof bin);
    model_path(cfg.model, model, sizeof model);
    snprintf(dir, sizeof dir, "%s", bin);
    *strrchr(dir, '/') = 0;
    unsigned char r[16];
    if (getrandom(r, sizeof r, 0) != sizeof r) return -1;
    for (int i = 0; i < 16; i++) sprintf(local_key + 2 * i, "%02x", r[i]);
    port = free_port();
    snprintf(ps, sizeof ps, "%d", port);
    long n = sysconf(_SC_NPROCESSORS_ONLN) / 2;   /* physical cores on most i5 */
    snprintf(threads, sizeof threads, "%ld", n < 2 ? 2 : n);
    snprintf(log, sizeof log, "%s/server.log", data_dir());
    server = fork();
    if (server == 0) {
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        setenv("LD_LIBRARY_PATH", dir, 1);
        setenv("LLAMA_API_KEY", local_key, 1);     /* not visible in `ps` */
        if (freopen(log, "w", stdout)) dup2(1, 2);
        execl(bin, "llama-server", "-m", model, "--host", "127.0.0.1", "--port", ps,
              "-c", "4096", "-t", threads, "--parallel", "1", "--reasoning", "off",
              "--no-webui", "--cache-ram", "256", (char *)NULL);
        _exit(127);
    }
    return server < 0 ? -1 : 0;
}
void server_stop(void) {
    if (server > 0) { kill(server, SIGKILL); waitpid(server, NULL, 0); }
    server = -1;
}
int server_alive(void) {
    if (server > 0 && waitpid(server, NULL, WNOHANG) == server) server = -1;
    return server > 0;
}
static size_t discard(char *p, size_t s, size_t n, void *u) { (void)p; (void)u; return s * n; }
int server_healthy(void) {
    char url[64];
    snprintf(url, sizeof url, "http://127.0.0.1:%d/health", port);
    CURL *c = curl_easy_init();
    if (!c) return 0;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_PROXY, "");
    curl_easy_setopt(c, CURLOPT_TIMEOUT_MS, 250L);
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, discard);
    long code = 0;
    if (curl_easy_perform(c) == CURLE_OK) curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(c);
    return code == 200;
}

/* ---- chat history (main thread only) ---- */
#define HIST 8
static struct { const char *role; char *text; } hist[HIST];
static int nhist;

static void push(const char *role, const char *text) {
    if (nhist == HIST) {
        free(hist[0].text); free(hist[1].text);
        memmove(hist, hist + 2, sizeof hist[0] * (HIST - 2));
        nhist -= 2;
    }
    hist[nhist].role = role;
    hist[nhist++].text = strdup(text);
}
void chat_remember(const char *answer) { push("assistant", answer); }
void chat_reset(void) { while (nhist) free(hist[--nhist].text); }

/* ---- jobs ---- */
typedef struct {
    char url[600], key[512], *body;
    char line[16384]; size_t len;
    char raw[600];    size_t rawlen;   /* error bodies are not SSE */
    int local, got, day;
    char city[128];
} Req;

static void emit(const char *s) {
    pthread_mutex_lock(&job.lock);
    size_t l = strlen(job.text);
    snprintf(job.text + l, sizeof job.text - l, "%s", s);
    pthread_mutex_unlock(&job.lock);
}
static void finish(int error) {
    pthread_mutex_lock(&job.lock);
    job.state = JOB_DONE;
    job.error = error;
    pthread_mutex_unlock(&job.lock);
}
static int cancelled(void *u, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d) {
    (void)u; (void)a; (void)b; (void)c; (void)d;
    return atomic_load(&job.cancel);
}

static size_t on_sse(char *p, size_t s, size_t n, void *u) {
    Req *r = u;
    for (size_t i = 0; i < s * n; i++) {
        if (r->rawlen < sizeof r->raw - 1) r->raw[r->rawlen++] = p[i];
        if (p[i] != '\n') {
            if (r->len < sizeof r->line - 1) r->line[r->len++] = p[i];
            continue;
        }
        r->line[r->len] = 0;
        r->len = 0;
        if (strncmp(r->line, "data:", 5)) continue;
        cJSON *j = cJSON_Parse(r->line + 5);
        cJSON *d = cJSON_GetObjectItem(cJSON_GetArrayItem(cJSON_GetObjectItem(j, "choices"), 0), "delta");
        char *t = cJSON_GetStringValue(cJSON_GetObjectItem(d, "content"));
        if (t && *t) { emit(t); r->got = 1; }
        cJSON_Delete(j);
    }
    return s * n;
}

static void *chat_thread(void *arg) {
    Req *r = arg;
    char auth[600];
    snprintf(auth, sizeof auth, "Authorization: Bearer %s", r->key);
    struct curl_slist *h = curl_slist_append(NULL, "Content-Type: application/json");
    if (*r->key) h = curl_slist_append(h, auth);
    CURL *c = curl_easy_init();
    long code = 0;
    CURLcode rc = CURLE_FAILED_INIT;
    if (c) {
        curl_easy_setopt(c, CURLOPT_URL, r->url);
        curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, r->body);
        curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, on_sse);
        curl_easy_setopt(c, CURLOPT_WRITEDATA, r);
        curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
        curl_easy_setopt(c, CURLOPT_TIMEOUT, 300L);
        curl_easy_setopt(c, CURLOPT_NOPROGRESS, 0L);
        curl_easy_setopt(c, CURLOPT_XFERINFOFUNCTION, cancelled);
        if (r->local) curl_easy_setopt(c, CURLOPT_PROXY, "");
        rc = curl_easy_perform(c);
        curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &code);
        curl_easy_cleanup(c);
    }
    curl_slist_free_all(h);
    int err = 0;
    if (!r->got && !atomic_load(&job.cancel)) {
        char msg[200];
        if (code == 401 || code == 403) snprintf(msg, sizeof msg, "Der API-Key wurde abgelehnt. Schau in die Einstellungen (F2).");
        else if (rc != CURLE_OK)        snprintf(msg, sizeof msg, "Keine Verbindung: %s", curl_easy_strerror(rc));
        else if (code >= 400)           snprintf(msg, sizeof msg, "Der Server meldet Fehler %ld. Prüfe Modell und URL (F2).", code);
        else                            snprintf(msg, sizeof msg, "Ich habe keine Antwort bekommen.");
        if (code >= 400) fprintf(stderr, "yuki: HTTP %ld: %s\n", code, r->raw);
        emit(msg);
        err = 1;
    }
    free(r->body);
    free(r);
    finish(err);
    return NULL;
}

static void start(void *(*fn)(void *), Req *r) {
    pthread_mutex_lock(&job.lock);
    job.text[0] = 0;
    job.state = JOB_RUNNING;
    job.error = 0;
    pthread_mutex_unlock(&job.lock);
    atomic_store(&job.cancel, 0);
    pthread_t t;
    if (pthread_create(&t, NULL, fn, r)) { free(r->body); free(r); finish(1); }
    else pthread_detach(t);
}

static void add_msg(cJSON *arr, const char *role, const char *text) {
    cJSON *m = cJSON_CreateObject();
    cJSON_AddStringToObject(m, "role", role);
    cJSON_AddStringToObject(m, "content", text);
    cJSON_AddItemToArray(arr, m);
}

void chat_start(const char *user) {
    Req *r = calloc(1, sizeof *r);
    if (!r) return;
    push("user", user);
    char sys[900], date[64];
    time_t now = time(NULL);
    strftime(date, sizeof date, "%d.%m.%Y", localtime(&now));
    snprintf(sys, sizeof sys,
        "Du bist Yuki, ein freundlicher kleiner Assistent auf SnowFoxOS. Heute ist der %s. "
        "Antworte in der Sprache des Nutzers, kurz (1-3 Sätze), ohne Markdown und ohne Emojis. "
        "Wenn du etwas nicht weißt, sag es. Du kannst Musik abspielen und das Wetter nachsehen; "
        "behaupte nie, dafür keinen Zugriff zu haben. Nur wenn der Nutzer eine dieser Aktionen verlangt, "
        "antworte ausschließlich mit: [[musik: Suchbegriff]] oder [[wetter: Ort]] oder [[einstellungen]].", date);
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "model", cfg.use_api ? cfg.api_model : "local");
    cJSON_AddBoolToObject(body, "stream", 1);
    cJSON *msgs = cJSON_AddArrayToObject(body, "messages");
    add_msg(msgs, "system", sys);
    for (int i = 0; i < nhist; i++) add_msg(msgs, hist[i].role, hist[i].text);
    if (!cfg.use_api) {
        cJSON_AddNumberToObject(body, "max_tokens", 320);
        cJSON_AddNumberToObject(body, "temperature", 0.6);
    }
    r->body = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    r->local = !cfg.use_api;
    if (cfg.use_api) {
        size_t l = strlen(cfg.api_url);
        snprintf(r->url, sizeof r->url, "%s%schat/completions", cfg.api_url,
                 l && cfg.api_url[l - 1] == '/' ? "" : "/");
        snprintf(r->key, sizeof r->key, "%s", cfg.api_key);
    } else {
        snprintf(r->url, sizeof r->url, "http://127.0.0.1:%d/v1/chat/completions", port);
        snprintf(r->key, sizeof r->key, "%s", local_key);
    }
    start(chat_thread, r);
}

/* ---- weather (Open-Meteo, no key) ---- */
typedef struct { char *p; size_t n; } Buf;
static size_t to_buf(char *p, size_t s, size_t n, void *u) {
    Buf *b = u;
    if (b->n + s * n > 1 << 20) return 0;
    char *q = realloc(b->p, b->n + s * n + 1);
    if (!q) return 0;
    b->p = q;
    memcpy(q + b->n, p, s * n);
    q[b->n += s * n] = 0;
    return s * n;
}
static cJSON *get_json(const char *url) {
    Buf b = {0};
    cJSON *j = NULL;
    CURL *c = curl_easy_init();
    if (!c) return NULL;
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, to_buf);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, &b);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 8L);
    curl_easy_setopt(c, CURLOPT_IPRESOLVE, (long)CURL_IPRESOLVE_V4);   /* broken IPv6 stalls */
    curl_easy_setopt(c, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(c, CURLOPT_FAILONERROR, 1L);
    if (curl_easy_perform(c) == CURLE_OK && b.p) j = cJSON_Parse(b.p);
    curl_easy_cleanup(c);
    free(b.p);
    return j;
}
static const char *sky(int c) {
    if (c == 0) return "klar";
    if (c <= 2) return "leicht bewölkt";
    if (c == 3) return "bedeckt";
    if (c <= 48) return "neblig";
    if (c <= 57) return "Nieselregen";
    if (c <= 67) return "Regen";
    if (c <= 77) return "Schnee";
    if (c <= 82) return "Regenschauer";
    if (c <= 86) return "Schneeschauer";
    return "Gewitter";
}
static double num(cJSON *o, const char *k, int i) {
    cJSON *v = cJSON_GetObjectItem(o, k);
    if (i >= 0) v = cJSON_GetArrayItem(v, i);
    return cJSON_IsNumber(v) ? v->valuedouble : 0;
}

static void *weather_thread(void *arg) {
    Req *r = arg;
    char url[900], out[600];
    char *q = curl_easy_escape(NULL, r->city, 0);
    snprintf(url, sizeof url, GEO_URL "?count=1&language=de&name=%s", q ? q : "");
    curl_free(q);
    cJSON *g = get_json(url), *w = NULL;
    cJSON *hit = cJSON_GetArrayItem(cJSON_GetObjectItem(g, "results"), 0);
    int err = 1;
    if (!g) snprintf(out, sizeof out, "Ich erreiche den Wetterdienst gerade nicht.");
    else if (!hit) snprintf(out, sizeof out, "Den Ort \"%s\" kenne ich nicht.", r->city);
    else {
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(hit, "name"));
        snprintf(url, sizeof url, WEATHER_URL "?latitude=%.4f&longitude=%.4f&timezone=auto&forecast_days=3"
                 "&current=temperature_2m,weather_code,wind_speed_10m"
                 "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max",
                 num(hit, "latitude", -1), num(hit, "longitude", -1));
        w = get_json(url);
        cJSON *now = cJSON_GetObjectItem(w, "current"), *day = cJSON_GetObjectItem(w, "daily");
        if (!now || !day) snprintf(out, sizeof out, "Ich erreiche den Wetterdienst gerade nicht.");
        else {
            int d = r->day;
            char cur[200] = "";
            if (!d) snprintf(cur, sizeof cur, "gerade %.0f Grad und %s, Wind %.0f km/h. Heute ",
                             num(now, "temperature_2m", -1), sky((int)num(now, "weather_code", -1)),
                             num(now, "wind_speed_10m", -1));
            snprintf(out, sizeof out, "In %s%s %s%.0f bis %.0f Grad, %s, Regenrisiko %.0f %%.",
                     name ? name : r->city, d == 1 ? " morgen:" : d == 2 ? " übermorgen:" : ":", cur,
                     num(day, "temperature_2m_min", d), num(day, "temperature_2m_max", d),
                     sky((int)num(day, "weather_code", d)), num(day, "precipitation_probability_max", d));
            err = 0;
        }
    }
    cJSON_Delete(g);
    cJSON_Delete(w);
    if (!atomic_load(&job.cancel)) emit(out);
    free(r);
    finish(err);
    return NULL;
}

void weather_start(const char *city, int day) {
    Req *r = calloc(1, sizeof *r);
    if (!r) return;
    snprintf(r->city, sizeof r->city, "%s", city);
    r->day = day;
    start(weather_thread, r);
}
