/* SnowFox Yuki — window, input, subtitles, setup and settings screens. */
#include "yuki.h"
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <X11/keysym.h>
#include <cairo-xlib.h>
#include <curl/curl.h>
#include <locale.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <fcntl.h>
#include <time.h>
#include <unistd.h>

enum { SCR_FACE, SCR_SETUP, SCR_SETTINGS };
enum { R_MODE, R_MODEL, R_PROVIDER, R_URL, R_APIMODEL, R_KEY, R_CITY, R_VOICE, R_STT, R_WAKE, R_TTS, R_SAVE, R_COUNT };

static Display *dpy;
static Window win;
static XIC xic;
static Atom wm_delete, a_clip, a_utf8, a_prop, a_state, a_full;
static int W = 960, H = 640, screen = SCR_FACE, quit;
static double now_s, last_input, hint_until;

static char input[1024];
static char answer[8192];                       /* what the subtitles show */
static double shown;                            /* typewriter position (bytes) */
static int waiting_job, awake, loading, resubmit;
static int scroll;                              /* lines scrolled up from the end */
static int sel, editing;
static size_t voiced;                           /* bytes of the answer already queued for speech */
static char heard_line[1024];                   /* what the microphone understood */
static double listen_until;                     /* follow-up without wake word */
static int was_talking;
static double load_since, health_at;
static struct { double x, y, w, h; int id; } hits[16];
static int nhits, hover_x, hover_y;

