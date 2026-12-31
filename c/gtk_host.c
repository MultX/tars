#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "tinyasr.h"

#define SAMPLE_RATE 16000
#define CHUNK_SAMPLES 1600 /* 100 ms */
#define CHUNK_BYTES (CHUNK_SAMPLES * 2)
#define WAVE_BARS 52
#define HUD_BARS 13
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static long current_rss_kb(void) {
    FILE *f = fopen("/proc/self/status", "r");
    if (!f) return 0;
    char line[256];
    long kb = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            sscanf(line + 6, "%ld", &kb);
            break;
        }
    }
    fclose(f);
    return kb;
}

static int count_words(const char *s) {
    if (!s) return 0;
    int count = 0;
    bool in_word = false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (isspace(*p)) in_word = false;
        else if (!in_word) { in_word = true; count++; }
    }
    return count;
}

static void get_socket_path(char *buf, size_t sz) {
    const char *rt = getenv("XDG_RUNTIME_DIR");
    snprintf(buf, sz, "%s/tars.sock", (rt && rt[0]) ? rt : "/tmp");
}

static char *json_escape_str(const char *s) {
    if (!s) return g_strdup("");
    GString *out = g_string_new("");
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        switch (*p) {
            case '"':  g_string_append(out, "\\\""); break;
            case '\\': g_string_append(out, "\\\\"); break;
            case '\n': g_string_append(out, "\\n"); break;
            case '\r': g_string_append(out, "\\r"); break;
            case '\t': g_string_append(out, "\\t"); break;
            default:
                if (*p < 0x20) g_string_append_printf(out, "\\u%04x", *p);
                else g_string_append_c(out, (char)*p);
        }
    }
    return g_string_free(out, FALSE);
}

/* ==================== Minimal JSON Field Parsers ==================== */

static char *json_extract_string_field(const char *obj, const char *end, const char *key) {
    char needle[96];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = obj;
    while (p && p < end) {
        p = strstr(p, needle);
        if (!p || p >= end) return NULL;
        p += strlen(needle);
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p < end && *p == ':') {
            p++;
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            if (p < end && *p == '"') {
                p++;
                GString *out = g_string_new("");
                while (p < end && *p && *p != '"') {
                    if (*p == '\\' && p + 1 < end) {
                        p++;
                        switch (*p) {
                            case 'n': g_string_append_c(out, '\n'); break;
                            case 't': g_string_append_c(out, '\t'); break;
                            case 'r': g_string_append_c(out, '\r'); break;
                            case '\\': g_string_append_c(out, '\\'); break;
                            case '"': g_string_append_c(out, '"'); break;
                            case '/': g_string_append_c(out, '/'); break;
                            case 'u':
                                if (p + 4 < end) {
                                    char hex[5] = { p[1], p[2], p[3], p[4], 0 };
                                    gunichar ch = (gunichar)strtoul(hex, NULL, 16);
                                    g_string_append_unichar(out, ch);
                                    p += 4;
                                }
                                break;
                            default: g_string_append_c(out, *p); break;
                        }
                    } else {
                        g_string_append_c(out, *p);
                    }
                    p++;
                }
                return g_string_free(out, FALSE);
            }
            return NULL;
        }
    }
    return NULL;
}

static bool json_extract_int_field(const char *obj, const char *end, const char *key, int *out_val) {
    char needle[96];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = obj;
    while (p && p < end) {
        p = strstr(p, needle);
        if (!p || p >= end) return false;
        p += strlen(needle);
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p < end && *p == ':') {
            p++;
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            if (p < end && (*p == '-' || isdigit((unsigned char)*p))) {
                *out_val = (int)strtol(p, NULL, 10);
                return true;
            }
            return false;
        }
    }
    return false;
}

static bool json_extract_double_field(const char *obj, const char *end, const char *key, double *out_val) {
    char needle[96];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = obj;
    while (p && p < end) {
        p = strstr(p, needle);
        if (!p || p >= end) return false;
        p += strlen(needle);
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p < end && *p == ':') {
            p++;
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            if (p < end && (*p == '-' || isdigit((unsigned char)*p))) {
                *out_val = g_ascii_strtod(p, NULL);
                return true;
            }
            return false;
        }
    }
    return false;
}

static bool json_extract_bool_field(const char *obj, const char *end, const char *key, bool *out_val) {
    char needle[96];
    snprintf(needle, sizeof(needle), "\"%s\"", key);
    const char *p = obj;
    while (p && p < end) {
        p = strstr(p, needle);
        if (!p || p >= end) return false;
        p += strlen(needle);
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
        if (p < end && *p == ':') {
            p++;
            while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r')) p++;
            if (p + 4 <= end && strncmp(p, "true", 4) == 0) { *out_val = true; return true; }
            if (p + 5 <= end && strncmp(p, "false", 5) == 0) { *out_val = false; return true; }
            return false;
        }
    }
    return false;
}

/* ==================== Native IPC Client ==================== */

static int ipc_roundtrip_once(const char *sock_path, const char *cmd, char *reply_buf, size_t reply_sz) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    struct timeval tv = { .tv_sec = 5, .tv_usec = 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", sock_path);
    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }
    ssize_t w = write(fd, cmd, strlen(cmd));
    (void)w;
    shutdown(fd, SHUT_WR);
    size_t got = 0;
    while (got + 1 < reply_sz) {
        ssize_t r = read(fd, reply_buf + got, reply_sz - 1 - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    reply_buf[got] = '\0';
    close(fd);
    return got > 0 ? 0 : -1;
}

int tars_ipc_send(const char *cmd, int auto_start) {
    char sock_path[256];
    get_socket_path(sock_path, sizeof(sock_path));
    char reply[8192];
    if (ipc_roundtrip_once(sock_path, cmd, reply, sizeof(reply)) == 0) {
        fputs(reply, stdout);
        if (reply[0] && reply[strlen(reply) - 1] != '\n') fputc('\n', stdout);
        fflush(stdout);
        return 0;
    }
    if (!auto_start) {
        if (strcmp(cmd, "status") == 0) {
            printf("{\"ok\":false,\"running\":false,\"backend\":\"blood\"}\n");
            fflush(stdout);
        }
        return 1;
    }

    char exe[1024];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return 1;
    exe[n] = '\0';

    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            dup2(dn, STDIN_FILENO);
            dup2(dn, STDOUT_FILENO);
            dup2(dn, STDERR_FILENO);
            if (dn > 2) close(dn);
        }
        char *argv[] = { exe, "--hidden", NULL };
        execv(exe, argv);
        _exit(127);
    }
    if (pid < 0) return 1;

    for (int i = 0; i < 240; i++) {
        usleep(25000);
        if (ipc_roundtrip_once(sock_path, cmd, reply, sizeof(reply)) == 0) {
            fputs(reply, stdout);
            if (reply[0] && reply[strlen(reply) - 1] != '\n') fputc('\n', stdout);
            fflush(stdout);
            return 0;
        }
    }
    fprintf(stderr, "tars: daemon did not respond in time\n");
    return 1;
}

/* ==================== Native Chime WAV Synthesizer ==================== */

static void write_chime_wav(const char *path, const double *freqs, const double *durs, int count, double amp) {
    const uint32_t sr = 24000;
    uint32_t total_samples = 0;
    for (int i = 0; i < count; i++) total_samples += (uint32_t)(durs[i] * sr);
    uint32_t data_bytes = total_samples * 2;
    uint32_t riff_size = 36 + data_bytes;

    FILE *f = fopen(path, "wb");
    if (!f) return;

    uint8_t hdr[44];
    memcpy(hdr + 0, "RIFF", 4);
    memcpy(hdr + 4, &riff_size, 4);
    memcpy(hdr + 8, "WAVEfmt ", 8);
    uint32_t fmt_sz = 16; uint16_t pcm = 1; uint16_t ch = 1;
    uint32_t byte_rate = sr * 2; uint16_t block_align = 2; uint16_t bps = 16;
    memcpy(hdr + 16, &fmt_sz, 4);
    memcpy(hdr + 20, &pcm, 2);
    memcpy(hdr + 22, &ch, 2);
    memcpy(hdr + 24, &sr, 4);
    memcpy(hdr + 28, &byte_rate, 4);
    memcpy(hdr + 32, &block_align, 2);
    memcpy(hdr + 34, &bps, 2);
    memcpy(hdr + 36, "data", 4);
    memcpy(hdr + 40, &data_bytes, 4);
    fwrite(hdr, 1, 44, f);

    int16_t *samples = malloc(data_bytes);
    if (samples) {
        uint32_t idx = 0;
        for (int n = 0; n < count; n++) {
            uint32_t len = (uint32_t)(durs[n] * sr);
            double f0 = freqs[n];
            for (uint32_t i = 0; i < len && idx < total_samples; i++) {
                double t = (double)i / (double)sr;
                double env = sin(M_PI * (double)i / (double)len);
                double attack = (i < sr / 200) ? ((double)i / (sr / 200.0)) : 1.0;
                double v = (f0 > 1.0)
                    ? (0.78 * sin(2.0 * M_PI * f0 * t) + 0.22 * sin(4.0 * M_PI * f0 * t)) * env * attack * amp
                    : 0.0;
                if (v > 0.99) v = 0.99;
                if (v < -0.99) v = -0.99;
                samples[idx++] = (int16_t)(v * 32767.0);
            }
        }
        fwrite(samples, 2, total_samples, f);
        free(samples);
    }
    fclose(f);
}

static char *ensure_chime_dir(void) {
    const char *xdg = g_getenv("XDG_CACHE_HOME");
    char *dir = (xdg && xdg[0])
        ? g_build_filename(xdg, "tars", "sounds", NULL)
        : g_build_filename(g_get_home_dir(), ".cache", "tars", "sounds", NULL);
    g_mkdir_with_parents(dir, 0755);

    char *p_start = g_build_filename(dir, "start.wav", NULL);
    char *p_stop = g_build_filename(dir, "stop.wav", NULL);
    char *p_cancel = g_build_filename(dir, "cancel.wav", NULL);

    if (!g_file_test(p_start, G_FILE_TEST_IS_REGULAR)) {
        const double f[] = { 659.25, 880.0 };
        const double d[] = { 0.055, 0.085 };
        write_chime_wav(p_start, f, d, 2, 0.32);
    }
    if (!g_file_test(p_stop, G_FILE_TEST_IS_REGULAR)) {
        const double f[] = { 783.99, 587.33 };
        const double d[] = { 0.055, 0.09 };
        write_chime_wav(p_stop, f, d, 2, 0.28);
    }
    if (!g_file_test(p_cancel, G_FILE_TEST_IS_REGULAR)) {
        const double f[] = { 392.0, 0.0, 311.13 };
        const double d[] = { 0.05, 0.025, 0.085 };
        write_chime_wav(p_cancel, f, d, 3, 0.28);
    }

    g_free(p_start); g_free(p_stop); g_free(p_cancel);
    return dir;
}

/* ==================== TinyASR Event Parser ==================== */

static void append_words_array(GString *dst, const char *start, const char *end, bool has_prefix) {
    const char *p = start;
    bool first = true;
    while (p < end) {
        const char *obj = strchr(p, '{');
        if (!obj || obj >= end) break;
        const char *obj_end = strchr(obj, '}');
        if (!obj_end || obj_end > end) break;
        char *text = json_extract_string_field(obj, obj_end, "text");
        const char *jt = strstr(obj, "\"join\":true");
        bool join = (jt != NULL && jt < obj_end);
        if (text) {
            if ((!first || has_prefix) && !join) g_string_append_c(dst, ' ');
            g_string_append(dst, text);
            g_free(text);
            first = false;
        }
        p = obj_end + 1;
    }
}

static bool apply_tinyasr_events(const char *json, GString *committed, GString *draft, char *lang_buf, size_t lang_sz) {
    if (!json || json[0] != '[') return false;
    bool changed = false;
    const char *p = json + 1;
    while (*p) {
        while (*p && *p != '{') p++;
        if (!*p) break;
        int depth = 0;
        bool in_str = false;
        const char *q = p;
        while (*q) {
            if (*q == '\\' && in_str && q[1]) { q += 2; continue; }
            if (*q == '"') in_str = !in_str;
            else if (!in_str) {
                if (*q == '{') depth++;
                else if (*q == '}') { depth--; if (depth == 0) break; }
            }
            q++;
        }
        if (depth != 0) break;
        const char *ev_end = q + 1;
        char *ev_type = json_extract_string_field(p, ev_end, "type");
        if (ev_type) {
            if (strcmp(ev_type, "language") == 0) {
                char *lg = json_extract_string_field(p, ev_end, "lang");
                if (lg) { g_strlcpy(lang_buf, lg, lang_sz); g_free(lg); changed = true; }
            } else if (strcmp(ev_type, "commit") == 0 || strcmp(ev_type, "replace") == 0) {
                if (strcmp(ev_type, "replace") == 0) g_string_truncate(committed, 0);
                const char *w = strstr(p, "\"words\":[");
                if (w && w < ev_end) {
                    const char *arr_end = strchr(w + 9, ']');
                    if (arr_end && arr_end < ev_end) {
                        append_words_array(committed, w + 9, arr_end, committed->len > 0);
                        g_string_truncate(draft, 0);
                        changed = true;
                    }
                }
            } else if (strcmp(ev_type, "partial") == 0) {
                g_string_truncate(draft, 0);
                const char *op = strstr(p, "\"open\":[");
                if (op && op < ev_end) {
                    const char *op_end = strchr(op + 8, ']');
                    if (op_end && op_end < ev_end) append_words_array(draft, op + 8, op_end, committed->len > 0);
                }
                const char *tl = strstr(p, "\"tail\":[");
                if (tl && tl < ev_end) {
                    const char *tl_end = strchr(tl + 8, ']');
                    if (tl_end && tl_end < ev_end) append_words_array(draft, tl + 8, tl_end, committed->len > 0 || draft->len > 0);
                }
                changed = true;
            }
            g_free(ev_type);
        }
        p = ev_end;
    }
    return changed;
}

/* ==================== WAV Benchmark Entrypoint ==================== */

int tars_host_bench_wav(const char *model_path, const char *vad_path, const char *wav_path, const char *language, uint32_t threads) {
    char err[512] = {0};
    double t0 = now_sec();
    tinyasr_models *m = tinyasr_load_file(model_path, vad_path, err, sizeof(err));
    double load_ms = (now_sec() - t0) * 1000.0;
    if (!m) { fprintf(stderr, "tinyasr_load_file failed: %s\n", err); return 1; }
    tinyasr_set_threads(m, threads > 0 ? threads : 4);

    FILE *wf = fopen(wav_path, "rb");
    if (!wf) { fprintf(stderr, "cannot open wav: %s\n", wav_path); tinyasr_free(m); return 1; }
    uint8_t hdr[12];
    if (fread(hdr, 1, 12, wf) != 12 || memcmp(hdr, "RIFF", 4) != 0) {
        fclose(wf); tinyasr_free(m); fprintf(stderr, "invalid wav header\n"); return 1;
    }
    uint32_t data_len = 0;
    while (1) {
        uint8_t ch[8];
        if (fread(ch, 1, 8, wf) != 8) break;
        uint32_t sz = (uint32_t)ch[4] | ((uint32_t)ch[5] << 8) | ((uint32_t)ch[6] << 16) | ((uint32_t)ch[7] << 24);
        if (memcmp(ch, "data", 4) == 0) { data_len = sz; break; }
        fseek(wf, sz, SEEK_CUR);
    }
    size_t n_samples = data_len / 2;
    int16_t *pcm16 = malloc(n_samples * sizeof(int16_t));
    float *pcmf = malloc(n_samples * sizeof(float));
    if (!pcm16 || !pcmf || fread(pcm16, 2, n_samples, wf) != n_samples) {
        free(pcm16); free(pcmf); fclose(wf); tinyasr_free(m);
        fprintf(stderr, "failed reading wav samples\n"); return 1;
    }
    fclose(wf);
    for (size_t i = 0; i < n_samples; i++) pcmf[i] = (float)pcm16[i] / 32768.0f;
    free(pcm16);

    const char *langs_arg = (language && language[0] && strcmp(language, "auto") != 0) ? language : NULL;
    double ts0 = now_sec();
    tinyasr_file *tf = tinyasr_file_new(m, langs_arg, 0);
    GString *text = g_string_new("");
    for (size_t off = 0; off < n_samples; off += SAMPLE_RATE) {
        size_t chunk = (n_samples - off > SAMPLE_RATE) ? SAMPLE_RATE : (n_samples - off);
        tinyasr_file_push(tf, pcmf + off, chunk);
        const char *piece;
        while ((piece = tinyasr_file_next(tf)) != NULL) {
            append_words_array(text, piece, piece + strlen(piece), text->len > 0);
        }
    }
    tinyasr_file_finish(tf);
    const char *piece;
    while ((piece = tinyasr_file_next(tf)) != NULL) {
        append_words_array(text, piece, piece + strlen(piece), text->len > 0);
    }
    double transcribe_ms = (now_sec() - ts0) * 1000.0;
    const char *det_lang = tinyasr_file_lang(tf);
    char lang_copy[32];
    g_strlcpy(lang_copy, det_lang ? det_lang : "", sizeof(lang_copy));

    long rss_kb = current_rss_kb();
    tinyasr_file_free(tf); free(pcmf); tinyasr_free(m);

    char *escaped = json_escape_str(text->str);
    printf("{\"backend\":\"blood\",\"load_ms\":%.1f,\"transcribe_ms\":%.1f,\"audio_s\":%.2f,\"rss_kb\":%ld,\"language\":\"%s\",\"text\":\"%s\"}\n",
           load_ms, transcribe_ms, (double)n_samples / SAMPLE_RATE, rss_kb, lang_copy, escaped);
    g_free(escaped);
    g_string_free(text, TRUE);
    return 0;
}

/* ==================== App Data Structures ==================== */

typedef enum {
    STATE_NO_MODEL = 0,
    STATE_LOADING,
    STATE_IDLE,
    STATE_RECORDING,
    STATE_STOPPING
} AppState;

typedef struct {
    char *stamp;
    char *lang;
    double duration_s;
    char *text;
} HistItem;

typedef struct {
    char *name;
    char *description;
} MicDevice;

typedef struct {
    char *remote_path; /* e.g. models/en-es-it-pt.tzf.gz */
    char *local_name;  /* e.g. en-es-it-pt.tzf */
    char *desc;        /* e.g. English, Spanish, Italian, Portuguese */
    gint64 size_bytes;
    double size_mb;
    int kind;          /* 0=tzf, 1=tpar, 2=onnx */
} CatalogItem;

typedef struct {
    char *model_path;
    char *para_path;
    char *vad_path;
    char *language;
    char *start_lang;
    int threads;
    int beam;
    bool low_cpu;
    char *context_title;
    char *context_desc;
    int context_score; /* tenths, 5..40 => 0.5..4.0 */
    char *mic_source;
    bool sound_enabled;
    int sound_volume;  /* 10..100 */
    bool hud_enabled;
    char *hud_position;
    int hud_margin;    /* 8..96 */
    bool hud_show_text;
    int hud_hide_ms;   /* 250..3000 */
    bool auto_paste;
    bool auto_copy;
    bool trailing_space;
    bool start_hidden;
    bool autostart;
    int max_history;
} Cfg;

static const int THREAD_PRESETS[] = { 1, 2, 4, 6, 8 };
#define THREAD_PRESET_COUNT 5
static const int BEAM_PRESETS[] = { 1, 4, 8 };
static const char *BEAM_LABELS[] = { "Fast", "Balanced", "Accurate" };
#define BEAM_PRESET_COUNT 3

static const char *HUD_POS_IDS[] = {
    "top-left", "top-center", "top-right",
    "bottom-left", "bottom-center", "bottom-right"
};
static const char *HUD_POS_GLYPHS[] = { "↖", "↑", "↗", "↙", "↓", "↘" };
#define HUD_POS_COUNT 6

typedef struct App App;

struct App {
    GtkApplication *gapp;
    GtkWidget *main_win;
    GtkWidget *stack;

    /* Sidebar + Topbar widgets */
    GtkWidget *nav_btns[4];
    GtkWidget *nav_icons[4];
    GtkWidget *nav_hist_pill;
    GtkWidget *page_title_label;
    GtkWidget *brand_dot;
    GtkWidget *sb_model_label;
    GtkWidget *sb_spec_label;
    GtkWidget *sb_state_label;
    GtkWidget *sb_rss_label;

    /* Dictate view widgets */
    GtkWidget *wave_card;
    GtkWidget *wave_area;
    double wave_levels[WAVE_BARS];
    double wave_disp[WAVE_BARS];
    double wave_rgb[3];
    GtkWidget *wave_db_label;
    GtkWidget *timer_label;
    GtkWidget *lang_badge;
    GtkWidget *mic_badge;
    GtkWidget *rec_btn;
    GtkWidget *cancel_btn;
    GtkWidget *quick_lang_dd;
    GtkWidget *text_view;
    GtkTextBuffer *text_buf;
    GtkTextTag *draft_tag;
    GtkWidget *dictate_empty;
    GtkWidget *meta_label;
    GtkWidget *counts_label;

    /* History view widgets */
    GtkWidget *hist_search;
    GtkWidget *hist_count_label;
    GtkWidget *hist_stack;
    GtkWidget *hist_empty_title;
    GtkWidget *hist_list;

    /* File transcription view widgets */
    GtkWidget *file_path_label;
    GtkWidget *file_ctx_label;
    GtkWidget *file_run_btn;
    GtkWidget *file_cancel_btn;
    GtkWidget *file_progress;
    GtkWidget *file_meta_label;
    GtkWidget *file_text_view;
    GtkTextBuffer *file_text_buf;
    GtkWidget *file_empty;
    char *selected_media_path;
    volatile int file_cancel_flag;
    bool file_running;
    volatile pid_t ffmpeg_pid;

    /* Settings view widgets */
    GtkWidget *set_model_dd;
    GtkWidget *set_model_info;
    GtkWidget *set_para_dd;
    GtkWidget *set_vad_dd;
    GtkWidget *set_thread_btns[THREAD_PRESET_COUNT];
    GtkWidget *set_beam_btns[BEAM_PRESET_COUNT];
    GtkWidget *set_low_cpu_sw;
    GtkWidget *set_lang_subtitle;
    GtkWidget *set_lang_flow;
    GtkWidget *set_ctx_title;
    GtkWidget *set_mic_dd;
    GtkWidget *set_sound_sw;
    GtkWidget *set_vol_scale;
    GtkWidget *set_vol_val;
    GtkWidget *set_hud_sw;
    GtkWidget *set_hud_pos_btns[HUD_POS_COUNT];
    GtkWidget *set_hud_text_sw;
    GtkWidget *set_paste_sw;
    GtkWidget *set_copy_sw;
    GtkWidget *set_space_sw;
    GtkWidget *set_hidden_sw;
    GtkWidget *set_autostart_sw;

    /* Model Catalog Dialog */
    GtkWidget *catalog_win;
    GtkWidget *catalog_search;
    GtkWidget *catalog_list;
    GtkWidget *catalog_prog_box;
    GtkWidget *catalog_prog;
    GtkWidget *catalog_cancel_btn;
    GtkWidget *catalog_status;
    GPtrArray *catalog_items;
    bool catalog_busy;
    volatile int catalog_cancel;
    volatile pid_t dl_pid;
    volatile int dl_stage; /* 0=downloading, 1=extracting */
    guint dl_poll_id;
    char *dl_part_path;
    char *dl_local_name;
    gint64 dl_total_bytes;

    /* HUD Pill */
    GtkWidget *hud_win;
    GtkWidget *hud_pill;
    GtkWidget *hud_dot;
    GtkWidget *hud_bars;
    GtkWidget *hud_timer;
    GtkWidget *hud_lang;
    GtkWidget *hud_text;
    double hud_levels[HUD_BARS];
    double hud_disp[HUD_BARS];
    double hud_rgb[3];
    int hud_mode; /* 0=rec, 1=stopping, 2=done, 3=preview */
    guint hud_hide_id;
    bool hud_layer_ok;
    double anim_phase;
    guint anim_timer_id;

    /* Runtime state */
    Cfg cfg;
    AppState state;
    char *settings_path;
    char *history_path;
    char *default_vad_path;
    char *assets_dir;
    char *chime_dir;
    bool force_hidden;
    double load_ms;
    uint32_t chunk_ms;
    double model_mb;
    char *last_text;
    GPtrArray *discovered_models;
    GPtrArray *discovered_paras;
    GPtrArray *discovered_vads;
    GPtrArray *model_langs;
    GPtrArray *mics;
    GPtrArray *history;
    bool syncing_ui;

    /* TinyASR & Recording */
    pthread_mutex_t model_mu;
    tinyasr_models *models;
    volatile int stop_flag;
    volatile int cancel_flag;
    volatile pid_t parecord_pid;
    bool rec_thread_running;

    /* IPC */
    int ipc_fd;
    char sock_path[256];

    /* GDBus SNI + DBusMenu */
    GDBusConnection *bus;
    guint sni_reg_id;
    guint menu_reg_id;
    guint menu_rev;
    guint stats_timer_id;
};

/* ==================== Obsidian Carbon CSS (Design Spec) ==================== */

static const char *APP_CSS =
    "window.main-win { background-color: #0c0e13; color: #e8ecf5; }\n"

    /* Sidebar */
    ".sidebar { background-color: #101218; border-right: 1px solid #1a1e29; }\n"
    ".brand-title { font-size: 14px; font-weight: 800; color: #f2f5fc; letter-spacing: 2.0px; }\n"
    ".brand-sub { font-size: 10px; font-weight: 600; color: #545c72; letter-spacing: 0.4px; }\n"

    ".nav-btn { background-image: none; background-color: transparent; color: #8b93a9; border: 1px solid transparent; border-radius: 7px; padding: 7px 10px; font-size: 12.5px; font-weight: 500; }\n"
    ".nav-btn:hover { background-color: rgba(255, 255, 255, 0.035); color: #dce1f2; }\n"
    ".nav-btn-active { background-color: #181c28; color: #f2f5fc; border-color: #252c3f; font-weight: 600; }\n"
    ".nav-pill { background-color: #1c202d; color: #7e879f; border-radius: 99px; padding: 1px 6px; font-size: 10px; font-family: monospace; }\n"
    ".nav-kbd { color: #434a5e; font-family: monospace; font-size: 10px; }\n"

    ".engine-tile { background-image: none; background-color: #131620; border: 1px solid #1d212e; border-radius: 9px; padding: 10px 11px; }\n"
    ".engine-tile:hover { background-color: #171b27; border-color: #2a3146; }\n"
    ".engine-name { font-size: 11.5px; font-weight: 600; color: #dbe0f2; }\n"
    ".engine-meta { font-family: monospace; font-size: 10.5px; color: #677089; }\n"

    /* Top drag bar */
    ".topbar { background-color: #0c0e13; border-bottom: 1px solid #181c26; padding: 0 14px 0 20px; min-height: 42px; }\n"
    ".page-title { font-size: 13px; font-weight: 600; color: #e2e6f2; }\n"
    ".kbd-chip { background-color: #13161e; color: #6e7791; border: 1px solid #1f2432; border-radius: 5px; padding: 2px 8px; font-family: monospace; font-size: 10.5px; }\n"
    ".win-btn { background-image: none; background-color: transparent; border: none; border-radius: 6px; padding: 5px; min-width: 26px; min-height: 26px; }\n"
    ".win-btn:hover { background-color: #1a1e2a; }\n"

    /* Surfaces & Cards */
    ".surface { background-color: #13161e; border: 1px solid #1d212d; border-radius: 11px; }\n"
    ".surface-rec { border-color: rgba(239, 95, 118, 0.50); }\n"
    ".section-hdr { font-size: 10px; font-weight: 700; color: #586077; letter-spacing: 1.2px; margin-top: 6px; }\n"
    ".row-title { font-size: 12.5px; font-weight: 500; color: #e2e6f0; }\n"
    ".muted { color: #626a82; font-size: 11px; }\n"
    ".mono { font-family: monospace; font-size: 11px; color: #828aa3; }\n"
    ".chip { background-color: #1a2032; color: #7fa8ff; border-radius: 5px; padding: 2px 7px; font-size: 10px; font-weight: 700; letter-spacing: 0.4px; }\n"
    ".chip-muted { background-color: #171a24; color: #7c849c; border-radius: 5px; padding: 2px 7px; font-size: 11px; }\n"
    ".empty-title { font-size: 13.5px; font-weight: 600; color: #6c748c; }\n"
    ".empty-sub { font-size: 11.5px; color: #4c5368; }\n"

    /* Buttons */
    ".primary-btn { background-image: none; background-color: #5b8cff; color: #090c14; border: none; border-radius: 7px; padding: 6px 16px; font-size: 12.5px; font-weight: 700; }\n"
    ".primary-btn:hover { background-color: #729dff; }\n"
    ".primary-btn:disabled { background-color: #1b1f2c; color: #50576b; }\n"
    ".primary-btn-rec { background-image: none; background-color: #ef5f76; color: #0e0a0c; }\n"
    ".primary-btn-rec:hover { background-color: #f6768b; }\n"

    ".ghost-btn { background-image: none; background-color: transparent; color: #959db4; border: 1px solid #222736; border-radius: 7px; padding: 5px 10px; font-size: 12px; font-weight: 500; }\n"
    ".ghost-btn:hover { background-color: #1a1f2c; color: #e8ecf5; border-color: #323950; }\n"
    ".ghost-btn:disabled { opacity: 0.4; }\n"
    ".btn-copied { color: #4cc38a; border-color: rgba(76, 195, 138, 0.45); background-color: rgba(76, 195, 138, 0.08); }\n"
    ".chip-btn { background-image: none; background-color: #1a2032; color: #7fa8ff; border: 1px solid transparent; border-radius: 5px; padding: 2px 8px; font-size: 10.5px; font-weight: 700; min-height: 20px; }\n"
    ".chip-btn:hover { border-color: #3a4c78; }\n"
    ".chip-btn-muted { background-image: none; background-color: #171a24; color: #7c849c; border: 1px solid transparent; border-radius: 5px; padding: 2px 8px; font-size: 11px; min-height: 20px; }\n"
    ".chip-btn-muted:hover { border-color: #2c3245; color: #c8d0e4; }\n"
    ".icon-btn { background-image: none; background-color: transparent; border: 1px solid #202534; border-radius: 7px; padding: 5px 7px; min-width: 28px; min-height: 28px; }\n"
    ".icon-btn:hover { background-color: #1a1f2c; border-color: #323950; }\n"
    ".icon-btn-subtle { background-image: none; background-color: transparent; border: 1px solid transparent; border-radius: 6px; padding: 4px 6px; min-width: 26px; min-height: 26px; }\n"
    ".icon-btn-subtle:hover { background-color: #1c2130; border-color: #272e42; }\n"
    ".icon-btn-danger { background-image: none; background-color: transparent; border: 1px solid transparent; border-radius: 6px; padding: 4px 6px; min-width: 26px; min-height: 26px; }\n"
    ".icon-btn-danger:hover { background-color: rgba(239, 95, 118, 0.14); border-color: rgba(239, 95, 118, 0.35); }\n"

    ".danger-btn { background-image: none; background-color: transparent; color: #e56b7f; border: 1px solid rgba(229, 107, 127, 0.28); border-radius: 7px; padding: 5px 10px; font-size: 12px; font-weight: 500; }\n"
    ".danger-btn:hover { background-color: rgba(229, 107, 127, 0.12); border-color: rgba(229, 107, 127, 0.5); }\n"

    /* Segmented Controls */
    ".seg-group { background-color: #0a0c10; border: 1px solid #1d212e; border-radius: 7px; padding: 2px; }\n"
    ".seg-btn { background-image: none; background-color: transparent; color: #747c94; border: 1px solid transparent; border-radius: 5px; padding: 3px 10px; font-size: 11.5px; font-weight: 600; min-height: 22px; }\n"
    ".seg-btn:hover { color: #d2d8ea; }\n"
    ".seg-btn-active { background-color: #1e2436; color: #7fa8ff; border-color: #2e3854; }\n"

    /* HUD 2x3 Screen Position Grid */
    ".hud-bezel { background-color: #0a0c10; border: 1px solid #222736; border-radius: 8px; padding: 4px; }\n"
    ".hud-cell { background-image: none; background-color: transparent; color: #50586e; border: 1px solid transparent; border-radius: 4px; padding: 2px 7px; font-size: 11px; min-width: 26px; min-height: 20px; }\n"
    ".hud-cell:hover { background-color: #171b26; color: #b8c0d9; }\n"
    ".hud-cell-active { background-color: #202942; color: #7fa8ff; border-color: #3a4c78; }\n"

    /* Custom Cairo Pill Toggle + Language Chips */
    ".pill-toggle { background-image: none; background-color: transparent; border: none; padding: 0; margin: 0; min-width: 38px; min-height: 22px; box-shadow: none; }\n"
    ".pill-toggle:hover { background-color: transparent; }\n"
    ".lang-chip { background-image: none; background-color: #0a0c10; color: #7a8299; border: 1px solid #202534; border-radius: 6px; padding: 3px 11px; font-size: 11.5px; font-weight: 600; min-height: 24px; }\n"
    ".lang-chip:hover { border-color: #363f59; color: #d8ddf0; }\n"
    ".lang-chip-active { background-color: #1c2640; color: #7fa8ff; border-color: #4668b8; }\n"

    /* Form Controls */
    "entry, searchentry { background-color: #0a0c10; color: #e8ecf5; border: 1px solid #202534; border-radius: 7px; padding: 5px 10px; font-size: 12px; min-height: 28px; }\n"
    "entry:focus, searchentry:focus { border-color: #5b8cff; }\n"
    "dropdown button { background-image: none; background-color: #0a0c10; color: #dbe0f2; border: 1px solid #202534; border-radius: 7px; padding: 4px 10px; font-size: 12px; min-height: 28px; }\n"
    "dropdown button:hover { border-color: #333b52; }\n"
    "scale trough { background-color: #1d212e; min-height: 3px; border-radius: 99px; }\n"
    "scale highlight { background-color: #5b8cff; border-radius: 99px; }\n"
    "scale slider { background-color: #eef2ff; border: none; border-radius: 99px; min-width: 12px; min-height: 12px; margin: -4px; padding: 0; }\n"

    /* Editor & Lists */
    "textview, textview text { background-color: #13161e; color: #edf0f8; font-size: 15px; }\n"
    ".editor-dock { border-top: 1px solid #1b1f2b; padding: 9px 14px; background-color: #10131a; border-bottom-left-radius: 11px; border-bottom-right-radius: 11px; }\n"
    "progressbar trough { background-color: #1b1f2c; min-height: 4px; border-radius: 99px; }\n"
    "progressbar progress { background-color: #5b8cff; min-height: 4px; border-radius: 99px; }\n"
    "listbox.hist-list { background-color: transparent; }\n"
    "listbox.hist-list row { background-color: #13161e; border: 1px solid #1d212d; border-radius: 10px; padding: 12px 14px; margin-bottom: 8px; }\n"
    "listbox.hist-list row:hover { border-color: #2a3145; }\n"
    ".hist-text { font-size: 13.5px; color: #e6eaf4; }\n"
    "separator.hairline { background-color: #1a1e2a; min-height: 1px; }\n"

    /* Floating Layer-Shell HUD Pill (Obsidian Glass) */
    "window.hud-win { background-color: transparent; }\n"
    ".pill { background-color: rgba(12, 14, 20, 0.94); border: 1px solid rgba(239, 95, 118, 0.58); border-radius: 99px; padding: 7px 16px; }\n"
    ".pill-stopping { border-color: rgba(229, 181, 103, 0.58); }\n"
    ".pill-done { border-color: rgba(76, 195, 138, 0.58); }\n"
    ".pill-preview { border-color: rgba(91, 140, 255, 0.65); }\n"
    ".hud-timer { color: #9aa3ba; font-family: monospace; font-size: 11.5px; font-weight: 600; }\n"
    ".hud-lang { background-color: #1a2030; color: #7fa8ff; border-radius: 5px; padding: 1px 6px; font-size: 10px; font-weight: 700; }\n"
    ".hud-text { color: #e8ecf5; font-size: 12.5px; }\n"
    ".hud-muted { color: #5c647a; font-size: 12.5px; font-style: italic; }\n";

