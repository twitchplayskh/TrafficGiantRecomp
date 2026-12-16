/* Separate volume levels for the game's sound effects.
 *
 * The game has no music; its sounds are the 45 effects in FX_1, one
 * DirectSound buffer each, played by one function (0x4fbda0, thiscall
 * play(sound, channel, pan, volume); volume in hundredths of a dB, 0 = full).
 * Each kind of sound has its own channel, which plays one sound at a time:
 *   0       interface and event sounds
 *   1       traffic noise of the city (sounds 7-12, louder with more traffic)
 *   2, 5, 6 vehicles (a vehicle's own sound; short sounds of things on screen)
 *   3, 4    ambience (quieter background sounds)
 * The volume passed to the game's play call gets the group's level and the
 * master level added. Levels are 0-100 %, saved in recomp.ini [sound]. */
#include "rt.h"
#include "display.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const k_keys[SND_GROUPS] = {"Master", "Interface", "Traffic", "Vehicles", "Ambience"};
static int g_level[SND_GROUPS] = {100, 100, 100, 100, 100};
static int g_loaded;

static void ini_path(char *p) {
    DWORD n = GetModuleFileNameA(NULL, p, MAX_PATH);
    while (n && p[n - 1] != '\\' && p[n - 1] != '/') n--;
    strcpy(p + n, "recomp.ini");
}

static void load(void) {
    if (g_loaded) return;
    g_loaded = 1;
    char p[MAX_PATH];
    ini_path(p);
    for (int i = 0; i < SND_GROUPS; i++) {
        int v = GetPrivateProfileIntA("sound", k_keys[i], 100, p);
        g_level[i] = v < 0 ? 0 : v > 100 ? 100 : v;
    }
}

int snd_level(int g) { load(); return g >= 0 && g < SND_GROUPS ? g_level[g] : 100; }

void snd_set_level(int g, int v) {
    load();
    if (g < 0 || g >= SND_GROUPS) return;
    g_level[g] = v < 0 ? 0 : v > 100 ? 100 : v;
}

void snd_save(void) {
    char p[MAX_PATH], v[16];
    ini_path(p);
    for (int i = 0; i < SND_GROUPS; i++) {
        sprintf(v, "%d", g_level[i]);
        WritePrivateProfileStringA("sound", k_keys[i], v, p);
    }
}

static int group_of(u32 channel) {
    switch (channel) {
    case 1: return SND_TRAFFIC;
    case 2: case 5: case 6: return SND_VEHICLES;
    case 3: case 4: return SND_AMBIENCE;
    default: return SND_INTERFACE;
    }
}

/* level in % -> hundredths of a dB (DirectSound volume); -10000 is silence */
static int mb(int level) { return level <= 0 ? -10000 : (int)lround(2000.0 * log10(level / 100.0)); }

/* play (thiscall sound object, sound, channel, pan, volume; ret 0x10) */
void LIFTED ORIG(004FBDA0)(CPU *c);
void OVERRIDE(0x4fbda0) {
    load();
    u32 channel = ARG(1);
    int g = group_of(channel);
    int vol = (int)ARG(3);
    int eff = vol + mb(g_level[SND_MASTER]) + mb(g_level[g]);
    if (!g_level[SND_MASTER] || !g_level[g] || eff < -10000) eff = -10000;
    if (eff > 0) eff = 0;
    WR32(c->esp + 4 + 4 * 3, (u32)eff);
    static int dbg = -1;
    if (dbg < 0) dbg = getenv("RECOMP_SOUNDLOG") != NULL;
    if (dbg) rt_log("sound %u channel %u pan %d volume %d -> %d", ARG(0), channel, (int)ARG(2), vol, eff);
    ORIG(004FBDA0)(c);
}