static double mono(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- speaking ---- */
static void speak(const char *s, Emotion e) {
    snprintf(answer, sizeof answer, "%s", s);
    shown = 0;
    scroll = 0;
    voiced = 0;
    heard_line[0] = 0;
    voice_hush();
    face_set(e);
    last_input = now_s;
}

static void wake_up(void) {
    awake = 1;
    loading = 0;
    face_wake();
    last_input = now_s;
}

static void apply_voice(void) {
    voice_stop();
    if (cfg.voice && voice_ready() && voice_start()) speak("Die Spracheingabe startet nicht.", EMO_SAD);
}

/* Bring up whatever backend is configured. */
static void start_backend(void) {
    server_stop();
    awake = 0;
    loading = 0;
    voice_stop();
    if (setup_needed()) { screen = SCR_SETUP; return; }
    apply_voice();
    if (cfg.use_api) { wake_up(); return; }
    if (server_start()) { wake_up(); speak("Ich konnte das Modell nicht starten.", EMO_SAD); return; }
    loading = 1;
    load_since = now_s;
}

static void cancel_job(void) {
    if (waiting_job) atomic_store(&job.cancel, 1);
}

static void run_action(Action *a) {
    switch (a->kind) {
    case ACT_SAY:      speak(a->text, emotion_guess(a->text)); break;
    case ACT_SETTINGS: screen = SCR_SETTINGS; sel = 0; editing = 0; face_set(EMO_NEUTRAL); break;
    case ACT_WEATHER:  speak("Ich schaue nach …", EMO_THINK); waiting_job = 1; weather_start(a->city, a->day); break;
    case ACT_RESET:    chat_reset(); speak("Okay, neues Gespräch.", EMO_HAPPY); break;
    case ACT_QUIT:     quit = 1; break;
    default: break;
    }
}

static void submit(void) {
    if (!*input) return;
    int busy;
    pthread_mutex_lock(&job.lock);
    busy = job.state == JOB_RUNNING;
    pthread_mutex_unlock(&job.lock);
    if (busy) { cancel_job(); resubmit = 1; return; }  /* sent once the old job stopped */
    char line[sizeof input];
    snprintf(line, sizeof line, "%s", input);
    input[0] = 0;
    answer[0] = 0;
    voice_hush();
    voiced = 0;
    shown = 0;
    scroll = 0;
    Emotion mood = emotion_guess(line);
    Action a = actions_handle(line);
    if (a.kind != ACT_NONE) {
        run_action(&a);
        if (a.kind == ACT_SAY && mood != EMO_NEUTRAL) face_set(mood);
        return;
    }
    if (!awake) { speak("Einen Moment, ich wache noch auf.", EMO_SLEEP); return; }
    waiting_job = 2;                            /* 2 = chat, 1 = weather */
    face_set(EMO_THINK);
    chat_start(line);
}

static void poll_job(void) {
    if (!waiting_job) return;
    char text[sizeof job.text];
    pthread_mutex_lock(&job.lock);
    int done = job.state == JOB_DONE, err = job.error;
    memcpy(text, job.text, sizeof text);
    if (done) job.state = JOB_IDLE;
    pthread_mutex_unlock(&job.lock);

    const char *s = text;
    while (*s == ' ' || *s == '\n') s++;
    if (!strncmp(s, "[[", 2) || !strcmp(s, "[")) {       /* action tag: don't show it */
        if (!done) return;
        Action a;
        waiting_job = 0;
        if (!err && actions_tag(s, &a)) { run_action(&a); return; }
        speak("Das habe ich nicht verstanden.", EMO_SAD);
        return;
    }
    if (*s && (waiting_job == 2 || done)) {
        if (waiting_job == 1) { shown = 0; voiced = 0; voice_hush(); }
        snprintf(answer, sizeof answer, "%s", s);
        face_set(err ? EMO_SAD : emotion_guess(answer));
    }
    if (done) {
        if (waiting_job == 2 && !err && *answer) chat_remember(answer);
        waiting_job = 0;
        if (atomic_load(&job.cancel) && !*answer) face_set(EMO_NEUTRAL);
        last_input = now_s;
    }
}

/* ---- voice ---- */
static void on_heard(const char *t) {
    if (screen != SCR_FACE || *input) return;         /* typing has priority */
    const char *cmd = wake_find(t, cfg.wake);
    if (!cmd) {
        if (now_s > listen_until) {                   /* not meant for us, but show it */
            if (!waiting_job && *t)
                snprintf(heard_line, sizeof heard_line, "gehört: „%.200s“ – ohne „%s“", t, cfg.wake);
            return;
        }
        cmd = t;
    }
    last_input = now_s;
    face_set(EMO_NEUTRAL);
    face_blink();
    if (!*cmd) {
        speak("Ja?", EMO_NEUTRAL);
        listen_until = now_s + 10;
        return;
    }
    listen_until = 0;
    snprintf(input, sizeof input, "%s", cmd);
    char shown_cmd[sizeof heard_line];
    snprintf(shown_cmd, sizeof shown_cmd, "› %.900s", cmd);
    submit();
    snprintf(heard_line, sizeof heard_line, "%s", shown_cmd);
}

/* Speak the answer sentence by sentence while it is still streaming. */
static void feed_voice(void) {
    size_t len = strlen(answer), end = voiced;
    if (!voice_active() || voiced >= len) return;
    if (!waiting_job) end = len;
    else if (waiting_job == 2)
        for (size_t i = voiced; i + 1 < len; i++)
            if (strchr(".!?", answer[i]) && answer[i + 1] == ' ') end = i + 1;
    if (end > voiced) { voice_say(answer + voiced, end - voiced); voiced = end; }
}

/* ---- drawing ---- */
static PangoLayout *layout(cairo_t *cr, const char *s, double size, double width) {
    PangoLayout *l = pango_cairo_create_layout(cr);
    PangoFontDescription *f = pango_font_description_from_string("Inter, Sans");
    pango_font_description_set_absolute_size(f, size * PANGO_SCALE);
    pango_layout_set_font_description(l, f);
    pango_font_description_free(f);
    pango_layout_set_width(l, (int)(width * PANGO_SCALE));
    pango_layout_set_wrap(l, PANGO_WRAP_WORD_CHAR);
    pango_layout_set_alignment(l, PANGO_ALIGN_CENTER);
    pango_layout_set_text(l, s, -1);
    return l;
}
/* Draw centred text; max_lines keeps only the newest lines (subtitle style). */
static double text(cairo_t *cr, const char *s, double y, double size, double grey, int max_lines) {
    double width = W * 0.82;
    PangoLayout *l = layout(cr, s, size, width);
    int n = pango_layout_get_line_count(l);
    if (max_lines && n > max_lines) {
        PangoLayoutLine *ln = pango_layout_get_line_readonly(l, (n - 1) / max_lines * max_lines);
        pango_layout_set_text(l, s + ln->start_index, -1);
    }
    int h;
    pango_layout_get_pixel_size(l, NULL, &h);
    cairo_set_source_rgb(cr, grey, grey, grey);
    cairo_move_to(cr, (W - width) / 2, y);
    pango_cairo_show_layout(cr, l);
    g_object_unref(l);
    return y + h;
}
static void button(cairo_t *cr, int id, const char *label, double x, double y, double w, double h, int focus) {
    int hot = focus || (hover_x >= x && hover_x <= x + w && hover_y >= y && hover_y <= y + h);
    double r = h / 2.6;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -1.5708, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, 1.5708);
    cairo_arc(cr, x + r, y + h - r, r, 1.5708, 3.14159);
    cairo_arc(cr, x + r, y + r, r, 3.14159, 4.71239);
    cairo_close_path(cr);
    double g = hot ? 1 : 0.13;
    cairo_set_source_rgb(cr, g, g, g);
    cairo_fill(cr);
    PangoLayout *l = layout(cr, label, h * 0.38, w - 20);
    pango_layout_set_ellipsize(l, PANGO_ELLIPSIZE_END);
    int th;
    pango_layout_get_pixel_size(l, NULL, &th);
    g = hot ? 0 : 1;
    cairo_set_source_rgb(cr, g, g, g);
    cairo_move_to(cr, x + 10, y + (h - th) / 2.0);
    pango_cairo_show_layout(cr, l);
    g_object_unref(l);
    if (nhits < 16) { hits[nhits].x = x; hits[nhits].y = y; hits[nhits].w = w; hits[nhits].h = h; hits[nhits++].id = id; }
}