/* ==================== Settings Load / Save ==================== */

static void cfg_set_defaults(Cfg *c) {
    g_free(c->model_path);    c->model_path = g_strdup("");
    g_free(c->para_path);     c->para_path = g_strdup("");
    g_free(c->vad_path);      c->vad_path = g_strdup("");
    g_free(c->language);      c->language = g_strdup("auto");
    g_free(c->start_lang);    c->start_lang = g_strdup("");
    c->threads = 4;
    c->beam = 4;
    c->low_cpu = false;
    g_free(c->context_title); c->context_title = g_strdup("");
    g_free(c->context_desc);  c->context_desc = g_strdup("");
    c->context_score = 15;
    g_free(c->mic_source);    c->mic_source = g_strdup("");
    c->sound_enabled = true;
    c->sound_volume = 65;
    c->hud_enabled = true;
    g_free(c->hud_position);  c->hud_position = g_strdup("bottom-center");
    c->hud_margin = 24;
    c->hud_show_text = true;
    c->hud_hide_ms = 850;
    c->auto_paste = true;
    c->auto_copy = true;
    c->trailing_space = false;
    c->start_hidden = false;
    c->autostart = false;
    c->max_history = 50;
}

static void cfg_parse_json(Cfg *c, const char *json) {
    if (!json || !json[0]) return;
    const char *end = json + strlen(json);
    char *s;
    if ((s = json_extract_string_field(json, end, "model_path")))    { g_free(c->model_path); c->model_path = s; }
    if ((s = json_extract_string_field(json, end, "para_path")))     { g_free(c->para_path); c->para_path = s; }
    if ((s = json_extract_string_field(json, end, "vad_path")))      { g_free(c->vad_path); c->vad_path = s; }
    if ((s = json_extract_string_field(json, end, "language")))      { g_free(c->language); c->language = s; }
    if ((s = json_extract_string_field(json, end, "start_lang")))    { g_free(c->start_lang); c->start_lang = s; }
    if ((s = json_extract_string_field(json, end, "context_title"))) { g_free(c->context_title); c->context_title = s; }
    if ((s = json_extract_string_field(json, end, "context_desc")))  { g_free(c->context_desc); c->context_desc = s; }
    if ((s = json_extract_string_field(json, end, "mic_source")))    { g_free(c->mic_source); c->mic_source = s; }
    if ((s = json_extract_string_field(json, end, "hud_position")))  { g_free(c->hud_position); c->hud_position = s; }
    json_extract_int_field(json, end, "threads", &c->threads);
    json_extract_int_field(json, end, "beam", &c->beam);
    json_extract_bool_field(json, end, "low_cpu", &c->low_cpu);
    json_extract_int_field(json, end, "context_score", &c->context_score);
    json_extract_bool_field(json, end, "sound_enabled", &c->sound_enabled);
    json_extract_int_field(json, end, "sound_volume", &c->sound_volume);
    json_extract_bool_field(json, end, "hud_enabled", &c->hud_enabled);
    json_extract_int_field(json, end, "hud_margin", &c->hud_margin);
    json_extract_bool_field(json, end, "hud_show_text", &c->hud_show_text);
    json_extract_int_field(json, end, "hud_hide_ms", &c->hud_hide_ms);
    json_extract_bool_field(json, end, "auto_paste", &c->auto_paste);
    json_extract_bool_field(json, end, "auto_copy", &c->auto_copy);
    json_extract_bool_field(json, end, "trailing_space", &c->trailing_space);
    json_extract_bool_field(json, end, "start_hidden", &c->start_hidden);
    json_extract_bool_field(json, end, "autostart", &c->autostart);
    json_extract_int_field(json, end, "max_history", &c->max_history);
}

static void app_save_settings(App *app) {
    if (!app->settings_path || !app->settings_path[0]) return;
    char *dir = g_path_get_dirname(app->settings_path);
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);

    Cfg *c = &app->cfg;
    char *em = json_escape_str(c->model_path);
    char *ep = json_escape_str(c->para_path);
    char *ev = json_escape_str(c->vad_path);
    char *el = json_escape_str(c->language);
    char *esl = json_escape_str(c->start_lang);
    char *ect = json_escape_str(c->context_title);
    char *ecd = json_escape_str(c->context_desc);
    char *emic = json_escape_str(c->mic_source);
    char *ehp = json_escape_str(c->hud_position);

    char *json = g_strdup_printf(
        "{\n"
        "  \"model_path\": \"%s\",\n"
        "  \"para_path\": \"%s\",\n"
        "  \"vad_path\": \"%s\",\n"
        "  \"language\": \"%s\",\n"
        "  \"start_lang\": \"%s\",\n"
        "  \"threads\": %d,\n"
        "  \"beam\": %d,\n"
        "  \"low_cpu\": %s,\n"
        "  \"context_title\": \"%s\",\n"
        "  \"context_desc\": \"%s\",\n"
        "  \"context_score\": %d,\n"
        "  \"mic_source\": \"%s\",\n"
        "  \"sound_enabled\": %s,\n"
        "  \"sound_volume\": %d,\n"
        "  \"hud_enabled\": %s,\n"
        "  \"hud_position\": \"%s\",\n"
        "  \"hud_margin\": %d,\n"
        "  \"hud_show_text\": %s,\n"
        "  \"hud_hide_ms\": %d,\n"
        "  \"auto_paste\": %s,\n"
        "  \"auto_copy\": %s,\n"
        "  \"trailing_space\": %s,\n"
        "  \"start_hidden\": %s,\n"
        "  \"autostart\": %s,\n"
        "  \"max_history\": %d\n"
        "}\n",
        em, ep, ev, el, esl, c->threads, c->beam, c->low_cpu ? "true" : "false",
        ect, ecd, c->context_score, emic,
        c->sound_enabled ? "true" : "false", c->sound_volume,
        c->hud_enabled ? "true" : "false", ehp, c->hud_margin,
        c->hud_show_text ? "true" : "false", c->hud_hide_ms,
        c->auto_paste ? "true" : "false", c->auto_copy ? "true" : "false",
        c->trailing_space ? "true" : "false", c->start_hidden ? "true" : "false",
        c->autostart ? "true" : "false",
        c->max_history);

    char *tmp = g_strdup_printf("%s.tmp", app->settings_path);
    if (g_file_set_contents(tmp, json, -1, NULL)) rename(tmp, app->settings_path);
    g_free(tmp); g_free(json);
    g_free(em); g_free(ep); g_free(ev); g_free(el); g_free(esl);
    g_free(ect); g_free(ecd); g_free(emic); g_free(ehp);
}

/* ==================== History Persistence ==================== */

static void hist_item_free(gpointer p) {
    HistItem *h = (HistItem *)p;
    if (!h) return;
    g_free(h->stamp); g_free(h->lang); g_free(h->text); g_free(h);
}

static void save_history(App *app) {
    if (!app->history_path) return;
    char *dir = g_path_get_dirname(app->history_path);
    g_mkdir_with_parents(dir, 0755);
    g_free(dir);
    GString *out = g_string_new("[\n");
    for (guint i = 0; i < app->history->len; i++) {
        HistItem *h = app->history->pdata[i];
        char *es = json_escape_str(h->stamp);
        char *el = json_escape_str(h->lang);
        char *et = json_escape_str(h->text);
        g_string_append_printf(out, "  {\"stamp\":\"%s\",\"lang\":\"%s\",\"duration_s\":%.2f,\"text\":\"%s\"}%s\n",
                               es, el, h->duration_s, et, (i + 1 < app->history->len) ? "," : "");
        g_free(es); g_free(el); g_free(et);
    }
    g_string_append(out, "]\n");
    char *tmp = g_strdup_printf("%s.tmp", app->history_path);
    if (g_file_set_contents(tmp, out->str, -1, NULL)) rename(tmp, app->history_path);
    g_free(tmp);
    g_string_free(out, TRUE);
}

static void load_history(App *app) {
    if (!app->history_path) return;
    char *contents = NULL;
    if (!g_file_get_contents(app->history_path, &contents, NULL, NULL) || !contents) return;
    const char *p = contents;
    while (*p) {
        while (*p && *p != '{') p++;
        if (!*p) break;
        const char *q = p;
        int depth = 0;
        bool in_str = false;
        while (*q) {
            if (*q == '\\' && in_str && q[1]) { q += 2; continue; }
            if (*q == '"') in_str = !in_str;
            else if (!in_str) {
                if (*q == '{') depth++;
                else if (*q == '}') { depth--; if (depth == 0) break; }
            }
            q++;
        }
        if (depth != 0) break;
        const char *end = q + 1;
        char *txt = json_extract_string_field(p, end, "text");
        if (txt && txt[0]) {
            HistItem *it = g_new0(HistItem, 1);
            it->stamp = json_extract_string_field(p, end, "stamp");
            if (!it->stamp) it->stamp = g_strdup("--:--:--");
            it->lang = json_extract_string_field(p, end, "lang");
            if (!it->lang) it->lang = g_strdup("AUTO");
            it->duration_s = 0.0;
            json_extract_double_field(p, end, "duration_s", &it->duration_s);
            it->text = txt;
            g_ptr_array_add(app->history, it);
        } else {
            g_free(txt);
        }
        p = end;
    }
    g_free(contents);
}

/* ==================== System Helpers ==================== */

static void play_sound_file(App *app, const char *name) {
    if (!app->cfg.sound_enabled || !app->chime_dir) return;
    char *path = g_build_filename(app->chime_dir, name, NULL);
    if (g_file_test(path, G_FILE_TEST_IS_REGULAR)) {
        char vol_arg[32];
        snprintf(vol_arg, sizeof(vol_arg), "--volume=%.2f", (double)app->cfg.sound_volume / 100.0);
        char *argv[] = { "pw-play", vol_arg, path, NULL };
        g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, NULL);
    }
    g_free(path);
}

static void copy_clipboard(const char *text) {
    if (!text || !text[0]) return;
    int stdin_fd = -1;
    char *argv[] = { "wl-copy", NULL };
    if (g_spawn_async_with_pipes(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                                 NULL, NULL, NULL, &stdin_fd, NULL, NULL, NULL)) {
        ssize_t _w = write(stdin_fd, text, strlen(text));
        (void)_w;
        close(stdin_fd);
    }
}

static void paste_universal(const char *text) {
    if (!text || !text[0]) return;
    char *argv[] = { "omarchy-clipboard-paste-text", "--universal", (char *)text, NULL };
    if (!g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                       NULL, NULL, NULL, NULL)) {
        copy_clipboard(text);
    }
}

static void mic_device_free(gpointer p) {
    MicDevice *m = (MicDevice *)p;
    if (!m) return;
    g_free(m->name); g_free(m->description); g_free(m);
}

static void discover_mics(App *app) {
    g_ptr_array_set_size(app->mics, 0);
    MicDevice *def = g_new0(MicDevice, 1);
    def->name = g_strdup("");
    def->description = g_strdup("System Default Microphone");
    g_ptr_array_add(app->mics, def);

    char *out = NULL;
    char *argv[] = { "pactl", "list", "sources", NULL };
    if (!g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &out, NULL, NULL, NULL) || !out) return;

    char **lines = g_strsplit(out, "\n", -1);
    g_free(out);
    char *cur_name = NULL, *cur_desc = NULL;
    for (int i = 0; lines[i]; i++) {
        char *ln = g_strstrip(lines[i]);
        if (g_str_has_prefix(ln, "Source #")) {
            if (cur_name && !g_str_has_suffix(cur_name, ".monitor")) {
                MicDevice *m = g_new0(MicDevice, 1);
                m->name = cur_name;
                m->description = cur_desc ? cur_desc : g_strdup(cur_name);
                g_ptr_array_add(app->mics, m);
            } else { g_free(cur_name); g_free(cur_desc); }
            cur_name = NULL; cur_desc = NULL;
        } else if (g_str_has_prefix(ln, "Name:")) {
            g_free(cur_name); cur_name = g_strdup(g_strstrip(ln + 5));
        } else if (g_str_has_prefix(ln, "Description:")) {
            g_free(cur_desc); cur_desc = g_strdup(g_strstrip(ln + 12));
        }
    }
    if (cur_name && !g_str_has_suffix(cur_name, ".monitor")) {
        MicDevice *m = g_new0(MicDevice, 1);
        m->name = cur_name;
        m->description = cur_desc ? cur_desc : g_strdup(cur_name);
        g_ptr_array_add(app->mics, m);
    } else { g_free(cur_name); g_free(cur_desc); }
    g_strfreev(lines);
}

static const char *active_mic_label(App *app) {
    if (!app->cfg.mic_source || !app->cfg.mic_source[0]) return "Default Mic";
    for (guint i = 0; i < app->mics->len; i++) {
        MicDevice *m = app->mics->pdata[i];
        if (strcmp(m->name, app->cfg.mic_source) == 0) return m->description;
    }
    return app->cfg.mic_source;
}

static void discover_files_with_ext(GPtrArray *dst, const char *ext, const char *extra_path) {
    g_ptr_array_set_size(dst, 0);
    GHashTable *seen = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);

    if (extra_path && extra_path[0] && g_file_test(extra_path, G_FILE_TEST_IS_REGULAR)) {
        char *rp = realpath(extra_path, NULL);
        if (rp) {
            g_hash_table_add(seen, g_strdup(rp));
            g_ptr_array_add(dst, g_strdup(rp));
            free(rp);
        }
    }

    const char *home = g_get_home_dir();
    const char *xdg_data = g_getenv("XDG_DATA_HOME");
    const char *env_dir1 = g_getenv("TARS_MODELS_DIR");
    const char *env_dir2 = g_getenv("TINYASR_MODELS_DIR");
    char *d1 = (env_dir1 && env_dir1[0]) ? g_strdup(env_dir1) : NULL;
    char *d2 = (env_dir2 && env_dir2[0]) ? g_strdup(env_dir2) : NULL;
    char *d3 = (xdg_data && xdg_data[0]) ? g_build_filename(xdg_data, "tars", "models", NULL)
                                         : g_build_filename(home, ".local", "share", "tars", "models", NULL);
    char *d4 = (xdg_data && xdg_data[0]) ? g_build_filename(xdg_data, "tinyasr", "models", NULL)
                                         : g_build_filename(home, ".local", "share", "tinyasr", "models", NULL);
    char *d5 = g_build_filename(home, "models", NULL);
    char *dirs[5] = { d1, d2, d3, d4, d5 };

    for (int i = 0; i < 5; i++) {
        if (!dirs[i]) continue;
        GDir *gd = g_dir_open(dirs[i], 0, NULL);
        if (!gd) continue;
        GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
        const char *name;
        while ((name = g_dir_read_name(gd)) != NULL) {
            if (g_str_has_suffix(name, ext)) g_ptr_array_add(names, g_strdup(name));
        }
        g_dir_close(gd);
        for (guint a = 0; a < names->len; a++) {
            for (guint b = a + 1; b < names->len; b++) {
                if (strcmp(names->pdata[a], names->pdata[b]) > 0) {
                    gpointer t = names->pdata[a]; names->pdata[a] = names->pdata[b]; names->pdata[b] = t;
                }
            }
        }
        for (guint j = 0; j < names->len; j++) {
            char *full = g_build_filename(dirs[i], names->pdata[j], NULL);
            char *rp = realpath(full, NULL);
            g_free(full);
            if (rp && !g_hash_table_contains(seen, rp)) {
                g_hash_table_add(seen, g_strdup(rp));
                g_ptr_array_add(dst, g_strdup(rp));
            }
            free(rp);
        }
        g_ptr_array_unref(names);
    }
    g_free(d1); g_free(d2); g_free(d3); g_free(d4); g_free(d5);
    g_hash_table_destroy(seen);
}

static void discover_models_into(App *app) {
    discover_files_with_ext(app->discovered_models, ".tzf", app->cfg.model_path);
    discover_files_with_ext(app->discovered_paras, ".tpar", app->cfg.para_path);
    discover_files_with_ext(app->discovered_vads, ".onnx", app->cfg.vad_path);
}

/* ==================== Forward Declarations ==================== */

static void app_toggle_recording(App *app);
static void app_start_recording(App *app);
static void app_stop_recording(App *app);
static void app_cancel_recording(App *app);
static void app_show_window(App *app);
static void app_hide_window(App *app);
static void app_select_model_async(App *app, const char *path);
static void app_quit(App *app);
static void hud_apply_geometry(App *app);
static void hud_preview(App *app);
static void rebuild_history_list(App *app);
static void sync_settings_widgets(App *app);
static void sni_notify_change(App *app);
static void switch_page(App *app, int idx);

/* ==================== Cairo Vector Icon Engine (Lucide / GPUI Precision) ==================== */

typedef enum {
    ICON_MIC = 0,
    ICON_CLOCK,
    ICON_FILE_WAVE,
    ICON_SLIDERS,
    ICON_COPY,
    ICON_TRASH,
    ICON_REFRESH,
    ICON_MINIMIZE,
    ICON_CLOSE
} IconKind;

static void draw_vector_icon(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer ud) {
    (void)ud;
    IconKind kind = (IconKind)GPOINTER_TO_INT(g_object_get_data(G_OBJECT(area), "icon_kind"));
    int tint = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(area), "icon_tint"));
    /* tint: 0=muted/secondary, 1=accent blue, 2=danger red, 3=dim empty state */
    if (tint == 1) cairo_set_source_rgba(cr, 0.498, 0.659, 1.0, 0.96);
    else if (tint == 2) cairo_set_source_rgba(cr, 0.90, 0.42, 0.50, 0.90);
    else if (tint == 3) cairo_set_source_rgba(cr, 0.42, 0.46, 0.57, 0.55);
    else cairo_set_source_rgba(cr, 0.56, 0.60, 0.70, 0.92);

    double s = fmin((double)w, (double)h) / 16.0;
    cairo_save(cr);
    cairo_translate(cr, (w - 16.0 * s) / 2.0, (h - 16.0 * s) / 2.0);
    cairo_scale(cr, s, s);
    cairo_set_line_width(cr, 1.45);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    switch (kind) {
        case ICON_MIC:
            cairo_new_sub_path(cr);
            cairo_arc(cr, 8.0, 4.2, 2.2, M_PI, 2.0 * M_PI);
            cairo_arc(cr, 8.0, 7.8, 2.2, 0.0, M_PI);
            cairo_close_path(cr);
            cairo_stroke(cr);
            cairo_new_path(cr);
            cairo_arc(cr, 8.0, 7.8, 4.3, 0.0, M_PI);
            cairo_move_to(cr, 8.0, 12.1);
            cairo_line_to(cr, 8.0, 14.3);
            cairo_move_to(cr, 5.6, 14.3);
            cairo_line_to(cr, 10.4, 14.3);
            cairo_stroke(cr);
            break;
        case ICON_CLOCK:
            cairo_arc(cr, 8.0, 8.0, 5.8, 0.0, 2.0 * M_PI);
            cairo_stroke(cr);
            cairo_move_to(cr, 8.0, 4.7);
            cairo_line_to(cr, 8.0, 8.2);
            cairo_line_to(cr, 10.6, 9.6);
            cairo_stroke(cr);
            break;
        case ICON_FILE_WAVE:
            cairo_move_to(cr, 4.0, 2.2);
            cairo_line_to(cr, 9.8, 2.2);
            cairo_line_to(cr, 12.6, 5.0);
            cairo_line_to(cr, 12.6, 13.8);
            cairo_line_to(cr, 4.0, 13.8);
            cairo_close_path(cr);
            cairo_stroke(cr);
            cairo_move_to(cr, 6.2, 9.5); cairo_line_to(cr, 6.2, 11.2);
            cairo_move_to(cr, 8.3, 7.6); cairo_line_to(cr, 8.3, 11.6);
            cairo_move_to(cr, 10.4, 8.8); cairo_line_to(cr, 10.4, 11.2);
            cairo_stroke(cr);
            break;
        case ICON_SLIDERS:
            cairo_move_to(cr, 2.5, 4.2); cairo_line_to(cr, 13.5, 4.2);
            cairo_move_to(cr, 2.5, 8.0); cairo_line_to(cr, 13.5, 8.0);
            cairo_move_to(cr, 2.5, 11.8); cairo_line_to(cr, 13.5, 11.8);
            cairo_stroke(cr);
            cairo_arc(cr, 5.6, 4.2, 1.5, 0.0, 2.0 * M_PI); cairo_fill(cr);
            cairo_arc(cr, 10.4, 8.0, 1.5, 0.0, 2.0 * M_PI); cairo_fill(cr);
            cairo_arc(cr, 6.8, 11.8, 1.5, 0.0, 2.0 * M_PI); cairo_fill(cr);
            break;
        case ICON_COPY:
            cairo_rectangle(cr, 5.6, 5.6, 7.4, 7.8);
            cairo_stroke(cr);
            cairo_move_to(cr, 10.4, 5.6);
            cairo_line_to(cr, 10.4, 3.0);
            cairo_line_to(cr, 3.0, 3.0);
            cairo_line_to(cr, 3.0, 10.8);
            cairo_line_to(cr, 5.6, 10.8);
            cairo_stroke(cr);
            break;
        case ICON_TRASH:
            cairo_move_to(cr, 3.0, 4.4); cairo_line_to(cr, 13.0, 4.4);
            cairo_move_to(cr, 6.2, 4.4); cairo_line_to(cr, 6.2, 2.8); cairo_line_to(cr, 9.8, 2.8); cairo_line_to(cr, 9.8, 4.4);
            cairo_move_to(cr, 4.4, 4.4); cairo_line_to(cr, 5.1, 13.4); cairo_line_to(cr, 10.9, 13.4); cairo_line_to(cr, 11.6, 4.4);
            cairo_stroke(cr);
            break;
        case ICON_REFRESH:
            cairo_arc(cr, 8.0, 8.0, 4.8, 0.35, 2.0 * M_PI - 0.55);
            cairo_stroke(cr);
            cairo_move_to(cr, 11.6, 2.8); cairo_line_to(cr, 12.6, 5.6); cairo_line_to(cr, 9.7, 5.8);
            cairo_stroke(cr);
            break;
        case ICON_MINIMIZE:
            cairo_move_to(cr, 4.0, 8.5); cairo_line_to(cr, 12.0, 8.5);
            cairo_stroke(cr);
            break;
        case ICON_CLOSE:
            cairo_move_to(cr, 4.2, 4.2); cairo_line_to(cr, 11.8, 11.8);
            cairo_move_to(cr, 11.8, 4.2); cairo_line_to(cr, 4.2, 11.8);
            cairo_stroke(cr);
            break;
    }
    cairo_restore(cr);
}

static GtkWidget *make_vector_icon(IconKind kind, int px, int tint) {
    GtkWidget *da = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(da), px);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(da), px);
    g_object_set_data(G_OBJECT(da), "icon_kind", GINT_TO_POINTER((int)kind));
    g_object_set_data(G_OBJECT(da), "icon_tint", GINT_TO_POINTER(tint));
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(da), draw_vector_icon, NULL, NULL);
    return da;
}

static void draw_status_dot(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer ud) {
    (void)area;
    App *app = (App *)ud;
    double cx = w / 2.0, cy = h / 2.0;
    double r = 0.30, g = 0.76, b = 0.54; /* emerald ready */
    bool pulse = false;
    if (app->state == STATE_RECORDING) { r = 0.937; g = 0.373; b = 0.463; pulse = true; }
    else if (app->state != STATE_IDLE) { r = 0.898; g = 0.710; b = 0.404; }

    if (pulse) {
        double p = 0.5 + 0.5 * sin(app->anim_phase);
        cairo_set_source_rgba(cr, r, g, b, 0.16 + 0.20 * p);
        cairo_arc(cr, cx, cy, 4.5 + 2.5 * p, 0, 2.0 * M_PI);
        cairo_fill(cr);
    }
    cairo_set_source_rgba(cr, r, g, b, 1.0);
    cairo_arc(cr, cx, cy, 3.6, 0, 2.0 * M_PI);
    cairo_fill(cr);
}

static void draw_hud_dot(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer ud) {
    (void)area;
    App *app = (App *)ud;
    double cx = w / 2.0, cy = h / 2.0;
    if (app->hud_mode == 2) {
        /* Crisp emerald checkmark */
        cairo_set_source_rgba(cr, 0.298, 0.765, 0.541, 1.0);
        cairo_set_line_width(cr, 2.0);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_move_to(cr, cx - 4.0, cy + 0.3);
        cairo_line_to(cr, cx - 1.0, cy + 3.2);
        cairo_line_to(cr, cx + 4.5, cy - 3.0);
        cairo_stroke(cr);
        return;
    }
    double r = app->hud_rgb[0], g = app->hud_rgb[1], b = app->hud_rgb[2];
    if (app->hud_mode == 0 || app->hud_mode == 3) {
        double p = 0.5 + 0.5 * sin(app->anim_phase);
        cairo_set_source_rgba(cr, r, g, b, 0.18 + 0.22 * p);
        cairo_arc(cr, cx, cy, 4.2 + 2.4 * p, 0, 2.0 * M_PI);
        cairo_fill(cr);
    }
    cairo_set_source_rgba(cr, r, g, b, 1.0);
    cairo_arc(cr, cx, cy, 3.6, 0, 2.0 * M_PI);
    cairo_fill(cr);
}

/* ==================== 30fps Liquid Waveform Smoothing ==================== */

static gboolean on_anim_tick(gpointer data) {
    App *app = (App *)data;
    bool hud_vis = app->hud_win && gtk_widget_get_visible(app->hud_win);
    bool active = (app->state == STATE_RECORDING || app->state == STATE_STOPPING || hud_vis);
    app->anim_phase += 0.16;

    bool moving = false;
    for (int i = 0; i < WAVE_BARS; i++) {
        double t = app->wave_levels[i];
        double k = (t > app->wave_disp[i]) ? 0.55 : 0.18;
        app->wave_disp[i] += (t - app->wave_disp[i]) * k;
        if (fabs(t - app->wave_disp[i]) > 0.004) moving = true;
    }
    for (int i = 0; i < HUD_BARS; i++) {
        double t = app->hud_levels[i];
        double k = (t > app->hud_disp[i]) ? 0.58 : 0.20;
        app->hud_disp[i] += (t - app->hud_disp[i]) * k;
        if (fabs(t - app->hud_disp[i]) > 0.004) moving = true;
    }

    if (app->wave_area && gtk_widget_get_visible(app->main_win)) gtk_widget_queue_draw(app->wave_area);
    if (app->brand_dot && gtk_widget_get_visible(app->main_win)) gtk_widget_queue_draw(app->brand_dot);
    if (hud_vis) {
        if (app->hud_bars) gtk_widget_queue_draw(app->hud_bars);
        if (app->hud_dot) gtk_widget_queue_draw(app->hud_dot);
    }

    if (!active && !moving) {
        app->anim_timer_id = 0;
        return G_SOURCE_REMOVE;
    }
    return G_SOURCE_CONTINUE;
}

