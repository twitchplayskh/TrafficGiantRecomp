/* Host services for the portable runtime: the Windows-named helpers of winport.h (ini files,
 * the exe's path, timers), the game folder, and guest path translation. */
#include "port.h"
#include <ctype.h>
#include <time.h>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#ifndef _WIN32
#include <strings.h>
#endif

char g_game_dir[1024];
char g_vcwd[MAX_PATH] = VDIR;

#ifndef _WIN32
int _stricmp(const char *a, const char *b) { return strcasecmp(a, b); }
#endif

/* the recompiled program's own path */
DWORD GetModuleFileNameA(void *mod, char *out, DWORD n) {
    (void)mod;
    const char *base = SDL_GetBasePath();
    snprintf(out, n, "%strafficgiant_recomp%s", base ? base : "./",
#ifdef _WIN32
             ".exe"
#else
             ""
#endif
    );
    return (DWORD)strlen(out);
}

DWORD GetTickCount(void) { return (DWORD)SDL_GetTicks(); }
DWORD timeGetTime(void) { return (DWORD)SDL_GetTicks(); }
BOOL QueryPerformanceCounter(LARGE_INTEGER *v) { v->QuadPart = (int64_t)SDL_GetPerformanceCounter(); return 1; }
BOOL QueryPerformanceFrequency(LARGE_INTEGER *v) { v->QuadPart = (int64_t)SDL_GetPerformanceFrequency(); return 1; }
void Sleep(DWORD ms) { SDL_Delay(ms); }
BOOL SetCursorPos(int x, int y) { SDL_WarpMouseGlobal((float)x, (float)y); return 1; }

/* ---------------------------------------------------------------- ini files */
typedef struct { char *text; size_t len; } Txt;
static Txt read_all(const char *path) {
    Txt t = {0};
    FILE *f = fopen(path, "rb");
    if (!f) return t;
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    t.text = malloc(n + 1);
    t.len = fread(t.text, 1, n, f);
    t.text[t.len] = 0;
    fclose(f);
    return t;
}
static int line_is_section(const char *l, const char *sec) {
    while (*l == ' ' || *l == '\t') l++;
    if (*l != '[') return 0;
    size_t n = strlen(sec);
    return !SDL_strncasecmp(l + 1, sec, n) && l[1 + n] == ']';
}
static const char *key_value(const char *l, const char *key) {
    while (*l == ' ' || *l == '\t') l++;
    size_t n = strlen(key);
    if (SDL_strncasecmp(l, key, n)) return NULL;
    l += n;
    while (*l == ' ' || *l == '\t') l++;
    return *l == '=' ? l + 1 : NULL;
}
DWORD GetPrivateProfileStringA(const char *sec, const char *key, const char *def, char *out, DWORD n, const char *file) {
    Txt t = read_all(file);
    int in = 0;
    const char *val = NULL;
    for (char *l = t.text; l && *l && !val; ) {
        char *e = strpbrk(l, "\r\n"), sv = 0;
        if (e) { sv = *e; *e = 0; }
        if (*l == '[') in = line_is_section(l, sec);
        else if (in) { const char *v = key_value(l, key); if (v) { snprintf(out, n, "%s", v); val = out; } }
        if (!e) break;
        *e = sv;
        l = e + 1;
        while (*l == '\r' || *l == '\n') l++;
    }
    if (!val) snprintf(out, n, "%s", def ? def : "");
    free(t.text);
    size_t k = strlen(out);
    while (k && (out[k - 1] == ' ' || out[k - 1] == '\t')) out[--k] = 0;
    return (DWORD)k;
}
UINT GetPrivateProfileIntA(const char *sec, const char *key, int def, const char *file) {
    char v[64];
    if (!GetPrivateProfileStringA(sec, key, "", v, sizeof v, file)) return (UINT)def;
    return (UINT)strtol(v, NULL, 10);
}
BOOL WritePrivateProfileStringA(const char *sec, const char *key, const char *val, const char *file) {
    Txt t = read_all(file);
    size_t cap = t.len + strlen(sec) + strlen(key) + (val ? strlen(val) : 0) + 64;
    char *o = malloc(cap); size_t on = 0;
    int in = 0, done = 0, seen = 0;
    for (char *l = t.text; l && *l; ) {
        char *e = strpbrk(l, "\r\n");
        size_t ln = e ? (size_t)(e - l) : strlen(l);
        char save = l[ln]; l[ln] = 0;
        if (*l == '[') {
            if (in && !done && val) { on += sprintf(o + on, "%s=%s\r\n", key, val); done = 1; }
            in = line_is_section(l, sec); seen |= in;
        }
        int skip = in && key_value(l, key);
        if (skip && val && !done) { on += sprintf(o + on, "%s=%s\r\n", key, val); done = 1; }
        if (!skip) { memcpy(o + on, l, ln); on += ln; o[on++] = '\r'; o[on++] = '\n'; }
        l[ln] = save;
        l += ln;
        while (*l == '\r' || *l == '\n') l++;
    }
    if (!done && val) {
        if (!seen) on += sprintf(o + on, "[%s]\r\n", sec);
        on += sprintf(o + on, "%s=%s\r\n", key, val);
    }
    FILE *f = fopen(file, "wb");
    if (f) { fwrite(o, 1, on, f); fclose(f); }
    free(o); free(t.text);
    return f != NULL;
}