static void draw_setup(cairo_t *cr) {
    pthread_mutex_lock(&setup.lock);
    int running = setup.running, failed = setup.failed;
    double p = setup.progress;
    char st[256];
    snprintf(st, sizeof st, "%s", setup.status);
    pthread_mutex_unlock(&setup.lock);
    double y = text(cr, "Hallo, ich bin Yuki.", H * 0.12, H * 0.065, 1, 0) + 16;
    if (running) {
        y = text(cr, st, H * 0.45, 18, 1, 0) + 20;
        double bw = W * 0.6, x = (W - bw) / 2;
        cairo_set_source_rgb(cr, 0.15, 0.15, 0.15);
        cairo_rectangle(cr, x, y, bw, 8); cairo_fill(cr);
        cairo_set_source_rgb(cr, 1, 1, 1);
        double f = p < 0 ? 0.2 : p, off = p < 0 ? (bw * 0.8) * (now_s - (long)now_s) : 0;
        cairo_rectangle(cr, x + off, y, bw * f, 8); cairo_fill(cr);
        text(cr, "Du kannst das Fenster schließen. Der Download wird später fortgesetzt.", H * 0.85, 14, 0.45, 0);
        return;
    }
    y = text(cr, "Damit ich offline denken kann, lade ich einmalig eine kleine KI-Engine (25 MB) und ein Modell.\n"
                 "1. Modell wählen   2. Weiter klicken   3. Kurz warten\n"
                 "Kein Passwort nötig. Nur falls Systempakete fehlen, fragt dein System danach.", y, 16, 0.7, 0) + 16;
    if (cfg.voice) y = text(cr, "Sprachmodus an: zusätzlich Spracherkennung und Stimme (ca. 180–310 MB).", y - 8, 15, 1, 0) + 10;
    double bw = W * 0.55 > 340 ? W * 0.55 : 340, x = (W - bw) / 2;
    char label[160];
    for (int i = 0; i < MODEL_COUNT; i++, y += 50) {
        snprintf(label, sizeof label, "%s%s  ·  %s", i == cfg.model ? "●  " : "○  ", MODELS[i].name, MODELS[i].size);
        button(cr, 10 + i, label, x, y, bw, 42, 0);
    }
    button(cr, 3, cfg.voice ? "Sprache: an  (antippen zum Ausschalten)" : "Sprache: aus  (antippen für Wakeword und Stimme)", x, y, bw, 42, 0);
    y += 56;
    button(cr, 1, "Weiter  →", x, y, bw * 0.58, 48, 1);
    button(cr, 2, "Lieber API nutzen", x + bw * 0.62, y, bw * 0.38, 48, 0);
    if (failed) text(cr, st, y + 58, 15, 1, 0);
}