static void ensure_anim_running(App *app) {
    if (!app->anim_timer_id) {
        app->anim_timer_id = g_timeout_add(33, on_anim_tick, app);
    }
}

/* ==================== Waveform Canvas & HUD Pill ==================== */

static void draw_pill_bar(cairo_t *cr, double x, double y, double w, double h) {
    double r = fmin(w / 2.0, h / 2.0);
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI / 2.0, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, M_PI / 2.0);
    cairo_arc(cr, x + r, y + h - r, r, M_PI / 2.0, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, 3.0 * M_PI / 2.0);
    cairo_close_path(cr);
    cairo_fill(cr);
}

static void draw_main_waveform(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer ud) {
    (void)area;
    App *app = (App *)ud;

    /* Subtle ambient crimson radial glow while actively recording */
    if (app->state == STATE_RECORDING) {
        double p = 0.5 + 0.5 * sin(app->anim_phase * 0.7);
        cairo_pattern_t *pat = cairo_pattern_create_radial(w * 0.5, h * 0.5, 4.0, w * 0.5, h * 0.5, w * 0.45);
        cairo_pattern_add_color_stop_rgba(pat, 0.0, 0.937, 0.373, 0.463, 0.11 + 0.05 * p);
        cairo_pattern_add_color_stop_rgba(pat, 1.0, 0.937, 0.373, 0.463, 0.0);
        cairo_set_source(cr, pat);
        cairo_rectangle(cr, 0, 0, w, h);
        cairo_fill(cr);
        cairo_pattern_destroy(pat);
    }

    cairo_set_source_rgba(cr, 0.34, 0.38, 0.50, 0.14);
    cairo_set_line_width(cr, 1.0);
    cairo_move_to(cr, 0, h / 2.0);
    cairo_line_to(cr, w, h / 2.0);
    cairo_stroke(cr);

    double gap = 4.0;
    double bar_w = fmax(2.0, (w - gap * (WAVE_BARS - 1)) / WAVE_BARS);
    if (bar_w > 3.0) {
        bar_w = 3.0;
        gap = (w - bar_w * WAVE_BARS) / (WAVE_BARS - 1);
    }
    for (int i = 0; i < WAVE_BARS; i++) {
        double v = app->wave_disp[i];
        double bh = fmax(3.0, v * (h - 8.0));
        double x = i * (bar_w + gap);
        double y = (h - bh) / 2.0;
        double fade = 0.50 + 0.50 * ((double)i / (double)(WAVE_BARS - 1));
        double alpha = (app->state == STATE_RECORDING) ? ((0.35 + 0.65 * v) * fade) : (0.24 * fade);
        cairo_set_source_rgba(cr, app->wave_rgb[0], app->wave_rgb[1], app->wave_rgb[2], alpha);
        draw_pill_bar(cr, x, y, bar_w, bh);
    }
}

static void hud_draw_bars(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer ud) {
    (void)area;
    App *app = (App *)ud;
    double bar_w = 2.2;
    double gap = (w - bar_w * HUD_BARS) / (HUD_BARS - 1);
    for (int i = 0; i < HUD_BARS; i++) {
        double v = app->hud_disp[i];
        double bh = fmax(2.8, v * (h - 2.0));
        double x = i * (bar_w + gap);
        double y = (h - bh) / 2.0;
        cairo_set_source_rgba(cr, app->hud_rgb[0], app->hud_rgb[1], app->hud_rgb[2], 0.92);
        draw_pill_bar(cr, x, y, bar_w, bh);
    }
}

static gboolean hud_hide_cb(gpointer data) {
    App *app = (App *)data;
    app->hud_hide_id = 0;
    if (app->hud_win) gtk_widget_set_visible(app->hud_win, FALSE);
    return G_SOURCE_REMOVE;
}

static void hud_cancel_hide(App *app) {
    if (app->hud_hide_id) { g_source_remove(app->hud_hide_id); app->hud_hide_id = 0; }
}

static void hud_apply_geometry(App *app) {
    if (!app->hud_win || !app->hud_layer_ok) return;
    const char *pos = app->cfg.hud_position ? app->cfg.hud_position : "bottom-center";
    bool top = g_str_has_prefix(pos, "top");
    bool left = g_str_has_suffix(pos, "left");
    bool right = g_str_has_suffix(pos, "right");
    int m = app->cfg.hud_margin;

    gtk_layer_set_anchor(GTK_WINDOW(app->hud_win), GTK_LAYER_SHELL_EDGE_TOP, top);
    gtk_layer_set_anchor(GTK_WINDOW(app->hud_win), GTK_LAYER_SHELL_EDGE_BOTTOM, !top);
    gtk_layer_set_anchor(GTK_WINDOW(app->hud_win), GTK_LAYER_SHELL_EDGE_LEFT, left);
    gtk_layer_set_anchor(GTK_WINDOW(app->hud_win), GTK_LAYER_SHELL_EDGE_RIGHT, right);

    gtk_layer_set_margin(GTK_WINDOW(app->hud_win), GTK_LAYER_SHELL_EDGE_TOP, top ? m : 0);
    gtk_layer_set_margin(GTK_WINDOW(app->hud_win), GTK_LAYER_SHELL_EDGE_BOTTOM, !top ? m : 0);
    gtk_layer_set_margin(GTK_WINDOW(app->hud_win), GTK_LAYER_SHELL_EDGE_LEFT, left ? m : 0);
    gtk_layer_set_margin(GTK_WINDOW(app->hud_win), GTK_LAYER_SHELL_EDGE_RIGHT, right ? m : 0);

    gtk_widget_set_visible(app->hud_text, app->cfg.hud_show_text);
}

static void hud_set_mode(App *app, const char *mode) {
    gtk_widget_remove_css_class(app->hud_pill, "pill-stopping");
    gtk_widget_remove_css_class(app->hud_pill, "pill-done");
    gtk_widget_remove_css_class(app->hud_pill, "pill-preview");
    if (strcmp(mode, "stopping") == 0) {
        app->hud_mode = 1;
        gtk_widget_add_css_class(app->hud_pill, "pill-stopping");
        app->hud_rgb[0] = 0.898; app->hud_rgb[1] = 0.710; app->hud_rgb[2] = 0.404;
        for (int i = 0; i < HUD_BARS; i++) app->hud_levels[i] = 0.22;
    } else if (strcmp(mode, "done") == 0) {
        app->hud_mode = 2;
        gtk_widget_add_css_class(app->hud_pill, "pill-done");
        app->hud_rgb[0] = 0.298; app->hud_rgb[1] = 0.765; app->hud_rgb[2] = 0.541;
        for (int i = 0; i < HUD_BARS; i++) app->hud_levels[i] = 0.22;
    } else if (strcmp(mode, "preview") == 0) {
        app->hud_mode = 3;
        gtk_widget_add_css_class(app->hud_pill, "pill-preview");
        app->hud_rgb[0] = 0.357; app->hud_rgb[1] = 0.549; app->hud_rgb[2] = 1.0;
        const double demo[HUD_BARS] = { 0.18, 0.38, 0.68, 0.48, 0.92, 0.72, 0.42, 0.86, 0.64, 0.44, 0.70, 0.36, 0.18 };
        for (int i = 0; i < HUD_BARS; i++) { app->hud_levels[i] = demo[i]; app->hud_disp[i] = demo[i] * 0.4; }
    } else {
        app->hud_mode = 0;
        app->hud_rgb[0] = 0.937; app->hud_rgb[1] = 0.373; app->hud_rgb[2] = 0.463;
    }
    ensure_anim_running(app);
    gtk_widget_queue_draw(app->hud_dot);
    gtk_widget_queue_draw(app->hud_bars);
}

static void hud_show(App *app) {
    if (!app->cfg.hud_enabled) return;
    hud_cancel_hide(app);
    hud_apply_geometry(app);
    hud_set_mode(app, "recording");
    for (int i = 0; i < HUD_BARS; i++) { app->hud_levels[i] = 0.14; app->hud_disp[i] = 0.14; }
    gtk_label_set_text(GTK_LABEL(app->hud_timer), "00:00");
    char *up = g_ascii_strup(app->cfg.language ? app->cfg.language : "auto", -1);
    gtk_label_set_text(GTK_LABEL(app->hud_lang), up);
    g_free(up);
    gtk_widget_remove_css_class(app->hud_text, "hud-text");
    gtk_widget_add_css_class(app->hud_text, "hud-muted");
    gtk_label_set_text(GTK_LABEL(app->hud_text), "Listening…");
    gtk_widget_set_visible(app->hud_win, TRUE);
}

static void hud_preview(App *app) {
    hud_cancel_hide(app);
    hud_apply_geometry(app);
    hud_set_mode(app, "preview");
    gtk_label_set_text(GTK_LABEL(app->hud_timer), "00:03");
    char *up = g_ascii_strup(app->cfg.language ? app->cfg.language : "auto", -1);
    gtk_label_set_text(GTK_LABEL(app->hud_lang), up);
    g_free(up);
    gtk_widget_remove_css_class(app->hud_text, "hud-muted");
    gtk_widget_add_css_class(app->hud_text, "hud-text");
    gtk_label_set_text(GTK_LABEL(app->hud_text), "TARS HUD preview · zero focus loss");
    gtk_widget_set_visible(app->hud_win, TRUE);
    app->hud_hide_id = g_timeout_add(2200, hud_hide_cb, app);
}

/* ==================== GDBus StatusNotifierItem + DBusMenu ==================== */

static const char *SNI_XML =
    "<node>"
    "  <interface name='org.kde.StatusNotifierItem'>"
    "    <property name='Category' type='s' access='read'/>"
    "    <property name='Id' type='s' access='read'/>"
    "    <property name='Title' type='s' access='read'/>"
    "    <property name='Status' type='s' access='read'/>"
    "    <property name='WindowId' type='u' access='read'/>"
    "    <property name='IconName' type='s' access='read'/>"
    "    <property name='IconThemePath' type='s' access='read'/>"
    "    <property name='IconPixmap' type='a(iiay)' access='read'/>"
    "    <property name='ToolTip' type='(sa(iiay)ss)' access='read'/>"
    "    <property name='Menu' type='o' access='read'/>"
    "    <property name='ItemIsMenu' type='b' access='read'/>"
    "    <method name='Activate'><arg name='x' type='i' direction='in'/><arg name='y' type='i' direction='in'/></method>"
    "    <method name='SecondaryActivate'><arg name='x' type='i' direction='in'/><arg name='y' type='i' direction='in'/></method>"
    "    <method name='ContextMenu'><arg name='x' type='i' direction='in'/><arg name='y' type='i' direction='in'/></method>"
    "    <signal name='NewIcon'/>"
    "    <signal name='NewToolTip'/>"
    "    <signal name='NewStatus'><arg name='status' type='s'/></signal>"
    "  </interface>"
    "</node>";

static const char *MENU_XML =
    "<node>"
    "  <interface name='com.canonical.dbusmenu'>"
    "    <property name='Version' type='u' access='read'/>"
    "    <property name='Status' type='s' access='read'/>"
    "    <method name='GetLayout'>"
    "      <arg name='parentId' type='i' direction='in'/>"
    "      <arg name='recursionDepth' type='i' direction='in'/>"
    "      <arg name='propertyNames' type='as' direction='in'/>"
    "      <arg name='revision' type='u' direction='out'/>"
    "      <arg name='layout' type='(ia{sv}av)' direction='out'/>"
    "    </method>"
    "    <method name='GetGroupProperties'>"
    "      <arg name='ids' type='ai' direction='in'/>"
    "      <arg name='propertyNames' type='as' direction='in'/>"
    "      <arg name='properties' type='a(ia{sv})' direction='out'/>"
    "    </method>"
    "    <method name='Event'>"
    "      <arg name='id' type='i' direction='in'/>"
    "      <arg name='eventId' type='s' direction='in'/>"
    "      <arg name='data' type='v' direction='in'/>"
    "      <arg name='timestamp' type='u' direction='in'/>"
    "    </method>"
    "    <method name='AboutToShow'>"
    "      <arg name='id' type='i' direction='in'/>"
    "      <arg name='needUpdate' type='b' direction='out'/>"
    "    </method>"
    "    <signal name='LayoutUpdated'>"
    "      <arg name='revision' type='u'/>"
    "      <arg name='parent' type='i'/>"
    "    </signal>"
    "  </interface>"
    "</node>";

static void sni_notify_change(App *app) {
    if (!app->bus) return;
    g_dbus_connection_emit_signal(app->bus, NULL, "/StatusNotifierItem",
                                  "org.kde.StatusNotifierItem", "NewIcon", NULL, NULL);
    app->menu_rev++;
    g_dbus_connection_emit_signal(app->bus, NULL, "/MenuBar",
                                  "com.canonical.dbusmenu", "LayoutUpdated",
                                  g_variant_new("(ui)", app->menu_rev, 0), NULL);
}

static GVariant *menu_item_variant(int id, const char *label, bool enabled, const char *toggle_type, int toggle_state, bool is_sep) {
    GVariantBuilder props;
    g_variant_builder_init(&props, G_VARIANT_TYPE("a{sv}"));
    if (is_sep) {
        g_variant_builder_add(&props, "{sv}", "type", g_variant_new_string("separator"));
    } else {
        g_variant_builder_add(&props, "{sv}", "label", g_variant_new_string(label));
        g_variant_builder_add(&props, "{sv}", "enabled", g_variant_new_boolean(enabled));
        if (toggle_type) {
            g_variant_builder_add(&props, "{sv}", "toggle-type", g_variant_new_string(toggle_type));
            g_variant_builder_add(&props, "{sv}", "toggle-state", g_variant_new_int32(toggle_state));
        }
    }
    GVariantBuilder empty_children;
    g_variant_builder_init(&empty_children, G_VARIANT_TYPE("av"));
    return g_variant_new("(ia{sv}av)", id, &props, &empty_children);
}

static GVariant *build_menu_layout(App *app) {
    GVariantBuilder root_props;
    g_variant_builder_init(&root_props, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&root_props, "{sv}", "children-display", g_variant_new_string("submenu"));

    GVariantBuilder kids;
    g_variant_builder_init(&kids, G_VARIANT_TYPE("av"));
    const char *rec_lbl = app->state == STATE_RECORDING ? "Stop Recording"
                        : app->state == STATE_IDLE ? "Start Recording" : "Loading model…";
    bool rec_en = (app->state == STATE_IDLE || app->state == STATE_RECORDING);
    g_variant_builder_add(&kids, "v", menu_item_variant(1, rec_lbl, rec_en, NULL, 0, false));
    g_variant_builder_add(&kids, "v", menu_item_variant(2, "Show / Hide Window", true, NULL, 0, false));
    g_variant_builder_add(&kids, "v", menu_item_variant(3, "Copy Last Transcript", app->last_text && app->last_text[0], NULL, 0, false));
    g_variant_builder_add(&kids, "v", menu_item_variant(4, NULL, true, NULL, 0, true));
    g_variant_builder_add(&kids, "v", menu_item_variant(5, "Auto-paste when backgrounded", true, "checkmark", app->cfg.auto_paste ? 1 : 0, false));
    g_variant_builder_add(&kids, "v", menu_item_variant(6, "Sound chimes", true, "checkmark", app->cfg.sound_enabled ? 1 : 0, false));
    g_variant_builder_add(&kids, "v", menu_item_variant(7, "Floating HUD overlay", true, "checkmark", app->cfg.hud_enabled ? 1 : 0, false));
    g_variant_builder_add(&kids, "v", menu_item_variant(8, NULL, true, NULL, 0, true));
    g_variant_builder_add(&kids, "v", menu_item_variant(9, "Quit TARS", true, NULL, 0, false));
    return g_variant_new("(ia{sv}av)", 0, &root_props, &kids);
}

static GVariant *build_sni_icon_pixmap(App *app) {
    const int sz = 64;
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, sz, sz);
    cairo_t *cr = cairo_create(surf);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);

    double r = 0.87, g = 0.90, b = 0.97;
    if (app->state == STATE_RECORDING) { r = 0.94; g = 0.37; b = 0.46; }
    else if (app->state != STATE_IDLE) { r = 0.90; g = 0.71; b = 0.40; }

    /* Sleek SF-Symbols-grade studio microphone (64x64 HiDPI crisp) */
    cairo_set_source_rgba(cr, r, g, b, 1.0);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    /* Rounded capsule body (18x28 centered at x=32, y=9..37) */
    draw_pill_bar(cr, 23.0, 9.0, 18.0, 28.0);

    /* Cradle U-arc */
    cairo_set_line_width(cr, 4.4);
    cairo_new_path(cr);
    cairo_arc(cr, 32.0, 28.0, 15.0, 0.0, M_PI);
    cairo_stroke(cr);

    /* Stem + base foot */
    cairo_new_path(cr);
    cairo_move_to(cr, 32.0, 43.0);
    cairo_line_to(cr, 32.0, 53.0);
    cairo_move_to(cr, 22.0, 53.5);
    cairo_line_to(cr, 42.0, 53.5);
    cairo_stroke(cr);

    /* Live recording wave arcs on both sides */
    if (app->state == STATE_RECORDING) {
        cairo_set_line_width(cr, 3.6);
        cairo_set_source_rgba(cr, r, g, b, 0.78);
        cairo_new_path(cr);
        cairo_arc(cr, 32.0, 24.0, 23.5, -0.52, 0.52);
        cairo_stroke(cr);
        cairo_new_path(cr);
        cairo_arc(cr, 32.0, 24.0, 23.5, M_PI - 0.52, M_PI + 0.52);
        cairo_stroke(cr);
    }

    cairo_destroy(cr);
    cairo_surface_flush(surf);

    /* Convert Cairo host-endian premultiplied ARGB32 to SNI network byte order (A,R,G,B) */
    size_t nbytes = (size_t)(sz * sz * 4);
    uint8_t *argb = g_malloc(nbytes);
    const uint8_t *src = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    for (int y = 0; y < sz; y++) {
        const uint32_t *row = (const uint32_t *)(src + y * stride);
        for (int x = 0; x < sz; x++) {
            uint32_t px = row[x];
            size_t o = (size_t)((y * sz + x) * 4);
            argb[o + 0] = (uint8_t)((px >> 24) & 0xFF);
            argb[o + 1] = (uint8_t)((px >> 16) & 0xFF);
            argb[o + 2] = (uint8_t)((px >> 8) & 0xFF);
            argb[o + 3] = (uint8_t)(px & 0xFF);
        }
    }
    cairo_surface_destroy(surf);

    GBytes *gb = g_bytes_new_take(argb, nbytes);
    GVariant *ay = g_variant_new_from_bytes(G_VARIANT_TYPE("ay"), gb, TRUE);
    g_bytes_unref(gb);

    GVariantBuilder arr;
    g_variant_builder_init(&arr, G_VARIANT_TYPE("a(iiay)"));
    g_variant_builder_add(&arr, "(ii@ay)", sz, sz, ay);
    return g_variant_builder_end(&arr);
}

static GVariant *sni_get_prop(GDBusConnection *conn, const char *sender, const char *path,
                              const char *iface, const char *prop, GError **err, gpointer ud) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)err;
    App *app = (App *)ud;
    if (strcmp(prop, "Category") == 0) return g_variant_new_string("ApplicationStatus");
    if (strcmp(prop, "Id") == 0) return g_variant_new_string("tars");
    if (strcmp(prop, "Title") == 0) return g_variant_new_string("TARS");
    if (strcmp(prop, "Status") == 0) return g_variant_new_string("Active");
    if (strcmp(prop, "WindowId") == 0) return g_variant_new_uint32(0);
    if (strcmp(prop, "IconName") == 0) return g_variant_new_string("");
    if (strcmp(prop, "IconThemePath") == 0) {
        char *icons = g_build_filename(app->assets_dir, "icons", NULL);
        GVariant *v = g_variant_new_string(icons);
        g_free(icons);
        return v;
    }
    if (strcmp(prop, "IconPixmap") == 0) return build_sni_icon_pixmap(app);
    if (strcmp(prop, "ToolTip") == 0) {
        GVariantBuilder empty_px;
        g_variant_builder_init(&empty_px, G_VARIANT_TYPE("a(iiay)"));
        const char *sub = app->state == STATE_RECORDING ? "Recording…"
                        : app->state == STATE_IDLE ? "Ready · Hold Right Alt" : "Loading model…";
        return g_variant_new("(sa(iiay)ss)", "", &empty_px, "TARS", sub);
    }
    if (strcmp(prop, "Menu") == 0) return g_variant_new_object_path("/MenuBar");
    if (strcmp(prop, "ItemIsMenu") == 0) return g_variant_new_boolean(FALSE);
    return NULL;
}

static void sni_method_call(GDBusConnection *conn, const char *sender, const char *path,
                            const char *iface, const char *method, GVariant *params,
                            GDBusMethodInvocation *inv, gpointer ud) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)params;
    App *app = (App *)ud;
    if (strcmp(method, "Activate") == 0 || strcmp(method, "ContextMenu") == 0) {
        if (gtk_widget_get_visible(app->main_win)) app_hide_window(app);
        else app_show_window(app);
    } else if (strcmp(method, "SecondaryActivate") == 0) {
        app_toggle_recording(app);
    }
    g_dbus_method_invocation_return_value(inv, NULL);
}

static GVariant *menu_get_prop(GDBusConnection *conn, const char *sender, const char *path,
                               const char *iface, const char *prop, GError **err, gpointer ud) {
    (void)conn; (void)sender; (void)path; (void)iface; (void)err; (void)ud;
    if (strcmp(prop, "Version") == 0) return g_variant_new_uint32(3);
    if (strcmp(prop, "Status") == 0) return g_variant_new_string("normal");
    return NULL;
}

static void menu_method_call(GDBusConnection *conn, const char *sender, const char *path,
                             const char *iface, const char *method, GVariant *params,
                             GDBusMethodInvocation *inv, gpointer ud) {
    (void)conn; (void)sender; (void)path; (void)iface;
    App *app = (App *)ud;
    if (strcmp(method, "GetLayout") == 0) {
        GVariant *layout = build_menu_layout(app);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(u@(ia{sv}av))", app->menu_rev, layout));
    } else if (strcmp(method, "GetGroupProperties") == 0) {
        GVariantBuilder arr;
        g_variant_builder_init(&arr, G_VARIANT_TYPE("a(ia{sv})"));
        g_dbus_method_invocation_return_value(inv, g_variant_new("(a(ia{sv}))", &arr));
    } else if (strcmp(method, "AboutToShow") == 0) {
        g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", FALSE));
    } else if (strcmp(method, "Event") == 0) {
        gint32 id = 0;
        const char *ev_id = NULL;
        g_variant_get(params, "(i&svu)", &id, &ev_id, NULL, NULL);
        if (ev_id && strcmp(ev_id, "clicked") == 0) {
            if (id == 1) app_toggle_recording(app);
            else if (id == 2) {
                if (gtk_widget_get_visible(app->main_win)) app_hide_window(app);
                else app_show_window(app);
            } else if (id == 3) copy_clipboard(app->last_text);
            else if (id == 5) { app->cfg.auto_paste = !app->cfg.auto_paste; sync_settings_widgets(app); app_save_settings(app); sni_notify_change(app); }
            else if (id == 6) { app->cfg.sound_enabled = !app->cfg.sound_enabled; sync_settings_widgets(app); app_save_settings(app); sni_notify_change(app); }
            else if (id == 7) { app->cfg.hud_enabled = !app->cfg.hud_enabled; sync_settings_widgets(app); app_save_settings(app); sni_notify_change(app); }
            else if (id == 9) app_quit(app);
        }
        g_dbus_method_invocation_return_value(inv, NULL);
    } else {
        g_dbus_method_invocation_return_value(inv, NULL);
    }
}

static void on_sni_watcher_appeared(GDBusConnection *conn, const char *name,
                                    const char *owner, gpointer ud) {
    (void)name; (void)owner; (void)ud;
    const char *uniq = g_dbus_connection_get_unique_name(conn);
    if (!uniq) return;
    g_dbus_connection_call(conn, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher",
                           "org.kde.StatusNotifierWatcher", "RegisterStatusNotifierItem",
                           g_variant_new("(s)", uniq), NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL, NULL);
}

static void setup_sni_tray(App *app) {
    GError *err = NULL;
    app->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
    if (!app->bus) { if (err) g_error_free(err); return; }
    static const GDBusInterfaceVTable sni_vt = { sni_method_call, sni_get_prop, NULL, {0} };
    static const GDBusInterfaceVTable menu_vt = { menu_method_call, menu_get_prop, NULL, {0} };

    GDBusNodeInfo *sni_info = g_dbus_node_info_new_for_xml(SNI_XML, NULL);
    GDBusNodeInfo *menu_info = g_dbus_node_info_new_for_xml(MENU_XML, NULL);
    app->sni_reg_id = g_dbus_connection_register_object(
        app->bus, "/StatusNotifierItem", sni_info->interfaces[0], &sni_vt, app, NULL, NULL);
    app->menu_reg_id = g_dbus_connection_register_object(
        app->bus, "/MenuBar", menu_info->interfaces[0], &menu_vt, app, NULL, NULL);
    g_dbus_node_info_unref(sni_info);
    g_dbus_node_info_unref(menu_info);

    /* Automatically register now AND re-register whenever the bar/shell restarts */
    g_bus_watch_name_on_connection(app->bus, "org.kde.StatusNotifierWatcher",
                                   G_BUS_NAME_WATCHER_FLAGS_NONE,
                                   on_sni_watcher_appeared, NULL, app, NULL);
}

/* ==================== UI State & Refresh Helpers ==================== */

static void update_sidebar_telemetry(App *app) {
    if (app->sb_rss_label) {
        char buf[32];
        snprintf(buf, sizeof(buf), "%.0f MB", (double)current_rss_kb() / 1024.0);
        gtk_label_set_text(GTK_LABEL(app->sb_rss_label), buf);
    }
    if (app->sb_spec_label) {
        char buf[64];
        if (app->model_mb > 0.1) snprintf(buf, sizeof(buf), "%.1f MB · %dT · B%d", app->model_mb, app->cfg.threads, app->cfg.beam);
        else snprintf(buf, sizeof(buf), "%dT · B%d", app->cfg.threads, app->cfg.beam);
        gtk_label_set_text(GTK_LABEL(app->sb_spec_label), buf);
    }
}

static gboolean on_stats_timer(gpointer data) {
    update_sidebar_telemetry((App *)data);
    return G_SOURCE_CONTINUE;
}

static void update_text_counts(App *app) {
    GtkTextIter s, e;
    gtk_text_buffer_get_bounds(app->text_buf, &s, &e);
    char *txt = gtk_text_buffer_get_text(app->text_buf, &s, &e, FALSE);
    int w = count_words(txt);
    glong ch = g_utf8_strlen(txt, -1);
    char buf[64];
    snprintf(buf, sizeof(buf), "%dw · %ldc", w, ch);
    gtk_label_set_text(GTK_LABEL(app->counts_label), buf);
    if (app->dictate_empty) {
        gtk_widget_set_visible(app->dictate_empty, ch == 0 && app->state != STATE_RECORDING);
    }
    g_free(txt);
}

static void app_set_state(App *app, AppState st) {
    app->state = st;
    gtk_widget_remove_css_class(app->rec_btn, "primary-btn-rec");
    gtk_widget_remove_css_class(app->wave_card, "surface-rec");

    if (st == STATE_NO_MODEL) {
        gtk_label_set_text(GTK_LABEL(app->sb_state_label), "No model");
        gtk_button_set_label(GTK_BUTTON(app->rec_btn), "Select Model");
        gtk_widget_set_sensitive(app->rec_btn, FALSE);
        gtk_widget_set_visible(app->cancel_btn, FALSE);
        app->wave_rgb[0] = 0.42; app->wave_rgb[1] = 0.45; app->wave_rgb[2] = 0.56;
    } else if (st == STATE_LOADING) {
        gtk_label_set_text(GTK_LABEL(app->sb_state_label), "Loading…");
        gtk_button_set_label(GTK_BUTTON(app->rec_btn), "Loading…");
        gtk_widget_set_sensitive(app->rec_btn, FALSE);
        gtk_widget_set_visible(app->cancel_btn, FALSE);
        app->wave_rgb[0] = 0.898; app->wave_rgb[1] = 0.710; app->wave_rgb[2] = 0.404;
    } else if (st == STATE_IDLE) {
        gtk_label_set_text(GTK_LABEL(app->sb_state_label), "Ready");
        gtk_button_set_label(GTK_BUTTON(app->rec_btn), "●  Record");
        gtk_widget_set_sensitive(app->rec_btn, TRUE);
        gtk_widget_set_visible(app->cancel_btn, FALSE);
        app->wave_rgb[0] = 0.357; app->wave_rgb[1] = 0.549; app->wave_rgb[2] = 1.0;
        for (int i = 0; i < WAVE_BARS; i++) app->wave_levels[i] = 0.05;
        gtk_label_set_text(GTK_LABEL(app->wave_db_label), "IDLE");
    } else if (st == STATE_RECORDING) {
        gtk_widget_add_css_class(app->rec_btn, "primary-btn-rec");
        gtk_widget_add_css_class(app->wave_card, "surface-rec");
        gtk_label_set_text(GTK_LABEL(app->sb_state_label), "Recording");
        gtk_button_set_label(GTK_BUTTON(app->rec_btn), "■  Stop");
        gtk_widget_set_sensitive(app->rec_btn, TRUE);
        gtk_widget_set_visible(app->cancel_btn, TRUE);
        app->wave_rgb[0] = 0.937; app->wave_rgb[1] = 0.373; app->wave_rgb[2] = 0.463;
    } else if (st == STATE_STOPPING) {
        gtk_label_set_text(GTK_LABEL(app->sb_state_label), "Finishing…");
        gtk_widget_set_sensitive(app->rec_btn, FALSE);
        gtk_widget_set_visible(app->cancel_btn, FALSE);
        app->wave_rgb[0] = 0.898; app->wave_rgb[1] = 0.710; app->wave_rgb[2] = 0.404;
    }
    update_text_counts(app);
    ensure_anim_running(app);
    if (app->brand_dot) gtk_widget_queue_draw(app->brand_dot);
    gtk_widget_queue_draw(app->wave_area);
    update_sidebar_telemetry(app);
    sni_notify_change(app);
}

