/* Commands are recognised in C: instant and reliable, no model needed. */
#include "yuki.h"
#include <ctype.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pid_t music = -1, loader = -1, detached[8];
static int paused, ask_city, ask_day;
static struct { time_t at; char what[128]; } timers[8];

/* Lower-case ASCII and German umlauts; byte length stays the same. */
static void lower(char *d, const char *s, size_t n) {
    size_t i = 0;
    for (; s[i] && i < n - 1; i++) {
        unsigned char c = s[i];
        if (i && (unsigned char)s[i - 1] == 0xC3 && (c == 0x84 || c == 0x96 || c == 0x9C)) d[i] = c + 0x20;
        else d[i] = tolower(c);
    }
    d[i] = 0;
}
static int has(const char *t, const char *w) { return strstr(t, w) != NULL; }
static int any(const char *t, const char *const *w) {
    for (; *w; w++) if (has(t, *w)) return 1;
    return 0;
}
#define ANY(t, ...) any(t, (const char *const[]){ __VA_ARGS__, NULL })

static void trim(char *s) {
    char *p = s;
    while (*p == ' ') p++;
    memmove(s, p, strlen(p) + 1);
    size_t l = strlen(s);
    while (l && strchr(" .?!,", s[l - 1])) s[--l] = 0;
}
static void cut_words(char *s, const char *const *words) {
    for (; *words; words++) {
        size_t l = strlen(*words), n = strlen(s);
        if (n > l && !strcasecmp(s + n - l, *words) && s[n - l - 1] == ' ') { s[n - l - 1] = 0; trim(s); }
    }
}

/* Start argv in its own process group; `input` answers the CLI's prompt. */
static pid_t spawn(char *const argv[], const char *input) {
    int fd[2];
    if (pipe(fd)) return -1;
    pid_t p = fork();
    if (p == 0) {
        setpgid(0, 0);
        dup2(fd[0], 0);
        close(fd[0]); close(fd[1]);
        int null = open("/dev/null", O_WRONLY);
        if (null >= 0) { dup2(null, 1); dup2(null, 2); }
        execvp(argv[0], argv);
        _exit(127);
    }
    close(fd[0]);
    if (p > 0 && input && write(fd[1], input, strlen(input)) < 0) perror("yuki: write");
    close(fd[1]);
    if (p > 0) setpgid(p, p);
    return p;
}
/* fire-and-forget helpers (pactl, browser): remembered so they can be reaped */
static void launch(char *const argv[]) {
    pid_t p = spawn(argv, NULL);
    for (int i = 0; i < 8 && p > 0; i++)
        if (!detached[i]) { detached[i] = p; break; }
}
static void stop_music(void) {
    if (music > 0) { kill(-music, SIGCONT); kill(-music, SIGTERM); waitpid(music, NULL, 0); }
    music = -1;
    paused = 0;
}
static void play(const char *q) {
    stop_music();
    /* `snowfox stream` lists 5 hits and asks which one: answer "1". */
    char *a[] = { "snowfox", "stream", "-a", (char *)q, NULL };
    music = spawn(a, "1\n");
}
int music_playing(void) { return music > 0 && !paused; }

static void drop(char *p, size_t n) { memmove(p, p + n, strlen(p + n) + 1); }

/* Is this a request for music? If so, q receives the search term. */
static int music_query(const char *in, const char *low, char *q, size_t n) {
    int verb = ANY(low, "spiel", "play ", "stream ");
    int thing = ANY(low, "lied", "song", "musik", "\"", "„");
    int start = !strncmp(low, "spiel", 5) || !strncmp(low, "play ", 5) || !strncmp(low, "stream ", 7);
    int ask = ANY(low, "abspiel", "spiel mir", "spiele mir", "spiel mal", "spiele mal", "spiel bitte", "spiele bitte")
              || (verb && (thing || ANY(low, "kannst du", "könntest du", "bitte", "yuki")))
              || (thing && ANY(low, "hören", "anmach", "mach ", "leg "));
    if (!(start || ask) || ANY(low, "schach", "ein spiel", "spielen wir", "spiele gern", "spiel gern")) return 0;

    static const char *const lead[] = { "hey ", "hallo ", "yuki", ",", ":", " ", "kannst du ", "könntest du ",
        "ich will ", "ich möchte ", "bitte ", "mir ", "mal ", "doch ", "gerne ", "spiele ", "spiel ", "spielen ",
        "play ", "stream ", "mach ", "leg ", "das lied ", "den song ", "den titel ", "lied ", "song ",
        "musik von ", "etwas von ", "was von ", "von ", NULL };
    static const char *const tail[] = { " abspielen", " abspielst", " spielen", " hören", " anmachen", " ab",
        " an", " auf", " vor", " bitte", " mal", " das lied", " den song", " auf youtube", ",", ".", "?", "!", " ", NULL };
    char l[512];
    snprintf(q, n, "%.500s", in);
    for (int again = 1; again; ) {
        again = 0;
        lower(l, q, sizeof l);
        for (int i = 0; lead[i] && !again; i++)
            if (!strncmp(l, lead[i], strlen(lead[i]))) { drop(q, strlen(lead[i])); again = 1; }
        size_t len = strlen(l);
        for (int i = 0; tail[i] && !again; i++) {
            size_t k = strlen(tail[i]);
            if (len >= k && !strcmp(l + len - k, tail[i])) { q[len - k] = 0; again = 1; }
        }
    }
    /* quotes and commas only disturb the search */
    char *d = q;
    for (const char *s = q; *s; s++) {
        if (!strncmp(s, "„", 3) || !strncmp(s, "“", 3) || !strncmp(s, "”", 3)) { s += 2; continue; }
        if (*s != '"' && *s != ',') *d++ = *s;
    }
    *d = 0;
    if (!*q || !strcasecmp(q, "musik") || !strcasecmp(q, "was") || !strcasecmp(q, "etwas"))
        snprintf(q, n, "lofi hip hop radio");
    return 1;
}