static char *field(int row) {
    return row == R_URL ? cfg.api_url : row == R_APIMODEL ? cfg.api_model
         : row == R_KEY ? cfg.api_key : row == R_CITY ? cfg.city : row == R_WAKE ? cfg.wake : NULL;
}
static size_t field_size(int row) {
    return row == R_URL ? sizeof cfg.api_url : row == R_APIMODEL ? sizeof cfg.api_model
         : row == R_KEY ? sizeof cfg.api_key : row == R_WAKE ? sizeof cfg.wake : sizeof cfg.city;
}
static void draw_settings(cairo_t *cr) {
    static const char *names[] = { "Modus", "Offline-Modell", "API-Anbieter", "API-URL", "API-Modell", "API-Key", "Wetter-Ort",
                                   "Sprache", "Spracherkennung", "Wakeword", "Stimme" };
    static const char *voices[] = { "Roboter (hell)", "Roboter (retro)", "Thorsten (männlich)" };
    text(cr, "Einstellungen", H * 0.04, 26, 1, 0);
    double step = (H * 0.80) / R_COUNT, bh = step * 0.78 > 46 ? 46 : step * 0.78;
    double bw = W * 0.86 > 720 ? 720 : W * 0.86, x = (W - bw) / 2, y = H * 0.13;
    for (int i = 0; i < R_COUNT; i++, y += step) {
        char v[700] = "", label[900];
        const char *f = field(i);
        if (i == R_MODE) snprintf(v, sizeof v, "%s", cfg.use_api ? "Online (API)" : "Offline");
        else if (i == R_MODEL) snprintf(v, sizeof v, "%s", MODELS[cfg.model].name);
        else if (i == R_PROVIDER) snprintf(v, sizeof v, "%s", PROVIDERS[cfg.provider].name);
        else if (i == R_KEY && *f) {
            size_t l = strlen(f);
            snprintf(v, sizeof v, "••••••••%s", l > 8 ? f + l - 4 : "");
        } else if (f) snprintf(v, sizeof v, "%s", f);
        else if (i == R_STT) snprintf(v, sizeof v, "%s", STT_MODELS[cfg.stt].name);
        else if (i == R_TTS) snprintf(v, sizeof v, "%s", voices[cfg.tts]);
        if (i == R_VOICE) snprintf(v, sizeof v, "%s", cfg.voice ? "An (Wakeword + Stimme)" : "Aus");
        if (i == R_SAVE) snprintf(label, sizeof label, "Speichern und zurück");
        else snprintf(label, sizeof label, "%s:  %s%s", names[i], *v || (editing && i == sel) ? v : "—",
                      editing && i == sel ? "▏" : "");
        button(cr, 100 + i, label, x, y, bw, bh, i == sel);
    }
    text(cr, editing ? "Tippen oder Strg+V, Enter bestätigt" : "↑↓ wählen · Enter ändern · Esc speichern",
         H * 0.95, 13, 0.45, 0);
}

/* The whole answer stays on screen: smaller font first, then scrolling. */
static void subtitles(cairo_t *cr, double size) {
    char part[sizeof answer];
    size_t n = (size_t)shown, len = strlen(answer);
    if (n > len) n = len;
    while (n < len && (answer[n] & 0xC0) == 0x80) n++;       /* whole UTF-8 chars */
    memcpy(part, answer, n);
    part[n] = 0;

    double top = H * 0.60, room = H * 0.31, width = W * 0.82;
    int h;
    for (;; size -= 1) {        /* measure the full text so the size does not jump */
        PangoLayout *m = layout(cr, answer, size, width);
        pango_layout_get_pixel_size(m, NULL, &h);
        g_object_unref(m);
        if (h <= room || size <= 15) break;
    }
    PangoLayout *l = layout(cr, part, size, width);
    pango_layout_get_pixel_size(l, NULL, &h);
    int lines = pango_layout_get_line_count(l);
    double lh = lines ? (double)h / lines : size * 1.3, off = 0;
    int hidden = h > room ? (int)((h - room) / lh + 0.999) : 0;
    if (scroll > hidden) scroll = hidden;
    if (hidden) off = (hidden - scroll) * lh;
    cairo_save(cr);
    cairo_rectangle(cr, 0, top, W, (int)(room / lh) * lh + 2);
    cairo_clip(cr);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_move_to(cr, (W - width) / 2, top - off);
    pango_cairo_show_layout(cr, l);
    cairo_restore(cr);
    g_object_unref(l);
}