static void refresh_model_dropdown(App *app) {
    discover_models_into(app);
    app->syncing_ui = true;

    GtkStringList *list = gtk_string_list_new(NULL);
    guint sel = 0;
    for (guint i = 0; i < app->discovered_models->len; i++) {
        const char *p = app->discovered_models->pdata[i];
        char *base = g_path_get_basename(p);
        gtk_string_list_append(list, base);
        g_free(base);
        if (app->cfg.model_path && strcmp(p, app->cfg.model_path) == 0) sel = i;
    }
    gtk_drop_down_set_model(GTK_DROP_DOWN(app->set_model_dd), G_LIST_MODEL(list));
    if (app->discovered_models->len > 0) gtk_drop_down_set_selected(GTK_DROP_DOWN(app->set_model_dd), sel);
    g_object_unref(list);

    /* Paragraphs (.tpar) dropdown */
    GtkStringList *plist = gtk_string_list_new(NULL);
    gtk_string_list_append(plist, "Off");
    guint psel = 0;
    for (guint i = 0; i < app->discovered_paras->len; i++) {
        const char *p = app->discovered_paras->pdata[i];
        char *base = g_path_get_basename(p);
        gtk_string_list_append(plist, base);
        g_free(base);
        if (app->cfg.para_path && strcmp(p, app->cfg.para_path) == 0) psel = i + 1;
    }
    gtk_drop_down_set_model(GTK_DROP_DOWN(app->set_para_dd), G_LIST_MODEL(plist));
    gtk_drop_down_set_selected(GTK_DROP_DOWN(app->set_para_dd), psel);
    g_object_unref(plist);

    /* Silero VAD (.onnx) dropdown */
    GtkStringList *vlist = gtk_string_list_new(NULL);
    gtk_string_list_append(vlist, "Auto (cached)");
    guint vsel = 0;
    for (guint i = 0; i < app->discovered_vads->len; i++) {
        const char *p = app->discovered_vads->pdata[i];
        char *base = g_path_get_basename(p);
        gtk_string_list_append(vlist, base);
        g_free(base);
        if (app->cfg.vad_path && strcmp(p, app->cfg.vad_path) == 0) vsel = i + 1;
    }
    gtk_drop_down_set_model(GTK_DROP_DOWN(app->set_vad_dd), G_LIST_MODEL(vlist));
    gtk_drop_down_set_selected(GTK_DROP_DOWN(app->set_vad_dd), vsel);
    g_object_unref(vlist);

    if (app->cfg.model_path && app->cfg.model_path[0]) {
        char *base = g_path_get_basename(app->cfg.model_path);
        gtk_label_set_text(GTK_LABEL(app->sb_model_label), base);
        g_free(base);
    } else {
        gtk_label_set_text(GTK_LABEL(app->sb_model_label), "No model");
    }
    app->syncing_ui = false;
}

/* ==================== Custom Cairo Pill Toggle ==================== */

typedef void (*PillToggleCb)(App *app, bool active);

static void pill_toggle_draw(GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer ud) {
    (void)area;
    GtkWidget *btn = (GtkWidget *)ud;
    bool on = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "active")) != 0;
    double tw = 36.0, th = 20.0;
    double x = (w - tw) / 2.0, y = (h - th) / 2.0, r = th / 2.0;

    /* Track */
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + tw - r, y + r, r, -M_PI / 2.0, M_PI / 2.0);
    cairo_arc(cr, x + r, y + r, r, M_PI / 2.0, 3.0 * M_PI / 2.0);
    cairo_close_path(cr);
    if (on) {
        cairo_set_source_rgb(cr, 0.357, 0.549, 1.0);
        cairo_fill(cr);
    } else {
        cairo_set_source_rgb(cr, 0.133, 0.153, 0.212);
        cairo_fill_preserve(cr);
        cairo_set_source_rgb(cr, 0.20, 0.23, 0.31);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
    }

    /* Thumb */
    double cx = on ? (x + tw - r) : (x + r);
    cairo_arc(cr, cx, y + r, 7.0, 0, 2.0 * M_PI);
    if (on) cairo_set_source_rgb(cr, 0.96, 0.97, 1.0);
    else cairo_set_source_rgb(cr, 0.60, 0.64, 0.75);
    cairo_fill(cr);
}

static void on_pill_toggle_clicked(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    bool cur = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "active")) != 0;
    bool next = !cur;
    g_object_set_data(G_OBJECT(btn), "active", GINT_TO_POINTER(next ? 1 : 0));
    GtkWidget *da = gtk_button_get_child(btn);
    if (da) gtk_widget_queue_draw(da);
    PillToggleCb cb = (PillToggleCb)g_object_get_data(G_OBJECT(btn), "cb");
    if (cb && !app->syncing_ui) cb(app, next);
}

static GtkWidget *make_pill_toggle(App *app, PillToggleCb cb) {
    GtkWidget *btn = gtk_button_new();
    gtk_widget_add_css_class(btn, "pill-toggle");
    GtkWidget *da = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(da), 38);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(da), 22);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(da), pill_toggle_draw, btn, NULL);
    gtk_button_set_child(GTK_BUTTON(btn), da);
    g_object_set_data(G_OBJECT(btn), "cb", (gpointer)cb);
    g_signal_connect(btn, "clicked", G_CALLBACK(on_pill_toggle_clicked), app);
    return btn;
}

static void pill_toggle_set(GtkWidget *btn, bool on) {
    if (!btn) return;
    g_object_set_data(G_OBJECT(btn), "active", GINT_TO_POINTER(on ? 1 : 0));
    GtkWidget *da = gtk_button_get_child(GTK_BUTTON(btn));
    if (da) gtk_widget_queue_draw(da);
}

/* ==================== Human Language Names & Dynamic Chips ==================== */

static const char *lang_display_name(const char *code) {
    if (!code || !code[0]) return "Auto";
    static const struct { const char *c; const char *name; } map[] = {
        {"auto", "Auto"}, {"en", "English"}, {"ru", "Russian"}, {"uk", "Ukrainian"},
        {"be", "Belarusian"}, {"kk", "Kazakh"}, {"de", "German"}, {"fr", "French"},
        {"es", "Spanish"}, {"it", "Italian"}, {"pt", "Portuguese"}, {"nl", "Dutch"},
        {"pl", "Polish"}, {"cs", "Czech"}, {"sk", "Slovak"}, {"ro", "Romanian"},
        {"bg", "Bulgarian"}, {"sr", "Serbian"}, {"hr", "Croatian"}, {"sl", "Slovenian"},
        {"sv", "Swedish"}, {"no", "Norwegian"}, {"da", "Danish"}, {"fi", "Finnish"},
        {"et", "Estonian"}, {"lv", "Latvian"}, {"lt", "Lithuanian"}, {"el", "Greek"},
        {"tr", "Turkish"}, {"ar", "Arabic"}, {"he", "Hebrew"}, {"fa", "Persian"},
        {"hi", "Hindi"}, {"bn", "Bengali"}, {"ur", "Urdu"}, {"zh", "Chinese"},
        {"ja", "Japanese"}, {"ko", "Korean"}, {"vi", "Vietnamese"}, {"th", "Thai"},
        {"id", "Indonesian"}, {"ms", "Malay"}, {"tl", "Tagalog"}, {"ka", "Georgian"},
        {"hy", "Armenian"}, {"az", "Azerbaijani"}, {"uz", "Uzbek"},
        {"uz_cyrillic", "Uzbek (Cyr)"}, {"uz_latin", "Uzbek (Lat)"},
        {"tg", "Tajik"}, {"ky", "Kyrgyz"}, {"mn", "Mongolian"}, {"hu", "Hungarian"},
        {"ca", "Catalan"}, {"gl", "Galician"}, {"eu", "Basque"}, {"sw", "Swahili"},
        {"af", "Afrikaans"}, {"ta", "Tamil"}, {"te", "Telugu"}, {"mr", "Marathi"},
        {"gu", "Gujarati"}, {"kn", "Kannada"}, {"ml", "Malayalam"}, {"pa", "Punjabi"},
        {NULL, NULL}
    };
    for (int i = 0; map[i].c; i++) {
        if (g_ascii_strcasecmp(code, map[i].c) == 0) return map[i].name;
    }
    return code;
}

typedef struct {
    GtkWidget *btn;
    char *orig_label;
} FlashCtx;

static gboolean restore_btn_label_cb(gpointer data) {
    FlashCtx *fc = (FlashCtx *)data;
    if (GTK_IS_BUTTON(fc->btn)) {
        gtk_button_set_label(GTK_BUTTON(fc->btn), fc->orig_label);
        gtk_widget_remove_css_class(fc->btn, "btn-copied");
    }
    g_object_unref(fc->btn);
    g_free(fc->orig_label);
    g_free(fc);
    return G_SOURCE_REMOVE;
}

static void flash_btn_copied(GtkButton *btn) {
    if (!btn) return;
    const char *cur = gtk_button_get_label(btn);
    if (!cur || strcmp(cur, "Copied ✓") == 0) return;
    FlashCtx *fc = g_new0(FlashCtx, 1);
    fc->btn = g_object_ref(GTK_WIDGET(btn));
    fc->orig_label = g_strdup(cur);
    gtk_button_set_label(btn, "Copied ✓");
    gtk_widget_add_css_class(GTK_WIDGET(btn), "btn-copied");
    g_timeout_add(1100, restore_btn_label_cb, fc);
}

static bool lang_is_selected(const char *cfg_lang, const char *code) {
    if (!cfg_lang || !cfg_lang[0] || g_ascii_strcasecmp(cfg_lang, "auto") == 0) return false;
    char **parts = g_strsplit(cfg_lang, ",", -1);
    bool found = false;
    for (int i = 0; parts[i]; i++) {
        char *p = g_strstrip(parts[i]);
        if (g_ascii_strcasecmp(p, code) == 0) { found = true; break; }
    }
    g_strfreev(parts);
    return found;
}

static char *format_lang_human(const char *cfg_lang, guint model_lang_count) {
    if (!cfg_lang || !cfg_lang[0] || g_ascii_strcasecmp(cfg_lang, "auto") == 0) {
        if (model_lang_count > 1) return g_strdup_printf("Auto (All %u)", model_lang_count);
        return g_strdup("Auto");
    }
    char **parts = g_strsplit(cfg_lang, ",", -1);
    GString *out = g_string_new("");
    for (int i = 0; parts[i]; i++) {
        char *p = g_strstrip(parts[i]);
        if (!p[0]) continue;
        if (out->len > 0) g_string_append(out, " + ");
        g_string_append(out, lang_display_name(p));
    }
    g_strfreev(parts);
    if (out->len == 0) { g_string_free(out, TRUE); return g_strdup("Auto"); }
    return g_string_free(out, FALSE);
}

static void refresh_lang_dropdowns(App *app);

static void on_lang_chip_clicked(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    const char *code = (const char *)g_object_get_data(G_OBJECT(btn), "lang_code");
    if (!code || strcmp(code, "auto") == 0) {
        g_free(app->cfg.language);
        app->cfg.language = g_strdup("auto");
    } else {
        GPtrArray *sel = g_ptr_array_new_with_free_func(g_free);
        bool was_auto = (!app->cfg.language || !app->cfg.language[0] || g_ascii_strcasecmp(app->cfg.language, "auto") == 0);
        if (was_auto) {
            g_ptr_array_add(sel, g_strdup(code));
        } else {
            bool present = false;
            for (guint i = 0; i < app->model_langs->len; i++) {
                const char *mc = app->model_langs->pdata[i];
                bool is_this = (g_ascii_strcasecmp(mc, code) == 0);
                bool in_cur = lang_is_selected(app->cfg.language, mc);
                if (is_this) {
                    if (!in_cur) g_ptr_array_add(sel, g_strdup(mc));
                    present = true;
                } else if (in_cur) {
                    g_ptr_array_add(sel, g_strdup(mc));
                }
            }
            if (!present) g_ptr_array_add(sel, g_strdup(code));
        }
        g_free(app->cfg.language);
        if (sel->len == 0 || sel->len >= app->model_langs->len) {
            app->cfg.language = g_strdup("auto");
        } else {
            GString *joined = g_string_new("");
            for (guint i = 0; i < sel->len; i++) {
                if (i > 0) g_string_append_c(joined, ',');
                g_string_append(joined, (char *)sel->pdata[i]);
            }
            app->cfg.language = g_string_free(joined, FALSE);
        }
        g_ptr_array_unref(sel);
    }
    app_save_settings(app);
    refresh_lang_dropdowns(app);
}

static void refresh_lang_dropdowns(App *app) {
    app->syncing_ui = true;

    /* Sanitize saved language list against currently loaded model languages */
    if (app->model_langs->len > 0 && app->cfg.language && g_ascii_strcasecmp(app->cfg.language, "auto") != 0) {
        GString *valid = g_string_new("");
        guint count = 0;
        for (guint i = 0; i < app->model_langs->len; i++) {
            const char *mc = app->model_langs->pdata[i];
            if (lang_is_selected(app->cfg.language, mc)) {
                if (valid->len > 0) g_string_append_c(valid, ',');
                g_string_append(valid, mc);
                count++;
            }
        }
        g_free(app->cfg.language);
        if (count == 0 || count >= app->model_langs->len) app->cfg.language = g_strdup("auto");
        else app->cfg.language = g_strdup(valid->str);
        g_string_free(valid, TRUE);
    }

    /* Rebuild quick dropdown on Dictate page with human names */
    GtkStringList *qlist = gtk_string_list_new(NULL);
    char *auto_lbl = (app->model_langs->len > 1)
        ? g_strdup_printf("Auto (%u langs)", app->model_langs->len)
        : g_strdup("Auto");
    gtk_string_list_append(qlist, auto_lbl);
    g_free(auto_lbl);
    guint sel = 0;
    bool is_multi = (app->cfg.language && strchr(app->cfg.language, ',') != NULL);
    for (guint i = 0; i < app->model_langs->len; i++) {
        const char *code = app->model_langs->pdata[i];
        gtk_string_list_append(qlist, lang_display_name(code));
        if (!is_multi && app->cfg.language && g_ascii_strcasecmp(app->cfg.language, code) == 0) sel = i + 1;
    }
    if (is_multi) {
        char *ml = format_lang_human(app->cfg.language, app->model_langs->len);
        gtk_string_list_append(qlist, ml);
        g_free(ml);
        sel = app->model_langs->len + 1;
    }
    gtk_drop_down_set_model(GTK_DROP_DOWN(app->quick_lang_dd), G_LIST_MODEL(qlist));
    gtk_drop_down_set_selected(GTK_DROP_DOWN(app->quick_lang_dd), sel);
    g_object_unref(qlist);

    /* Update dynamic explanatory subtitle in Settings */
    if (app->set_lang_subtitle) {
        char *mbase = (app->cfg.model_path && app->cfg.model_path[0]) ? g_path_get_basename(app->cfg.model_path) : g_strdup("model");
        char *sub = NULL;
        if (app->model_langs->len == 0) {
            sub = g_strdup("Load a .tzf model above — its supported languages will appear here automatically");
        } else if (app->model_langs->len == 1) {
            sub = g_strdup_printf("%s supports %s only — switches automatically with any other .tzf model",
                                  mbase, lang_display_name(app->model_langs->pdata[0]));
        } else {
            sub = g_strdup_printf("%u languages detected inside %s — updates automatically when you switch models",
                                  app->model_langs->len, mbase);
        }
        gtk_label_set_text(GTK_LABEL(app->set_lang_subtitle), sub);
        g_free(sub); g_free(mbase);
    }

    /* Rebuild dynamic multi-select language chips in Settings */
    if (app->set_lang_flow) {
        GtkWidget *child;
        while ((child = gtk_widget_get_first_child(app->set_lang_flow)) != NULL) {
            gtk_flow_box_remove(GTK_FLOW_BOX(app->set_lang_flow), child);
        }
        bool is_auto = (!app->cfg.language || !app->cfg.language[0] || g_ascii_strcasecmp(app->cfg.language, "auto") == 0);
        if (app->model_langs->len > 1) {
            char *al = g_strdup_printf("Auto (All %u)", app->model_langs->len);
            GtkWidget *abtn = gtk_button_new_with_label(al);
            g_free(al);
            gtk_widget_add_css_class(abtn, "lang-chip");
            if (is_auto) gtk_widget_add_css_class(abtn, "lang-chip-active");
            gtk_widget_set_tooltip_text(abtn, "Detect any language supported by the loaded model");
            g_object_set_data_full(G_OBJECT(abtn), "lang_code", g_strdup("auto"), g_free);
            g_signal_connect(abtn, "clicked", G_CALLBACK(on_lang_chip_clicked), app);
            gtk_flow_box_append(GTK_FLOW_BOX(app->set_lang_flow), abtn);
        }

        for (guint i = 0; i < app->model_langs->len; i++) {
            const char *code = app->model_langs->pdata[i];
            const char *hname = lang_display_name(code);
            GtkWidget *cb = gtk_button_new_with_label(hname);
            gtk_widget_add_css_class(cb, "lang-chip");
            char tip[64]; snprintf(tip, sizeof(tip), "%s (%s)", hname, code);
            gtk_widget_set_tooltip_text(cb, tip);
            bool active = (app->model_langs->len == 1) || (!is_auto && lang_is_selected(app->cfg.language, code));
            if (active) gtk_widget_add_css_class(cb, "lang-chip-active");
            g_object_set_data_full(G_OBJECT(cb), "lang_code", g_strdup(code), g_free);
            g_signal_connect(cb, "clicked", G_CALLBACK(on_lang_chip_clicked), app);
            gtk_flow_box_append(GTK_FLOW_BOX(app->set_lang_flow), cb);
        }
    }

    char *badge = format_lang_human(app->cfg.language, app->model_langs->len);
    gtk_button_set_label(GTK_BUTTON(app->lang_badge), badge);
    if (app->file_ctx_label) {
        char *mbase = (app->cfg.model_path && app->cfg.model_path[0]) ? g_path_get_basename(app->cfg.model_path) : g_strdup("No model");
        char *fc = g_strdup_printf("%s · %s", mbase, badge);
        gtk_label_set_text(GTK_LABEL(app->file_ctx_label), fc);
        g_free(fc); g_free(mbase);
    }
    g_free(badge);
    app->syncing_ui = false;
}

static void refresh_mic_dropdown(App *app) {
    discover_mics(app);
    app->syncing_ui = true;
    GtkStringList *list = gtk_string_list_new(NULL);
    guint sel = 0;
    for (guint i = 0; i < app->mics->len; i++) {
        MicDevice *m = app->mics->pdata[i];
        gtk_string_list_append(list, m->description);
        if (app->cfg.mic_source && strcmp(m->name, app->cfg.mic_source) == 0) sel = i;
    }
    gtk_drop_down_set_model(GTK_DROP_DOWN(app->set_mic_dd), G_LIST_MODEL(list));
    gtk_drop_down_set_selected(GTK_DROP_DOWN(app->set_mic_dd), sel);
    g_object_unref(list);
    gtk_button_set_label(GTK_BUTTON(app->mic_badge), active_mic_label(app));
    app->syncing_ui = false;
}

static void sync_segmented_controls(App *app) {
    for (int i = 0; i < THREAD_PRESET_COUNT; i++) {
        if (app->cfg.threads == THREAD_PRESETS[i]) gtk_widget_add_css_class(app->set_thread_btns[i], "seg-btn-active");
        else gtk_widget_remove_css_class(app->set_thread_btns[i], "seg-btn-active");
    }
    for (int i = 0; i < BEAM_PRESET_COUNT; i++) {
        if (app->cfg.beam == BEAM_PRESETS[i]) gtk_widget_add_css_class(app->set_beam_btns[i], "seg-btn-active");
        else gtk_widget_remove_css_class(app->set_beam_btns[i], "seg-btn-active");
    }
    for (int i = 0; i < HUD_POS_COUNT; i++) {
        bool match = app->cfg.hud_position && strcmp(app->cfg.hud_position, HUD_POS_IDS[i]) == 0;
        if (match) gtk_widget_add_css_class(app->set_hud_pos_btns[i], "hud-cell-active");
        else gtk_widget_remove_css_class(app->set_hud_pos_btns[i], "hud-cell-active");
    }
}

static void sync_settings_widgets(App *app) {
    app->syncing_ui = true;
    Cfg *c = &app->cfg;

    sync_segmented_controls(app);
    pill_toggle_set(app->set_low_cpu_sw, c->low_cpu);
    gtk_editable_set_text(GTK_EDITABLE(app->set_ctx_title), c->context_title ? c->context_title : "");

    char b1[32];
    pill_toggle_set(app->set_sound_sw, c->sound_enabled);
    gtk_range_set_value(GTK_RANGE(app->set_vol_scale), c->sound_volume);
    snprintf(b1, sizeof(b1), "%d%%", c->sound_volume);
    gtk_label_set_text(GTK_LABEL(app->set_vol_val), b1);

    pill_toggle_set(app->set_hud_sw, c->hud_enabled);
    pill_toggle_set(app->set_hud_text_sw, c->hud_show_text);

    pill_toggle_set(app->set_paste_sw, c->auto_paste);
    pill_toggle_set(app->set_copy_sw, c->auto_copy);
    pill_toggle_set(app->set_space_sw, c->trailing_space);
    pill_toggle_set(app->set_hidden_sw, c->start_hidden);
    pill_toggle_set(app->set_autostart_sw, c->autostart);

    update_sidebar_telemetry(app);
    app->syncing_ui = false;
}

/* ==================== History View ==================== */

static void on_hist_copy_btn(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    const char *txt = g_object_get_data(G_OBJECT(btn), "transcript");
    if (txt && txt[0]) {
        copy_clipboard(txt);
        gtk_label_set_text(GTK_LABEL(app->meta_label), "Copied from history.");
    }
}

static void on_hist_del_btn(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    guint idx = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(btn), "hindex"));
    if (idx < app->history->len) {
        g_ptr_array_remove_index(app->history, idx);
        save_history(app);
        rebuild_history_list(app);
    }
}

static void rebuild_history_list(App *app) {
    if (!app->hist_list) return;
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(app->hist_list)) != NULL) {
        gtk_list_box_remove(GTK_LIST_BOX(app->hist_list), child);
    }
    const char *q = app->hist_search ? gtk_editable_get_text(GTK_EDITABLE(app->hist_search)) : "";
    char *qlow = g_utf8_strdown(q ? q : "", -1);
    guint shown = 0;

    for (guint i = 0; i < app->history->len; i++) {
        HistItem *h = app->history->pdata[i];
        if (qlow[0]) {
            char *tlow = g_utf8_strdown(h->text, -1);
            bool match = (strstr(tlow, qlow) != NULL);
            g_free(tlow);
            if (!match) continue;
        }
        shown++;
        GtkWidget *row = gtk_list_box_row_new();
        GtkWidget *vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);

        /* Text-first visual hierarchy */
        GtkWidget *tl = gtk_label_new(h->text);
        gtk_label_set_xalign(GTK_LABEL(tl), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(tl), TRUE);
        gtk_label_set_lines(GTK_LABEL(tl), 3);
        gtk_label_set_ellipsize(GTK_LABEL(tl), PANGO_ELLIPSIZE_END);
        gtk_widget_add_css_class(tl, "hist-text");

        /* Quiet metadata + crisp Cairo vector action buttons below */
        GtkWidget *bot = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        GtkWidget *ts = gtk_label_new(h->stamp);
        gtk_widget_add_css_class(ts, "mono");
        GtkWidget *lg = gtk_label_new(lang_display_name(h->lang));
        gtk_widget_add_css_class(lg, "chip");
        char stats[64];
        snprintf(stats, sizeof(stats), "%.1fs · %dw", h->duration_s, count_words(h->text));
        GtkWidget *st = gtk_label_new(stats);
        gtk_widget_add_css_class(st, "muted");
        GtkWidget *sp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_set_hexpand(sp, TRUE);

        GtkWidget *cbtn = gtk_button_new();
        gtk_widget_add_css_class(cbtn, "icon-btn-subtle");
        gtk_widget_set_tooltip_text(cbtn, "Copy transcript");
        gtk_button_set_child(GTK_BUTTON(cbtn), make_vector_icon(ICON_COPY, 14, 0));
        g_object_set_data_full(G_OBJECT(cbtn), "transcript", g_strdup(h->text), g_free);
        g_signal_connect(cbtn, "clicked", G_CALLBACK(on_hist_copy_btn), app);

        GtkWidget *dbtn = gtk_button_new();
        gtk_widget_add_css_class(dbtn, "icon-btn-danger");
        gtk_widget_set_tooltip_text(dbtn, "Delete");
        gtk_button_set_child(GTK_BUTTON(dbtn), make_vector_icon(ICON_TRASH, 14, 2));
        g_object_set_data(G_OBJECT(dbtn), "hindex", GUINT_TO_POINTER(i));
        g_signal_connect(dbtn, "clicked", G_CALLBACK(on_hist_del_btn), app);

        gtk_box_append(GTK_BOX(bot), ts);
        gtk_box_append(GTK_BOX(bot), lg);
        gtk_box_append(GTK_BOX(bot), st);
        gtk_box_append(GTK_BOX(bot), sp);
        gtk_box_append(GTK_BOX(bot), cbtn);
        gtk_box_append(GTK_BOX(bot), dbtn);

        gtk_box_append(GTK_BOX(vbox), tl);
        gtk_box_append(GTK_BOX(vbox), bot);

        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), vbox);
        gtk_list_box_append(GTK_LIST_BOX(app->hist_list), row);
    }
    if (app->hist_stack) {
        if (shown == 0) {
            if (app->hist_empty_title) {
                gtk_label_set_text(GTK_LABEL(app->hist_empty_title),
                    qlow[0] ? "No matching transcripts" : "No transcripts yet");
            }
            gtk_stack_set_visible_child_name(GTK_STACK(app->hist_stack), "empty");
        } else {
            gtk_stack_set_visible_child_name(GTK_STACK(app->hist_stack), "list");
        }
    }
    g_free(qlow);

    char cbuf[64];
    snprintf(cbuf, sizeof(cbuf), "%u of %u", shown, app->history->len);
    gtk_label_set_text(GTK_LABEL(app->hist_count_label), cbuf);
    if (app->nav_hist_pill) {
        char nbuf[16];
        snprintf(nbuf, sizeof(nbuf), "%u", app->history->len);
        gtk_label_set_text(GTK_LABEL(app->nav_hist_pill), nbuf);
        gtk_widget_set_visible(app->nav_hist_pill, app->history->len > 0);
    }
}

static void append_history(App *app, const char *lang, double dur_s, const char *text) {
    time_t t = time(NULL);
    struct tm tm_now;
    localtime_r(&t, &tm_now);
    char ts[16];
    strftime(ts, sizeof(ts), "%H:%M:%S", &tm_now);

    HistItem *it = g_new0(HistItem, 1);
    it->stamp = g_strdup(ts);
    it->lang = g_ascii_strup(lang && lang[0] ? lang : "auto", -1);
    it->duration_s = dur_s;
    it->text = g_strdup(text);
    g_ptr_array_insert(app->history, 0, it);
    while ((int)app->history->len > app->cfg.max_history) {
        g_ptr_array_remove_index(app->history, app->history->len - 1);
    }
    save_history(app);
    rebuild_history_list(app);
}

/* ==================== Async Model Loader ==================== */

typedef struct {
    App *app;
    char *path;
    char *para_path;
    char *vad_path;
    int threads;
    tinyasr_models *models;
    double load_ms;
    double file_mb;
    char err[512];
} LoadJob;

static gboolean on_model_loaded_idle(gpointer data) {
    LoadJob *job = (LoadJob *)data;
    App *app = job->app;
    if (job->models) {
        pthread_mutex_lock(&app->model_mu);
        if (app->models) tinyasr_free(app->models);
        app->models = job->models;
        pthread_mutex_unlock(&app->model_mu);

        g_free(app->cfg.model_path);
        app->cfg.model_path = g_strdup(job->path);
        app->load_ms = job->load_ms;
        app->chunk_ms = tinyasr_chunk_ms(app->models);
        app->model_mb = job->file_mb;

        g_ptr_array_set_size(app->model_langs, 0);
        uint32_t lc = tinyasr_lang_count(app->models);
        GString *lang_summary = g_string_new("");
        for (uint32_t i = 0; i < lc; i++) {
            const char *code = tinyasr_lang(app->models, i);
            if (code) {
                g_ptr_array_add(app->model_langs, g_strdup(code));
                if (lang_summary->len > 0) g_string_append(lang_summary, ", ");
                g_string_append(lang_summary, lang_display_name(code));
            }
        }
        refresh_lang_dropdowns(app);
        refresh_model_dropdown(app);
        char *base = g_path_get_basename(app->cfg.model_path);
        const char *para_tag = (app->cfg.para_path && app->cfg.para_path[0]) ? " · +paragraphs" : "";
        char *info = g_strdup_printf("%.1f MB · %u langs (%s)%s · loaded in %.0f ms",
                                     app->model_mb, lc, lang_summary->str, para_tag, app->load_ms);
        gtk_label_set_text(GTK_LABEL(app->set_model_info), info);
        char *meta = g_strdup_printf("Loaded %s in %.0f ms · %s%s · %d threads",
                                     base, app->load_ms, lang_summary->str, para_tag, app->cfg.threads);
        gtk_label_set_text(GTK_LABEL(app->meta_label), meta);
        g_free(info); g_free(meta); g_free(base);
        g_string_free(lang_summary, TRUE);
        app_set_state(app, STATE_IDLE);
    } else {
        char *msg = g_strdup_printf("Load error: %s", job->err[0] ? job->err : "unknown");
        gtk_label_set_text(GTK_LABEL(app->meta_label), msg);
        gtk_label_set_text(GTK_LABEL(app->set_model_info), msg);
        g_free(msg);
        app_set_state(app, app->models ? STATE_IDLE : STATE_NO_MODEL);
    }
    g_free(job->path); g_free(job->para_path); g_free(job->vad_path); g_free(job);
    return G_SOURCE_REMOVE;
}

static void *load_model_thread(void *arg) {
    LoadJob *job = (LoadJob *)arg;
    struct stat st;
    if (stat(job->path, &st) == 0) job->file_mb = (double)st.st_size / (1024.0 * 1024.0);
    double t0 = now_sec();
    job->models = tinyasr_load_file(job->path, job->vad_path, job->err, sizeof(job->err));
    if (job->models) {
        tinyasr_set_threads(job->models, job->threads > 0 ? (uint32_t)job->threads : 4);
        if (job->para_path && job->para_path[0]) {
            char perr[256] = {0};
            tinyasr_set_para_file(job->models, job->para_path, perr, sizeof(perr));
        }
    }
    job->load_ms = (now_sec() - t0) * 1000.0;
    g_idle_add(on_model_loaded_idle, job);
    return NULL;
}

static void app_select_model_async(App *app, const char *path) {
    if (!path || !path[0]) {
        app_set_state(app, STATE_NO_MODEL);
        gtk_label_set_text(GTK_LABEL(app->meta_label), "Select a .tzf model in Settings to start.");
        return;
    }
    char *rp = realpath(path, NULL);
    char *resolved = rp ? g_strdup(rp) : g_strdup(path);
    free(rp);
    g_free(app->cfg.model_path);
    app->cfg.model_path = g_strdup(resolved);
    app_save_settings(app);
    app_set_state(app, STATE_LOADING);

    char *base = g_path_get_basename(resolved);
    char *msg = g_strdup_printf("Loading %s…", base);
    gtk_label_set_text(GTK_LABEL(app->meta_label), msg);
    gtk_label_set_text(GTK_LABEL(app->set_model_info), msg);
    g_free(msg); g_free(base);

    const char *vad = (app->cfg.vad_path && app->cfg.vad_path[0]) ? app->cfg.vad_path : app->default_vad_path;

    LoadJob *job = g_new0(LoadJob, 1);
    job->app = app;
    job->path = resolved;
    job->para_path = g_strdup(app->cfg.para_path ? app->cfg.para_path : "");
    job->vad_path = g_strdup(vad ? vad : "");
    job->threads = app->cfg.threads;
    pthread_t th;
    pthread_create(&th, NULL, load_model_thread, job);
    pthread_detach(th);
}

/* ==================== Recording & Live Streaming Worker ==================== */

typedef struct {
    App *app;
    int kind; /* 0=level, 1=update, 2=done, 3=cancelled, 4=error */
    double rms;
    double db;
    double elapsed;
    double flush_ms;
    char *committed;
    char *draft;
    char *lang;
} RecEvent;