static void say(Action *a, const char *s) {
    a->kind = ACT_SAY;
    snprintf(a->text, sizeof a->text, "%s", s);
}

/* "... in Berlin morgen" -> city, day */
static void parse_city(const char *in, const char *low, Action *a) {
    static const char *const tail[] = { "heute", "morgen", "übermorgen", "gerade", "aus", "sein", "jetzt", "bitte", "today", "tomorrow", NULL };
    a->day = has(low, "übermorgen") ? 2 : (has(low, "morgen") || has(low, "tomorrow")) ? 1 : 0;
    const char *p = strstr(low, " in ");
    if (!p) p = strstr(low, " für ");
    if (!p) return;
    p = strchr(p + 1, ' ') + 1;
    snprintf(a->city, sizeof a->city, "%s", in + (p - low));
    trim(a->city);
    for (int i = 0; i < 3; i++) cut_words(a->city, tail);
}

static int number_before(const char *t, const char *unit) {
    const char *u = strstr(t, unit);
    if (!u) return 0;
    while (u > t && u[-1] == ' ') u--;
    const char *s = u;
    while (s > t && isdigit((unsigned char)s[-1])) s--;
    if (s != u) return atoi(s);
    static const struct { const char *w; int v; } words[] = {
        { "fünfzehn", 15 }, { "zwanzig", 20 }, { "dreißig", 30 }, { "eine", 1 }, { "einer", 1 }, { "zwei", 2 },
        { "drei", 3 }, { "vier", 4 }, { "fünf", 5 }, { "sechs", 6 }, { "sieben", 7 }, { "acht", 8 },
        { "neun", 9 }, { "zehn", 10 }, { "elf", 11 }, { "zwölf", 12 }, { NULL, 0 } };
    for (int i = 0; words[i].w; i++) {
        size_t l = strlen(words[i].w);
        if ((size_t)(u - t) >= l && !strncmp(u - l, words[i].w, l)) return words[i].v;
    }
    return 0;
}

static void status_line(Action *a) {
    long total = 0, avail = 0, v;
    char k[64], out[200];
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        while (fscanf(f, "%63s %ld kB", k, &v) == 2) {
            if (!strcmp(k, "MemTotal:")) total = v;
            if (!strcmp(k, "MemAvailable:")) avail = v;
        }
        fclose(f);
    }
    int bat = -1;
    for (int i = 0; i < 2 && bat < 0; i++) {
        snprintf(k, sizeof k, "/sys/class/power_supply/BAT%d/capacity", i);
        if ((f = fopen(k, "r"))) { if (fscanf(f, "%d", &bat) != 1) bat = -1; fclose(f); }
    }
    int l = snprintf(out, sizeof out, "RAM: %.1f von %.1f GB frei.", avail / 1048576.0, total / 1048576.0);
    if (bat >= 0) snprintf(out + l, sizeof out - l, " Akku: %d %%.", bat);
    say(a, out);
}