static void draw_face(cairo_t *cr, double dt) {
    if (awake) face_draw(cr, W, H, dt, *input != 0, music_playing() || voice_talking());
    if (voice_active()) {                             /* microphone indicator */
        double g = voice_hearing() || now_s < listen_until ? 1 : 0.25;
        cairo_set_source_rgb(cr, g, g, g);
        double r = 4 + fmin(voice_level() / 400.0, 8);      /* grows with the mic level */
        cairo_arc(cr, 22, H - 22, r, 0, 6.2832);
        cairo_fill(cr);
    }
    if (*heard_line && !*input) text(cr, heard_line, H * 0.545, 14, 0.45, 1);
    else if (loading && now_s - load_since > 3) text(cr, "wacht auf …", H * 0.9, 14, 0.3, 0);
    double size = H * 0.036 < 17 ? 17 : H * 0.036;
    if (*input) text(cr, input, H * 0.66, size, 1, 3);
    else if (*answer) subtitles(cr, size);
    if (now_s < hint_until) text(cr, "Schreib einfach los  ·  F2 Einstellungen  ·  F11 Vollbild  ·  F4 sprechen  ·  Esc Ruhe", H * 0.93, 13, 0.35, 0);
}

/* ---- input ---- */
static void apply_settings(int old_api, int old_model);
static int saved_api, saved_model, saved_voice, saved_stt, saved_tts;
static void apply_settings(int old_api, int old_model) {
    if (!*cfg.wake) snprintf(cfg.wake, sizeof cfg.wake, "yuki");
    cfg_save();
    screen = SCR_FACE;
    int voice_changed = saved_voice != cfg.voice || saved_stt != cfg.stt || saved_tts != cfg.tts;
    int new_voice = saved_tts != cfg.tts;
    saved_tts = cfg.tts;
    saved_voice = cfg.voice;
    saved_stt = cfg.stt;
    if (voice_changed && !setup_needed()) apply_voice();
    if (new_voice && voice_active()) speak("So klinge ich jetzt.", EMO_HAPPY);
    if (old_api != cfg.use_api || old_model != cfg.model || (!cfg.use_api && !server_alive()) || setup_needed()) {
        chat_reset();
        cancel_job();
        start_backend();
    }
}

static void click(int id) {
    if (id >= 10 && id < 10 + MODEL_COUNT) cfg.model = id - 10;
    else if (id == 3) { cfg.voice = !cfg.voice; cfg_save(); if (!setup_needed()) { screen = SCR_FACE; start_backend(); } }
    else if (id == 1) { cfg_save(); setup_start(cfg.model); }
    else if (id == 2) { cfg.use_api = 1; screen = SCR_SETTINGS; sel = R_PROVIDER; editing = 0; saved_api = -1; }
    else if (id >= 100) {
        sel = id - 100;
        editing = 0;
        if (sel == R_MODE) cfg.use_api = !cfg.use_api;
        else if (sel == R_MODEL) cfg.model = (cfg.model + 1) % MODEL_COUNT;
        else if (sel == R_VOICE) cfg.voice = !cfg.voice;
        else if (sel == R_TTS) cfg.tts = (cfg.tts + 1) % TTS_COUNT;
        else if (sel == R_STT) cfg.stt = (cfg.stt + 1) % STT_COUNT;
        else if (sel == R_PROVIDER) {
            cfg.provider = (cfg.provider + 1) % PROVIDER_COUNT;
            snprintf(cfg.api_url, sizeof cfg.api_url, "%s", PROVIDERS[cfg.provider].url);
            snprintf(cfg.api_model, sizeof cfg.api_model, "%s", PROVIDERS[cfg.provider].model);
            cfg.api_key[0] = 0;                 /* never send a key to another provider */
        } else if (sel == R_SAVE) apply_settings(saved_api, saved_model);
        else editing = 1;
    }
}

static void append(char *dst, size_t cap, const char *s, int n) {
    size_t l = strlen(dst);
    for (int i = 0; i < n && s[i]; ) {
        unsigned char c = s[i];
        int k = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        if (i + k > n || l + k >= cap) break;
        if (c >= 0x20 && c != 0x7F) { memcpy(dst + l, s + i, k); l += k; }
        i += k;
    }
    dst[l] = 0;
}
static void backspace(char *s) {
    size_t l = strlen(s);
    while (l && (s[--l] & 0xC0) == 0x80) { }
    s[l] = 0;
}