static gboolean on_rec_event_idle(gpointer data) {
    RecEvent *ev = (RecEvent *)data;
    App *app = ev->app;
    if (ev->kind == 0) {
        if (app->state == STATE_RECORDING) {
            int sec = (int)ev->elapsed;
            char tbuf[16];
            snprintf(tbuf, sizeof(tbuf), "%02d:%02d", sec / 60, sec % 60);
            gtk_label_set_text(GTK_LABEL(app->timer_label), tbuf);
            gtk_label_set_text(GTK_LABEL(app->hud_timer), tbuf);

            char dbbuf[24];
            snprintf(dbbuf, sizeof(dbbuf), "%+.0f dB", ev->db);
            gtk_label_set_text(GTK_LABEL(app->wave_db_label), dbbuf);

            double lvl = fmax(0.08, fmin(1.0, ev->rms * 1.7 + 0.08));
            memmove(&app->wave_levels[0], &app->wave_levels[1], (WAVE_BARS - 1) * sizeof(double));
            app->wave_levels[WAVE_BARS - 1] = lvl;
            gtk_widget_queue_draw(app->wave_area);

            memmove(&app->hud_levels[0], &app->hud_levels[1], (HUD_BARS - 1) * sizeof(double));
            app->hud_levels[HUD_BARS - 1] = lvl;
            gtk_widget_queue_draw(app->hud_bars);
        }
    } else if (ev->kind == 1) {
        if (ev->lang && ev->lang[0]) {
            gtk_button_set_label(GTK_BUTTON(app->lang_badge), lang_display_name(ev->lang));
            char *up = g_ascii_strup(ev->lang, -1);
            gtk_label_set_text(GTK_LABEL(app->hud_lang), up);
            g_free(up);
        }
        gtk_text_buffer_set_text(app->text_buf, ev->committed ? ev->committed : "", -1);
        if (ev->draft && ev->draft[0]) {
            GtkTextIter end;
            gtk_text_buffer_get_end_iter(app->text_buf, &end);
            gtk_text_buffer_insert_with_tags(app->text_buf, &end, ev->draft, -1, app->draft_tag, NULL);
        }
        update_text_counts(app);
        char *combined = g_strdup_printf("%s%s", ev->committed ? ev->committed : "", ev->draft ? ev->draft : "");
        g_strstrip(combined);
        if (combined[0]) {
            gtk_widget_remove_css_class(app->hud_text, "hud-muted");
            gtk_widget_add_css_class(app->hud_text, "hud-text");
            gtk_label_set_text(GTK_LABEL(app->hud_text), combined);
        }
        g_free(combined);
    } else if (ev->kind == 2) {
        app->rec_thread_running = false;
        const char *raw = ev->committed ? ev->committed : "";
        char *out_txt = (raw[0] && app->cfg.trailing_space) ? g_strdup_printf("%s ", raw) : g_strdup(raw);
        gtk_text_buffer_set_text(app->text_buf, raw, -1);
        update_text_counts(app);
        app_set_state(app, STATE_IDLE);
        if (raw[0]) {
            g_free(app->last_text);
            app->last_text = g_strdup(raw);
            append_history(app, ev->lang, ev->elapsed, raw);

            if (app->cfg.hud_enabled) {
                hud_set_mode(app, "done");
                gtk_widget_remove_css_class(app->hud_text, "hud-muted");
                gtk_widget_add_css_class(app->hud_text, "hud-text");
                gtk_label_set_text(GTK_LABEL(app->hud_text), raw);
                hud_cancel_hide(app);
                app->hud_hide_id = g_timeout_add((guint)app->cfg.hud_hide_ms, hud_hide_cb, app);
            }

            bool focused = gtk_widget_get_visible(app->main_win) && gtk_window_is_active(GTK_WINDOW(app->main_win));
            const char *act = "ready";
            if (app->cfg.auto_paste && !focused) { paste_universal(out_txt); act = "pasted"; }
            else if (app->cfg.auto_copy) { copy_clipboard(out_txt); act = "copied"; }

            char *up = g_ascii_strup(ev->lang && ev->lang[0] ? ev->lang : "auto", -1);
            char *meta = g_strdup_printf("%.1fs audio · flush %.0f ms · %s · %s", ev->elapsed, ev->flush_ms, up, act);
            gtk_label_set_text(GTK_LABEL(app->meta_label), meta);
            g_free(meta); g_free(up);
            sni_notify_change(app);
        } else {
            hud_cancel_hide(app);
            gtk_widget_set_visible(app->hud_win, FALSE);
            char *meta = g_strdup_printf("%.1fs audio · no speech detected", ev->elapsed);
            gtk_label_set_text(GTK_LABEL(app->meta_label), meta);
            g_free(meta);
        }
        g_free(out_txt);
    } else if (ev->kind == 3) {
        app->rec_thread_running = false;
        app_set_state(app, STATE_IDLE);
        hud_cancel_hide(app);
        gtk_widget_set_visible(app->hud_win, FALSE);
        gtk_label_set_text(GTK_LABEL(app->meta_label), "Recording cancelled.");
    } else if (ev->kind == 4) {
        app->rec_thread_running = false;
        app_set_state(app, app->models ? STATE_IDLE : STATE_NO_MODEL);
        hud_cancel_hide(app);
        gtk_widget_set_visible(app->hud_win, FALSE);
        char *msg = g_strdup_printf("Error: %s", ev->committed ? ev->committed : "recording failed");
        gtk_label_set_text(GTK_LABEL(app->meta_label), msg);
        g_free(msg);
    }
    g_free(ev->committed); g_free(ev->draft); g_free(ev->lang); g_free(ev);
    return G_SOURCE_REMOVE;
}

static void *recording_thread_fn(void *arg) {
    App *app = (App *)arg;
    double started = now_sec();
    GString *committed = g_string_new("");
    GString *draft = g_string_new("");
    char det_lang[32];
    g_strlcpy(det_lang, app->cfg.language ? app->cfg.language : "auto", sizeof(det_lang));

    if (app->stop_flag) {
        RecEvent *ev = g_new0(RecEvent, 1);
        ev->app = app; ev->kind = app->cancel_flag ? 3 : 2;
        ev->committed = g_strdup(""); ev->lang = g_strdup(det_lang);
        g_idle_add(on_rec_event_idle, ev);
        g_string_free(committed, TRUE); g_string_free(draft, TRUE);
        return NULL;
    }

    pthread_mutex_lock(&app->model_mu);
    tinyasr_models *m = app->models;
    const char *langs_arg = (app->cfg.language && strcmp(app->cfg.language, "auto") != 0 && app->cfg.language[0])
                          ? app->cfg.language : NULL;
    const char *start_arg = (app->cfg.start_lang && app->cfg.start_lang[0]) ? app->cfg.start_lang : NULL;
    tinyasr_session *sess = m ? tinyasr_session_new(m, langs_arg, start_arg, NULL,
                                                    (uint32_t)app->cfg.beam, app->cfg.low_cpu ? 1 : 0) : NULL;
    if (sess && ((app->cfg.context_title && app->cfg.context_title[0]) || (app->cfg.context_desc && app->cfg.context_desc[0]))) {
        tinyasr_session_set_context(sess,
            (app->cfg.context_title && app->cfg.context_title[0]) ? app->cfg.context_title : NULL,
            (app->cfg.context_desc && app->cfg.context_desc[0]) ? app->cfg.context_desc : NULL,
            NULL, (float)app->cfg.context_score / 10.0f);
    }
    pthread_mutex_unlock(&app->model_mu);

    if (!sess) {
        RecEvent *ev = g_new0(RecEvent, 1);
        ev->app = app; ev->kind = 4; ev->committed = g_strdup("tinyasr_session_new failed");
        g_idle_add(on_rec_event_idle, ev);
        g_string_free(committed, TRUE); g_string_free(draft, TRUE);
        return NULL;
    }

    int pfd[2];
    if (pipe(pfd) != 0) {
        tinyasr_session_free(sess);
        RecEvent *ev = g_new0(RecEvent, 1);
        ev->app = app; ev->kind = 4; ev->committed = g_strdup("pipe failed");
        g_idle_add(on_rec_event_idle, ev);
        g_string_free(committed, TRUE); g_string_free(draft, TRUE);
        return NULL;
    }

    char *mic_copy = g_strdup(app->cfg.mic_source ? app->cfg.mic_source : "");
    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]);
        dup2(pfd[1], STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) { dup2(devnull, STDERR_FILENO); close(devnull); }
        close(pfd[1]);
        if (mic_copy[0]) {
            char dev_arg[320];
            snprintf(dev_arg, sizeof(dev_arg), "--device=%s", mic_copy);
            execlp("parecord", "parecord", "--raw", "--format=s16le", "--rate=16000", "--channels=1",
                   "--latency-msec=80", dev_arg, (char *)NULL);
        } else {
            execlp("parecord", "parecord", "--raw", "--format=s16le", "--rate=16000", "--channels=1",
                   "--latency-msec=80", (char *)NULL);
        }
        _exit(127);
    }
    g_free(mic_copy);
    close(pfd[1]);
    app->parecord_pid = pid;

    int16_t pcm16[CHUNK_SAMPLES];
    float pcmf[CHUNK_SAMPLES];
    size_t total_samples = 0;

    while (!app->stop_flag) {
        size_t got = 0;
        while (got < CHUNK_BYTES && !app->stop_flag) {
            ssize_t r = read(pfd[0], ((uint8_t *)pcm16) + got, CHUNK_BYTES - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        size_t n = got / 2;
        if (n == 0) break;
        total_samples += n;

        double sum_sq = 0.0;
        for (size_t i = 0; i < n; i++) {
            double s = (double)pcm16[i];
            sum_sq += s * s;
            pcmf[i] = (float)(s / 32768.0);
        }
        double rms_raw = sqrt(sum_sq / (double)n) / 32768.0;
        double db = (rms_raw > 1e-6) ? (20.0 * log10(rms_raw)) : -60.0;
        if (db < -60.0) db = -60.0;
        double rms = fmin(1.0, sqrt(sum_sq / (double)n) / 11000.0);

        RecEvent *lev = g_new0(RecEvent, 1);
        lev->app = app; lev->kind = 0; lev->rms = rms; lev->db = db; lev->elapsed = now_sec() - started;
        g_idle_add(on_rec_event_idle, lev);

        const char *j = tinyasr_session_push(sess, pcmf, n);
        if (apply_tinyasr_events(j, committed, draft, det_lang, sizeof(det_lang))) {
            RecEvent *uev = g_new0(RecEvent, 1);
            uev->app = app; uev->kind = 1;
            uev->committed = g_strdup(committed->str);
            uev->draft = g_strdup(draft->str);
            uev->lang = g_strdup(det_lang);
            g_idle_add(on_rec_event_idle, uev);
        }
    }

    if (pid > 0) { kill(pid, SIGTERM); waitpid(pid, NULL, 0); }
    app->parecord_pid = 0;
    close(pfd[0]);

    if (app->cancel_flag) {
        tinyasr_session_free(sess);
        RecEvent *ev = g_new0(RecEvent, 1);
        ev->app = app; ev->kind = 3;
        g_idle_add(on_rec_event_idle, ev);
        g_string_free(committed, TRUE); g_string_free(draft, TRUE);
        return NULL;
    }

    double f0 = now_sec();
    const char *fj = tinyasr_session_finish(sess);
    apply_tinyasr_events(fj, committed, draft, det_lang, sizeof(det_lang));
    const char *sl = tinyasr_session_lang(sess);
    if (sl && sl[0]) g_strlcpy(det_lang, sl, sizeof(det_lang));
    double flush_ms = (now_sec() - f0) * 1000.0;
    tinyasr_session_free(sess);

    char *final_txt = g_strdup_printf("%s%s", committed->str, draft->str);
    g_strstrip(final_txt);
    RecEvent *dev = g_new0(RecEvent, 1);
    dev->app = app; dev->kind = 2;
    dev->committed = final_txt;
    dev->lang = g_strdup(det_lang);
    dev->elapsed = (double)total_samples / SAMPLE_RATE;
    dev->flush_ms = flush_ms;
    g_idle_add(on_rec_event_idle, dev);

    g_string_free(committed, TRUE); g_string_free(draft, TRUE);
    return NULL;
}

/* ==================== Batch File Transcription Worker ==================== */

typedef struct {
    App *app;
    int kind;
    double progress;
    double pos_s;
    double wall_s;
    char *text;
    char *lang;
} FileEvent;

static gboolean on_file_event_idle(gpointer data) {
    FileEvent *ev = (FileEvent *)data;
    App *app = ev->app;
    if (ev->kind == 0) {
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->file_progress), fmax(0.0, fmin(1.0, ev->progress)));
        if (ev->text) gtk_text_buffer_set_text(app->file_text_buf, ev->text, -1);
        char meta[128];
        int s = (int)ev->pos_s;
        snprintf(meta, sizeof(meta), "Decoded %02d:%02d · %s…", s / 60, s % 60, ev->lang && ev->lang[0] ? ev->lang : "auto");
        gtk_label_set_text(GTK_LABEL(app->file_meta_label), meta);
    } else if (ev->kind == 1) {
        app->file_running = false;
        gtk_widget_set_sensitive(app->file_run_btn, TRUE);
        gtk_widget_set_visible(app->file_cancel_btn, FALSE);
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->file_progress), 1.0);
        if (ev->text) gtk_text_buffer_set_text(app->file_text_buf, ev->text, -1);
        double rtf = (ev->wall_s > 0.01) ? (ev->pos_s / ev->wall_s) : 0.0;
        char meta[160];
        snprintf(meta, sizeof(meta), "Done · %.1fs in %.2fs (%.1fx realtime) · %d words · %s",
                 ev->pos_s, ev->wall_s, rtf, count_words(ev->text), ev->lang && ev->lang[0] ? ev->lang : "auto");
        gtk_label_set_text(GTK_LABEL(app->file_meta_label), meta);
    } else {
        app->file_running = false;
        gtk_widget_set_sensitive(app->file_run_btn, TRUE);
        gtk_widget_set_visible(app->file_cancel_btn, FALSE);
        gtk_label_set_text(GTK_LABEL(app->file_meta_label), ev->text ? ev->text : "Cancelled.");
    }
    g_free(ev->text); g_free(ev->lang); g_free(ev);
    return G_SOURCE_REMOVE;
}

static void *file_transcribe_thread(void *arg) {
    App *app = (App *)arg;
    char *path = g_strdup(app->selected_media_path ? app->selected_media_path : "");
    double t0 = now_sec();

    pthread_mutex_lock(&app->model_mu);
    tinyasr_models *m = app->models;
    const char *langs_arg = (app->cfg.language && strcmp(app->cfg.language, "auto") != 0 && app->cfg.language[0])
                          ? app->cfg.language : NULL;
    tinyasr_file *tf = m ? tinyasr_file_new(m, langs_arg, (uint32_t)app->cfg.beam) : NULL;
    if (tf && ((app->cfg.context_title && app->cfg.context_title[0]) || (app->cfg.context_desc && app->cfg.context_desc[0]))) {
        tinyasr_file_set_context(tf,
            (app->cfg.context_title && app->cfg.context_title[0]) ? app->cfg.context_title : NULL,
            (app->cfg.context_desc && app->cfg.context_desc[0]) ? app->cfg.context_desc : NULL,
            NULL, (float)app->cfg.context_score / 10.0f);
    }
    pthread_mutex_unlock(&app->model_mu);

    if (!tf) {
        FileEvent *ev = g_new0(FileEvent, 1);
        ev->app = app; ev->kind = 2; ev->text = g_strdup("No model loaded.");
        g_idle_add(on_file_event_idle, ev); g_free(path); return NULL;
    }

    int pfd[2];
    if (pipe(pfd) != 0) {
        tinyasr_file_free(tf);
        FileEvent *ev = g_new0(FileEvent, 1);
        ev->app = app; ev->kind = 2; ev->text = g_strdup("Pipe failed.");
        g_idle_add(on_file_event_idle, ev); g_free(path); return NULL;
    }

    pid_t pid = fork();
    if (pid == 0) {
        close(pfd[0]); dup2(pfd[1], STDOUT_FILENO);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDERR_FILENO); close(dn); }
        close(pfd[1]);
        execlp("ffmpeg", "ffmpeg", "-v", "error", "-i", path, "-f", "f32le",
               "-acodec", "pcm_f32le", "-ac", "1", "-ar", "16000", "pipe:1", (char *)NULL);
        _exit(127);
    }
    close(pfd[1]); app->ffmpeg_pid = pid; g_free(path);

    float buf[SAMPLE_RATE];
    GString *out = g_string_new("");
    size_t total_samples = 0;

    while (!app->file_cancel_flag) {
        size_t want = sizeof(buf), got = 0;
        while (got < want && !app->file_cancel_flag) {
            ssize_t r = read(pfd[0], ((uint8_t *)buf) + got, want - got);
            if (r <= 0) break;
            got += (size_t)r;
        }
        size_t n = got / sizeof(float);
        if (n == 0) break;
        total_samples += n;
        tinyasr_file_push(tf, buf, n);
        bool updated = false;
        const char *piece;
        while ((piece = tinyasr_file_next(tf)) != NULL) {
            append_words_array(out, piece, piece + strlen(piece), out->len > 0);
            updated = true;
        }
        if (updated || (total_samples % (SAMPLE_RATE * 2) == 0)) {
            FileEvent *pe = g_new0(FileEvent, 1);
            pe->app = app; pe->kind = 0;
            pe->progress = tinyasr_file_progress(tf);
            pe->pos_s = (double)total_samples / SAMPLE_RATE;
            pe->text = updated ? g_strdup(out->str) : NULL;
            const char *lg = tinyasr_file_lang(tf);
            pe->lang = g_strdup(lg ? lg : "auto");
            g_idle_add(on_file_event_idle, pe);
        }
    }

    if (pid > 0) { if (app->file_cancel_flag) kill(pid, SIGTERM); waitpid(pid, NULL, 0); }
    app->ffmpeg_pid = 0; close(pfd[0]);

    if (app->file_cancel_flag) {
        tinyasr_file_free(tf); g_string_free(out, TRUE);
        FileEvent *ev = g_new0(FileEvent, 1);
        ev->app = app; ev->kind = 2; ev->text = g_strdup("Cancelled.");
        g_idle_add(on_file_event_idle, ev); return NULL;
    }

    tinyasr_file_finish(tf);
    const char *piece;
    while ((piece = tinyasr_file_next(tf)) != NULL) {
        append_words_array(out, piece, piece + strlen(piece), out->len > 0);
    }
    const char *lg = tinyasr_file_lang(tf);
    FileEvent *de = g_new0(FileEvent, 1);
    de->app = app; de->kind = 1;
    de->pos_s = (double)total_samples / SAMPLE_RATE;
    de->wall_s = now_sec() - t0;
    de->text = g_strdup(out->str);
    de->lang = g_strdup(lg ? lg : "auto");
    tinyasr_file_free(tf); g_string_free(out, TRUE);
    g_idle_add(on_file_event_idle, de);
    return NULL;
}

/* ==================== Core Actions ==================== */

static void app_start_recording(App *app) {
    if (app->state != STATE_IDLE || app->rec_thread_running) return;
    gtk_text_buffer_set_text(app->text_buf, "", -1);
    update_text_counts(app);
    gtk_label_set_text(GTK_LABEL(app->timer_label), "00:00");
    gtk_label_set_text(GTK_LABEL(app->meta_label), "Listening… live streaming active.");
    app->stop_flag = 0;
    app->cancel_flag = 0;
    app->rec_thread_running = true;
    app_set_state(app, STATE_RECORDING);
    play_sound_file(app, "start.wav");
    hud_show(app);
    pthread_t th;
    pthread_create(&th, NULL, recording_thread_fn, app);
    pthread_detach(th);
}

static void app_stop_recording(App *app) {
    if (app->state != STATE_RECORDING) return;
    app->stop_flag = 1;
    if (app->parecord_pid > 0) kill(app->parecord_pid, SIGTERM);
    app_set_state(app, STATE_STOPPING);
    play_sound_file(app, "stop.wav");
    if (app->cfg.hud_enabled) hud_set_mode(app, "stopping");
}

static void app_cancel_recording(App *app) {
    if (app->state != STATE_RECORDING) return;
    app->cancel_flag = 1; app->stop_flag = 1;
    if (app->parecord_pid > 0) kill(app->parecord_pid, SIGTERM);
    play_sound_file(app, "cancel.wav");
    hud_cancel_hide(app);
    gtk_widget_set_visible(app->hud_win, FALSE);
}

static void app_toggle_recording(App *app) {
    if (app->state == STATE_IDLE) app_start_recording(app);
    else if (app->state == STATE_RECORDING) app_stop_recording(app);
}

static void app_show_window(App *app) {
    refresh_model_dropdown(app);
    update_sidebar_telemetry(app);
    gtk_widget_set_visible(app->main_win, TRUE);
    gtk_window_present(GTK_WINDOW(app->main_win));
}

static void app_hide_window(App *app) {
    gtk_widget_set_visible(app->main_win, FALSE);
}

static void app_quit(App *app) {
    app->cancel_flag = 1; app->stop_flag = 1; app->file_cancel_flag = 1;
    if (app->parecord_pid > 0) kill(app->parecord_pid, SIGTERM);
    if (app->ffmpeg_pid > 0) kill(app->ffmpeg_pid, SIGTERM);
    if (app->ipc_fd >= 0) { close(app->ipc_fd); app->ipc_fd = -1; }
    if (app->sock_path[0]) unlink(app->sock_path);
    g_application_quit(G_APPLICATION(app->gapp));
}

/* ==================== IPC Socket Server ==================== */

typedef struct {
    App *app;
    char cmd[512];
    pthread_mutex_t mu;
    pthread_cond_t cv;
    bool done;
    char *reply;
} IpcReq;

static const char *state_name(AppState st) {
    switch (st) {
        case STATE_NO_MODEL: return "no_model";
        case STATE_LOADING: return "loading";
        case STATE_IDLE: return "idle";
        case STATE_RECORDING: return "recording";
        case STATE_STOPPING: return "stopping";
    }
    return "unknown";
}

static char *status_json(App *app) {
    char *base = (app->cfg.model_path && app->cfg.model_path[0]) ? g_path_get_basename(app->cfg.model_path) : g_strdup("");
    char *esc_p = json_escape_str(app->cfg.model_path);
    char *esc_t = json_escape_str(app->last_text);
    GString *langs = g_string_new("[");
    for (guint i = 0; i < app->model_langs->len; i++) {
        if (i > 0) g_string_append_c(langs, ',');
        g_string_append_printf(langs, "\"%s\"", (char *)app->model_langs->pdata[i]);
    }
    g_string_append_c(langs, ']');
    char *out = g_strdup_printf(
        "{\"ok\":true,\"backend\":\"blood\",\"state\":\"%s\",\"model\":\"%s\",\"model_path\":\"%s\","
        "\"language\":\"%s\",\"languages\":%s,\"threads\":%d,\"beam\":%d,\"low_cpu\":%s,"
        "\"hud_supported\":%s,\"hud_enabled\":%s,\"hud_position\":\"%s\","
        "\"auto_paste\":%s,\"sound_enabled\":%s,\"window_visible\":%s,"
        "\"load_ms\":%.1f,\"rss_kb\":%ld,\"history_count\":%u,\"last_text\":\"%s\"}\n",
        state_name(app->state), base, esc_p,
        app->cfg.language ? app->cfg.language : "auto", langs->str,
        app->cfg.threads, app->cfg.beam, app->cfg.low_cpu ? "true" : "false",
        app->hud_layer_ok ? "true" : "false", app->cfg.hud_enabled ? "true" : "false",
        app->cfg.hud_position ? app->cfg.hud_position : "bottom-center",
        app->cfg.auto_paste ? "true" : "false", app->cfg.sound_enabled ? "true" : "false",
        gtk_widget_get_visible(app->main_win) ? "true" : "false",
        app->load_ms, current_rss_kb(), app->history->len, esc_t);
    g_free(base); g_free(esc_p); g_free(esc_t);
    g_string_free(langs, TRUE);
    return out;
}

static gboolean handle_ipc_main(gpointer data) {
    IpcReq *req = (IpcReq *)data;
    App *app = req->app;
    if (strcmp(req->cmd, "toggle") == 0) app_toggle_recording(app);
    else if (strcmp(req->cmd, "start") == 0) app_start_recording(app);
    else if (strcmp(req->cmd, "stop") == 0) app_stop_recording(app);
    else if (strcmp(req->cmd, "cancel") == 0) app_cancel_recording(app);
    else if (strcmp(req->cmd, "show") == 0) app_show_window(app);
    else if (strcmp(req->cmd, "hide") == 0) app_hide_window(app);
    else if (strcmp(req->cmd, "preview-hud") == 0) hud_preview(app);
    else if (strncmp(req->cmd, "model ", 6) == 0) app_select_model_async(app, req->cmd + 6);
    else if (strcmp(req->cmd, "quit") == 0) {
        pthread_mutex_lock(&req->mu);
        req->reply = g_strdup("{\"ok\":true,\"state\":\"quitting\"}\n");
        req->done = true;
        pthread_cond_signal(&req->cv);
        pthread_mutex_unlock(&req->mu);
        app_quit(app);
        return G_SOURCE_REMOVE;
    }

    pthread_mutex_lock(&req->mu);
    req->reply = status_json(app);
    req->done = true;
    pthread_cond_signal(&req->cv);
    pthread_mutex_unlock(&req->mu);
    return G_SOURCE_REMOVE;
}

static void *ipc_server_thread(void *arg) {
    App *app = (App *)arg;
    while (app->ipc_fd >= 0) {
        int cfd = accept(app->ipc_fd, NULL, NULL);
        if (cfd < 0) break;
        char buf[512] = {0};
        ssize_t n = read(cfd, buf, sizeof(buf) - 1);
        if (n > 0) {
            g_strstrip(buf);
            IpcReq *req = g_new0(IpcReq, 1);
            req->app = app;
            g_strlcpy(req->cmd, buf[0] ? buf : "show", sizeof(req->cmd));
            pthread_mutex_init(&req->mu, NULL);
            pthread_cond_init(&req->cv, NULL);
            g_idle_add(handle_ipc_main, req);

            pthread_mutex_lock(&req->mu);
            while (!req->done) pthread_cond_wait(&req->cv, &req->mu);
            if (req->reply) { ssize_t _w = write(cfd, req->reply, strlen(req->reply)); (void)_w; }
            pthread_mutex_unlock(&req->mu);
            pthread_cond_destroy(&req->cv);
            pthread_mutex_destroy(&req->mu);
            g_free(req->reply); g_free(req);
        }
        close(cfd);
    }
    return NULL;
}

static void start_ipc_server(App *app) {
    get_socket_path(app->sock_path, sizeof(app->sock_path));
    unlink(app->sock_path);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return;
    struct sockaddr_un addr = {0};
    addr.sun_family = AF_UNIX;
    g_strlcpy(addr.sun_path, app->sock_path, sizeof(addr.sun_path));
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 8) != 0) { close(fd); return; }
    chmod(app->sock_path, 0600);
    app->ipc_fd = fd;
    pthread_t th;
    pthread_create(&th, NULL, ipc_server_thread, app);
    pthread_detach(th);
}

/* ==================== Navigation & UI Callbacks ==================== */

static const char *PAGE_NAMES[] = { "dictate", "history", "file", "settings" };
static const char *PAGE_TITLES[] = { "Dictate", "History", "Transcribe File", "Settings" };

static void switch_page(App *app, int idx) {
    if (idx < 0 || idx > 3) return;
    gtk_stack_set_visible_child_name(GTK_STACK(app->stack), PAGE_NAMES[idx]);
    gtk_label_set_text(GTK_LABEL(app->page_title_label), PAGE_TITLES[idx]);
    for (int i = 0; i < 4; i++) {
        if (i == idx) gtk_widget_add_css_class(app->nav_btns[i], "nav-btn-active");
        else gtk_widget_remove_css_class(app->nav_btns[i], "nav-btn-active");
        if (app->nav_icons[i]) {
            g_object_set_data(G_OBJECT(app->nav_icons[i]), "icon_tint", GINT_TO_POINTER(i == idx ? 1 : 0));
            gtk_widget_queue_draw(app->nav_icons[i]);
        }
    }
}

static gboolean on_win_key_pressed(GtkEventControllerKey *ctrl, guint keyval, guint keycode, GdkModifierType state, gpointer ud) {
    (void)ctrl; (void)keycode;
    App *app = (App *)ud;
    if (keyval == GDK_KEY_Escape) {
        if (app->state == STATE_RECORDING) app_cancel_recording(app);
        else app_hide_window(app);
        return TRUE;
    }
    if ((state & GDK_CONTROL_MASK) != 0) {
        if (keyval == GDK_KEY_1) { switch_page(app, 0); return TRUE; }
        if (keyval == GDK_KEY_2) { switch_page(app, 1); return TRUE; }
        if (keyval == GDK_KEY_3) { switch_page(app, 2); return TRUE; }
        if (keyval == GDK_KEY_4) { switch_page(app, 3); return TRUE; }
    }
    return FALSE;
}

static void on_nav_clicked(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "page_idx"));
    switch_page(app, idx);
}

static void on_engine_tile_clicked(GtkButton *btn, gpointer ud) {
    (void)btn;
    switch_page((App *)ud, 3);
}

static gboolean on_main_close(GtkWindow *win, gpointer ud) {
    (void)win;
    app_hide_window((App *)ud);
    return TRUE;
}

static void on_quick_lang_changed(GObject *dd, GParamSpec *pspec, gpointer ud) {
    (void)pspec;
    App *app = (App *)ud;
    if (app->syncing_ui) return;
    guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
    if (idx == 0) {
        g_free(app->cfg.language);
        app->cfg.language = g_strdup("auto");
    } else if (idx - 1 < app->model_langs->len) {
        g_free(app->cfg.language);
        app->cfg.language = g_strdup(app->model_langs->pdata[idx - 1]);
    } else {
        return; /* keep existing multi-language subset */
    }
    app_save_settings(app);
    refresh_lang_dropdowns(app);
}

static void on_copy_clicked(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    GtkTextIter s, e;
    gtk_text_buffer_get_bounds(app->text_buf, &s, &e);
    char *txt = gtk_text_buffer_get_text(app->text_buf, &s, &e, FALSE);
    g_strstrip(txt);
    if (txt[0]) { copy_clipboard(txt); flash_btn_copied(btn); gtk_label_set_text(GTK_LABEL(app->meta_label), "Copied to clipboard."); }
    else if (app->last_text && app->last_text[0]) { copy_clipboard(app->last_text); flash_btn_copied(btn); gtk_label_set_text(GTK_LABEL(app->meta_label), "Copied last transcript."); }
    g_free(txt);
}

static void on_paste_now_clicked(GtkButton *btn, gpointer ud) {
    (void)btn;
    App *app = (App *)ud;
    GtkTextIter s, e;
    gtk_text_buffer_get_bounds(app->text_buf, &s, &e);
    char *txt = gtk_text_buffer_get_text(app->text_buf, &s, &e, FALSE);
    g_strstrip(txt);
    if (txt[0]) { app_hide_window(app); paste_universal(txt); }
    g_free(txt);
}

static void on_clear_clicked(GtkButton *btn, gpointer ud) {
    (void)btn;
    App *app = (App *)ud;
    gtk_text_buffer_set_text(app->text_buf, "", -1);
    update_text_counts(app);
}

static void on_text_buf_changed(GtkTextBuffer *buf, gpointer ud) {
    (void)buf;
    update_text_counts((App *)ud);
}

