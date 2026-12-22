/* theme.c - colour themes.
 *
 * A theme is eighteen colours, each given twice: as RGB for true-colour
 * terminals and as an xterm 256-colour index.  The indices are the themes'
 * own 256-colour palettes where they publish one (gruvbox, Dracula and
 * Solarized), and hand-picked for the others so that colours which must be
 * told apart (download / upload, CPU / network, good / warm / hot) stay
 * apart; a plain nearest-colour search merges some of them.  Indices 0-15
 * are not used because terminals redefine them.  16-colour terminals keep
 * the terminal's own palette: there a theme only picks which of the basic
 * colours to use.  The escape strings are built once per theme change. */
#define DCKIT_IMPLEMENTATION
#include "dckit.h"
#include "theme.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

enum { K_TEXT, K_DIM, K_BORDER, K_TITLE, K_CPU, K_RAM, K_DL, K_UL, K_DISK, K_GPU, K_GOOD, K_WARN,
       K_HOT, K_EMPTY, K_CPU_BAR, K_RAM_BAR, K_GPU_BAR, K_VRAM, K_COUNT };

enum { P_DEFAULT, P_MONO, P_LIGHT }; /* 16-colour variants */

typedef struct {
    const char *name;
    uint32_t    rgb[K_COUNT];
    uint8_t     x256[K_COUNT];
    int         p16;
} theme_t;

/* order of the colours:
 * text, dim, border, title, cpu, ram, download, upload, disk, gpu, good, warm, hot, empty,
 * cpu bar, ram bar, gpu bar, vram bar.  The section colours (cpu, ram, gpu) draw the graphs;
 * the bars take another colour of the same palette. */
static const theme_t TUNED[] = {
    {"default",
     {0xd0d0d0, 0x8a8a8a, 0x585858, 0xeeeeee, 0x5fd7d7, 0x87d787, 0x5fafff, 0xaf87ff, 0xffd75f, 0xff875f,
      0x87d787, 0xffd75f, 0xff5f5f, 0x444444,
      0x5f87ff, 0x00af5f, 0xffaf00, 0xd787af},
     {252, 245, 240, 255, 80, 114, 75, 141, 221, 209, 114, 221, 203, 238, 69, 35, 214, 175},
     P_DEFAULT},
    /* https://www.nordtheme.com/docs/colors-and-palettes: snow storm text,
     * frost for CPU and network, aurora for the rest; dim is the brightened
     * nord3 that Nord uses for comments */
    {"nord",
     {0xd8dee9, 0x7b88a1, 0x4c566a, 0xeceff4, 0x88c0d0, 0xa3be8c, 0x81a1c1, 0xb48ead, 0xebcb8b, 0xd08770,
      0xa3be8c, 0xebcb8b, 0xbf616a, 0x3b4252,
      0x5e81ac, 0x8fbcbb, 0xb48ead, 0xebcb8b},
     {253, 103, 240, 255, 110, 150, 67, 139, 222, 173, 150, 222, 131, 238, 67, 109, 139, 222},
     P_DEFAULT},
    /* gruvbox dark, bright accents; 256 indices from gruvbox.vim */
    {"gruvbox",
     {0xebdbb2, 0x928374, 0x665c54, 0xfbf1c7, 0x8ec07c, 0xb8bb26, 0x83a598, 0xd3869b, 0xfabd2f, 0xfe8019,
      0xb8bb26, 0xfabd2f, 0xfb4934, 0x3c3836,
      0x458588, 0x689d6a, 0xd3869b, 0xfabd2f},
     {223, 245, 241, 229, 108, 142, 109, 175, 214, 208, 142, 214, 167, 237, 66, 72, 175, 214},
     P_DEFAULT},
    /* https://draculatheme.com/contribute: 256 indices from dracula/vim */
    {"dracula",
     {0xf8f8f2, 0x8a93b8, 0x6272a4, 0xffffff, 0x8be9fd, 0x50fa7b, 0xbd93f9, 0xff79c6, 0xf1fa8c, 0xffb86c,
      0x50fa7b, 0xf1fa8c, 0xff5555, 0x44475a,
      0xbd93f9, 0x8be9fd, 0xff79c6, 0xbd93f9},
     {253, 103, 61, 231, 117, 84, 141, 212, 228, 215, 84, 228, 203, 239, 141, 117, 212, 141},
     P_DEFAULT},
    /* Solarized dark roles: body text base0, secondary base00, borders
     * base01, emphasis base1, bar background base02; 256 indices are
     * Solarized's own degraded palette */
    {"solarized",
     {0x839496, 0x657b83, 0x586e75, 0x93a1a1, 0x2aa198, 0x859900, 0x268bd2, 0x6c71c4, 0xb58900, 0xcb4b16,
      0x859900, 0xb58900, 0xdc322f, 0x073642,
      0x268bd2, 0x2aa198, 0xd33682, 0x6c71c4},
     {244, 241, 240, 245, 37, 64, 33, 61, 136, 166, 64, 136, 160, 235, 33, 37, 125, 61},
     P_DEFAULT},
    {"mono",
     {0xd0d0d0, 0x8a8a8a, 0x585858, 0xffffff, 0xbcbcbc, 0xbcbcbc, 0xbcbcbc, 0xbcbcbc, 0xbcbcbc, 0xbcbcbc,
      0xbcbcbc, 0xeeeeee, 0xffffff, 0x3a3a3a,
      0xe4e4e4, 0xe4e4e4, 0xe4e4e4, 0x949494},
     {252, 245, 240, 231, 250, 250, 250, 250, 250, 250, 250, 255, 231, 237, 254, 254, 254, 246},
     P_MONO},
};
#define NTUNED ((int)(sizeof TUNED / sizeof TUNED[0]))