static void key(XKeyEvent *ev) {
    char buf[64];
    KeySym ks = NoSymbol;
    Status st = 0;
    int n = xic ? Xutf8LookupString(xic, ev, buf, sizeof buf - 1, &ks, &st)
                : XLookupString(ev, buf, sizeof buf - 1, &ks, NULL);
    if (xic && st == XBufferOverflow) n = 0;
    buf[n] = 0;
    int ctrl = ev->state & ControlMask;
    last_input = now_s;

    if (ks == XK_F11) {
        XEvent e = { .xclient = { .type = ClientMessage, .window = win, .message_type = a_state, .format = 32 } };
        e.xclient.data.l[0] = 2;
        e.xclient.data.l[1] = a_full;
        XSendEvent(dpy, DefaultRootWindow(dpy), False, SubstructureRedirectMask | SubstructureNotifyMask, &e);
        return;
    }
    if (ks == XK_F4 && screen == SCR_FACE) { voice_hush(); listen_until = now_s + 10; return; }
    if (ctrl && (ks == XK_q)) { quit = 1; return; }
    if (ctrl && (ks == XK_v)) { XConvertSelection(dpy, a_clip, a_utf8, a_prop, win, ev->time); return; }

    if (screen == SCR_SETUP) {
        if (ks == XK_Return) click(1);
        else if (ks == XK_Down) cfg.model = (cfg.model + 1) % MODEL_COUNT;
        else if (ks == XK_Up) cfg.model = (cfg.model + MODEL_COUNT - 1) % MODEL_COUNT;
        return;
    }
    if (screen == SCR_SETTINGS) {
        if (editing) {
            char *f = field(sel);
            if (ks == XK_Return || ks == XK_Escape) editing = 0;
            else if (ks == XK_BackSpace) { if (ctrl) f[0] = 0; else backspace(f); }
            else if (!ctrl) append(f, field_size(sel), buf, n);
        } else if (ks == XK_Escape) apply_settings(saved_api, saved_model);
        else if (ks == XK_Down || ks == XK_Tab) sel = (sel + 1) % R_COUNT;
        else if (ks == XK_Up) sel = (sel + R_COUNT - 1) % R_COUNT;
        else if (ks == XK_Return) click(100 + sel);
        return;
    }
    if (ks == XK_F2) { Action a = { .kind = ACT_SETTINGS }; run_action(&a); return; }
    if (ks == XK_Return || ks == XK_KP_Enter) submit();
    else if (ks == XK_Escape) {
        if (*input) input[0] = 0;
        else if (voice_talking()) { voice_hush(); voiced = sizeof answer; }
        else { cancel_job(); answer[0] = 0; heard_line[0] = 0; face_set(EMO_NEUTRAL); }
    } else if (ks == XK_BackSpace) { if (ctrl) input[0] = 0; else backspace(input); }
    else if (ks == XK_Up) scroll++;
    else if (ks == XK_Down) { if (scroll) scroll--; }
    else if (!ctrl && n > 0 && (unsigned char)buf[0] >= 0x20 && buf[0] != 0x7F) {
        if (!*input && !waiting_job) { answer[0] = 0; heard_line[0] = 0; voice_hush(); face_set(EMO_NEUTRAL); }
        append(input, sizeof input, buf, n);
    }
}

static void paste(void) {
    Atom type;
    int fmt;
    unsigned long n, rest;
    unsigned char *data = NULL;
    if (XGetWindowProperty(dpy, win, a_prop, 0, 1024, True, a_utf8, &type, &fmt, &n, &rest, &data) != Success || !data)
        return;
    if (fmt == 8) {
        if (screen == SCR_SETTINGS && editing) append(field(sel), field_size(sel), (char *)data, (int)n);
        else if (screen == SCR_FACE) {
            if (!*input && !waiting_job) answer[0] = 0;
            append(input, sizeof input, (char *)data, (int)n);
        }
    }
    XFree(data);
}

static void on_signal(int s) { (void)s; quit = 1; }