static void on_hist_search_changed(GtkSearchEntry *entry, gpointer ud) { (void)entry; rebuild_history_list((App *)ud); }
static void on_hist_copy_all(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    GString *all = g_string_new("");
    for (guint i = 0; i < app->history->len; i++) {
        HistItem *h = app->history->pdata[i];
        if (all->len > 0) g_string_append_c(all, '\n');
        g_string_append(all, h->text);
    }
    if (all->len > 0) { copy_clipboard(all->str); flash_btn_copied(btn); }
    g_string_free(all, TRUE);
}
static void on_hist_export_done(GObject *src, GAsyncResult *res, gpointer ud) {
    App *app = (App *)ud;
    GFile *f = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (f) {
        char *path = g_file_get_path(f);
        if (path) {
            GString *all = g_string_new("");
            for (guint i = 0; i < app->history->len; i++) {
                HistItem *h = app->history->pdata[i];
                g_string_append_printf(all, "[%s · %s] %s\n", h->stamp, lang_display_name(h->lang), h->text);
            }
            g_file_set_contents(path, all->str, -1, NULL);
            g_string_free(all, TRUE);
            g_free(path);
        }
        g_object_unref(f);
    }
}
static void on_hist_export(GtkButton *btn, gpointer ud) {
    (void)btn; App *app = (App *)ud;
    if (app->history->len == 0) return;
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, "Export History");
    gtk_file_dialog_set_initial_name(dlg, "tars-history.txt");
    gtk_file_dialog_save(dlg, GTK_WINDOW(app->main_win), NULL, on_hist_export_done, app);
    g_object_unref(dlg);
}
static void on_hist_clear_all(GtkButton *btn, gpointer ud) {
    (void)btn; App *app = (App *)ud;
    g_ptr_array_set_size(app->history, 0); save_history(app); rebuild_history_list(app);
}

/* File callbacks */
static void on_media_chosen(GObject *src, GAsyncResult *res, gpointer ud) {
    App *app = (App *)ud;
    GFile *f = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (f) {
        char *path = g_file_get_path(f);
        if (path) {
            g_free(app->selected_media_path);
            app->selected_media_path = path;
            char *base = g_path_get_basename(path);
            gtk_label_set_text(GTK_LABEL(app->file_path_label), base);
            g_free(base);
            gtk_widget_set_sensitive(app->file_run_btn, !app->file_running && app->models != NULL);
        }
        g_object_unref(f);
    }
}

static void on_file_browse_clicked(GtkButton *btn, gpointer ud) {
    (void)btn; App *app = (App *)ud;
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, "Choose Audio or Video File");
    GtkFileFilter *flt = gtk_file_filter_new();
    gtk_file_filter_set_name(flt, "Audio & Video");
    const char *pats[] = { "*.wav", "*.mp3", "*.m4a", "*.ogg", "*.opus", "*.flac", "*.mp4", "*.mkv", "*.webm", NULL };
    for (int i = 0; pats[i]; i++) gtk_file_filter_add_pattern(flt, pats[i]);
    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    g_list_store_append(filters, flt);
    gtk_file_dialog_set_filters(dlg, G_LIST_MODEL(filters));
    gtk_file_dialog_open(dlg, GTK_WINDOW(app->main_win), NULL, on_media_chosen, app);
    g_object_unref(flt); g_object_unref(filters); g_object_unref(dlg);
}

static void on_file_run_clicked(GtkButton *btn, gpointer ud) {
    (void)btn; App *app = (App *)ud;
    if (app->file_running || !app->selected_media_path || !app->models) return;
    app->file_running = true; app->file_cancel_flag = 0;
    gtk_widget_set_sensitive(app->file_run_btn, FALSE);
    gtk_widget_set_visible(app->file_cancel_btn, TRUE);
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->file_progress), 0.0);
    gtk_text_buffer_set_text(app->file_text_buf, "", -1);
    if (app->file_empty) gtk_widget_set_visible(app->file_empty, FALSE);
    gtk_label_set_text(GTK_LABEL(app->file_meta_label), "Decoding with ffmpeg + TinyASR…");
    pthread_t th; pthread_create(&th, NULL, file_transcribe_thread, app); pthread_detach(th);
}

static void on_file_cancel_clicked(GtkButton *btn, gpointer ud) {
    (void)btn; App *app = (App *)ud;
    app->file_cancel_flag = 1;
    if (app->ffmpeg_pid > 0) kill(app->ffmpeg_pid, SIGTERM);
}

static void on_file_copy_clicked(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    GtkTextIter s, e; gtk_text_buffer_get_bounds(app->file_text_buf, &s, &e);
    char *txt = gtk_text_buffer_get_text(app->file_text_buf, &s, &e, FALSE);
    if (txt && txt[0]) { copy_clipboard(txt); flash_btn_copied(btn); }
    g_free(txt);
}

static void on_file_save_done(GObject *src, GAsyncResult *res, gpointer ud) {
    App *app = (App *)ud;
    GFile *f = gtk_file_dialog_save_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (f) {
        char *path = g_file_get_path(f);
        if (path) {
            GtkTextIter s, e; gtk_text_buffer_get_bounds(app->file_text_buf, &s, &e);
            char *txt = gtk_text_buffer_get_text(app->file_text_buf, &s, &e, FALSE);
            g_file_set_contents(path, txt, -1, NULL);
            g_free(txt); g_free(path);
            gtk_label_set_text(GTK_LABEL(app->file_meta_label), "Saved transcript.");
        }
        g_object_unref(f);
    }
}

static void on_file_save_clicked(GtkButton *btn, gpointer ud) {
    (void)btn; App *app = (App *)ud;
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, "Save Transcript");
    gtk_file_dialog_set_initial_name(dlg, "transcript.txt");
    gtk_file_dialog_save(dlg, GTK_WINDOW(app->main_win), NULL, on_file_save_done, app);
    g_object_unref(dlg);
}

/* Settings callbacks */
static void on_set_model_changed(GObject *dd, GParamSpec *pspec, gpointer ud) {
    (void)pspec; App *app = (App *)ud;
    if (app->syncing_ui) return;
    guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
    if (idx < app->discovered_models->len) {
        const char *p = app->discovered_models->pdata[idx];
        if (!app->cfg.model_path || strcmp(p, app->cfg.model_path) != 0) app_select_model_async(app, p);
    }
}

static void on_tzf_chosen(GObject *src, GAsyncResult *res, gpointer ud) {
    App *app = (App *)ud;
    GFile *f = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (f) {
        char *path = g_file_get_path(f);
        if (path) { app_select_model_async(app, path); g_free(path); }
        g_object_unref(f);
    }
}

static void on_browse_tzf(GtkButton *btn, gpointer ud) {
    (void)btn; App *app = (App *)ud;
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, "Select TinyASR .tzf Model");
    GtkFileFilter *flt = gtk_file_filter_new();
    gtk_file_filter_set_name(flt, "TinyASR models (*.tzf)");
    gtk_file_filter_add_pattern(flt, "*.tzf");
    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    g_list_store_append(filters, flt);
    gtk_file_dialog_set_filters(dlg, G_LIST_MODEL(filters));
    gtk_file_dialog_open(dlg, GTK_WINDOW(app->main_win), NULL, on_tzf_chosen, app);
    g_object_unref(flt); g_object_unref(filters); g_object_unref(dlg);
}

static void on_rescan_models(GtkButton *btn, gpointer ud) { (void)btn; refresh_model_dropdown((App *)ud); }

static void on_open_models_dir(GtkButton *btn, gpointer ud) {
    (void)btn; (void)ud;
    char *dir = g_build_filename(g_get_home_dir(), "models", NULL);
    g_mkdir_with_parents(dir, 0755);
    char *argv[] = { "xdg-open", dir, NULL };
    g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                  NULL, NULL, NULL, NULL);
    g_free(dir);
}

static void on_set_para_changed(GObject *dd, GParamSpec *pspec, gpointer ud) {
    (void)pspec; App *app = (App *)ud;
    if (app->syncing_ui) return;
    guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
    g_free(app->cfg.para_path);
    if (idx == 0 || idx - 1 >= app->discovered_paras->len) {
        app->cfg.para_path = g_strdup("");
        app_save_settings(app);
        pthread_mutex_lock(&app->model_mu);
        if (app->models) tinyasr_set_para(app->models, NULL, 0, NULL, 0);
        pthread_mutex_unlock(&app->model_mu);
    } else {
        app->cfg.para_path = g_strdup(app->discovered_paras->pdata[idx - 1]);
        app_save_settings(app);
        if (app->cfg.model_path && app->cfg.model_path[0]) app_select_model_async(app, app->cfg.model_path);
    }
}

static void on_set_vad_changed(GObject *dd, GParamSpec *pspec, gpointer ud) {
    (void)pspec; App *app = (App *)ud;
    if (app->syncing_ui) return;
    guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
    g_free(app->cfg.vad_path);
    if (idx == 0 || idx - 1 >= app->discovered_vads->len) app->cfg.vad_path = g_strdup("");
    else app->cfg.vad_path = g_strdup(app->discovered_vads->pdata[idx - 1]);
    app_save_settings(app);
    if (app->cfg.model_path && app->cfg.model_path[0]) app_select_model_async(app, app->cfg.model_path);
}

static void on_tpar_chosen(GObject *src, GAsyncResult *res, gpointer ud) {
    App *app = (App *)ud;
    GFile *f = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (f) {
        char *path = g_file_get_path(f);
        if (path) {
            g_free(app->cfg.para_path); app->cfg.para_path = path;
            refresh_model_dropdown(app); app_save_settings(app);
            if (app->cfg.model_path && app->cfg.model_path[0]) app_select_model_async(app, app->cfg.model_path);
        }
        g_object_unref(f);
    }
}

static void on_browse_tpar(GtkButton *btn, gpointer ud) {
    (void)btn; App *app = (App *)ud;
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, "Select Paragraph Model (.tpar)");
    GtkFileFilter *flt = gtk_file_filter_new();
    gtk_file_filter_set_name(flt, "TinyASR paragraph models (*.tpar)");
    gtk_file_filter_add_pattern(flt, "*.tpar");
    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    g_list_store_append(filters, flt);
    gtk_file_dialog_set_filters(dlg, G_LIST_MODEL(filters));
    gtk_file_dialog_open(dlg, GTK_WINDOW(app->main_win), NULL, on_tpar_chosen, app);
    g_object_unref(flt); g_object_unref(filters); g_object_unref(dlg);
}

static void on_vad_chosen(GObject *src, GAsyncResult *res, gpointer ud) {
    App *app = (App *)ud;
    GFile *f = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (f) {
        char *path = g_file_get_path(f);
        if (path) {
            g_free(app->cfg.vad_path); app->cfg.vad_path = path;
            refresh_model_dropdown(app); app_save_settings(app);
            if (app->cfg.model_path && app->cfg.model_path[0]) app_select_model_async(app, app->cfg.model_path);
        }
        g_object_unref(f);
    }
}

static void on_browse_vad(GtkButton *btn, gpointer ud) {
    (void)btn; App *app = (App *)ud;
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, "Select Silero VAD (.onnx)");
    GtkFileFilter *flt = gtk_file_filter_new();
    gtk_file_filter_set_name(flt, "ONNX models (*.onnx)");
    gtk_file_filter_add_pattern(flt, "*.onnx");
    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    g_list_store_append(filters, flt);
    gtk_file_dialog_set_filters(dlg, G_LIST_MODEL(filters));
    gtk_file_dialog_open(dlg, GTK_WINDOW(app->main_win), NULL, on_vad_chosen, app);
    g_object_unref(flt); g_object_unref(filters); g_object_unref(dlg);
}

static void on_thread_preset_clicked(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    int t = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "val"));
    app->cfg.threads = t;
    pthread_mutex_lock(&app->model_mu);
    if (app->models && !app->rec_thread_running && !app->file_running) {
        tinyasr_set_threads(app->models, (uint32_t)t);
    }
    pthread_mutex_unlock(&app->model_mu);
    sync_segmented_controls(app);
    update_sidebar_telemetry(app);
    app_save_settings(app);
}

static void on_beam_preset_clicked(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    app->cfg.beam = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "val"));
    sync_segmented_controls(app);
    update_sidebar_telemetry(app);
    app_save_settings(app);
}

static void on_hud_pos_cell_clicked(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "pos_idx"));
    if (idx >= 0 && idx < HUD_POS_COUNT) {
        g_free(app->cfg.hud_position);
        app->cfg.hud_position = g_strdup(HUD_POS_IDS[idx]);
        sync_segmented_controls(app);
        hud_apply_geometry(app);
        app_save_settings(app);
    }
}

/* ==================== Autostart Manager (systemd --user + XDG) ==================== */

static char *autostart_service_path(void) {
    const char *xdg = g_getenv("XDG_CONFIG_HOME");
    return (xdg && xdg[0])
        ? g_build_filename(xdg, "systemd", "user", "tars.service", NULL)
        : g_build_filename(g_get_home_dir(), ".config", "systemd", "user", "tars.service", NULL);
}

static char *autostart_desktop_path(void) {
    const char *xdg = g_getenv("XDG_CONFIG_HOME");
    return (xdg && xdg[0])
        ? g_build_filename(xdg, "autostart", "tars.desktop", NULL)
        : g_build_filename(g_get_home_dir(), ".config", "autostart", "tars.desktop", NULL);
}

static bool autostart_is_enabled(void) {
    char *svc = autostart_service_path();
    char *dsk = autostart_desktop_path();
    bool ok = g_file_test(svc, G_FILE_TEST_IS_REGULAR) || g_file_test(dsk, G_FILE_TEST_IS_REGULAR);
    g_free(svc); g_free(dsk);
    return ok;
}

static void autostart_apply(bool enable) {
    char *svc = autostart_service_path();
    char *dsk = autostart_desktop_path();
    if (enable) {
        char exe[1024];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        const char *bin = "tars";
        if (n > 0) { exe[n] = '\0'; bin = exe; }

        char *sdir = g_path_get_dirname(svc);
        g_mkdir_with_parents(sdir, 0755);
        g_free(sdir);
        char *unit = g_strdup_printf(
            "[Unit]\n"
            "Description=TARS — TinyASR Realtime Speech\n"
            "After=graphical-session.target pipewire.service\n"
            "PartOf=graphical-session.target\n\n"
            "[Service]\n"
            "ExecStart=%s --hidden\n"
            "Restart=on-failure\n"
            "RestartSec=2\n\n"
            "[Install]\n"
            "WantedBy=graphical-session.target\n", bin);
        g_file_set_contents(svc, unit, -1, NULL);
        g_free(unit);

        char *ddir = g_path_get_dirname(dsk);
        g_mkdir_with_parents(ddir, 0755);
        g_free(ddir);
        char *desk = g_strdup_printf(
            "[Desktop Entry]\n"
            "Type=Application\n"
            "Name=TARS\n"
            "Comment=TinyASR Realtime Speech\n"
            "Exec=%s --hidden\n"
            "Terminal=false\n"
            "X-GNOME-Autostart-enabled=true\n", bin);
        g_file_set_contents(dsk, desk, -1, NULL);
        g_free(desk);

        char *argv[] = { "/bin/sh", "-c", "systemctl --user daemon-reload && systemctl --user enable tars.service", NULL };
        g_spawn_async(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, NULL, NULL);
    } else {
        char *argv[] = { "/bin/sh", "-c", "systemctl --user disable tars.service 2>/dev/null || true; systemctl --user daemon-reload 2>/dev/null || true", NULL };
        g_spawn_async(NULL, argv, NULL, G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, NULL, NULL);
        unlink(svc);
        unlink(dsk);
    }
    g_free(svc); g_free(dsk);
}

/* ==================== Official TinyASR Model Catalog & Downloader ==================== */

static void catalog_item_free(gpointer p) {
    CatalogItem *it = (CatalogItem *)p;
    if (!it) return;
    g_free(it->remote_path); g_free(it->local_name); g_free(it->desc); g_free(it);
}

static char *catalog_describe_model(const char *local_name, int kind) {
    if (kind == 1) return g_strdup("Automatic line & paragraph breaks (optional)");
    if (kind == 2) return g_strdup("Silero VAD — speech & silence detector");
    /* Strip .tzf and split language codes by '-' */
    char *stem = g_strdup(local_name);
    char *dot = strstr(stem, ".tzf");
    if (dot) *dot = '\0';
    char **parts = g_strsplit(stem, "-", -1);
    GString *out = g_string_new("");
    for (int i = 0; parts[i]; i++) {
        if (!parts[i][0]) continue;
        if (out->len > 0) g_string_append(out, ", ");
        g_string_append(out, lang_display_name(parts[i]));
    }
    g_strfreev(parts);
    g_free(stem);
    return g_string_free(out, FALSE);
}

static char *catalog_local_path(const char *local_name) {
    return g_build_filename(g_get_home_dir(), "models", local_name, NULL);
}

static void rebuild_catalog_list(App *app);

typedef struct {
    App *app;
    char *remote_path;
    char *local_name;
    int kind;
    gint64 total_bytes;
    bool ok;
    bool cancelled;
    char err[256];
} DlJob;

static int run_child_capture_err(App *app, char *const argv[], const char *stdout_file, char *err_buf, size_t err_sz) {
    int ep[2] = { -1, -1 };
    if (pipe(ep) != 0) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        close(ep[0]);
        dup2(ep[1], STDERR_FILENO);
        close(ep[1]);
        if (stdout_file) {
            int fd = open(stdout_file, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0) _exit(126);
            dup2(fd, STDOUT_FILENO);
            close(fd);
        } else {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) { dup2(dn, STDOUT_FILENO); close(dn); }
        }
        execvp(argv[0], argv);
        _exit(127);
    }
    close(ep[1]);
    if (pid < 0) {
        close(ep[0]);
        return -1;
    }
    app->dl_pid = pid;
    char tmp[512];
    size_t pos = 0;
    ssize_t n;
    while ((n = read(ep[0], tmp, sizeof(tmp))) > 0) {
        if (err_buf && pos + 1 < err_sz) {
            size_t cp = (size_t)n;
            if (pos + cp >= err_sz) cp = err_sz - 1 - pos;
            memcpy(err_buf + pos, tmp, cp);
            pos += cp;
            err_buf[pos] = '\0';
        }
    }
    close(ep[0]);
    int st = 0;
    waitpid(pid, &st, 0);
    app->dl_pid = 0;
    if (err_buf && pos > 0) g_strstrip(err_buf);
    return (WIFEXITED(st)) ? WEXITSTATUS(st) : -1;
}

static gboolean on_dl_progress_tick(gpointer data) {
    App *app = (App *)data;
    if (!app->catalog_busy) {
        app->dl_poll_id = 0;
        return G_SOURCE_REMOVE;
    }
    if (app->dl_stage == 1) {
        if (app->catalog_prog) gtk_progress_bar_pulse(GTK_PROGRESS_BAR(app->catalog_prog));
        if (app->catalog_status && app->dl_local_name) {
            char msg[256];
            snprintf(msg, sizeof(msg), "Extracting %s…", app->dl_local_name);
            gtk_label_set_text(GTK_LABEL(app->catalog_status), msg);
        }
        return G_SOURCE_CONTINUE;
    }
    struct stat st;
    gint64 got = (app->dl_part_path && stat(app->dl_part_path, &st) == 0) ? (gint64)st.st_size : 0;
    double got_mb = (double)got / (1024.0 * 1024.0);
    double tot_mb = (double)app->dl_total_bytes / (1024.0 * 1024.0);
    if (app->catalog_prog) {
        if (app->dl_total_bytes > 0 && got > 0) {
            double frac = (double)got / (double)app->dl_total_bytes;
            if (frac > 1.0) frac = 1.0;
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->catalog_prog), frac);
        } else {
            gtk_progress_bar_pulse(GTK_PROGRESS_BAR(app->catalog_prog));
        }
    }
    if (app->catalog_status && app->dl_local_name) {
        char msg[256];
        if (app->dl_total_bytes > 0 && got > 0) {
            int pct = (int)((100.0 * (double)got) / (double)app->dl_total_bytes);
            if (pct > 100) pct = 100;
            snprintf(msg, sizeof(msg), "Downloading %s — %.1f / %.1f MB (%d%%)", app->dl_local_name, got_mb, tot_mb, pct);
        } else {
            snprintf(msg, sizeof(msg), "Connecting to mirror for %s (%.1f MB)…", app->dl_local_name, tot_mb);
        }
        gtk_label_set_text(GTK_LABEL(app->catalog_status), msg);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean on_dl_done_idle(gpointer data) {
    DlJob *job = (DlJob *)data;
    App *app = job->app;
    app->catalog_busy = false;
    if (app->dl_poll_id) { g_source_remove(app->dl_poll_id); app->dl_poll_id = 0; }
    g_clear_pointer(&app->dl_part_path, g_free);
    g_clear_pointer(&app->dl_local_name, g_free);
    if (app->catalog_prog_box) gtk_widget_set_visible(app->catalog_prog_box, FALSE);
    if (job->cancelled) {
        if (app->catalog_status) gtk_label_set_text(GTK_LABEL(app->catalog_status), "Download cancelled.");
    } else if (job->ok) {
        char *msg = g_strdup_printf("Downloaded %s to ~/models — click Use to activate.", job->local_name);
        if (app->catalog_status) gtk_label_set_text(GTK_LABEL(app->catalog_status), msg);
        g_free(msg);
        refresh_model_dropdown(app);
    } else {
        char *msg = g_strdup_printf("Download failed for %s: %s", job->local_name, job->err[0] ? job->err : "network error");
        if (app->catalog_status) gtk_label_set_text(GTK_LABEL(app->catalog_status), msg);
        g_free(msg);
    }
    rebuild_catalog_list(app);
    g_free(job->remote_path); g_free(job->local_name); g_free(job);
    return G_SOURCE_REMOVE;
}

static void *dl_model_thread(void *arg) {
    DlJob *job = (DlJob *)arg;
    App *app = job->app;
    char *mdir = g_build_filename(g_get_home_dir(), "models", NULL);
    g_mkdir_with_parents(mdir, 0755);
    g_free(mdir);

    char *dst = catalog_local_path(job->local_name);
    char *part = g_strdup_printf("%s.gz.part", dst);
    char *tmp = g_strdup_printf("%s.tmp", dst);
    unlink(part);
    unlink(tmp);

    /* Try official GitHub mirror first (fast direct CDN), fall back to Hugging Face */
    char *urls[2];
    urls[0] = g_strdup_printf("https://raw.githubusercontent.com/dkaraush/tinyasr/main/%s", job->remote_path);
    urls[1] = g_strdup_printf("https://huggingface.co/TelegramMessenger/TinyASR/resolve/main/%s", job->remote_path);

    bool fetched = false;
    char last_err[256] = "";
    app->dl_stage = 0;

    for (int m = 0; m < 2 && !fetched && !app->catalog_cancel; m++) {
        unlink(part);
        char err_buf[256] = "";
        char *argv[] = {
            "curl", "-fsSL",
            "--connect-timeout", "15",
            "--speed-time", "15",
            "--speed-limit", "2048",
            "--retry", "2",
            "--retry-delay", "1",
            "-o", part,
            urls[m],
            NULL
        };
        int rc = run_child_capture_err(app, argv, NULL, err_buf, sizeof(err_buf));
        struct stat st;
        if (!app->catalog_cancel && rc == 0 && stat(part, &st) == 0 && st.st_size > 1024) {
            fetched = true;
        } else if (err_buf[0]) {
            g_strlcpy(last_err, err_buf, sizeof(last_err));
        } else {
            snprintf(last_err, sizeof(last_err), "curl exited with code %d", rc);
        }
    }

    if (app->catalog_cancel) {
        job->cancelled = true;
    } else if (fetched) {
        app->dl_stage = 1;
        char err_buf[256] = "";
        char *gz_argv[] = { "gzip", "-dc", part, NULL };
        int rc = run_child_capture_err(app, gz_argv, tmp, err_buf, sizeof(err_buf));
        struct stat st;
        if (app->catalog_cancel) {
            job->cancelled = true;
        } else if (rc == 0 && stat(tmp, &st) == 0 && st.st_size > 1024) {
            if (rename(tmp, dst) == 0) {
                job->ok = true;
            } else {
                g_strlcpy(job->err, strerror(errno), sizeof(job->err));
            }
        } else {
            g_strlcpy(job->err, err_buf[0] ? err_buf : "corrupt archive (gzip failed)", sizeof(job->err));
        }
    } else {
        g_strlcpy(job->err, last_err[0] ? last_err : "mirrors unreachable", sizeof(job->err));
    }

    unlink(part);
    if (!job->ok) unlink(tmp);
    g_free(urls[0]); g_free(urls[1]);
    g_free(tmp); g_free(part); g_free(dst);
    g_idle_add(on_dl_done_idle, job);
    return NULL;
}

static void on_catalog_cancel_clicked(GtkButton *btn, gpointer ud) {
    (void)btn;
    App *app = (App *)ud;
    if (!app->catalog_busy) return;
    app->catalog_cancel = 1;
    pid_t pid = app->dl_pid;
    if (pid > 0) kill(pid, SIGTERM);
    if (app->catalog_status) gtk_label_set_text(GTK_LABEL(app->catalog_status), "Cancelling download…");
}

static void on_catalog_action_clicked(GtkButton *btn, gpointer ud) {
    App *app = (App *)ud;
    guint idx = GPOINTER_TO_UINT(g_object_get_data(G_OBJECT(btn), "cidx"));
    if (idx >= app->catalog_items->len) return;
    CatalogItem *it = app->catalog_items->pdata[idx];
    char *dst = catalog_local_path(it->local_name);
    if (g_file_test(dst, G_FILE_TEST_IS_REGULAR)) {
        if (it->kind == 0) {
            app_select_model_async(app, dst);
        } else if (it->kind == 1) {
            g_free(app->cfg.para_path); app->cfg.para_path = g_strdup(dst);
            app_save_settings(app); refresh_model_dropdown(app);
            if (app->cfg.model_path && app->cfg.model_path[0]) app_select_model_async(app, app->cfg.model_path);
        } else {
            g_free(app->cfg.vad_path); app->cfg.vad_path = g_strdup(dst);
            app_save_settings(app); refresh_model_dropdown(app);
            if (app->cfg.model_path && app->cfg.model_path[0]) app_select_model_async(app, app->cfg.model_path);
        }
        if (app->catalog_status) {
            char *msg = g_strdup_printf("Activated %s.", it->local_name);
            gtk_label_set_text(GTK_LABEL(app->catalog_status), msg);
            g_free(msg);
        }
        g_free(dst);
        return;
    }
    if (app->catalog_busy) { g_free(dst); return; }
    app->catalog_busy = true;
    app->catalog_cancel = 0;
    app->dl_stage = 0;
    g_free(app->dl_part_path);
    app->dl_part_path = g_strdup_printf("%s.gz.part", dst);
    g_free(app->dl_local_name);
    app->dl_local_name = g_strdup(it->local_name);
    app->dl_total_bytes = it->size_bytes;
    g_free(dst);

    if (app->catalog_prog) gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(app->catalog_prog), 0.0);
    if (app->catalog_prog_box) gtk_widget_set_visible(app->catalog_prog_box, TRUE);
    if (app->catalog_status) {
        char *msg = g_strdup_printf("Connecting to mirror for %s (%.1f MB)…", it->local_name, it->size_mb);
        gtk_label_set_text(GTK_LABEL(app->catalog_status), msg);
        g_free(msg);
    }
    if (app->dl_poll_id) g_source_remove(app->dl_poll_id);
    app->dl_poll_id = g_timeout_add(150, on_dl_progress_tick, app);

    rebuild_catalog_list(app);
    DlJob *job = g_new0(DlJob, 1);
    job->app = app;
    job->remote_path = g_strdup(it->remote_path);
    job->local_name = g_strdup(it->local_name);
    job->kind = it->kind;
    job->total_bytes = it->size_bytes;
    pthread_t th;
    pthread_create(&th, NULL, dl_model_thread, job);
    pthread_detach(th);
}

static void rebuild_catalog_list(App *app) {
    if (!app->catalog_list) return;
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(app->catalog_list)) != NULL) {
        gtk_list_box_remove(GTK_LIST_BOX(app->catalog_list), child);
    }
    const char *q = app->catalog_search ? gtk_editable_get_text(GTK_EDITABLE(app->catalog_search)) : "";
    char *qlow = g_utf8_strdown(q ? q : "", -1);

    for (guint i = 0; i < app->catalog_items->len; i++) {
        CatalogItem *it = app->catalog_items->pdata[i];
        if (qlow[0]) {
            char *nlow = g_utf8_strdown(it->local_name, -1);
            char *dlow = g_utf8_strdown(it->desc, -1);
            bool m = (strstr(nlow, qlow) != NULL || strstr(dlow, qlow) != NULL);
            g_free(nlow); g_free(dlow);
            if (!m) continue;
        }
        char *dst = catalog_local_path(it->local_name);
        bool installed = g_file_test(dst, G_FILE_TEST_IS_REGULAR);
        g_free(dst);

        GtkWidget *row = gtk_list_box_row_new();
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_set_hexpand(col, TRUE);

        GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        GtkWidget *nl = gtk_label_new(it->local_name);
        gtk_widget_add_css_class(nl, "row-title");
        char sb[32]; snprintf(sb, sizeof(sb), "%.1f MB", it->size_mb);
        GtkWidget *sl = gtk_label_new(sb);
        gtk_widget_add_css_class(sl, "mono");
        gtk_box_append(GTK_BOX(top), nl);
        gtk_box_append(GTK_BOX(top), sl);
        if (installed) {
            GtkWidget *ib = gtk_label_new("Installed");
            gtk_widget_add_css_class(ib, "chip");
            gtk_box_append(GTK_BOX(top), ib);
        }

        GtkWidget *dl = gtk_label_new(it->desc);
        gtk_label_set_xalign(GTK_LABEL(dl), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(dl), TRUE);
        gtk_widget_add_css_class(dl, "muted");
        gtk_box_append(GTK_BOX(col), top);
        gtk_box_append(GTK_BOX(col), dl);

        GtkWidget *btn = gtk_button_new_with_label(installed ? "Use" : "Download");
        gtk_widget_add_css_class(btn, installed ? "primary-btn" : "ghost-btn");
        gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
        gtk_widget_set_sensitive(btn, installed || !app->catalog_busy);
        g_object_set_data(G_OBJECT(btn), "cidx", GUINT_TO_POINTER(i));
        g_signal_connect(btn, "clicked", G_CALLBACK(on_catalog_action_clicked), app);

        gtk_box_append(GTK_BOX(box), col);
        gtk_box_append(GTK_BOX(box), btn);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), box);
        gtk_list_box_append(GTK_LIST_BOX(app->catalog_list), row);
    }
    g_free(qlow);
}

typedef struct {
    App *app;
    GPtrArray *items;
    char err[256];
} FetchCatalogJob;

static gboolean on_catalog_fetched_idle(gpointer data) {
    FetchCatalogJob *job = (FetchCatalogJob *)data;
    App *app = job->app;
    if (job->items && job->items->len > 0) {
        g_ptr_array_set_size(app->catalog_items, 0);
        for (guint i = 0; i < job->items->len; i++) {
            g_ptr_array_add(app->catalog_items, job->items->pdata[i]);
            job->items->pdata[i] = NULL;
        }
        char msg[128];
        snprintf(msg, sizeof(msg), "%u official TinyASR models available — pick any language pack.", app->catalog_items->len);
        if (app->catalog_status) gtk_label_set_text(GTK_LABEL(app->catalog_status), msg);
        rebuild_catalog_list(app);
    } else if (app->catalog_status) {
        char msg[320];
        snprintf(msg, sizeof(msg), "Could not load TinyASR catalog: %s", job->err[0] ? job->err : "offline");
        gtk_label_set_text(GTK_LABEL(app->catalog_status), msg);
    }
    if (job->items) g_ptr_array_unref(job->items);
    g_free(job);
    return G_SOURCE_REMOVE;
}