/* ---------------------------------------------------------------- paths */
static int is_dir(const char *p) { struct stat st; return !stat(p, &st) && S_ISDIR(st.st_mode); }
static int exists(const char *p) { struct stat st; return !stat(p, &st); }

/* the absolute guest form of a guest path (C:\TrafficGiant\...) */
void path_full(const char *g, char *out, size_t n) {
    char tmp[MAX_PATH * 2];
    if (g[0] && g[1] == ':') snprintf(tmp, sizeof tmp, "%s", g);
    else if (g[0] == '\\' || g[0] == '/') snprintf(tmp, sizeof tmp, "C:%s", g);
    else snprintf(tmp, sizeof tmp, "%s\\%s", g_vcwd, g);
    /* normalise: '/' -> '\', drop ".", resolve "..", collapse "\\" */
    char *parts[64]; int np = 0;
    for (char *q = tmp; *q; q++) if (*q == '/') *q = '\\';
    char *s = tmp + 2;
    for (char *t = strtok(s, "\\"); t; t = strtok(NULL, "\\")) {
        if (!strcmp(t, ".")) continue;
        if (!strcmp(t, "..")) { if (np) np--; continue; }
        if (np < 64) parts[np++] = t;
    }
    size_t o = (size_t)snprintf(out, n, "%c:", toupper((unsigned char)tmp[0]));
    for (int k = 0; k < np && o < n; k++) o += (size_t)snprintf(out + o, n - o, "\\%s", parts[k]);
    if (!np && o < n) snprintf(out + o, n - o, "\\");
}

/* one path component, matched case-insensitively in host directory dir */
static int match_ci(const char *dir, const char *name, char *out, size_t n) {
    snprintf(out, n, "%s/%s", dir, name);
    if (exists(out)) return 1;
    {
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    int ok = 0;
    while ((e = readdir(d))) if (!_stricmp(e->d_name, name)) { snprintf(out, n, "%s/%s", dir, e->d_name); ok = 1; break; }
    closedir(d);
    if (ok) return 1;
    }
    snprintf(out, n, "%s/%s", dir, name);
    return 0;
}

int path_to_host(const char *guest, char *out, size_t n) {
    char full[MAX_PATH * 2];
    path_full(guest, full, sizeof full);
    size_t vl = strlen(VDIR);
    if (SDL_strncasecmp(full, VDIR, vl) || (full[vl] && full[vl] != '\\')) { snprintf(out, n, "%s", full); return 0; }
    char cur[2048], nxt[2048];
    snprintf(cur, sizeof cur, "%s", g_game_dir);
    char rest[MAX_PATH * 2];
    snprintf(rest, sizeof rest, "%s", full[vl] ? full + vl + 1 : "");
    for (char *t = strtok(rest, "\\"); t; t = strtok(NULL, "\\")) {
        match_ci(cur, t, nxt, sizeof nxt);
        snprintf(cur, sizeof cur, "%s", nxt);
    }
    snprintf(out, n, "%s", cur);
    return 1;
}

FILE *host_fopen_ci(const char *host, const char *mode) { return fopen(host, mode); }

/* ---------------------------------------------------------------- game folder
 * recomp.ini [paths] GameDir (the launcher writes it), else the current directory. */
static int is_game_dir(const char *d) {
    char p[1200], q[1200];
    snprintf(p, sizeof p, "%s/trafficgiant.exe", d);
    if (!exists(p)) { char dd[1100]; snprintf(dd, sizeof dd, "%s", d); if (!match_ci(dd, "trafficgiant.exe", q, sizeof q)) return 0; }
    snprintf(p, sizeof p, "%s/Libs", d);
    return is_dir(p) || match_ci(d, "libs", q, sizeof q);
}

void port_find_game(void) {
    char ini[MAX_PATH + 32], d[1024];
    GetModuleFileNameA(NULL, ini, MAX_PATH);
    char *s = strrchr(ini, '/'), *b = strrchr(ini, '\\');
    if (b > s) s = b;
    strcpy(s ? s + 1 : ini, "recomp.ini");
    const char *env = getenv("RECOMP_GAMEDIR");
    if (env && is_game_dir(env)) snprintf(d, sizeof d, "%s", env);
    else if (!(GetPrivateProfileStringA("paths", "GameDir", "", d, sizeof d, ini) && is_game_dir(d))) {
        if (!getcwd(d, sizeof d) || !is_game_dir(d)) {
            if (!getenv("RECOMP_NOBOX"))
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Traffic Giant Recomp",
                    "The Traffic Giant game folder was not found.\n\nStart the game from the launcher, or set "
                    "GameDir under [paths] in recomp.ini next to this program.", NULL);
            exit(4);
        }
    }
    for (char *q = d; *q; q++) if (*q == '\\') *q = '/';
    size_t n = strlen(d);
    while (n > 1 && d[n - 1] == '/') d[--n] = 0;
    snprintf(g_game_dir, sizeof g_game_dir, "%s", d);
    if (chdir(g_game_dir)) {}
    rt_log("game folder: %s (seen by the game as %s)", g_game_dir, VDIR);
}