/* SGR parameters of the 16-colour variants, per K_* */
static const char *const P16[][K_COUNT] = {
    [P_DEFAULT] = {"37", "90", "90", "97", "36", "32", "34", "35", "33", "91", "32", "33", "31", "90",
                   "34", "36", "35", "33"},
    [P_MONO] = {"37", "90", "90", "97", "37", "37", "37", "37", "37", "37", "37", "97", "97", "90",
                "97", "97", "97", "97"},
    [P_LIGHT] = {"39", "90", "90", "39", "36", "32", "34", "35", "33", "31", "32", "33", "31", "37",
                 "34", "36", "35", "33"},
};

/* slot -> theme colour, and which slots are bold */
static const uint8_t KEY[C_COUNT] = {
    [C_TEXT] = K_TEXT, [C_DIM] = K_DIM,     [C_BORDER] = K_BORDER, [C_TITLE] = K_TITLE,
    [C_BOLD] = K_TITLE, [C_CPU] = K_CPU,    [C_CPU_B] = K_CPU,     [C_RAM] = K_RAM,
    [C_RAM_B] = K_RAM, [C_DL] = K_DL,       [C_DL_B] = K_DL,       [C_UL] = K_UL,
    [C_UL_B] = K_UL,   [C_DISK] = K_DISK,   [C_DISK_B] = K_DISK,   [C_GPU] = K_GPU,
    [C_GPU_B] = K_GPU, [C_GOOD] = K_GOOD,   [C_WARN] = K_WARN,     [C_HOT] = K_HOT,
    [C_EMPTY] = K_EMPTY, [C_CPU_BAR] = K_CPU_BAR, [C_RAM_BAR] = K_RAM_BAR,
    [C_GPU_BAR] = K_GPU_BAR, [C_VRAM] = K_VRAM, [C_ALERT] = K_HOT,
};
static const uint32_t BOLD = 1u << C_TITLE | 1u << C_BOLD | 1u << C_CPU_B | 1u << C_RAM_B |
                             1u << C_DL_B | 1u << C_UL_B | 1u << C_DISK_B | 1u << C_GPU_B |
                             1u << C_HOT | 1u << C_ALERT;