static void *fetch_catalog_thread(void *arg) {
    FetchCatalogJob *job = (FetchCatalogJob *)arg;
    job->items = g_ptr_array_new_with_free_func(catalog_item_free);
    static const char *catalog_urls[2] = {
        "https://huggingface.co/api/models/TelegramMessenger/TinyASR/tree/main/models",
        "https://api.github.com/repos/dkaraush/tinyasr/contents/models"
    };
    char *out = NULL;
    for (int u = 0; u < 2 && !out; u++) {
        char *argv[] = { "curl", "-fsSL", "--max-time", "12", (char *)catalog_urls[u], NULL };
        int st = -1;
        GError *gerr = NULL;
        char *buf = NULL;
        if (g_spawn_sync(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL, &buf, NULL, &st, &gerr) && st == 0 && buf && buf[0]) {
            out = buf;
        } else {
            if (gerr) { g_strlcpy(job->err, gerr->message, sizeof(job->err)); g_error_free(gerr); }
            g_free(buf);
        }
    }
    if (!out) {
        g_idle_add(on_catalog_fetched_idle, job);
        return NULL;
    }

    const char *p = out;
    while (*p) {
        while (*p && *p != '{') p++;
        if (!*p) break;
        const char *q = p;
        int depth = 0; bool in_str = false;
        while (*q) {
            if (*q == '\\' && in_str && q[1]) { q += 2; continue; }
            if (*q == '"') in_str = !in_str;
            else if (!in_str) {
                if (*q == '{') depth++;
                else if (*q == '}') { depth--; if (depth == 0) break; }
            }
            q++;
        }
        if (depth != 0) break;
        const char *end = q + 1;
        char *rpath = json_extract_string_field(p, end, "path");
        int sz_bytes = 0;
        json_extract_int_field(p, end, "size", &sz_bytes);
        if (rpath && g_str_has_prefix(rpath, "models/")) {
            int kind = -1;
            if (g_str_has_suffix(rpath, ".tzf.gz")) kind = 0;
            else if (g_str_has_suffix(rpath, ".tpar.gz")) kind = 1;
            else if (g_str_has_suffix(rpath, ".onnx.gz")) kind = 2;
            if (kind >= 0) {
                const char *bn = rpath + 7; /* after "models/" */
                size_t len = strlen(bn);
                char *local = g_strndup(bn, len > 3 ? len - 3 : len); /* strip .gz */
                CatalogItem *it = g_new0(CatalogItem, 1);
                it->remote_path = g_strdup(rpath);
                it->local_name = local;
                it->kind = kind;
                it->size_bytes = (gint64)sz_bytes;
                it->size_mb = (double)sz_bytes / (1024.0 * 1024.0);
                it->desc = catalog_describe_model(local, kind);
                g_ptr_array_add(job->items, it);
            }
        }
        g_free(rpath);
        p = end;
    }
    g_free(out);
    g_idle_add(on_catalog_fetched_idle, job);
    return NULL;
}

static void on_catalog_search_changed(GtkSearchEntry *e, gpointer ud) { (void)e; rebuild_catalog_list((App *)ud); }
static gboolean on_catalog_close(GtkWindow *w, gpointer ud) {
    (void)w; App *app = (App *)ud;
    gtk_widget_set_visible(app->catalog_win, FALSE);
    return TRUE;
}
static gboolean on_catalog_key(GtkEventControllerKey *ctrl, guint keyval, guint keycode, GdkModifierType state, gpointer ud) {
    (void)ctrl; (void)keycode; (void)state;
    App *app = (App *)ud;
    if (keyval == GDK_KEY_Escape && app->catalog_win) {
        gtk_widget_set_visible(app->catalog_win, FALSE);
        return TRUE;
    }
    return FALSE;
}
static void start_catalog_fetch(App *app) {
    if (app->catalog_status) gtk_label_set_text(GTK_LABEL(app->catalog_status), "Fetching catalog of official TinyASR models…");
    FetchCatalogJob *job = g_new0(FetchCatalogJob, 1);
    job->app = app;
    pthread_t th;
    pthread_create(&th, NULL, fetch_catalog_thread, job);
    pthread_detach(th);
}
static void on_catalog_refresh_clicked(GtkButton *btn, gpointer ud) {
    (void)btn;
    App *app = (App *)ud;
    if (!app->catalog_busy) start_catalog_fetch(app);
}

static void on_open_catalog_clicked(GtkButton *btn, gpointer ud) {
    (void)btn;
    App *app = (App *)ud;
    if (!app->catalog_win) {
        app->catalog_win = gtk_application_window_new(app->gapp);
        gtk_widget_add_css_class(app->catalog_win, "main-win");
        gtk_window_set_title(GTK_WINDOW(app->catalog_win), "TinyASR Model Catalog");
        gtk_window_set_default_size(GTK_WINDOW(app->catalog_win), 620, 560);
        gtk_window_set_transient_for(GTK_WINDOW(app->catalog_win), GTK_WINDOW(app->main_win));
        gtk_window_set_modal(GTK_WINDOW(app->catalog_win), FALSE);
        g_signal_connect(app->catalog_win, "close-request", G_CALLBACK(on_catalog_close), app);

        GtkEventController *kc = gtk_event_controller_key_new();
        g_signal_connect(kc, "key-pressed", G_CALLBACK(on_catalog_key), app);
        gtk_widget_add_controller(app->catalog_win, kc);

        GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
        gtk_widget_set_margin_top(root, 16);
        gtk_widget_set_margin_bottom(root, 14);
        gtk_widget_set_margin_start(root, 18);
        gtk_widget_set_margin_end(root, 18);

        GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        GtkWidget *hcol = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_set_hexpand(hcol, TRUE);
        GtkWidget *t = gtk_label_new("TinyASR Model Catalog");
        gtk_label_set_xalign(GTK_LABEL(t), 0.0f);
        gtk_widget_add_css_class(t, "page-title");
        GtkWidget *sub = gtk_label_new("Download any official language pack into ~/models (GitHub + Hugging Face)");
        gtk_label_set_xalign(GTK_LABEL(sub), 0.0f);
        gtk_widget_add_css_class(sub, "muted");
        gtk_box_append(GTK_BOX(hcol), t);
        gtk_box_append(GTK_BOX(hcol), sub);
        GtkWidget *rb = gtk_button_new_with_label("Refresh");
        gtk_widget_add_css_class(rb, "ghost-btn");
        gtk_widget_set_valign(rb, GTK_ALIGN_CENTER);
        g_signal_connect(rb, "clicked", G_CALLBACK(on_catalog_refresh_clicked), app);
        GtkWidget *cb = gtk_button_new_with_label("Close");
        gtk_widget_add_css_class(cb, "ghost-btn");
        gtk_widget_set_valign(cb, GTK_ALIGN_CENTER);
        g_signal_connect_swapped(cb, "clicked", G_CALLBACK(gtk_window_close), app->catalog_win);
        gtk_box_append(GTK_BOX(hdr), hcol);
        gtk_box_append(GTK_BOX(hdr), rb);
        gtk_box_append(GTK_BOX(hdr), cb);
        GtkWidget *handle = gtk_window_handle_new();
        gtk_window_handle_set_child(GTK_WINDOW_HANDLE(handle), hdr);
        gtk_box_append(GTK_BOX(root), handle);

        app->catalog_search = gtk_search_entry_new();
        g_signal_connect(app->catalog_search, "search-changed", G_CALLBACK(on_catalog_search_changed), app);
        gtk_box_append(GTK_BOX(root), app->catalog_search);

        GtkWidget *scr = gtk_scrolled_window_new();
        gtk_widget_set_vexpand(scr, TRUE);
        app->catalog_list = gtk_list_box_new();
        gtk_widget_add_css_class(app->catalog_list, "hist-list");
        gtk_list_box_set_selection_mode(GTK_LIST_BOX(app->catalog_list), GTK_SELECTION_NONE);
        gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), app->catalog_list);
        gtk_box_append(GTK_BOX(root), scr);

        app->catalog_prog_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        app->catalog_prog = gtk_progress_bar_new();
        gtk_widget_set_hexpand(app->catalog_prog, TRUE);
        gtk_widget_set_valign(app->catalog_prog, GTK_ALIGN_CENTER);
        app->catalog_cancel_btn = gtk_button_new_with_label("Cancel");
        gtk_widget_add_css_class(app->catalog_cancel_btn, "ghost-btn");
        g_signal_connect(app->catalog_cancel_btn, "clicked", G_CALLBACK(on_catalog_cancel_clicked), app);
        gtk_box_append(GTK_BOX(app->catalog_prog_box), app->catalog_prog);
        gtk_box_append(GTK_BOX(app->catalog_prog_box), app->catalog_cancel_btn);
        gtk_widget_set_visible(app->catalog_prog_box, FALSE);
        gtk_box_append(GTK_BOX(root), app->catalog_prog_box);

        app->catalog_status = gtk_label_new("Fetching catalog…");
        gtk_label_set_xalign(GTK_LABEL(app->catalog_status), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(app->catalog_status), TRUE);
        gtk_widget_add_css_class(app->catalog_status, "muted");
        gtk_box_append(GTK_BOX(root), app->catalog_status);

        gtk_window_set_child(GTK_WINDOW(app->catalog_win), root);
    }

    gtk_widget_set_visible(app->catalog_win, TRUE);
    gtk_window_present(GTK_WINDOW(app->catalog_win));

    if (app->catalog_items->len == 0) {
        start_catalog_fetch(app);
    } else {
        rebuild_catalog_list(app);
    }
}

static void on_autostart_sw_set(App *a, bool state) {
    a->cfg.autostart = state;
    autostart_apply(state);
    app_save_settings(a);
}

static void on_low_cpu_set(App *a, bool state) { a->cfg.low_cpu = state; app_save_settings(a); }
static void on_sound_sw_set(App *a, bool state) { a->cfg.sound_enabled = state; app_save_settings(a); sni_notify_change(a); }
static void on_hud_sw_set(App *a, bool state) { a->cfg.hud_enabled = state; app_save_settings(a); sni_notify_change(a); }
static void on_hud_text_sw_set(App *a, bool state) { a->cfg.hud_show_text = state; hud_apply_geometry(a); app_save_settings(a); }
static void on_paste_sw_set(App *a, bool state) { a->cfg.auto_paste = state; app_save_settings(a); sni_notify_change(a); }
static void on_copy_sw_set(App *a, bool state) { a->cfg.auto_copy = state; app_save_settings(a); }
static void on_space_sw_set(App *a, bool state) { a->cfg.trailing_space = state; app_save_settings(a); }
static void on_hidden_sw_set(App *a, bool state) { a->cfg.start_hidden = state; app_save_settings(a); }

static void on_ctx_changed(GtkEditable *ed, gpointer ud) {
    (void)ed; App *app = (App *)ud; if (app->syncing_ui) return;
    g_free(app->cfg.context_title);
    app->cfg.context_title = g_strdup(gtk_editable_get_text(GTK_EDITABLE(app->set_ctx_title)));
    app_save_settings(app);
}

static void on_mic_changed(GObject *dd, GParamSpec *pspec, gpointer ud) {
    (void)pspec; App *app = (App *)ud; if (app->syncing_ui) return;
    guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(dd));
    if (idx < app->mics->len) {
        MicDevice *m = app->mics->pdata[idx];
        g_free(app->cfg.mic_source); app->cfg.mic_source = g_strdup(m->name);
        gtk_button_set_label(GTK_BUTTON(app->mic_badge), m->description);
        app_save_settings(app);
    }
}

static void on_refresh_mics(GtkButton *btn, gpointer ud) { (void)btn; refresh_mic_dropdown((App *)ud); }

static void on_vol_changed(GtkRange *range, gpointer ud) {
    App *app = (App *)ud; if (app->syncing_ui) return;
    app->cfg.sound_volume = (int)llround(gtk_range_get_value(range));
    char b[16]; snprintf(b, sizeof(b), "%d%%", app->cfg.sound_volume);
    gtk_label_set_text(GTK_LABEL(app->set_vol_val), b);
    app_save_settings(app);
}

static void on_test_sound(GtkButton *btn, gpointer ud) {
    (void)btn; App *app = (App *)ud;
    bool prev = app->cfg.sound_enabled; app->cfg.sound_enabled = true;
    play_sound_file(app, "start.wav"); app->cfg.sound_enabled = prev;
}

static void on_preview_hud_clicked(GtkButton *btn, gpointer ud) { (void)btn; hud_preview((App *)ud); }

static void on_reset_defaults(GtkButton *btn, gpointer ud) {
    (void)btn; App *app = (App *)ud;
    char *keep_model = g_strdup(app->cfg.model_path);
    cfg_set_defaults(&app->cfg);
    g_free(app->cfg.model_path); app->cfg.model_path = keep_model;
    sync_settings_widgets(app); refresh_model_dropdown(app); refresh_lang_dropdowns(app); refresh_mic_dropdown(app);
    hud_apply_geometry(app); app_save_settings(app); sni_notify_change(app);
    gtk_label_set_text(GTK_LABEL(app->meta_label), "Reset to defaults (active model kept).");
}

/* ==================== GPUI-Style Row & Section Helpers ==================== */

static GtkWidget *make_section_label(const char *text) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0.0f);
    gtk_widget_add_css_class(l, "section-hdr");
    return l;
}

static GtkWidget *make_group_box(void) {
    GtkWidget *g = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(g, "surface");
    return g;
}

static void group_add_row(GtkWidget *group, GtkWidget *row, bool with_sep) {
    if (with_sep) {
        GtkWidget *sep = gtk_separator_new(GTK_ORIENTATION_HORIZONTAL);
        gtk_widget_add_css_class(sep, "hairline");
        gtk_box_append(GTK_BOX(group), sep);
    }
    gtk_widget_set_margin_top(row, 10);
    gtk_widget_set_margin_bottom(row, 10);
    gtk_widget_set_margin_start(row, 14);
    gtk_widget_set_margin_end(row, 14);
    gtk_box_append(GTK_BOX(group), row);
}

static GtkWidget *make_flat_row(const char *title, const char *subtitle, GtkWidget *control) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    GtkWidget *lbls = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(lbls, TRUE);
    GtkWidget *t = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(t), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(t), TRUE);
    gtk_widget_add_css_class(t, "row-title");
    gtk_box_append(GTK_BOX(lbls), t);
    if (subtitle && subtitle[0]) {
        GtkWidget *s = gtk_label_new(subtitle);
        gtk_label_set_xalign(GTK_LABEL(s), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(s), TRUE);
        gtk_widget_add_css_class(s, "muted");
        gtk_box_append(GTK_BOX(lbls), s);
    }
    gtk_box_append(GTK_BOX(row), lbls);
    gtk_widget_set_valign(control, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(row), control);
    return row;
}

static GtkWidget *make_stacked_row(const char *title, const char *subtitle, GtkWidget *control) {
    GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *t = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(t), 0.0f);
    gtk_widget_add_css_class(t, "row-title");
    gtk_box_append(GTK_BOX(col), t);
    if (subtitle && subtitle[0]) {
        GtkWidget *s = gtk_label_new(subtitle);
        gtk_label_set_xalign(GTK_LABEL(s), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(s), TRUE);
        gtk_widget_add_css_class(s, "muted");
        gtk_box_append(GTK_BOX(col), s);
    }
    gtk_widget_set_hexpand(control, TRUE);
    gtk_box_append(GTK_BOX(col), control);
    return col;
}

/* ==================== Pages ==================== */

static GtkWidget *build_dictate_page(App *app) {
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_widget_set_margin_top(page, 18);
    gtk_widget_set_margin_bottom(page, 16);
    gtk_widget_set_margin_start(page, 20);
    gtk_widget_set_margin_end(page, 20);

    /* Sleek Waveform Stage */
    app->wave_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_add_css_class(app->wave_card, "surface");
    gtk_widget_set_margin_bottom(app->wave_card, 0);

    GtkWidget *wpad = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(wpad, 12);
    gtk_widget_set_margin_bottom(wpad, 12);
    gtk_widget_set_margin_start(wpad, 14);
    gtk_widget_set_margin_end(wpad, 14);

    GtkWidget *wtop = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    app->lang_badge = gtk_button_new_with_label("Auto");
    gtk_widget_add_css_class(app->lang_badge, "chip-btn");
    gtk_widget_set_tooltip_text(app->lang_badge, "Configure languages in Settings");
    g_signal_connect(app->lang_badge, "clicked", G_CALLBACK(on_engine_tile_clicked), app);
    app->mic_badge = gtk_button_new_with_label("Default Mic");
    gtk_widget_add_css_class(app->mic_badge, "chip-btn-muted");
    gtk_widget_set_tooltip_text(app->mic_badge, "Choose microphone in Settings");
    g_signal_connect(app->mic_badge, "clicked", G_CALLBACK(on_engine_tile_clicked), app);
    GtkWidget *wsp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(wsp, TRUE);
    app->wave_db_label = gtk_label_new("IDLE");
    gtk_widget_add_css_class(app->wave_db_label, "mono");
    app->timer_label = gtk_label_new("00:00");
    gtk_widget_add_css_class(app->timer_label, "mono");
    gtk_box_append(GTK_BOX(wtop), app->lang_badge);
    gtk_box_append(GTK_BOX(wtop), app->mic_badge);
    gtk_box_append(GTK_BOX(wtop), wsp);
    gtk_box_append(GTK_BOX(wtop), app->wave_db_label);
    gtk_box_append(GTK_BOX(wtop), app->timer_label);
    gtk_box_append(GTK_BOX(wpad), wtop);

    app->wave_area = gtk_drawing_area_new();
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(app->wave_area), 68);
    gtk_widget_set_hexpand(app->wave_area, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(app->wave_area), draw_main_waveform, app, NULL);
    gtk_box_append(GTK_BOX(wpad), app->wave_area);
    gtk_box_append(GTK_BOX(app->wave_card), wpad);
    gtk_box_append(GTK_BOX(page), app->wave_card);

    /* Unified Transcript Surface + Overlay Empty State + Embedded Action Dock */
    GtkWidget *ecard = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(ecard, "surface");
    gtk_widget_set_vexpand(ecard, TRUE);

    GtkWidget *overlay = gtk_overlay_new();
    gtk_widget_set_vexpand(overlay, TRUE);

    GtkWidget *scr = gtk_scrolled_window_new();
    gtk_widget_set_vexpand(scr, TRUE);
    app->text_view = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(app->text_view), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(app->text_view), 18);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(app->text_view), 18);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(app->text_view), 16);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(app->text_view), 16);
    app->text_buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->text_view));
    app->draft_tag = gtk_text_buffer_create_tag(app->text_buf, "draft", "foreground", "#7fa8ff", "style", PANGO_STYLE_ITALIC, NULL);
    g_signal_connect(app->text_buf, "changed", G_CALLBACK(on_text_buf_changed), app);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), app->text_view);
    gtk_overlay_set_child(GTK_OVERLAY(overlay), scr);

    app->dictate_empty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(app->dictate_empty, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(app->dictate_empty, GTK_ALIGN_CENTER);
    gtk_widget_set_can_target(app->dictate_empty, FALSE);
    GtkWidget *eic = make_vector_icon(ICON_MIC, 26, 3);
    gtk_widget_set_halign(eic, GTK_ALIGN_CENTER);
    GtkWidget *et1 = gtk_label_new("Hold Right Alt anywhere to dictate");
    gtk_widget_add_css_class(et1, "empty-title");
    GtkWidget *et2 = gtk_label_new("or press Record below — live text appears here");
    gtk_widget_add_css_class(et2, "empty-sub");
    gtk_box_append(GTK_BOX(app->dictate_empty), eic);
    gtk_box_append(GTK_BOX(app->dictate_empty), et1);
    gtk_box_append(GTK_BOX(app->dictate_empty), et2);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), app->dictate_empty);
    gtk_box_append(GTK_BOX(ecard), overlay);

    GtkWidget *dock = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(dock, "editor-dock");

    app->rec_btn = gtk_button_new_with_label("●  Record");
    gtk_widget_add_css_class(app->rec_btn, "primary-btn");
    g_signal_connect_swapped(app->rec_btn, "clicked", G_CALLBACK(app_toggle_recording), app);

    app->cancel_btn = gtk_button_new_with_label("Cancel");
    gtk_widget_add_css_class(app->cancel_btn, "danger-btn");
    gtk_widget_set_visible(app->cancel_btn, FALSE);
    g_signal_connect_swapped(app->cancel_btn, "clicked", G_CALLBACK(app_cancel_recording), app);

    app->quick_lang_dd = gtk_drop_down_new(NULL, NULL);
    g_signal_connect(app->quick_lang_dd, "notify::selected", G_CALLBACK(on_quick_lang_changed), app);

    GtkWidget *dsp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(dsp, TRUE);

    app->counts_label = gtk_label_new("0w · 0c");
    gtk_widget_add_css_class(app->counts_label, "mono");

    GtkWidget *copy_btn = gtk_button_new_with_label("Copy");
    gtk_widget_add_css_class(copy_btn, "ghost-btn");
    g_signal_connect(copy_btn, "clicked", G_CALLBACK(on_copy_clicked), app);

    GtkWidget *paste_btn = gtk_button_new_with_label("Paste");
    gtk_widget_add_css_class(paste_btn, "ghost-btn");
    g_signal_connect(paste_btn, "clicked", G_CALLBACK(on_paste_now_clicked), app);

    GtkWidget *clr_btn = gtk_button_new_with_label("Clear");
    gtk_widget_add_css_class(clr_btn, "ghost-btn");
    g_signal_connect(clr_btn, "clicked", G_CALLBACK(on_clear_clicked), app);

    gtk_box_append(GTK_BOX(dock), app->rec_btn);
    gtk_box_append(GTK_BOX(dock), app->cancel_btn);
    gtk_box_append(GTK_BOX(dock), app->quick_lang_dd);
    gtk_box_append(GTK_BOX(dock), dsp);
    gtk_box_append(GTK_BOX(dock), app->counts_label);
    gtk_box_append(GTK_BOX(dock), copy_btn);
    gtk_box_append(GTK_BOX(dock), paste_btn);
    gtk_box_append(GTK_BOX(dock), clr_btn);
    gtk_box_append(GTK_BOX(ecard), dock);
    gtk_box_append(GTK_BOX(page), ecard);

    app->meta_label = gtk_label_new("Initializing TinyASR…");
    gtk_label_set_xalign(GTK_LABEL(app->meta_label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(app->meta_label), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(app->meta_label, "muted");
    gtk_box_append(GTK_BOX(page), app->meta_label);

    return page;
}

static GtkWidget *build_history_page(App *app) {
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(page, 18);
    gtk_widget_set_margin_bottom(page, 16);
    gtk_widget_set_margin_start(page, 20);
    gtk_widget_set_margin_end(page, 20);

    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    app->hist_search = gtk_search_entry_new();
    gtk_widget_set_hexpand(app->hist_search, TRUE);
    g_signal_connect(app->hist_search, "search-changed", G_CALLBACK(on_hist_search_changed), app);
    app->hist_count_label = gtk_label_new("0 of 0");
    gtk_widget_add_css_class(app->hist_count_label, "mono");
    GtkWidget *ca = gtk_button_new_with_label("Copy All");
    gtk_widget_add_css_class(ca, "ghost-btn");
    g_signal_connect(ca, "clicked", G_CALLBACK(on_hist_copy_all), app);
    GtkWidget *ex = gtk_button_new_with_label("Export…");
    gtk_widget_add_css_class(ex, "ghost-btn");
    g_signal_connect(ex, "clicked", G_CALLBACK(on_hist_export), app);
    GtkWidget *cl = gtk_button_new_with_label("Clear");
    gtk_widget_add_css_class(cl, "danger-btn");
    g_signal_connect(cl, "clicked", G_CALLBACK(on_hist_clear_all), app);
    gtk_box_append(GTK_BOX(bar), app->hist_search);
    gtk_box_append(GTK_BOX(bar), app->hist_count_label);
    gtk_box_append(GTK_BOX(bar), ca);
    gtk_box_append(GTK_BOX(bar), ex);
    gtk_box_append(GTK_BOX(bar), cl);
    gtk_box_append(GTK_BOX(page), bar);

    app->hist_stack = gtk_stack_new();
    gtk_widget_set_vexpand(app->hist_stack, TRUE);

    GtkWidget *hempty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(hempty, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(hempty, GTK_ALIGN_CENTER);
    GtkWidget *hic = make_vector_icon(ICON_CLOCK, 28, 3);
    gtk_widget_set_halign(hic, GTK_ALIGN_CENTER);
    app->hist_empty_title = gtk_label_new("No transcripts yet");
    gtk_widget_add_css_class(app->hist_empty_title, "empty-title");
    GtkWidget *hesub = gtk_label_new("Completed dictations are saved automatically");
    gtk_widget_add_css_class(hesub, "empty-sub");
    gtk_box_append(GTK_BOX(hempty), hic);
    gtk_box_append(GTK_BOX(hempty), app->hist_empty_title);
    gtk_box_append(GTK_BOX(hempty), hesub);
    gtk_stack_add_named(GTK_STACK(app->hist_stack), hempty, "empty");

    GtkWidget *scr = gtk_scrolled_window_new();
    gtk_widget_set_vexpand(scr, TRUE);
    app->hist_list = gtk_list_box_new();
    gtk_widget_add_css_class(app->hist_list, "hist-list");
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(app->hist_list), GTK_SELECTION_NONE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), app->hist_list);
    gtk_stack_add_named(GTK_STACK(app->hist_stack), scr, "list");
    gtk_box_append(GTK_BOX(page), app->hist_stack);
    return page;
}