Action actions_handle(const char *input) {
    Action a = { ACT_NONE, "", "", 0 };
    char in[1024], low[1024];
    snprintf(in, sizeof in, "%s", input);
    trim(in);
    lower(low, in, sizeof low);

    if (ask_city) {
        ask_city = 0;
        if (!ANY(low, "abbrechen", "egal", "nein")) {
            a.kind = ACT_WEATHER;
            a.day = ask_day;
            char city[128];
            snprintf(city, sizeof city, "%.120s", strncasecmp(in, "in ", 3) ? in : in + 3);
            snprintf(a.city, sizeof a.city, "%s", city);
            snprintf(cfg.city, sizeof cfg.city, "%s", city);
            cfg_save();
        } else say(&a, "Okay, lassen wir das.");
        return a;
    }
    if (ANY(low, "einstellungen", "settings", "konfigur")) { a.kind = ACT_SETTINGS; return a; }
    if (ANY(low, "wetter", "weather", "wird es regnen", "regnet es")) {
        parse_city(in, low, &a);
        if (!*a.city) snprintf(a.city, sizeof a.city, "%s", cfg.city);
        if (*a.city) a.kind = ACT_WEATHER;
        else { ask_city = 1; ask_day = a.day; say(&a, "Für welchen Ort soll ich nachsehen?"); }
        return a;
    }
    /* music control */
    if (ANY(low, "stopp", "stop", "musik aus", "ruhe") && strlen(low) < 30 && music > 0) {
        stop_music(); say(&a, "Musik ist aus."); return a;
    }
    if (ANY(low, "pause", "pausier") && music > 0 && !paused) {
        kill(-music, SIGSTOP); paused = 1; say(&a, "Pausiert."); return a;
    }
    if (ANY(low, "weiter", "resume") && music > 0 && paused) {
        kill(-music, SIGCONT); paused = 0; say(&a, "Weiter geht's."); return a;
    }
    if (ANY(low, "lauter", "leiser")) {
        char *v[] = { "pactl", "set-sink-volume", "@DEFAULT_SINK@", has(low, "lauter") ? "+10%" : "-10%", NULL };
        launch(v);
        say(&a, has(low, "lauter") ? "Lauter." : "Leiser.");
        return a;
    }
    char q[512];
    if (music_query(in, low, q, sizeof q)) {
        play(q);
        a.kind = ACT_SAY;
        snprintf(a.text, sizeof a.text, "Ich spiele %.200s. Sag \"stopp\", wenn es reicht.", q);
        return a;
    }
    /* download / fetch: only with an explicit URL */
    char *url = strstr(in, "https://");
    if (!url) url = strstr(in, "http://");
    if (url && ANY(low, "lade", "download", "herunter", "fetch")) {
        if (loader > 0) { say(&a, "Es läuft schon ein Download."); return a; }
        url[strcspn(url, " ")] = 0;
        int fetch = ANY(low, "fetch", "datei"), video = has(low, "video");
        char *d[] = { "snowfox", fetch ? "fetch" : "download", url, NULL };
        loader = spawn(d, fetch ? NULL : video ? "1\n" : "2\n");
        say(&a, fetch ? "Ich lade die Datei nach Downloads."
                      : video ? "Ich lade das Video nach Downloads." : "Ich lade die Tonspur als MP3 nach Downloads.");
        return a;
    }
    /* timer */
    if (ANY(low, "timer", "erinner", "wecke")) {
        int s = number_before(low, "stunde") * 3600 + number_before(low, "min") * 60 + number_before(low, "sek");
        if (!s) { say(&a, "Sag mir die Dauer, zum Beispiel: Timer 10 Minuten."); return a; }
        for (int i = 0; i < 8; i++)
            if (!timers[i].at) {
                timers[i].at = time(NULL) + s;
                snprintf(timers[i].what, sizeof timers[i].what, "%.120s", in);
                say(&a, "Okay, der Timer läuft. Lass mich dafür geöffnet.");
                return a;
            }
        say(&a, "Ich habe schon acht Timer.");
        return a;
    }
    /* notes */
    char path[1200];
    snprintf(path, sizeof path, "%s/notes.txt", data_dir());
    if (!strncmp(low, "merk dir ", 9) || !strncmp(low, "notiz ", 6)) {
        mkdirs(data_dir());
        FILE *f = fopen(path, "a");
        if (f) { fprintf(f, "%s\n", in + (low[0] == 'm' ? 9 : 6)); fclose(f); }
        say(&a, f ? "Gemerkt." : "Das konnte ich nicht speichern.");
        return a;
    }
    if (ANY(low, "meine notizen", "was hast du dir gemerkt")) {
        FILE *f = fopen(path, "r");
        char l[300];
        a.kind = ACT_SAY;
        while (f && fgets(l, sizeof l, f)) {
            size_t n = strlen(a.text);
            if (n > 700) { memmove(a.text, a.text + 300, n - 299); n -= 300; }
            l[strcspn(l, "\n")] = 0;
            snprintf(a.text + n, sizeof a.text - n, "• %s  ", l);
        }
        if (f) fclose(f);
        if (!*a.text) say(&a, "Ich habe noch nichts notiert.");
        return a;
    }
    if (ANY(low, "wie spät", "uhrzeit", "welcher tag", "welches datum", "der wievielte")) {
        time_t now = time(NULL);
        char t[100];
        strftime(t, sizeof t, "Es ist %H:%M Uhr, %A, der %d.%m.%Y.", localtime(&now));
        say(&a, t);
        return a;
    }
    if (ANY(low, "akku", "systemstatus", "wie viel ram", "arbeitsspeicher frei")) { status_line(&a); return a; }
    if (!strncmp(low, "öffne ", 7) || !strncmp(low, "starte ", 7)) {
        const char *w = strchr(low, ' ') + 1;
        const char *cmd = ANY(w, "browser", "firefox") ? "x-www-browser"
                        : has(w, "terminal") ? "x-terminal-emulator"
                        : ANY(w, "dateien", "downloads") ? "xdg-open" : NULL;
        if (cmd) {
            char dir[1100];
            snprintf(dir, sizeof dir, "%s%s", getenv("HOME") ? getenv("HOME") : "/", has(w, "downloads") ? "/Downloads" : "");
            char *o[] = { (char *)cmd, !strcmp(cmd, "xdg-open") ? dir : NULL, NULL };
            launch(o);
            say(&a, "Wird geöffnet.");
            return a;
        }
    }
    if (ANY(low, "vergiss alles", "neues gespräch")) { a.kind = ACT_RESET; return a; }
    if (!strcmp(low, "hilfe") || has(low, "was kannst du")) {
        say(&a, "Plaudern, Wetter, Musik (spiel …), Downloads, Timer, Notizen (merk dir …), "
                "Uhrzeit, Akku und RAM, öffne Browser oder Terminal. F2: Einstellungen.");
        return a;
    }
    if (!strcmp(low, "exit") || !strcmp(low, "beenden") || !strcmp(low, "tschüss")) a.kind = ACT_QUIT;
    return a;
}