/* Terminal diagnosis: level, what was understood, whether the wake word matched. */
static int mic_test(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    cfg_load();
    cfg.voice = 1;
    if (!voice_ready()) { puts("Sprache ist noch nicht eingerichtet: in Yuki F2 → Sprache: An → Speichern → Weiter."); return 1; }
    curl_global_init(CURL_GLOBAL_DEFAULT);
    mkdirs(data_dir());
    printf("Mikrofon: ");
    fflush(stdout);
    if (system("pactl get-default-source")) puts("unbekannt");
    voice_debug = 1;
    if (voice_start()) { puts("Spracherkennung startet nicht."); return 1; }
    printf("Sag „%s, wie spät ist es?“. Beenden mit Strg+C.\n", cfg.wake);
    char t[1024];
    while (!quit) {
        if (voice_poll(t, sizeof t))
            printf("Wakeword %s\n", wake_find(t, cfg.wake) ? "ERKANNT" : "nicht erkannt");
        if (!voice_active()) { puts("\nKeine Aufnahme möglich (parec). Siehe: pactl list short sources"); break; }
        usleep(50000);
    }
    voice_stop();
    return 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--mic-test")) {
        signal(SIGINT, on_signal);
        return mic_test();
    }
    if (argc > 1) {
        int v = !strcmp(argv[1], "--version");
        puts(v ? "snowfox-yuki 1.2.0" : "usage: snowfox yuki [--version|--mic-test]\n  Offline AI companion. F2 settings, F4 talk, F11 fullscreen, Ctrl+Q quit.");
        return 0;
    }
    setlocale(LC_ALL, "");
    srand(time(NULL));
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGHUP, on_signal);

    mkdirs(data_dir());
    char lock[1200];
    snprintf(lock, sizeof lock, "%s/lock", data_dir());
    int lfd = open(lock, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lfd >= 0 && flock(lfd, LOCK_EX | LOCK_NB)) { fputs("Yuki läuft bereits.\n", stderr); return 1; }

    curl_global_init(CURL_GLOBAL_DEFAULT);
    cfg_load();

    dpy = XOpenDisplay(NULL);
    if (!dpy) { fputs("snowfox-yuki: no X display\n", stderr); return 1; }
    fcntl(ConnectionNumber(dpy), F_SETFD, FD_CLOEXEC);
    int scr = DefaultScreen(dpy);
    win = XCreateSimpleWindow(dpy, RootWindow(dpy, scr), 0, 0, W, H, 0, 0, BlackPixel(dpy, scr));
    XStoreName(dpy, win, "Yuki");
    XClassHint ch = { "snowfox-yuki", "SnowFoxYuki" };
    XSetClassHint(dpy, win, &ch);
    /* dialog type: i3 opens it floating without any config change */
    Atom type = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE", False);
    Atom dialog = XInternAtom(dpy, "_NET_WM_WINDOW_TYPE_DIALOG", False);
    XChangeProperty(dpy, win, type, XA_ATOM, 32, PropModeReplace, (unsigned char *)&dialog, 1);
    XSizeHints sh = { .flags = PMinSize, .min_width = 640, .min_height = 480 };
    XSetWMNormalHints(dpy, win, &sh);
    wm_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
    XSetWMProtocols(dpy, win, &wm_delete, 1);
    a_clip = XInternAtom(dpy, "CLIPBOARD", False);
    a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
    a_prop = XInternAtom(dpy, "YUKI_PASTE", False);
    a_state = XInternAtom(dpy, "_NET_WM_STATE", False);
    a_full = XInternAtom(dpy, "_NET_WM_STATE_FULLSCREEN", False);
    XSelectInput(dpy, win, ExposureMask | KeyPressMask | ButtonPressMask | PointerMotionMask |
                           StructureNotifyMask | FocusChangeMask);
    XSetLocaleModifiers("");
    XIM im = XOpenIM(dpy, NULL, NULL, NULL);
    if (!im) { XSetLocaleModifiers("@im=none"); im = XOpenIM(dpy, NULL, NULL, NULL); }
    if (im) xic = XCreateIC(im, XNInputStyle, XIMPreeditNothing | XIMStatusNothing,
                            XNClientWindow, win, XNFocusWindow, win, NULL);
    XMapWindow(dpy, win);

    cairo_surface_t *xs = cairo_xlib_surface_create(dpy, win, DefaultVisual(dpy, scr), W, H);
    now_s = mono();
    last_input = now_s;
    hint_until = now_s + 14;
    start_backend();
    saved_api = cfg.use_api;
    saved_model = cfg.model;
    saved_voice = cfg.voice;
    saved_stt = cfg.stt;
    saved_tts = cfg.tts;

    double prev = now_s;
    int prev_screen = screen;
    while (!quit) {
        while (XPending(dpy)) {
            XEvent e;
            XNextEvent(dpy, &e);
            if (XFilterEvent(&e, None)) continue;
            if (e.type == KeyPress) key(&e.xkey);
            else if (e.type == ButtonPress && e.xbutton.button == 1) {
                last_input = now_s;
                for (int i = 0; i < nhits; i++)
                    if (e.xbutton.x >= hits[i].x && e.xbutton.x <= hits[i].x + hits[i].w &&
                        e.xbutton.y >= hits[i].y && e.xbutton.y <= hits[i].y + hits[i].h) { click(hits[i].id); break; }
                if (screen == SCR_FACE && awake) face_blink();
            } else if (e.type == ButtonPress && e.xbutton.button == 4) scroll++;
            else if (e.type == ButtonPress && e.xbutton.button == 5) { if (scroll) scroll--; }
            else if (e.type == MotionNotify) { hover_x = e.xmotion.x; hover_y = e.xmotion.y; }
            else if (e.type == ConfigureNotify) {
                W = e.xconfigure.width; H = e.xconfigure.height;
                cairo_xlib_surface_set_size(xs, W, H);
            } else if (e.type == FocusIn && xic) XSetICFocus(xic);
            else if (e.type == SelectionNotify && e.xselection.property) paste();
            else if (e.type == ClientMessage && (Atom)e.xclient.data.l[0] == wm_delete) quit = 1;
        }
        now_s = mono();
        double dt = now_s - prev;
        prev = now_s;
        if (screen == SCR_SETTINGS && prev_screen == SCR_FACE) { saved_api = cfg.use_api; saved_model = cfg.model; saved_voice = cfg.voice; saved_stt = cfg.stt; saved_tts = cfg.tts; }
        prev_screen = screen;

        if (loading && now_s > health_at) {
            health_at = now_s + 0.5;
            if (server_healthy()) wake_up();
            else if (!server_alive() || now_s - load_since > 180) {
                server_stop();
                wake_up();
                speak("Mein Modell lässt sich nicht laden. Details stehen in server.log. F2: anderes Modell wählen.", EMO_SAD);
            }
        }
        pthread_mutex_lock(&setup.lock);
        int finished = setup.done && !setup.failed;
        if (finished) setup.done = 0;
        pthread_mutex_unlock(&setup.lock);
        if (finished) {
            if (screen == SCR_SETUP) screen = SCR_FACE;
            start_backend();
        }
        poll_job();
        char note[256];
        if (screen == SCR_FACE && !waiting_job && actions_poll(note, sizeof note)) speak(note, EMO_SURPRISED);

        if (resubmit && !waiting_job) { resubmit = 0; submit(); }

        char said[1024];
        if (voice_poll(said, sizeof said)) on_heard(said);
        feed_voice();
        /* after a question, the next sentence needs no wake word */
        int talking = voice_talking();
        size_t al = strlen(answer);
        if (was_talking && !talking && al && answer[al - 1] == '?') listen_until = now_s + 10;
        was_talking = talking;
        if (talking) last_input = now_s;

        if (shown < strlen(answer)) shown += dt * 32;          /* typewriter */
        if (awake && !*input && !waiting_job && !music_playing() && now_s - last_input > 180)
            face_set(EMO_SLEEP);

        cairo_surface_t *back = cairo_surface_create_similar(xs, CAIRO_CONTENT_COLOR, W, H);
        cairo_t *cr = cairo_create(back);
        cairo_set_source_rgb(cr, 0, 0, 0);
        cairo_paint(cr);
        nhits = 0;
        if (screen == SCR_SETUP) draw_setup(cr);
        else if (screen == SCR_SETTINGS) draw_settings(cr);
        else draw_face(cr, dt > 0.1 ? 0.1 : dt);
        cairo_destroy(cr);
        cr = cairo_create(xs);
        cairo_set_source_surface(cr, back, 0, 0);
        cairo_paint(cr);
        cairo_destroy(cr);
        cairo_surface_destroy(back);
        XFlush(dpy);

        struct pollfd pf = { ConnectionNumber(dpy), POLLIN, 0 };
        if (!XPending(dpy)) poll(&pf, 1, 33);
    }
    cancel_job();
    atomic_store(&setup.cancel, 1);
    voice_stop();
    actions_shutdown();
    server_stop();
    cairo_surface_destroy(xs);
    XCloseDisplay(dpy);
    return 0;
}