static GtkWidget *build_file_page(App *app) {
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_widget_set_margin_top(page, 18);
    gtk_widget_set_margin_bottom(page, 16);
    gtk_widget_set_margin_start(page, 20);
    gtk_widget_set_margin_end(page, 20);

    GtkWidget *card = make_group_box();
    GtkWidget *inner = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    app->file_path_label = gtk_label_new("Choose audio or video (.wav, .mp3, .m4a, .ogg, .flac, .mp4)");
    gtk_label_set_xalign(GTK_LABEL(app->file_path_label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(app->file_path_label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_widget_set_hexpand(app->file_path_label, TRUE);
    gtk_widget_add_css_class(app->file_path_label, "mono");

    GtkWidget *bb = gtk_button_new_with_label("Browse…");
    gtk_widget_add_css_class(bb, "ghost-btn");
    g_signal_connect(bb, "clicked", G_CALLBACK(on_file_browse_clicked), app);

    app->file_run_btn = gtk_button_new_with_label("Transcribe");
    gtk_widget_add_css_class(app->file_run_btn, "primary-btn");
    gtk_widget_set_sensitive(app->file_run_btn, FALSE);
    g_signal_connect(app->file_run_btn, "clicked", G_CALLBACK(on_file_run_clicked), app);

    app->file_cancel_btn = gtk_button_new_with_label("Cancel");
    gtk_widget_add_css_class(app->file_cancel_btn, "danger-btn");
    gtk_widget_set_visible(app->file_cancel_btn, FALSE);
    g_signal_connect(app->file_cancel_btn, "clicked", G_CALLBACK(on_file_cancel_clicked), app);

    gtk_box_append(GTK_BOX(row), app->file_path_label);
    gtk_box_append(GTK_BOX(row), bb);
    gtk_box_append(GTK_BOX(row), app->file_run_btn);
    gtk_box_append(GTK_BOX(row), app->file_cancel_btn);
    gtk_box_append(GTK_BOX(inner), row);

    app->file_progress = gtk_progress_bar_new();
    gtk_box_append(GTK_BOX(inner), app->file_progress);
    GtkWidget *fmeta_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    app->file_meta_label = gtk_label_new("Streams via ffmpeg into TinyASR (~3 MB RAM even for hour-long recordings).");
    gtk_label_set_xalign(GTK_LABEL(app->file_meta_label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(app->file_meta_label), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(app->file_meta_label, TRUE);
    gtk_widget_add_css_class(app->file_meta_label, "muted");
    app->file_ctx_label = gtk_label_new("Auto");
    gtk_widget_add_css_class(app->file_ctx_label, "chip");
    gtk_box_append(GTK_BOX(fmeta_row), app->file_meta_label);
    gtk_box_append(GTK_BOX(fmeta_row), app->file_ctx_label);
    gtk_box_append(GTK_BOX(inner), fmeta_row);
    group_add_row(card, inner, false);
    gtk_box_append(GTK_BOX(page), card);

    GtkWidget *ecard = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(ecard, "surface");
    gtk_widget_set_vexpand(ecard, TRUE);

    GtkWidget *foverlay = gtk_overlay_new();
    gtk_widget_set_vexpand(foverlay, TRUE);
    GtkWidget *scr = gtk_scrolled_window_new();
    gtk_widget_set_vexpand(scr, TRUE);
    app->file_text_view = gtk_text_view_new();
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(app->file_text_view), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(app->file_text_view), 18);
    gtk_text_view_set_right_margin(GTK_TEXT_VIEW(app->file_text_view), 18);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(app->file_text_view), 16);
    gtk_text_view_set_bottom_margin(GTK_TEXT_VIEW(app->file_text_view), 16);
    app->file_text_buf = gtk_text_view_get_buffer(GTK_TEXT_VIEW(app->file_text_view));
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), app->file_text_view);
    gtk_overlay_set_child(GTK_OVERLAY(foverlay), scr);

    app->file_empty = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_halign(app->file_empty, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(app->file_empty, GTK_ALIGN_CENTER);
    gtk_widget_set_can_target(app->file_empty, FALSE);
    GtkWidget *fic = make_vector_icon(ICON_FILE_WAVE, 26, 3);
    gtk_widget_set_halign(fic, GTK_ALIGN_CENTER);
    GtkWidget *ft1 = gtk_label_new("Choose an audio or video file above");
    gtk_widget_add_css_class(ft1, "empty-title");
    GtkWidget *ft2 = gtk_label_new("Supports .wav, .mp3, .m4a, .ogg, .flac, .mp4, .webm");
    gtk_widget_add_css_class(ft2, "empty-sub");
    gtk_box_append(GTK_BOX(app->file_empty), fic);
    gtk_box_append(GTK_BOX(app->file_empty), ft1);
    gtk_box_append(GTK_BOX(app->file_empty), ft2);
    gtk_overlay_add_overlay(GTK_OVERLAY(foverlay), app->file_empty);
    gtk_box_append(GTK_BOX(ecard), foverlay);

    GtkWidget *dock = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(dock, "editor-dock");
    GtkWidget *sp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(sp, TRUE);
    GtkWidget *cb = gtk_button_new_with_label("Copy");
    gtk_widget_add_css_class(cb, "ghost-btn");
    g_signal_connect(cb, "clicked", G_CALLBACK(on_file_copy_clicked), app);
    GtkWidget *sb = gtk_button_new_with_label("Save .txt…");
    gtk_widget_add_css_class(sb, "ghost-btn");
    g_signal_connect(sb, "clicked", G_CALLBACK(on_file_save_clicked), app);
    gtk_box_append(GTK_BOX(dock), sp);
    gtk_box_append(GTK_BOX(dock), cb);
    gtk_box_append(GTK_BOX(dock), sb);
    gtk_box_append(GTK_BOX(ecard), dock);
    gtk_box_append(GTK_BOX(page), ecard);
    return page;
}

static GtkWidget *build_settings_page(App *app) {
    GtkWidget *scr = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scr), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_top(box, 16);
    gtk_widget_set_margin_bottom(box, 24);
    gtk_widget_set_margin_start(box, 20);
    gtk_widget_set_margin_end(box, 20);

    /* ---- MODELS ---- */
    gtk_box_append(GTK_BOX(box), make_section_label("MODELS"));
    GtkWidget *g1 = make_group_box();

    GtkWidget *mctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    app->set_model_dd = gtk_drop_down_new(NULL, NULL);
    gtk_widget_set_hexpand(app->set_model_dd, TRUE);
    g_signal_connect(app->set_model_dd, "notify::selected", G_CALLBACK(on_set_model_changed), app);
    GtkWidget *mb = gtk_button_new_with_label("Browse…");
    gtk_widget_add_css_class(mb, "ghost-btn");
    g_signal_connect(mb, "clicked", G_CALLBACK(on_browse_tzf), app);
    GtkWidget *mdl = gtk_button_new_with_label("Download…");
    gtk_widget_add_css_class(mdl, "primary-btn");
    gtk_widget_set_tooltip_text(mdl, "Browse & download any official TinyASR language pack");
    g_signal_connect(mdl, "clicked", G_CALLBACK(on_open_catalog_clicked), app);
    GtkWidget *mopen = gtk_button_new_with_label("Folder");
    gtk_widget_add_css_class(mopen, "ghost-btn");
    gtk_widget_set_tooltip_text(mopen, "Open ~/models to drop any .tzf / .tpar / .onnx files");
    g_signal_connect(mopen, "clicked", G_CALLBACK(on_open_models_dir), app);
    GtkWidget *mr = gtk_button_new();
    gtk_widget_add_css_class(mr, "icon-btn");
    gtk_widget_set_tooltip_text(mr, "Rescan model folders");
    gtk_button_set_child(GTK_BUTTON(mr), make_vector_icon(ICON_REFRESH, 14, 0));
    g_signal_connect(mr, "clicked", G_CALLBACK(on_rescan_models), app);
    gtk_box_append(GTK_BOX(mctrl), app->set_model_dd);
    gtk_box_append(GTK_BOX(mctrl), mdl);
    gtk_box_append(GTK_BOX(mctrl), mb);
    gtk_box_append(GTK_BOX(mctrl), mopen);
    gtk_box_append(GTK_BOX(mctrl), mr);

    GtkWidget *mwrap = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_box_append(GTK_BOX(mwrap), make_stacked_row("Speech Model (.tzf)", "Drop any TinyASR .tzf file into ~/models — languages are detected automatically from the model", mctrl));
    app->set_model_info = gtk_label_new("Not loaded");
    gtk_label_set_xalign(GTK_LABEL(app->set_model_info), 0.0f);
    gtk_widget_add_css_class(app->set_model_info, "mono");
    gtk_box_append(GTK_BOX(mwrap), app->set_model_info);
    group_add_row(g1, mwrap, false);

    GtkWidget *pctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    app->set_para_dd = gtk_drop_down_new(NULL, NULL);
    gtk_widget_set_size_request(app->set_para_dd, 170, -1);
    g_signal_connect(app->set_para_dd, "notify::selected", G_CALLBACK(on_set_para_changed), app);
    GtkWidget *pb = gtk_button_new_with_label("Browse…");
    gtk_widget_add_css_class(pb, "ghost-btn");
    g_signal_connect(pb, "clicked", G_CALLBACK(on_browse_tpar), app);
    gtk_box_append(GTK_BOX(pctrl), app->set_para_dd);
    gtk_box_append(GTK_BOX(pctrl), pb);
    group_add_row(g1, make_flat_row("Paragraphs (.tpar)", "Auto-splits long speech into paragraphs", pctrl), true);

    GtkWidget *vctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    app->set_vad_dd = gtk_drop_down_new(NULL, NULL);
    gtk_widget_set_size_request(app->set_vad_dd, 170, -1);
    g_signal_connect(app->set_vad_dd, "notify::selected", G_CALLBACK(on_set_vad_changed), app);
    GtkWidget *vb = gtk_button_new_with_label("Browse…");
    gtk_widget_add_css_class(vb, "ghost-btn");
    g_signal_connect(vb, "clicked", G_CALLBACK(on_browse_vad), app);
    gtk_box_append(GTK_BOX(vctrl), app->set_vad_dd);
    gtk_box_append(GTK_BOX(vctrl), vb);
    group_add_row(g1, make_flat_row("Silero VAD (.onnx)", "Voice & silence detector", vctrl), true);

    /* Quality & Threads */
    GtkWidget *bseg = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_add_css_class(bseg, "seg-group");
    for (int i = 0; i < BEAM_PRESET_COUNT; i++) {
        GtkWidget *b = gtk_button_new_with_label(BEAM_LABELS[i]);
        gtk_widget_add_css_class(b, "seg-btn");
        g_object_set_data(G_OBJECT(b), "val", GINT_TO_POINTER(BEAM_PRESETS[i]));
        g_signal_connect(b, "clicked", G_CALLBACK(on_beam_preset_clicked), app);
        gtk_box_append(GTK_BOX(bseg), b);
        app->set_beam_btns[i] = b;
    }
    group_add_row(g1, make_flat_row("Quality", "Fast = lowest latency · Balanced = default", bseg), true);

    GtkWidget *tseg = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    gtk_widget_add_css_class(tseg, "seg-group");
    for (int i = 0; i < THREAD_PRESET_COUNT; i++) {
        char lbl[8]; snprintf(lbl, sizeof(lbl), "%d", THREAD_PRESETS[i]);
        GtkWidget *b = gtk_button_new_with_label(lbl);
        gtk_widget_add_css_class(b, "seg-btn");
        g_object_set_data(G_OBJECT(b), "val", GINT_TO_POINTER(THREAD_PRESETS[i]));
        g_signal_connect(b, "clicked", G_CALLBACK(on_thread_preset_clicked), app);
        gtk_box_append(GTK_BOX(tseg), b);
        app->set_thread_btns[i] = b;
    }
    group_add_row(g1, make_flat_row("CPU Threads", "2–4 recommended on laptops", tseg), true);

    app->set_low_cpu_sw = make_pill_toggle(app, on_low_cpu_set);
    group_add_row(g1, make_flat_row("Battery Saver", "Reduces CPU load during live streaming", app->set_low_cpu_sw), true);
    gtk_box_append(GTK_BOX(box), g1);

    /* ---- LANGUAGE & WORDS ---- */
    gtk_box_append(GTK_BOX(box), make_section_label("LANGUAGE & WORDS"));
    GtkWidget *g2 = make_group_box();

    GtkWidget *lcol = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    GtkWidget *lt = gtk_label_new("Languages");
    gtk_label_set_xalign(GTK_LABEL(lt), 0.0f);
    gtk_widget_add_css_class(lt, "row-title");
    app->set_lang_subtitle = gtk_label_new("Detected automatically from the active .tzf model");
    gtk_label_set_xalign(GTK_LABEL(app->set_lang_subtitle), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(app->set_lang_subtitle), TRUE);
    gtk_widget_add_css_class(app->set_lang_subtitle, "muted");
    app->set_lang_flow = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(app->set_lang_flow), GTK_SELECTION_NONE);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(app->set_lang_flow), 6);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(app->set_lang_flow), 6);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(app->set_lang_flow), 8);
    gtk_box_append(GTK_BOX(lcol), lt);
    gtk_box_append(GTK_BOX(lcol), app->set_lang_subtitle);
    gtk_box_append(GTK_BOX(lcol), app->set_lang_flow);
    group_add_row(g2, lcol, false);

    app->set_ctx_title = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app->set_ctx_title), "TARS, Omarchy, Hyprland, Blood…");
    g_signal_connect(app->set_ctx_title, "changed", G_CALLBACK(on_ctx_changed), app);
    group_add_row(g2, make_stacked_row("Custom Words", "Optional names or terms to recognize more reliably", app->set_ctx_title), true);
    gtk_box_append(GTK_BOX(box), g2);

    /* ---- AUDIO & HUD ---- */
    gtk_box_append(GTK_BOX(box), make_section_label("AUDIO & FLOATING HUD"));
    GtkWidget *g3 = make_group_box();

    GtkWidget *micbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    app->set_mic_dd = gtk_drop_down_new(NULL, NULL);
    gtk_widget_set_hexpand(app->set_mic_dd, TRUE);
    g_signal_connect(app->set_mic_dd, "notify::selected", G_CALLBACK(on_mic_changed), app);
    GtkWidget *mref = gtk_button_new();
    gtk_widget_add_css_class(mref, "icon-btn");
    gtk_widget_set_tooltip_text(mref, "Refresh audio inputs");
    gtk_button_set_child(GTK_BUTTON(mref), make_vector_icon(ICON_REFRESH, 14, 0));
    g_signal_connect(mref, "clicked", G_CALLBACK(on_refresh_mics), app);
    gtk_box_append(GTK_BOX(micbox), app->set_mic_dd);
    gtk_box_append(GTK_BOX(micbox), mref);
    group_add_row(g3, make_stacked_row("Microphone", "PipeWire / PulseAudio input device", micbox), false);

    GtkWidget *sndbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    app->set_vol_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 10, 100, 5);
    gtk_widget_set_size_request(app->set_vol_scale, 95, -1);
    gtk_scale_set_draw_value(GTK_SCALE(app->set_vol_scale), FALSE);
    g_signal_connect(app->set_vol_scale, "value-changed", G_CALLBACK(on_vol_changed), app);
    app->set_vol_val = gtk_label_new("65%");
    gtk_widget_add_css_class(app->set_vol_val, "mono");
    GtkWidget *tbtn = gtk_button_new_with_label("Test");
    gtk_widget_add_css_class(tbtn, "ghost-btn");
    g_signal_connect(tbtn, "clicked", G_CALLBACK(on_test_sound), app);
    app->set_sound_sw = make_pill_toggle(app, on_sound_sw_set);
    gtk_box_append(GTK_BOX(sndbox), app->set_vol_scale);
    gtk_box_append(GTK_BOX(sndbox), app->set_vol_val);
    gtk_box_append(GTK_BOX(sndbox), tbtn);
    gtk_box_append(GTK_BOX(sndbox), app->set_sound_sw);
    group_add_row(g3, make_flat_row("Sound Chimes", "Soft start / stop tones", sndbox), true);

    GtkWidget *hctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *pbtn = gtk_button_new_with_label("Preview");
    gtk_widget_add_css_class(pbtn, "ghost-btn");
    g_signal_connect(pbtn, "clicked", G_CALLBACK(on_preview_hud_clicked), app);
    app->set_hud_sw = make_pill_toggle(app, on_hud_sw_set);
    gtk_box_append(GTK_BOX(hctrl), pbtn);
    gtk_box_append(GTK_BOX(hctrl), app->set_hud_sw);
    group_add_row(g3, make_flat_row("Floating HUD", "Non-focusing overlay pill while talking", hctrl), true);

    GtkWidget *bezel = gtk_grid_new();
    gtk_widget_add_css_class(bezel, "hud-bezel");
    gtk_grid_set_row_spacing(GTK_GRID(bezel), 2);
    gtk_grid_set_column_spacing(GTK_GRID(bezel), 2);
    for (int i = 0; i < HUD_POS_COUNT; i++) {
        GtkWidget *cb = gtk_button_new_with_label(HUD_POS_GLYPHS[i]);
        gtk_widget_add_css_class(cb, "hud-cell");
        gtk_widget_set_tooltip_text(cb, HUD_POS_IDS[i]);
        g_object_set_data(G_OBJECT(cb), "pos_idx", GINT_TO_POINTER(i));
        g_signal_connect(cb, "clicked", G_CALLBACK(on_hud_pos_cell_clicked), app);
        gtk_grid_attach(GTK_GRID(bezel), cb, i % 3, i / 3, 1, 1);
        app->set_hud_pos_btns[i] = cb;
    }
    group_add_row(g3, make_flat_row("HUD Position", "Anchor edge or corner", bezel), true);

    app->set_hud_text_sw = make_pill_toggle(app, on_hud_text_sw_set);
    group_add_row(g3, make_flat_row("Show Live Words in HUD", "Turn off for a compact waveform-only pill", app->set_hud_text_sw), true);
    gtk_box_append(GTK_BOX(box), g3);

    /* ---- OUTPUT ---- */
    gtk_box_append(GTK_BOX(box), make_section_label("OUTPUT"));
    GtkWidget *g5 = make_group_box();

    app->set_paste_sw = make_pill_toggle(app, on_paste_sw_set);
    group_add_row(g5, make_flat_row("Auto-paste", "Insert text into the active app after push-to-talk", app->set_paste_sw), false);

    app->set_copy_sw = make_pill_toggle(app, on_copy_sw_set);
    group_add_row(g5, make_flat_row("Auto-copy", "Copy to clipboard when window is focused", app->set_copy_sw), true);

    app->set_space_sw = make_pill_toggle(app, on_space_sw_set);
    group_add_row(g5, make_flat_row("Trailing Space", "Add a space after each dictated phrase", app->set_space_sw), true);

    app->set_hidden_sw = make_pill_toggle(app, on_hidden_sw_set);
    group_add_row(g5, make_flat_row("Start in Tray", "Launch silently in the background", app->set_hidden_sw), true);

    app->set_autostart_sw = make_pill_toggle(app, on_autostart_sw_set);
    group_add_row(g5, make_flat_row("Launch at Login", "Automatically start TARS in tray on desktop login", app->set_autostart_sw), true);

    GtkWidget *fbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    char *cpath = g_strdup_printf("%s", app->settings_path ? app->settings_path : "");
    GtkWidget *clbl = gtk_label_new(cpath);
    g_free(cpath);
    gtk_label_set_xalign(GTK_LABEL(clbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(clbl), PANGO_ELLIPSIZE_START);
    gtk_widget_set_hexpand(clbl, TRUE);
    gtk_widget_add_css_class(clbl, "mono");
    GtkWidget *rbtn = gtk_button_new_with_label("Reset Defaults");
    gtk_widget_add_css_class(rbtn, "danger-btn");
    g_signal_connect(rbtn, "clicked", G_CALLBACK(on_reset_defaults), app);
    gtk_box_append(GTK_BOX(fbar), clbl);
    gtk_box_append(GTK_BOX(fbar), rbtn);
    group_add_row(g5, fbar, true);
    gtk_box_append(GTK_BOX(box), g5);

    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scr), box);
    return scr;
}

static GtkWidget *make_nav_button(App *app, int idx, IconKind icon, const char *label, const char *kbd_hint, GtkWidget **pill_out) {
    GtkWidget *btn = gtk_button_new();
    gtk_widget_add_css_class(btn, "nav-btn");
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 9);
    GtkWidget *ic = make_vector_icon(icon, 15, 0);
    app->nav_icons[idx] = ic;
    GtkWidget *tx = gtk_label_new(label);
    gtk_label_set_xalign(GTK_LABEL(tx), 0.0f);
    gtk_widget_set_hexpand(tx, TRUE);
    gtk_box_append(GTK_BOX(row), ic);
    gtk_box_append(GTK_BOX(row), tx);
    if (pill_out) {
        GtkWidget *pill = gtk_label_new("0");
        gtk_widget_add_css_class(pill, "nav-pill");
        gtk_widget_set_visible(pill, FALSE);
        gtk_box_append(GTK_BOX(row), pill);
        *pill_out = pill;
    } else if (kbd_hint && kbd_hint[0]) {
        GtkWidget *kh = gtk_label_new(kbd_hint);
        gtk_widget_add_css_class(kh, "nav-kbd");
        gtk_box_append(GTK_BOX(row), kh);
    }
    gtk_button_set_child(GTK_BUTTON(btn), row);
    g_object_set_data(G_OBJECT(btn), "page_idx", GINT_TO_POINTER(idx));
    g_signal_connect(btn, "clicked", G_CALLBACK(on_nav_clicked), app);
    app->nav_btns[idx] = btn;
    return btn;
}

static void on_activate(GtkApplication *gapp, gpointer ud) {
    App *app = (App *)ud;
    app->gapp = gapp;
    g_application_hold(G_APPLICATION(gapp));

    GtkCssProvider *prov = gtk_css_provider_new();
    gtk_css_provider_load_from_string(prov, APP_CSS);
    gtk_style_context_add_provider_for_display(gdk_display_get_default(), GTK_STYLE_PROVIDER(prov),
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(prov);

    /* Frameless GPUI-style Floating Window */
    app->main_win = gtk_application_window_new(gapp);
    gtk_widget_add_css_class(app->main_win, "main-win");
    gtk_window_set_title(GTK_WINDOW(app->main_win), "TARS");
    gtk_window_set_decorated(GTK_WINDOW(app->main_win), FALSE);
    gtk_window_set_default_size(GTK_WINDOW(app->main_win), 840, 620);
    g_signal_connect(app->main_win, "close-request", G_CALLBACK(on_main_close), app);

    GtkEventController *keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_win_key_pressed), app);
    gtk_widget_add_controller(app->main_win, keys);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_window_set_child(GTK_WINDOW(app->main_win), root);

    /* ---- Left Sidebar ---- */
    GtkWidget *sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(sidebar, "sidebar");
    gtk_widget_set_size_request(sidebar, 196, -1);

    GtkWidget *sb_head_handle = gtk_window_handle_new();
    GtkWidget *sb_head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_margin_top(sb_head, 15);
    gtk_widget_set_margin_bottom(sb_head, 15);
    gtk_widget_set_margin_start(sb_head, 16);
    gtk_widget_set_margin_end(sb_head, 14);
    app->brand_dot = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(app->brand_dot), 14);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(app->brand_dot), 14);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(app->brand_dot), draw_status_dot, app, NULL);
    gtk_widget_set_valign(app->brand_dot, GTK_ALIGN_CENTER);
    GtkWidget *bcol = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *bt = gtk_label_new("TARS");
    gtk_label_set_xalign(GTK_LABEL(bt), 0.0f);
    gtk_widget_add_css_class(bt, "brand-title");
    GtkWidget *bs = gtk_label_new("Realtime Speech");
    gtk_label_set_xalign(GTK_LABEL(bs), 0.0f);
    gtk_widget_add_css_class(bs, "brand-sub");
    gtk_box_append(GTK_BOX(bcol), bt);
    gtk_box_append(GTK_BOX(bcol), bs);
    gtk_box_append(GTK_BOX(sb_head), app->brand_dot);
    gtk_box_append(GTK_BOX(sb_head), bcol);
    gtk_window_handle_set_child(GTK_WINDOW_HANDLE(sb_head_handle), sb_head);
    gtk_box_append(GTK_BOX(sidebar), sb_head_handle);

    GtkWidget *nav = gtk_box_new(GTK_ORIENTATION_VERTICAL, 3);
    gtk_widget_set_margin_start(nav, 10);
    gtk_widget_set_margin_end(nav, 10);
    gtk_box_append(GTK_BOX(nav), make_nav_button(app, 0, ICON_MIC, "Dictate", "^1", NULL));
    gtk_box_append(GTK_BOX(nav), make_nav_button(app, 1, ICON_CLOCK, "History", "^2", &app->nav_hist_pill));
    gtk_box_append(GTK_BOX(nav), make_nav_button(app, 2, ICON_FILE_WAVE, "Transcribe", "^3", NULL));
    gtk_box_append(GTK_BOX(nav), make_nav_button(app, 3, ICON_SLIDERS, "Settings", "^4", NULL));
    gtk_box_append(GTK_BOX(sidebar), nav);

    GtkWidget *sb_sp = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_vexpand(sb_sp, TRUE);
    gtk_box_append(GTK_BOX(sidebar), sb_sp);

    /* Bottom Engine Telemetry Card */
    GtkWidget *etile = gtk_button_new();
    gtk_widget_add_css_class(etile, "engine-tile");
    gtk_widget_set_margin_start(etile, 10);
    gtk_widget_set_margin_end(etile, 10);
    gtk_widget_set_margin_bottom(etile, 12);
    g_signal_connect(etile, "clicked", G_CALLBACK(on_engine_tile_clicked), app);

    GtkWidget *ecol = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    app->sb_model_label = gtk_label_new("No model");
    gtk_label_set_xalign(GTK_LABEL(app->sb_model_label), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(app->sb_model_label), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(app->sb_model_label, "engine-name");
    app->sb_spec_label = gtk_label_new("4T · B4");
    gtk_label_set_xalign(GTK_LABEL(app->sb_spec_label), 0.0f);
    gtk_widget_add_css_class(app->sb_spec_label, "engine-meta");
    GtkWidget *erow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    app->sb_state_label = gtk_label_new("Loading…");
    gtk_label_set_xalign(GTK_LABEL(app->sb_state_label), 0.0f);
    gtk_widget_set_hexpand(app->sb_state_label, TRUE);
    gtk_widget_add_css_class(app->sb_state_label, "engine-meta");
    app->sb_rss_label = gtk_label_new("0 MB");
    gtk_widget_add_css_class(app->sb_rss_label, "engine-meta");
    gtk_box_append(GTK_BOX(erow), app->sb_state_label);
    gtk_box_append(GTK_BOX(erow), app->sb_rss_label);
    gtk_box_append(GTK_BOX(ecol), app->sb_model_label);
    gtk_box_append(GTK_BOX(ecol), app->sb_spec_label);
    gtk_box_append(GTK_BOX(ecol), erow);
    gtk_button_set_child(GTK_BUTTON(etile), ecol);
    gtk_box_append(GTK_BOX(sidebar), etile);

    gtk_box_append(GTK_BOX(root), sidebar);

    /* ---- Right Content Stage ---- */
    GtkWidget *stage = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_hexpand(stage, TRUE);

    GtkWidget *top_handle = gtk_window_handle_new();
    GtkWidget *topbar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(topbar, "topbar");
    app->page_title_label = gtk_label_new("Dictate");
    gtk_widget_add_css_class(app->page_title_label, "page-title");
    GtkWidget *tsp = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(tsp, TRUE);
    GtkWidget *kbd = gtk_label_new("Hold Right Alt");
    gtk_widget_add_css_class(kbd, "kbd-chip");
    GtkWidget *min_btn = gtk_button_new();
    gtk_widget_add_css_class(min_btn, "win-btn");
    gtk_widget_set_tooltip_text(min_btn, "Hide to tray (Esc)");
    gtk_button_set_child(GTK_BUTTON(min_btn), make_vector_icon(ICON_MINIMIZE, 14, 0));
    g_signal_connect_swapped(min_btn, "clicked", G_CALLBACK(app_hide_window), app);
    GtkWidget *cls_btn = gtk_button_new();
    gtk_widget_add_css_class(cls_btn, "win-btn");
    gtk_widget_set_tooltip_text(cls_btn, "Hide to tray (Esc)");
    gtk_button_set_child(GTK_BUTTON(cls_btn), make_vector_icon(ICON_CLOSE, 14, 0));
    g_signal_connect_swapped(cls_btn, "clicked", G_CALLBACK(app_hide_window), app);
    gtk_box_append(GTK_BOX(topbar), app->page_title_label);
    gtk_box_append(GTK_BOX(topbar), tsp);
    gtk_box_append(GTK_BOX(topbar), kbd);
    gtk_box_append(GTK_BOX(topbar), min_btn);
    gtk_box_append(GTK_BOX(topbar), cls_btn);
    gtk_window_handle_set_child(GTK_WINDOW_HANDLE(top_handle), topbar);
    gtk_box_append(GTK_BOX(stage), top_handle);

    app->stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(app->stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(app->stack), 110);
    gtk_widget_set_vexpand(app->stack, TRUE);
    gtk_stack_add_named(GTK_STACK(app->stack), build_dictate_page(app), "dictate");
    gtk_stack_add_named(GTK_STACK(app->stack), build_history_page(app), "history");
    gtk_stack_add_named(GTK_STACK(app->stack), build_file_page(app), "file");
    gtk_stack_add_named(GTK_STACK(app->stack), build_settings_page(app), "settings");
    gtk_box_append(GTK_BOX(stage), app->stack);
    gtk_box_append(GTK_BOX(root), stage);

    switch_page(app, 0);

    /* ---- Floating Layer-Shell HUD Pill ---- */
    app->hud_win = gtk_window_new();
    gtk_widget_add_css_class(app->hud_win, "hud-win");
    gtk_window_set_decorated(GTK_WINDOW(app->hud_win), FALSE);
    gtk_window_set_resizable(GTK_WINDOW(app->hud_win), FALSE);
    gtk_widget_set_focusable(app->hud_win, FALSE);
    app->hud_layer_ok = gtk_layer_is_supported();
    if (app->hud_layer_ok) {
        gtk_layer_init_for_window(GTK_WINDOW(app->hud_win));
        gtk_layer_set_namespace(GTK_WINDOW(app->hud_win), "tars-hud");
        gtk_layer_set_layer(GTK_WINDOW(app->hud_win), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(app->hud_win), GTK_LAYER_SHELL_KEYBOARD_MODE_NONE);
    }

    app->hud_pill = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_add_css_class(app->hud_pill, "pill");
    app->hud_dot = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(app->hud_dot), 14);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(app->hud_dot), 14);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(app->hud_dot), draw_hud_dot, app, NULL);
    gtk_widget_set_valign(app->hud_dot, GTK_ALIGN_CENTER);
    app->hud_bars = gtk_drawing_area_new();
    gtk_drawing_area_set_content_width(GTK_DRAWING_AREA(app->hud_bars), 62);
    gtk_drawing_area_set_content_height(GTK_DRAWING_AREA(app->hud_bars), 16);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(app->hud_bars), hud_draw_bars, app, NULL);
    app->hud_timer = gtk_label_new("00:00");
    gtk_widget_add_css_class(app->hud_timer, "hud-timer");
    app->hud_lang = gtk_label_new("AUTO");
    gtk_widget_add_css_class(app->hud_lang, "hud-lang");
    app->hud_text = gtk_label_new("Listening…");
    gtk_widget_add_css_class(app->hud_text, "hud-muted");
    gtk_label_set_max_width_chars(GTK_LABEL(app->hud_text), 48);
    gtk_label_set_ellipsize(GTK_LABEL(app->hud_text), PANGO_ELLIPSIZE_START);
    gtk_box_append(GTK_BOX(app->hud_pill), app->hud_dot);
    gtk_box_append(GTK_BOX(app->hud_pill), app->hud_bars);
    gtk_box_append(GTK_BOX(app->hud_pill), app->hud_timer);
    gtk_box_append(GTK_BOX(app->hud_pill), app->hud_lang);
    gtk_box_append(GTK_BOX(app->hud_pill), app->hud_text);
    gtk_window_set_child(GTK_WINDOW(app->hud_win), app->hud_pill);
    gtk_widget_set_visible(app->hud_win, FALSE);
    hud_apply_geometry(app);

    /* Populate initial state */
    sync_settings_widgets(app);
    refresh_model_dropdown(app);
    refresh_lang_dropdowns(app);
    refresh_mic_dropdown(app);
    load_history(app);
    rebuild_history_list(app);
    setup_sni_tray(app);
    start_ipc_server(app);
    app->stats_timer_id = g_timeout_add_seconds(5, on_stats_timer, app);

    if (!app->force_hidden && !app->cfg.start_hidden) {
        gtk_widget_set_visible(app->main_win, TRUE);
    }
    if (app->cfg.model_path && app->cfg.model_path[0]) {
        app_select_model_async(app, app->cfg.model_path);
    } else {
        app_set_state(app, STATE_NO_MODEL);
        gtk_label_set_text(GTK_LABEL(app->meta_label), "No .tzf model found. Open Settings → Browse…");
    }
}

int tars_host_run(const char *settings_path, const char *settings_json,
                  const char *default_vad_path, const char *assets_dir, int force_hidden) {
    char lock_path[512];
    const char *rt = getenv("XDG_RUNTIME_DIR");
    snprintf(lock_path, sizeof(lock_path), "%s/tars.lock", (rt && rt[0]) ? rt : "/tmp");
    int lock_fd = open(lock_path, O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        close(lock_fd);
        if (!force_hidden) (void)tars_ipc_send("show", 0);
        return 0;
    }

    App *app = g_new0(App, 1);
    pthread_mutex_init(&app->model_mu, NULL);
    app->ipc_fd = -1;
    cfg_set_defaults(&app->cfg);
    cfg_parse_json(&app->cfg, settings_json);
    app->cfg.autostart = autostart_is_enabled();

    app->settings_path = g_strdup(settings_path ? settings_path : "");
    const char *xdg_data = g_getenv("XDG_DATA_HOME");
    app->history_path = (xdg_data && xdg_data[0])
        ? g_build_filename(xdg_data, "tars", "history.json", NULL)
        : g_build_filename(g_get_home_dir(), ".local", "share", "tars", "history.json", NULL);
    app->default_vad_path = g_strdup(default_vad_path ? default_vad_path : "");
    app->assets_dir = g_strdup((assets_dir && assets_dir[0]) ? assets_dir : ".");
    char *test_icons = g_build_filename(app->assets_dir, "icons", NULL);
    if (!g_file_test(test_icons, G_FILE_TEST_IS_DIR)) {
        char exe[1024];
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (n > 0) {
            exe[n] = '\0';
            char *edir = g_path_get_dirname(exe);
            g_free(app->assets_dir);
            app->assets_dir = edir;
        }
    }
    g_free(test_icons);
    char *abs_assets = realpath(app->assets_dir, NULL);
    if (abs_assets) { g_free(app->assets_dir); app->assets_dir = g_strdup(abs_assets); free(abs_assets); }
    app->chime_dir = ensure_chime_dir();
    app->force_hidden = force_hidden != 0;

    app->discovered_models = g_ptr_array_new_with_free_func(g_free);
    app->discovered_paras = g_ptr_array_new_with_free_func(g_free);
    app->discovered_vads = g_ptr_array_new_with_free_func(g_free);
    app->catalog_items = g_ptr_array_new_with_free_func(catalog_item_free);
    app->model_langs = g_ptr_array_new_with_free_func(g_free);
    app->mics = g_ptr_array_new_with_free_func(mic_device_free);
    app->history = g_ptr_array_new_with_free_func(hist_item_free);
    for (int i = 0; i < WAVE_BARS; i++) { app->wave_levels[i] = 0.05; app->wave_disp[i] = 0.05; }
    app->wave_rgb[0] = 0.357; app->wave_rgb[1] = 0.549; app->wave_rgb[2] = 1.0;
    for (int i = 0; i < HUD_BARS; i++) { app->hud_levels[i] = 0.14; app->hud_disp[i] = 0.14; }
    app->hud_rgb[0] = 0.937; app->hud_rgb[1] = 0.373; app->hud_rgb[2] = 0.463;

    GtkApplication *gapp = gtk_application_new("local.tars.app", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(gapp, "activate", G_CALLBACK(on_activate), app);
    int status = g_application_run(G_APPLICATION(gapp), 0, NULL);

    if (app->dl_poll_id) g_source_remove(app->dl_poll_id);
    if (app->dl_pid > 0) kill(app->dl_pid, SIGTERM);
    if (app->anim_timer_id) g_source_remove(app->anim_timer_id);
    if (app->stats_timer_id) g_source_remove(app->stats_timer_id);
    if (app->ipc_fd >= 0) close(app->ipc_fd);
    if (app->sock_path[0]) unlink(app->sock_path);
    pthread_mutex_lock(&app->model_mu);
    if (app->models) tinyasr_free(app->models);
    pthread_mutex_unlock(&app->model_mu);
    pthread_mutex_destroy(&app->model_mu);
    g_object_unref(gapp);
    if (lock_fd >= 0) close(lock_fd);
    return status;
}