/* Fallback for phrasings the rules miss. Only harmless actions are accepted. */
int actions_tag(const char *reply, Action *a) {
    const char *p = strstr(reply, "[["), *e = p ? strstr(p, "]]") : NULL;
    if (!e) return 0;
    char t[200], low[200];
    snprintf(t, sizeof t, "%.*s", (int)(e - p - 2), p + 2);
    lower(low, t, sizeof low);
    char *arg = strchr(t, ':');
    if (arg) { arg++; trim(arg); }
    memset(a, 0, sizeof *a);
    if (!strncmp(low, "einstellungen", 13)) a->kind = ACT_SETTINGS;
    else if (!strncmp(low, "musik", 5) && arg && *arg) {
        play(arg);
        a->kind = ACT_SAY;
        snprintf(a->text, sizeof a->text, "Ich spiele %s.", arg);
    } else if (!strncmp(low, "wetter", 6)) {
        const char *city = arg && *arg && strcasecmp(arg, "Ort") ? arg : cfg.city;
        if (*city) { a->kind = ACT_WEATHER; snprintf(a->city, sizeof a->city, "%s", city); }
        else { ask_city = 1; ask_day = 0; say(a, "Für welchen Ort soll ich nachsehen?"); }
    } else return 0;
    return 1;
}

int actions_poll(char *out, size_t n) {
    time_t now = time(NULL);
    int st;
    for (int i = 0; i < 8; i++)
        if (timers[i].at && now >= timers[i].at) {
            timers[i].at = 0;
            snprintf(out, n, "Die Zeit ist um! (%s)", timers[i].what);
            return 1;
        }
    if (music > 0 && waitpid(music, &st, WNOHANG) == music) {
        music = -1;
        if (!WIFEXITED(st) || WEXITSTATUS(st)) {
            snprintf(out, n, "Die Musik konnte nicht starten. Versuch: sudo snowfox up");
            return 1;
        }
    }
    if (loader > 0 && waitpid(loader, &st, WNOHANG) == loader) {
        loader = -1;
        snprintf(out, n, WIFEXITED(st) && !WEXITSTATUS(st) ? "Der Download ist fertig." : "Der Download ist fehlgeschlagen.");
        return 1;
    }
    for (int i = 0; i < 8; i++)
        if (detached[i] > 0 && waitpid(detached[i], NULL, WNOHANG) == detached[i]) detached[i] = 0;
    return 0;
}
void actions_shutdown(void) { stop_music(); }

Emotion emotion_guess(const char *text) {
    char t[1024];
    lower(t, text, sizeof t);
    if (ANY(t, "lieb dich", "hab dich lieb", "love you")) return EMO_LOVE;
    if (ANY(t, "traurig", "schade", "tut mir leid", "leider", "schlecht", "einsam", "sad")) return EMO_SAD;
    if (ANY(t, "dumm", "blöd", "idiot", "hasse dich", "nervst")) return EMO_ANGRY;
    if (ANY(t, "wow", "krass", "unglaublich", "überraschung", "echt jetzt")) return EMO_SURPRISED;
    if (ANY(t, "danke", "super", "toll", "cool", "haha", "freu", "schön", "gerne", "hallo", "witz", "prima")) return EMO_HAPPY;
    return EMO_NEUTRAL;
}