/* The themes and their order are those of all dc programs (dckit.h).  The ones
 * above have colours chosen for dcmon; the rest are made from the common roles. */
static const theme_t *look(int t)
{
    static theme_t made;
    static int made_for = -1;
    const struct dk_theme *d = dk_theme_get(t);
    for (int i = 0; i < NTUNED; i++)
        if (!strcmp(TUNED[i].name, d->name))
            return &TUNED[i];
    if (d->kind == DK_TERMINAL) /* only its 16-colour variant is used */
        return &TUNED[0];
    if (made_for != t || made.name != d->name) {
        static const uint8_t role[K_COUNT] = {
            [K_TEXT] = DK_TEXT, [K_DIM] = DK_DIM, [K_BORDER] = DK_FAINT, [K_TITLE] = DK_BRIGHT,
            [K_CPU] = DK_S1, [K_RAM] = DK_S2, [K_DL] = DK_S3, [K_UL] = DK_S4,
            [K_DISK] = DK_S5, [K_GPU] = DK_S6, [K_GOOD] = DK_GOOD, [K_WARN] = DK_WARN,
            [K_HOT] = DK_BAD, [K_EMPTY] = DK_LINE, [K_CPU_BAR] = DK_S7, [K_RAM_BAR] = DK_S8,
            [K_GPU_BAR] = DK_S4, [K_VRAM] = DK_S5,
        };
        made.name = d->name;
        made.p16 = d->kind == DK_LIGHT ? P_LIGHT : P_DEFAULT;
        for (int i = 0; i < K_COUNT; i++) {
            made.rgb[i] = d->c[role[i]];
            made.x256[i] = (uint8_t)dk_256(made.rgb[i]);
        }
        made_for = t;
    }
    return &made;
}

static int g_paint = 1;

void theme_paint(int on) { g_paint = on; }

int theme_count(void) { return dk_theme_count(); }

const char *theme_name(int t) { return dk_theme_get(t)->name; }

int theme_find(const char *name) { return dk_theme_find(name); }

const char *theme_sgr(int t, int m, int c)
{
    static char sgr[C_COUNT][64];
    static int ct = -1, cm = -1, cp = -1;
    if (m == CM_NONE || c < 0 || c >= C_COUNT)
        return "";
    if (t < 0 || t >= theme_count())
        t = 0;
    if (t != ct || m != cm || g_paint != cp) {
        const struct dk_theme *d = dk_theme_get(t);
        const theme_t *th = look(t);
        char bg[24] = "", fg[24];
        ct = t;
        cm = m;
        cp = g_paint;
        if (d->kind == DK_TERMINAL)
            m = CM_16;
        int bits = m == CM_TRUE ? 24 : 8;
        /* the original look and 16 colours leave the background alone */
        if (g_paint && d->kind != DK_DEFAULT && m != CM_16) {
            bg[0] = ';';
            dk_sgr(bg + 1, sizeof bg - 1, d->c[DK_BG], 1, bits);
        }
        snprintf(sgr[C_RESET], sizeof sgr[C_RESET], "\x1b[0%sm", bg);
        for (int s = 1; s < C_COUNT; s++) {
            const char *attr = s == C_ALERT ? "1;7;" : (BOLD >> s & 1u) ? "1;" : "";
            if (m == CM_TRUE)
                dk_sgr(fg, sizeof fg, th->rgb[KEY[s]], 0, 24);
            else if (m == CM_256)
                snprintf(fg, sizeof fg, "38;5;%u", (unsigned)th->x256[KEY[s]]);
            else
                snprintf(fg, sizeof fg, "%s", P16[th->p16][KEY[s]]);
            snprintf(sgr[s], sizeof sgr[s], "\x1b[0%s;%s%sm", bg, attr, fg);
        }
    }
    return sgr[c];
}
