/*
 * dcsaver - a lightweight terminal screensaver that shows a host name or text
 * SPDX-License-Identifier: MIT
 *
 * Single thread, no timers besides ppoll(), no libraries besides libc. Every
 * frame is drawn into memory and compared with the previous one, and only the
 * cells that changed are sent to the terminal, in one non-blocking write. If
 * the terminal or the SSH link cannot keep up, frames are skipped.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define DCKIT_IMPLEMENTATION
#include "dckit.h"

#define VERSION     "1.11.0"
#define MAX_COLS    512
#define MAX_ROWS    200
#define MAX_CELLS   (MAX_COLS * MAX_ROWS)
#define MAX_TEXT    256   /* characters */
#define MAX_LINES   8     /* after wrapping */
#define MAX_USER    32    /* characters of the user name */
#define CPU_PERIOD  5     /* s between updates of the CPU use and the load */
#define MAX_SCALE   12
#define CELL_BYTES  56    /* longest output for one cell, see flush_frame() */
#define SYNC_MIN    512   /* smaller frames are sent without sync markers */
#define TIMER_SLACK 20000000 /* ns, lets the kernel merge our wakeups */
#define MOVE_PERIOD 60    /* s between moves of the text, against burn-in */
#define NOTICE_TIME 5     /* s to tell whether the L key locked it */
#define PROMPT_TIME 15    /* s until an unfinished password is forgotten */
#define MAX_FAILED  20    /* failed attempts whose times are remembered */

#define ARRAY_LEN(a) ((int)(sizeof(a) / sizeof((a)[0])))

/* ------------------------------------------------------------------ state */

/*
 * The canvas has one pixel per column and two per row, which makes pixels
 * roughly square. A pixel is an index into the palette; 0 is the background.
 */
static uint8_t canvas[MAX_CELLS * 2];
static uint8_t layer[MAX_CELLS * 2];   /* scratch for the running theme */
static uint8_t layer2[MAX_CELLS * 2];

/* A cell is character | foreground << 16 | background << 24. */
static uint32_t back[MAX_CELLS], front[MAX_CELLS];
#define CELL(ch, fg, bg) \
	((uint32_t)(ch) | (uint32_t)(fg) << 16 | (uint32_t)(bg) << 24)
#define BLANK     CELL(' ', 0, 0)
#define UNKNOWN   0xffffffffu            /* what the terminal shows there */
#define CH_UPPER  0x2580
#define CH_LOWER  0x2584
#define CH_FULL   0x2588

static int cols = 80, rows = 24, height = 48; /* height is in pixels */

static uint32_t text[MAX_TEXT];        /* code points */
static int text_len;
static uint8_t mask[MAX_CELLS * 2];    /* the enlarged text, text_w per row */
static int text_w, text_h, text_x, text_y, text_scale;
static int small_text;                 /* does not fit: use plain characters */
static int only_clock;                 /* the text is the time */
static int text_changed;               /* in this frame; size and place stay */

/* A line of plain characters below the text. */
#define INFO_H      4                  /* pixels: an empty row and the line */
#define INFO_COLOR  255                /* palette index, set by the themes */
enum { I_HALF = 1, I_USER = 2, I_DATE = 4, I_CLOCK = 8, I_LOAD = 16,
       I_UPTIME = 32, I_CPU = 64 };
static int info_wanted = I_USER | I_DATE | I_CLOCK;
static int info_items;                 /* those that fit in the width */
static char login[256];                /* of the real user in /etc/passwd */
static int seconds, twelve_hours;      /* how to show the time */
static char user[256], date[16], cpu_use[16] = "-.--%", load[16], uptime[32];
static char digits[16], daytime[24];   /* the time without and with AM or PM */
static const char *half = "";          /* AM or PM */
static uint32_t info[MAX_USER + 96];
static int info_len, info_shown;       /* not shown if there is no room */

/* The text and the line below it, which move together. */
static int box_x, box_y, box_w, box_h;

static enum { C_AUTO, C_NONE, C_16, C_256, C_TRUE } color_mode;
static int utf8 = -1;
static int full_blocks;                /* see solid_cell() */
static uint32_t rng = 2463534242u;
static unsigned tick;                  /* frames since the theme started */
static int fps;

static int tty = -1;
static struct termios saved_tio;
static volatile sig_atomic_t quit, resized;

/* ---------------------------------------------------------------- helpers */

static int64_t mono_us(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* Uniform random number in 0..n-1 (xorshift32). */
static inline uint32_t rnd(uint32_t n)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return (uint32_t)(((uint64_t)rng * n) >> 32);
}

static inline uint32_t hash(uint32_t v)
{
	v = (v ^ (v >> 16)) * 0x45d9f3bu;
	v = (v ^ (v >> 16)) * 0x45d9f3bu;
	return v ^ (v >> 16);
}

static inline int clamp(int v, int lo, int hi)
{
	return v < lo ? lo : v > hi ? hi : v;
}

/* ------------------------------------------------------------------- font */

/*
 * 5x7 glyphs for '!' to '~' with two more rows for descenders, twelve glyphs
 * to a strip. Empty columns are trimmed, so the font is proportional.
 */
#define GLYPH_COLS  5
#define GLYPH_ROWS  9
#define STRIP_LEN   12

static const char font[][GLYPH_ROWS][STRIP_LEN * (GLYPH_COLS + 1)] = {
	/* !     "     #     $     %     &     '     (     )     *     +     , */
	{
		"#     # #    # #    #   ##  #  ##   #       #   #                      ",
		"#     # #    # #   #### ##  # #  #  #      #     #      #     #        ",
		"#           ##### # #      #  # #         #       #   # # #   #        ",
		"#            # #   ###    #    #          #       #    ###  #####      ",
		"#           #####   # #  #    # # #       #       #   # # #   #        ",
		"             # #  ####  #  ## #  #         #     #      #     #    #   ",
		"#            # #    #   #  ##  ## #         #   #                  #   ",
		"                                                                  #    ",
		"                                                                       ",
	},
	/* -     .     /     0     1     2     3     4     5     6     7     8 */
	{
		"                #  ###   #     ###  #####    #  #####   ##  #####  ### ",
		"                # #   # ##    #   #    #    ##  #      #        # #   #",
		"               #  #  ##  #        #   #    # #  ####  #        #  #   #",
		"####          #   # # #  #       #     #  #  #      # ####    #    ### ",
		"             #    ##  #  #      #       # #####     # #   #  #    #   #",
		"      ##    #     #   #  #     #    #   #    #  #   # #   #  #    #   #",
		"      ##    #      ###  ###   #####  ###     #   ###   ###   #     ### ",
		"                                                                       ",
		"                                                                       ",
	},
	/* 9     :     ;     <     =     >     ?     @     A     B     C     D */
	{
		" ###                 #        #      ###   ###   ###  ####   ###  #### ",
		"#   # ##    ##      #          #    #   # #   # #   # #   # #   # #   #",
		"#   # ##    ##     #    ####    #       # # ### #   # #   # #     #   #",
		" ####             #              #     #  # # # ##### ####  #     #   #",
		"    # ##    ##     #    ####    #     #   # ### #   # #   # #     #   #",
		"   #  ##     #      #          #          #     #   # #   # #   # #   #",
		" ##         #        #        #       #    ###  #   # ####   ###  #### ",
		"                                                                       ",
		"                                                                       ",
	},
	/* E     F     G     H     I     J     K     L     M     N     O     P */
	{
		"##### #####  ###  #   # ###     ### #   # #     #   # #   #  ###  #### ",
		"#     #     #   # #   #  #       #  #  #  #     ## ## #   # #   # #   #",
		"#     #     #     #   #  #       #  # #   #     # # # ##  # #   # #   #",
		"####  ####  # ### #####  #       #  ##    #     # # # # # # #   # #### ",
		"#     #     #   # #   #  #       #  # #   #     #   # #  ## #   # #    ",
		"#     #     #   # #   #  #    #  #  #  #  #     #   # #   # #   # #    ",
		"##### #      #### #   # ###    ##   #   # ##### #   # #   #  ###  #    ",
		"                                                                       ",
		"                                                                       ",
	},
	/* Q     R     S     T     U     V     W     X     Y     Z     [     \ */
	{
		" ###  ####   #### ##### #   # #   # #   # #   # #   # ##### ###   #    ",
		"#   # #   # #       #   #   # #   # #   # #   # #   #     # #     #    ",
		"#   # #   # #       #   #   # #   # #   #  # #  #   #    #  #      #   ",
		"#   # ####   ###    #   #   # #   # # # #   #    # #    #   #       #  ",
		"# # # # #       #   #   #   # #   # # # #  # #    #    #    #        # ",
		"#  #  #  #      #   #   #   #  # #  # # # #   #   #   #     #         #",
		" ## # #   # ####    #    ###    #    # #  #   #   #   ##### ###       #",
		"                                                                       ",
		"                                                                       ",
	},
	/* ]     ^     _     `     a     b     c     d     e     f     g     h */
	{
		"###     #         #           #               #         ##        #    ",
		"  #    # #         #          #               #        #          #    ",
		"  #   #   #              ###  # ##   ###   ## #  ###  ####   #### # ## ",
		"  #                         # ##  # #     #  ## #   #  #    #   # ##  #",
		"  #                      #### #   # #     #   # #####  #    #   # #   #",
		"  #                     #   # #   # #   # #   # #      #    #   # #   #",
		"###         #####        #### ####   ###   ####  ###   #     #### #   #",
		"                                                                #      ",
		"                                                             ###       ",
	},
	/* i     j     k     l     m     n     o     p     q     r     s     t */
	{
		"#       #   #     #                                                #   ",
		"            #     #                                                #   ",
		"#       #   #  #  #     ## #  # ##   ###  ####   #### # ##   #### #### ",
		"#       #   # #   #     # # # ##  # #   # #   # #   # ##    #      #   ",
		"#       #   ##    #     # # # #   # #   # #   # #   # #      ###   #   ",
		"#       #   # #   #     # # # #   # #   # #   # #   # #         #  #   ",
		"#       #   #  #   #    # # # #   #  ###  ####   #### #     ####    ## ",
		"      # #                                 #         #                  ",
		"       #                                  #         #                  ",
	},
	/* u     v     w     x     y     z     {     |     }     ~ */
	{
		"                                      ##  #     ##                     ",
		"                                     #    #       #                    ",
		"#   # #   # #   # #   # #   # #####  #    #       #    #               ",
		"#   # #   # #   #  # #  #   #    #  #     #        #  # # #            ",
		"#   # #   # # # #   #   #   #   #    #    #       #      #             ",
		"#  ##  # #  # # #  # #  #   #  #     #    #       #                    ",
		" ## #   #    # #  #   #  #### #####   ##  #     ##                     ",
		"                            #                                          ",
		"                         ###                                           ",
	},
};

/* Accents, drawn in the two rows above a letter (the cedilla: below it). */
enum { M_NONE, M_GRAVE, M_ACUTE, M_CIRC, M_TILDE, M_DIAER, M_RING, M_CEDIL };
static const char marks[][2][GLYPH_COLS + 1] = {
	[M_GRAVE] = { " #   ", "  #  " },
	[M_ACUTE] = { "   # ", "  #  " },
	[M_CIRC]  = { "  #  ", " # # " },
	[M_TILDE] = { " ## #", "#  # " },
	[M_DIAER] = { " # # ", "     " },
	[M_RING]  = { " ### ", " # # " },
	[M_CEDIL] = { "  #  ", " #   " },
};

/* Latin-1 letters from U+00C0 as a base letter and an accent. */
static const char latin_base[] =
	"AAAAAA?CEEEEIIII" "?NOOOOO?OUUUUY??"
	"aaaaaa?ceeeeiiii" "?nooooo?ouuuuy?y";
static const char latin_mark[] =
	"1234560712351235" "0412345001235200"
	"1234560712351235" "0412345001235205";

#define CELL_ROWS  11 /* accent, 7 rows of letter, descender */

/* Decode a code point into 5x11 bits and return its width, trimmed. */
static int glyph(uint32_t c, uint8_t out[CELL_ROWS], int *above, int *below)
{
	int mark = M_NONE, base, used = 0, left = 0, width = GLYPH_COLS;

	memset(out, 0, CELL_ROWS);
	if (c == ' ' || c == 0xa0)
		return 3;
	if (c >= 0xc0 && c <= 0xff) {
		mark = latin_mark[c - 0xc0] - '0';
		c = (unsigned char)latin_base[c - 0xc0];
	}
	if (c < '!' || c > '~')
		c = '?';
	base = (int)c - '!';
	for (int y = 0; y < GLYPH_ROWS; y++) {
		const char *s = &font[base / STRIP_LEN][y]
				     [base % STRIP_LEN * (GLYPH_COLS + 1)];
		for (int x = 0; x < GLYPH_COLS; x++)
			out[y + 2] |= (s[x] == '#') << x;
	}
	if (mark) {
		int y = mark == M_CEDIL ? 9 : c >= 'a' ? 2 : 0;
		if (c == 'i') {
			/* drop the dot, put the stem below the accent */
			out[2] = 0;
			for (int i = 4; i < 9; i++)
				out[i] = 1 << 2;
		}
		for (int i = 0; i < 2; i++)
			for (int x = 0; x < GLYPH_COLS; x++)
				out[y + i] |= (marks[mark][i][x] == '#') << x;
	}
	*above |= out[0] | out[1];
	*below |= out[9] | out[10];
	for (int y = 0; y < CELL_ROWS; y++)
		used |= out[y];
	while (!(used & 1 << left))
		left++;
	while (!(used & 1 << (width - 1)))
		width--;
	for (int y = 0; y < CELL_ROWS; y++)
		out[y] >>= left;
	return width - left;
}

/* ----------------------------------------------------------------- layout */

struct line { int start, len, width; };

/* How eagerly a line may be broken to make the letters larger. */
enum { WRAP_NONE, WRAP_SPACE, WRAP_PUNCT, NWRAPS };

static int can_break(uint32_t c, int wrap)
{
	return (wrap >= WRAP_SPACE && c == ' ') ||
	       (wrap >= WRAP_PUNCT && (c == '-' || c == '.' || c == '_' ||
				       c == '/' || c == '@' || c == ':'));
}

/* Split the text into lines at most `limit` wide. Returns the line count, or
 * 0 if that is not possible. */
static int wrap_lines(const uint8_t *adv, int limit, int wrap, struct line *ln)
{
	int n = 0, i = 0;

	while (i < text_len) {
		int start = i, w = 0, brk = -1, end, next;
		while (i < text_len && text[i] != '\n') {
			if (w + adv[i] - 1 > limit && text[i] != ' ')
				break;
			w += adv[i];
			if (can_break(text[i], wrap))
				brk = i;
			i++;
		}
		end = next = i;
		if (i < text_len && text[i] == '\n') {
			next = i + 1;
		} else if (i < text_len) {
			if (brk < 0)
				return 0;
			end = next = brk + 1;
		}
		while (end > start && text[end - 1] == ' ')
			end--;
		if (n == MAX_LINES)
			return 0;
		w = 0;
		for (int k = start; k < end; k++)
			w += adv[k];
		ln[n].start = start;
		ln[n].len = end - start;
		ln[n++].width = w ? w - 1 : 0;
		i = next;
	}
	return n;
}

/*
 * Whether pixel (u,v) of an s*s block belongs to the letter. `n` has the
 * 3x3 font pixels around the block. Corners on a diagonal are cut or filled,
 * which turns staircases into slopes.
 */
static int smooth(uint8_t n[3][3], int u, int v, int s)
{
	int vert, horz, far_vert, far_horz;

	vert     = v * 2 < s ? n[0][1] : n[2][1];
	far_vert = v * 2 < s ? n[2][1] : n[0][1];
	horz     = u * 2 < s ? n[1][0] : n[1][2];
	far_horz = u * 2 < s ? n[1][2] : n[1][0];
	u = u * 2 < s ? u : s - 1 - u;
	v = v * 2 < s ? v : s - 1 - v;
	if (u + v < s / 2 && vert == horz && vert != far_horz &&
	    horz != far_vert)
		return vert;
	return n[1][1];
}

/* Choose the size of the text, at most the given percentage of the screen,
 * and draw it into mask[]. */
static void layout(int percent)
{
	static uint8_t bits[MAX_TEXT][CELL_ROWS];
	static uint8_t grid[MAX_LINES * (CELL_ROWS + 2) + 2][MAX_COLS + 2];
	uint8_t adv[MAX_TEXT] = { 0 }, width[MAX_TEXT] = { 0 };
	struct line ln[MAX_LINES], best[MAX_LINES] = { 0 };
	int above = 0, below = 0, top, line_h, w1 = 0, n = 0, s = 0;
	int max_w = cols * percent / 100, max_h = height * percent / 100;
	int reserve = info_len ? INFO_H : 0;

	for (int i = 0; i < text_len; i++) {
		if (text[i] != '\n')
			width[i] = glyph(text[i], bits[i], &above, &below);
		if (only_clock && text[i] >= '0' && text[i] <= '9') {
			/* equally wide digits, so that the clock stays put */
			for (int y = 0; y < CELL_ROWS; y++)
				bits[i][y] <<= (GLYPH_COLS - width[i]) / 2;
			width[i] = GLYPH_COLS;
		}
		adv[i] = width[i] + 1;
	}
	top = above ? 0 : 2;
	line_h = (below ? CELL_ROWS : 9) - top;

again:
	/* Wrap only if the text would be tiny otherwise. */
	for (int wrap = 0; wrap < NWRAPS && s < 2; wrap++) {
		if (wrap == WRAP_PUNCT && s)
			break;
		for (int try = MAX_SCALE; try > s; try--) {
			/* the smallest size may use the whole screen */
			int lw = try > 1 ? max_w / try : cols;
			int lh = ((try > 1 ? max_h : height) - reserve) / try;
			int k = wrap_lines(adv, lw, wrap, ln);
			if (k && k * (line_h + 2) - 2 <= lh) {
				s = try;
				n = k;
				memcpy(best, ln, sizeof(best));
				break;
			}
		}
	}

	if (!s && reserve) {
		/* large letters are worth more than the line below them */
		reserve = 0;
		goto again;
	}

	small_text = !s;
	text_scale = s ? s : 1;
	info_shown = reserve || (small_text && info_len &&
				 height >= 2 + INFO_H);
	if (small_text) {
		text_w = text_len < cols ? text_len : cols;
		text_h = 2;
		for (int i = 0; i < text_w; i++)
			mask[i] = mask[text_w + i] =
				text[i] != ' ' && text[i] != '\n';
		return;
	}

	for (int i = 0; i < n; i++)
		if (best[i].width > w1)
			w1 = best[i].width;
	memset(grid, 0, sizeof(grid));
	for (int i = 0; i < n; i++) {
		int x0 = 1 + (w1 - best[i].width) / 2;
		int y0 = 1 + i * (line_h + 2);
		for (int k = best[i].start; k < best[i].start + best[i].len; k++) {
			for (int y = 0; y < line_h; y++)
				for (int x = 0; x < width[k]; x++)
					grid[y0 + y][x0 + x] =
						bits[k][top + y] >> x & 1;
			x0 += adv[k];
		}
	}

	text_w = w1 * s;
	text_h = (n * (line_h + 2) - 2) * s;
	for (int y = 0; y < text_h; y++) {
		for (int x = 0; x < text_w; x++) {
			int gx = x / s + 1, gy = y / s + 1;
			uint8_t near[3][3];
			for (int j = 0; j < 3; j++)
				memcpy(near[j], &grid[gy - 1 + j][gx - 1], 3);
			mask[y * text_w + x] = smooth(near, x % s, y % s, s);
		}
	}
}

/* Compute the size of the box after layout(). */
static void measure_box(void)
{
	box_w = text_w;
	box_h = text_h;
	if (info_shown) {
		if (info_len > box_w)
			box_w = info_len;
		box_h += (text_h & 1) + INFO_H;
	}
}

static void place_text(int x, int y)
{
	box_x = x;
	box_y = y;
	text_x = x + (box_w - text_w) / 2;
	text_y = y;
}

static void center_text(void)
{
	place_text((cols - box_w) / 2, (height - box_h) / 2 & ~1);
}

/* Move the text to a random place. */
static void move_text(void)
{
	int x = rnd(cols - box_w + 1);
	place_text(x, rnd(height - box_h + 1) & ~1);
}

static int time_to_move(void)
{
	return tick && tick % (unsigned)(MOVE_PERIOD * fps) == 0;
}

/* Whether a canvas pixel is covered by the text. */
static inline int on_text(int x, int y)
{
	x -= text_x;
	y -= text_y;
	return (unsigned)x < (unsigned)text_w && (unsigned)y < (unsigned)text_h &&
	       mask[y * text_w + x];
}

/* Iterate over the pixels of the text: tx,ty in the text, p on the canvas. */
#define FOR_TEXT(tx, ty, p)                                                   \
	for (int ty = 0; ty < text_h; ty++)                                   \
		for (int tx = 0, p = (text_y + ty) * cols + text_x;           \
		     tx < text_w; tx++, p++)                                  \
			if (mask[ty * text_w + tx])

/* ---------------------------------------------------------------- palette */

struct rgb { uint8_t r, g, b; };
#define RGB(r, g, b) ((struct rgb){ (r), (g), (b) })

static struct rgb palette[256];
static uint8_t ansi[256];      /* the closest of the 16 standard colors */
static char sgr[256][20];      /* "8;5;123", to follow a 3 or 4 */
static uint8_t canon[256];     /* first index that looks the same */

static const struct rgb ansi16[16] = {
	{ 0, 0, 0 },       { 170, 0, 0 },    { 0, 170, 0 },    { 170, 85, 0 },
	{ 0, 0, 170 },     { 170, 0, 170 },  { 0, 170, 170 },  { 170, 170, 170 },
	{ 85, 85, 85 },    { 255, 85, 85 },  { 85, 255, 85 },  { 255, 255, 85 },
	{ 85, 85, 255 },   { 255, 85, 255 }, { 85, 255, 255 }, { 255, 255, 255 },
};

static const struct dk_theme *colors; /* chosen by the user, or NULL */
static struct dk_config shared;       /* settings of all dc programs */

/* A color of the chosen colors, or else the one given. The background is always
 * black, so light colors are turned around. */
static struct rgb dye(int role, struct rgb own)
{
	uint32_t c;

	if (!colors)
		return own;
	c = colors->c[role];
	if (colors->kind == DK_LIGHT) {
		if (role == DK_BRIGHT)
			c = colors->c[DK_BG];
		else if (role == DK_LINE)
			c = dk_mix(colors->c[DK_DIM], 0, 0.5);
		else
			c = dk_mix(c, colors->c[DK_BG], 0.25);
	}
	return RGB(c >> 16 & 255, c >> 8 & 255, c & 255);
}

static struct rgb blend(struct rgb a, struct rgb b, int i, int n)
{
	return RGB(a.r + (b.r - a.r) * i / n, a.g + (b.g - a.g) * i / n,
		   a.b + (b.b - a.b) * i / n);
}

/* Fill n palette entries from `first` with a blend of two colors. */
static void gradient(int first, int n, struct rgb a, struct rgb b)
{
	int d = n > 1 ? n - 1 : 1;
	for (int i = 0; i < n; i++)
		palette[first + i] = RGB(a.r + (b.r - a.r) * i / d,
					 a.g + (b.g - a.g) * i / d,
					 a.b + (b.b - a.b) * i / d);
}

/* The colors of the text from top to bottom. 16 colors are too few for a blend:
 * only the tallest letters would reach the uppermost color. */
static void text_gradient(int first, int n, struct rgb a, struct rgb b)
{
	gradient(first, n, color_mode == C_16 ? b : a, b);
}

static int distance(struct rgb a, struct rgb b)
{
	int r = a.r - b.r, g = a.g - b.g, bl = a.b - b.b;
	return 3 * r * r + 4 * g * g + 2 * bl * bl;
}

static int cube_level(int v)
{
	return v < 48 ? 0 : v < 115 ? 1 : (v - 35) / 40;
}

/* The closest color of the 256 color palette, but never black. */
static int nearest256(struct rgb c)
{
	int r = cube_level(c.r), g = cube_level(c.g), b = cube_level(c.b);
	int gray = clamp(((c.r + c.g + c.b) / 3 - 3) / 10, 0, 23);
	int v = 8 + gray * 10;
	struct rgb cube = RGB(r ? 55 + r * 40 : 0, g ? 55 + g * 40 : 0,
			      b ? 55 + b * 40 : 0);

	if (!(r | g | b) || distance(c, RGB(v, v, v)) < distance(c, cube))
		return 232 + gray;
	return 16 + 36 * r + 6 * g + b;
}

/* The closest of the 16 standard colors, but never black. Pale colors would
 * often come out as gray, so gray is only for colors that are nearly gray. */
static int nearest16(struct rgb c)
{
	int max = c.r > c.g ? c.r : c.g, min = c.r < c.g ? c.r : c.g, best = 1;
	int colorful;

	max = c.b > max ? c.b : max;
	min = c.b < min ? c.b : min;
	colorful = max - min >= 60;
	for (int i = 2; i < 16; i++)
		if (!(colorful && (i == 7 || i == 8)) &&
		    distance(c, ansi16[i]) < distance(c, ansi16[best]))
			best = i;
	return best;
}

/* Prepare the escape sequences for the palette of a theme. */
static void build_palette(void)
{
	for (int i = 0; i < 256; i++) {
		struct rgb c = palette[i];
		ansi[i] = i ? nearest16(c) : 0;
		if (color_mode == C_TRUE)
			snprintf(sgr[i], sizeof(sgr[i]), "8;2;%d;%d;%d",
				 c.r, c.g, c.b);
		else if (color_mode == C_256)
			snprintf(sgr[i], sizeof(sgr[i]), "8;5;%d",
				 i ? nearest256(c) : 16);
		else if (color_mode == C_16)
			snprintf(sgr[i], sizeof(sgr[i]), "%d", ansi[i]);
		else
			sgr[i][0] = '\0';
		canon[i] = i;
		for (int k = 1; k < i; k++) {
			if (!strcmp(sgr[k], sgr[i])) {
				canon[i] = k;
				break;
			}
		}
	}
}

/* ----------------------------------------------------------------- output */

static char out[MAX_CELLS * CELL_BYTES + 64];
static size_t out_len, out_pos;
static int pen_fg, pen_bg;         /* colors the terminal has now, -1 unknown */
static uint64_t total_bytes, total_frames, total_wakeups;

static inline void put_str(const char *s)
{
	while (*s)
		out[out_len++] = *s++;
}

static void put_num(unsigned v)
{
	char b[10];
	int n = 0;
	do
		b[n++] = '0' + v % 10;
	while (v /= 10);
	while (n)
		out[out_len++] = b[--n];
}

/* base: 3 for the foreground, 4 for the background */
static void put_color(int base, int c)
{
	if (color_mode == C_16) {
		put_num(ansi[c] < 8 ? base * 10 + ansi[c] :
				      base * 10 + 60 + ansi[c] - 8);
	} else {
		put_num(base);
		put_str(sgr[c]);
	}
}

static void set_pen(uint32_t cell)
{
	int fg = cell >> 16 & 255, bg = cell >> 24;
	int need_fg = fg && fg != pen_fg;
	int need_bg = bg != pen_bg && (cell & 0xffff) != CH_FULL;

	if (color_mode == C_NONE || !(need_fg || need_bg))
		return;
	put_str("\033[");
	if (need_fg) {
		put_color(3, fg);
		pen_fg = fg;
	}
	if (need_bg) {
		if (need_fg)
			out[out_len++] = ';';
		put_color(4, bg);
		pen_bg = bg;
	}
	out[out_len++] = 'm';
}

static void put_char(uint32_t c)
{
	if (c < 0x80) {
		out[out_len++] = c;
	} else if (c < 0x800) {
		out[out_len++] = 0xc0 | c >> 6;
		out[out_len++] = 0x80 | (c & 63);
	} else {
		out[out_len++] = 0xe0 | c >> 12;
		out[out_len++] = 0x80 | (c >> 6 & 63);
		out[out_len++] = 0x80 | (c & 63);
	}
}

/* Whether a cell can be printed without setting a color. */
static int fits_pen(uint32_t cell)
{
	int fg = cell >> 16 & 255, bg = cell >> 24;

	return color_mode == C_NONE ||
	       ((!fg || fg == pen_fg) &&
		(bg == pen_bg || (cell & 0xffff) == CH_FULL));
}

/* Move the cursor by n columns: C is to the right, D to the left. */
static void put_step(int n, char direction)
{
	put_str("\033[");
	if (n > 1)
		put_num(n);
	out[out_len++] = direction;
}

/* Move the cursor over the lines and columns between two cells. */
static void step_cursor(int from, int to)
{
	int x = to % cols, at = from % cols, down = to / cols - from / cols;
	size_t start = out_len;

	if (!down && x > at && x - at <= 4) {
		/* print what is there anyway, if that is not longer */
		while (from < to && fits_pen(front[from]))
			put_char(front[from++] & 0xffff);
		if (from == to && out_len - start <= (x - at > 1 ? 4 : 3))
			return;
		out_len = start;
	}
	while (down--)
		out[out_len++] = '\n';
	if (!x && at)
		out[out_len++] = '\r';
	else if (x > at)
		put_step(x - at, 'C');
	else if (at - x > 4)
		put_step(at - x, 'D');
	else
		for (; at > x; at--)
			out[out_len++] = '\b';
}

/* Move the cursor to a cell in the shortest way. `from` is -1 if unknown. */
static void move_cursor(int from, int to)
{
	int x = to % cols + 1, y = to / cols + 1, down = y - 1 - from / cols;
	size_t start = out_len;

	if (from >= 0 && down >= 0 && down <= 3) {
		step_cursor(from, to);
		if (out_len - start < 6u + (y > 9) + (y > 99) + (x > 9) + (x > 99))
			return;
		out_len = start;
	}
	put_str("\033[");
	put_num(y);
	if (x > 1) {
		out[out_len++] = ';';
		put_num(x);
	}
	out[out_len++] = 'H';
}

/*
 * Queue the cells of back[] that differ from what the terminal shows. Escape
 * sequences take most of the bytes, so cells with the same colors go together,
 * beginning with those that the terminal has now.
 */
static void flush_frame(void)
{
	static const char sync_on[] = "\033[?2026h", sync_off[] = "\033[?2026l";
	const size_t reserve = sizeof(sync_on) - 1;
	/* the changed cells, as lists of those with the same pen; 0 ends them */
	static int cell[MAX_CELLS + 1], next[MAX_CELLS + 1];
	static struct { int first, last; } list[1 << 16]; /* by pen */
	static uint16_t pens[1 << 16]; /* those in use, sorted */
	uint8_t any_fg[256] = { 0 };
	int n = 1, npens = 0, at = -1;

	for (int y = 0; y < rows; y++) {
		const uint32_t *b = back + y * cols, *f = front + y * cols;

		if (!memcmp(b, f, cols * sizeof(*b)))
			continue;
		for (int x = 0; x < cols; x++) {
			if (b[x] == f[x])
				continue;
			cell[n++] = y * cols + x;
			/* spaces go with any foreground on their background */
			if (!any_fg[b[x] >> 24])
				any_fg[b[x] >> 24] = b[x] >> 16 & 255;
		}
	}
	for (int i = 1; i < n; i++) {
		uint32_t c = back[cell[i]];
		int fg = c >> 16 & 255, bg = c >> 24;
		int pen = (bg ^ (pen_bg & 255)) << 8 |
			  ((fg ? fg : any_fg[bg]) ^ (pen_fg & 255));

		next[i] = 0;
		if (list[pen].first) {
			next[list[pen].last] = i;
		} else {
			int k = npens++;
			for (; k && pens[k - 1] > pen; k--)
				pens[k] = pens[k - 1];
			pens[k] = pen;
			list[pen].first = i;
		}
		list[pen].last = i;
	}

	out_len = out_pos = reserve;
	for (int k = 0; k < npens; k++) {
		for (int i = list[pens[k]].first; i; i = next[i]) {
			int c = cell[i];
			if (c != at)
				move_cursor(at, c);
			set_pen(back[c]);
			put_char(back[c] & 0xffff);
			front[c] = back[c];
			at = (c + 1) % cols ? c + 1 : -1;
		}
		list[pens[k]].first = 0;
	}
	total_frames++;
	if (out_len == reserve) {
		out_len = out_pos = 0;
	} else if (out_len >= SYNC_MIN) {
		/* show big changes at once; ignored by terminals without it */
		memcpy(out, sync_on, reserve);
		out_pos = 0;
		put_str(sync_off);
	}
}

/* Send queued output. What the terminal does not take yet stays queued. */
static void send_output(void)
{
	while (out_pos < out_len) {
		ssize_t n = write(tty, out + out_pos, out_len - out_pos);
		if (n < 0) {
			if (errno != EAGAIN && errno != EINTR)
				quit = 1; /* the terminal is gone */
			return;
		}
		out_pos += n;
		total_bytes += n;
	}
	out_len = out_pos = 0;
}

/* Put a character on a cell that is otherwise empty. */
static inline void overlay(int cx, int cy, uint32_t ch, int color)
{
	uint32_t *c = &back[cy * cols + cx];
	if (*c == BLANK)
		*c = CELL(ch, canon[color], 0);
}

/* A cell that is filled with one color. Some fonts leave seams between full
 * blocks, so a colored space is better, but a theme can ask for blocks. */
static uint32_t solid_cell(int color)
{
	if ((color_mode == C_256 || color_mode == C_TRUE) && !full_blocks)
		return CELL(' ', 0, color);
	return CELL(utf8 ? CH_FULL : '#', color, 0);
}

/* A cell with two colors. */
static uint32_t split_cell(int upper, int lower)
{
	if (!utf8 || color_mode == C_NONE)
		return solid_cell(upper);
	if (color_mode == C_16 && ansi[lower] >= 8) {
		/* Not every terminal has bright backgrounds, and tmux and
		 * screen may replace them with dark ones. */
		return ansi[upper] >= 8 ? solid_cell(upper) :
					  CELL(CH_LOWER, lower, upper);
	}
	return CELL(CH_UPPER, upper, lower);
}

/* Whether eight pixels in a row are background, as most of them are. */
static inline int empty8(const uint8_t *p)
{
	uint64_t v;
	memcpy(&v, p, sizeof(v));
	return !v;
}

/* Convert the canvas into cells. */
static void compose(void)
{
	for (int y = 0; y < rows; y++) {
		const uint8_t *up = canvas + y * 2 * cols, *lo = up + cols;
		uint32_t *c = back + y * cols;
		for (int x = 0; x < cols; x++) {
			int u, l;
			if (!(up[x] | lo[x])) {
				c[x] = BLANK;
				while (x + 8 < cols && empty8(up + x + 1) &&
				       empty8(lo + x + 1))
					for (int i = 0; i < 8; i++)
						c[++x] = BLANK;
				continue;
			}
			u = canon[up[x]];
			l = canon[lo[x]];
			if (u == l)
				c[x] = solid_cell(u);
			else if (!l)
				c[x] = CELL(utf8 ? CH_UPPER : '"', u, 0);
			else if (!u)
				c[x] = CELL(utf8 ? CH_LOWER : '_', l, 0);
			else
				c[x] = split_cell(u, l);
		}
	}
	if (small_text) {
		int y = text_y / 2;
		for (int i = 0; i < text_w; i++) {
			int color = canon[canvas[y * 2 * cols + text_x + i]];
			if (mask[i] && color)
				back[y * cols + text_x + i] = CELL(
					utf8 || text[i] < 0x80 ? text[i] : '?',
					color, 0);
		}
	}
}

/* ------------------------------------------------------- the line of info */

/* Decode UTF-8 from s and append it to to[]. Anything but ASCII and Latin-1
 * becomes a question mark, so neither escape sequences nor wide characters get
 * through. Returns the new length. */
static int add_text(uint32_t *to, int len, int max, const char *s)
{
	const unsigned char *p = (const unsigned char *)s;

	while (*p && len < max) {
		uint32_t c = *p++;
		int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
		if (c >= 0x80) {
			c = more ? c & (0x3f >> more) : 0;
			for (; more && (*p & 0xc0) == 0x80; more--)
				c = c << 6 | (*p++ & 0x3f);
			if (more || c < 0xa0 || c > 0xff || c == 0xad)
				c = '?';
		} else if (c == '\t') {
			c = ' ';
		} else if ((c < ' ' && c != '\n') || c == 0x7f) {
			c = '?';
		}
		to[len++] = c;
	}
	return len;
}

/*
 * The name of the user we run as. Reading /etc/passwd ourselves keeps the name
 * service libraries out of the process, and out of static builds. Users from
 * elsewhere, such as LDAP, are looked up in the environment.
 */
static void find_user(void)
{
	const char *env = getenv("LOGNAME");
	char line[1024], name[sizeof(line)] = "";
	FILE *f = fopen("/etc/passwd", "re");

	if (!env || !*env)
		env = getenv("USER");
	while (f && fgets(line, sizeof(line), f)) {
		char *pw = strchr(line, ':'), *uid, *end;
		unsigned long id;
		if (!pw || !(uid = strchr(pw + 1, ':')))
			continue;
		*pw = '\0';
		id = strtoul(++uid, &end, 10);
		if (end == uid || *end != ':')
			continue;
		if (id == getuid() && !*login)
			snprintf(login, sizeof(login), "%.255s", line);
		if (id != geteuid())
			continue;
		if (!*name || (env && !strcmp(line, env)))
			snprintf(name, sizeof(name), "%s", line);
	}
	if (f)
		fclose(f);
	snprintf(user, sizeof(user), "%.255s", *name ? name : env ? env : "");
}

/* Put the given items into info[]. */
static void write_info(int items)
{
	const struct { int item; const char *label, *value; } all[] = {
		{ I_HALF, "", half }, { I_USER, "", user },
		{ I_DATE, "", date }, { I_CLOCK, "", daytime },
		{ I_LOAD, "load ", load }, { I_UPTIME, "up ", uptime },
		{ I_CPU, "cpu ", cpu_use },
	};

	info_len = 0;
	for (int i = 0; i < ARRAY_LEN(all); i++) {
		int max = all[i].item == I_USER ? MAX_USER : ARRAY_LEN(info);
		if (!(items & all[i].item) || !*all[i].value)
			continue;
		if (info_len)
			info_len = add_text(info, info_len, max, "  ");
		info_len = add_text(info, info_len, max, all[i].label);
		info_len = add_text(info, info_len, max, all[i].value);
	}
	info_items = items;
}

static int update_clock(void)
{
	static time_t last = -1;
	time_t now = time(NULL), unit = seconds ? now : now / 60;
	struct tm tm;
	int n;

	if (!(only_clock || info_wanted & (I_DATE | I_CLOCK)) || unit == last ||
	    !localtime_r(&now, &tm))
		return 0;
	last = unit;
	strftime(date, sizeof(date), "%a %d %b", &tm);
	if (twelve_hours) {
		half = tm.tm_hour < 12 ? "AM" : "PM";
		n = snprintf(digits, sizeof(digits), "%d",
			     (tm.tm_hour + 11) % 12 + 1);
	} else {
		n = snprintf(digits, sizeof(digits), "%02d", tm.tm_hour);
	}
	strftime(digits + n, sizeof(digits) - n, seconds ? ":%M:%S" : ":%M", &tm);
	snprintf(daytime, sizeof(daytime), "%s%s%s", digits, *half ? " " : "",
		 half);
	return 1;
}

/* The load average of the last minute, and the time since the start. */
static int update_system(void)
{
	static int64_t next;
	int64_t now;

	if (!(info_wanted & (I_LOAD | I_UPTIME)) || (now = mono_us()) < next)
		return 0;
	next = now + CPU_PERIOD * 1000000;
	if (info_wanted & I_LOAD) {
		int fd = open("/proc/loadavg", O_RDONLY | O_CLOEXEC);
		ssize_t n = fd < 0 ? 0 : read(fd, load, sizeof(load) - 1);
		load[n > 0 ? n : 0] = '\0';
		load[strcspn(load, " ")] = '\0';
		if (fd >= 0)
			close(fd);
	}
	if (info_wanted & I_UPTIME) {
		struct timespec ts = { 0 };
		long m;
		clock_gettime(CLOCK_BOOTTIME, &ts);
		m = (long)(ts.tv_sec / 60);
		if (m < 60)
			snprintf(uptime, sizeof(uptime), "%ldm", m);
		else if (m < 24 * 60)
			snprintf(uptime, sizeof(uptime), "%ldh %ldm",
				 m / 60, m % 60);
		else
			snprintf(uptime, sizeof(uptime), "%ldd %ldh",
				 m / (24 * 60), m / 60 % 24);
	}
	return 1;
}

/* Measure the CPU use of this process since the last update, as a percentage
 * of one core, kernel time included. */
static int update_cpu(void)
{
	static int64_t last_wall, last_cpu, next;
	struct timespec ts;
	int64_t now, used;

	if (!(info_wanted & I_CPU) || (now = mono_us()) < next)
		return 0;
	clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
	used = (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
	if (last_wall) {
		/* in 1/100 percent; ns per us is 1/1000 */
		int64_t v = (used - last_cpu) * 10 / (now - last_wall);
		int c = v < 0 ? 0 : v > 9999 ? 9999 : (int)v;
		if (c < 1000)
			snprintf(cpu_use, sizeof(cpu_use), "%d.%02d%%",
				 c / 100, c % 100);
		else /* as wide as the others */
			snprintf(cpu_use, sizeof(cpu_use), "%d.%d%%",
				 c / 100, c / 10 % 10);
	}
	/* the first number comes soon, without the work of starting up */
	next = now + (last_wall ? CPU_PERIOD * 1000000 : 1000000);
	last_wall = now;
	last_cpu = used;
	return 1;
}

/* Leave out items until the line fits in the width of the terminal. */
static void fit_info(void)
{
	static const int order[] = { I_DATE, I_USER, I_CPU, I_UPTIME, I_LOAD,
				     I_CLOCK };

	write_info(info_wanted);
	for (int i = 0; i < ARRAY_LEN(order) && info_len > cols; i++)
		write_info(info_items & ~order[i]);
}

/* Write the line over whatever the theme drew there. */
static void draw_info(void)
{
	uint32_t *c;

	if (!info_shown)
		return;
	c = back + ((text_y + text_h + 1) / 2 + 1) * cols +
	    box_x + (box_w - info_len) / 2;
	for (int i = 0; i < info_len; i++)
		c[i] = info[i] == ' ' || info[i] == '\n' ? BLANK :
		       CELL(utf8 || info[i] < 0x80 ? info[i] : '?',
			    canon[INFO_COLOR], 0);
}

/* ------------------------------------------------------------------- lock */

/*
 * unix_chkpwd checks the password. It belongs to PAM, which uses it in programs
 * that may not read /etc/shadow themselves, and it only accepts the user who
 * runs it. It reads the password from a pipe and reports by its exit status.
 */
static const char *const checkers[] = {
	"/usr/sbin/unix_chkpwd", "/sbin/unix_chkpwd", "/usr/bin/unix_chkpwd",
	"/run/wrappers/bin/unix_chkpwd",
};
enum { WRONG_PASSWORD = 7, NO_ACCESS = 9, UNKNOWN_USER = 10 }; /* as in PAM */

/* Seconds to wait after the first wrong password, the second and so on. The
 * last one is for all that follow. */
static const uint8_t cooldown[] = { 2, 2, 5, 10, 20, 40, 60 };

static int locked;                     /* only the password ends the program */
static const char *checker;
static char secret[256];               /* what has been typed */
static int secret_len;
static const char *lock_error;         /* shown until retry_at */
static int64_t prompt_until, retry_at;
static char notice[80];                /* shown until notice_until */
static int64_t notice_until;
static time_t failed_at[MAX_FAILED];   /* the latest ones, as a ring */
static unsigned failed;                /* all of them */

/* Run a program with the given input. Returns its exit status, or -1. */
static int run_helper(const char *const argv[], const char *in, size_t in_len,
		      char *reply, size_t size)
{
	int to[2], from[2], status;
	size_t got = 0;
	ssize_t n;
	pid_t pid;

	if (pipe2(to, O_CLOEXEC) < 0)
		return -1;
	if (pipe2(from, O_CLOEXEC) < 0) {
		close(to[0]);
		close(to[1]);
		return -1;
	}
	pid = fork();
	if (pid == 0) {
		int null = open("/dev/null", O_WRONLY | O_CLOEXEC);
		sigset_t none;

		sigemptyset(&none);
		signal(SIGPIPE, SIG_DFL);
		sigprocmask(SIG_SETMASK, &none, NULL);
		dup2(to[0], STDIN_FILENO);
		dup2(from[1], STDOUT_FILENO);
		dup2(null, STDERR_FILENO);
		execv(argv[0], (char *const *)(uintptr_t)argv);
		_exit(127);
	}
	close(to[0]);
	close(from[1]);
	if (pid > 0 && in_len && write(to[1], in, in_len) < 0)
		in_len = 0; /* the exit status will tell */
	close(to[1]);
	while (pid > 0) {
		char skip[64];
		int keep = got + 1 < size;
		n = read(from[0], keep ? reply + got : skip,
			 keep ? size - 1 - got : sizeof(skip));
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		if (keep)
			got += (size_t)n;
	}
	close(from[0]);
	if (size)
		reply[got] = '\0';
	if (pid < 0)
		return -1;
	while (waitpid(pid, &status, 0) < 0)
		if (errno != EINTR)
			return -1;
	return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

/* Prepare the lock. Returns the reason if it would not work, because a lock
 * that cannot be opened, or that does not hold, is worse than none. */
static const char *init_lock(void)
{
	const char *const status[] = { "/usr/bin/passwd", "-S", NULL };
	const char *argv[] = { NULL, login, "chkexpiry", NULL };
	const char *e;
	char line[512], state[8];
	int fd, result;

	if (((e = getenv("TMUX")) && *e) || ((e = getenv("STY")) && *e))
		return "the keys of tmux and screen would get around it";
	if (!*login)
		return "your account is not in /etc/passwd";
	for (int i = 0; i < ARRAY_LEN(checkers) && !checker; i++)
		if (!access(checkers[i], X_OK))
			checker = checkers[i];
	if (!checker)
		return "unix_chkpwd, a part of PAM, is missing";

	/* the pipes of run_helper() must not become stdin, stdout or stderr */
	while ((fd = open("/dev/null", O_RDWR)) >= 0 && fd <= STDERR_FILENO)
		;
	if (fd >= 0)
		close(fd);
	signal(SIGPIPE, SIG_IGN);

	/* Can it read /etc/shadow? Some containers and sandboxes prevent that. */
	argv[0] = checker;
	result = run_helper(argv, NULL, 0, NULL, 0);
	if (result < 0 || result > 100 || result == NO_ACCESS ||
	    result == UNKNOWN_USER)
		return "unix_chkpwd cannot check passwords here";

	/* Not every passwd tells this to users. L: locked, NP: no password. */
	if (!run_helper(status, NULL, 0, line, sizeof(line)) &&
	    sscanf(line, "%*s %7s", state) == 1 &&
	    (*state == 'L' || *state == 'N'))
		return "your account has no password";

	/* keep the password out of core dumps, debuggers and the swap */
	prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
	if (mlock(secret, sizeof(secret)) < 0)
		return "cannot lock memory";
	return NULL;
}

/* Lock it while it runs, and tell whether that worked. */
static void lock_now(void)
{
	const char *reason;

	find_user();
	reason = init_lock();
	locked = !reason;
	if (locked)
		snprintf(notice, sizeof(notice), " Locked, ends with your password ");
	else
		snprintf(notice, sizeof(notice), " Not locked: %s ", reason);
	notice_until = mono_us() + NOTICE_TIME * 1000000;
}

static void forget_secret(void)
{
	explicit_bzero(secret, sizeof(secret));
	secret_len = 0;
}

static void check_secret(void)
{
	const char *const argv[] = { checker, login, "nonull", NULL };
	int result;

	secret[secret_len] = '\0';
	result = run_helper(argv, secret, (size_t)secret_len + 1, NULL, 0);
	forget_secret();
	if (result == 0) {
		quit = 1;
		return;
	}
	failed_at[failed++ % MAX_FAILED] = time(NULL);
	lock_error = result == WRONG_PASSWORD ? "Wrong password" :
		     "Cannot check the password";
	retry_at = mono_us() + (int64_t)1000000 *
		   cooldown[failed < ARRAY_LEN(cooldown) ? failed - 1 :
			    ARRAY_LEN(cooldown) - 1];
	prompt_until = retry_at + PROMPT_TIME * 1000000;
}

/* Tell about the failed attempts, once the terminal is back to normal. */
static void report_failed(void)
{
	unsigned i = failed > MAX_FAILED ? failed - MAX_FAILED : 0;

	if (!failed) {
		puts("dcsaver: no failed attempts to unlock");
		return;
	}
	printf("dcsaver: %u failed attempt%s to unlock%s\n", failed,
	       failed == 1 ? "" : "s", i ? ", the latest:" : ":");
	for (; i < failed; i++) {
		char when[32] = "?";
		struct tm tm;

		if (localtime_r(&failed_at[i % MAX_FAILED], &tm))
			strftime(when, sizeof(when), "%a %d %b  %H:%M:%S", &tm);
		printf("  %s\n", when);
	}
}

static void type_secret(const char *b, ssize_t n)
{
	int64_t now = mono_us();
	int visible = now < prompt_until;

	if (now < retry_at)
		return;
	notice_until = 0;
	prompt_until = now + PROMPT_TIME * 1000000;
	if (*b == '\033') { /* Esc, or a key that has no character */
		if (n == 1)
			forget_secret();
		return;
	}
	if (!visible && n == 1 && (*b == ' ' || *b == '\r'))
		return; /* only wakes it up */
	for (; n > 0; b++, n--) {
		if (*b == '\r' || *b == '\n') {
			if (secret_len)
				check_secret();
			return; /* and ignore what was typed ahead */
		} else if (*b == 0x7f || *b == '\b') {
			while (secret_len && (secret[--secret_len] & 0xc0) == 0x80)
				;
		} else if (*b == 'U' - 64 || *b == 'C' - 64) {
			forget_secret();
		} else if ((unsigned char)*b >= ' ' &&
			   secret_len < (int)sizeof(secret) - 1) {
			secret[secret_len++] = *b;
		}
	}
}

/* Write a message over the theme near the bottom. */
static void draw_message(const char *s, int len)
{
	uint32_t *c = back + (rows - 1 - (rows > 6)) * cols +
		      clamp((cols - len) / 2, 0, cols);

	for (int i = 0; i < len && i < cols; i++)
		c[i] = s[i] == ' ' ? BLANK : CELL(s[i], canon[INFO_COLOR], 0);
}

/* The prompt is there while it is needed. */
static void draw_prompt(void)
{
	char line[64];
	int len, x, stars = 0;
	int64_t now = mono_us();

	if (now < notice_until)
		draw_message(notice, (int)strlen(notice));
	if (!prompt_until)
		return;
	if (now >= prompt_until) {
		prompt_until = 0;
		forget_secret();
		return;
	}
	for (int i = 0; i < secret_len; i++)
		stars += (secret[i] & 0xc0) != 0x80;
	if (now < retry_at)
		len = snprintf(line, sizeof(line), " %s, wait %d s ", lock_error,
			       (int)((retry_at - now + 999999) / 1000000));
	else
		len = snprintf(line, sizeof(line), " Password: %.*s ", stars,
			       "********************************");
	/* if it is too long, the end matters more */
	x = len > cols ? len - cols : 0;
	draw_message(line + x, len - x);
}

/* ----------------------------------------------------------------- themes */

/*
 * A theme sets up its palette and state in init() and draws one frame in
 * step(): pixels on the cleared canvas, then compose(), then characters with
 * overlay(). To stay light, as few cells as possible should change per frame.
 */

/* A wave like a sine, from -256 to 256; 1024 is the whole circle. */
static int wave(int a)
{
	int x = a & 511, v = x * (512 - x) / 256;
	return a & 512 ? -v : v;
}

/* Set a pixel, if it is on the canvas. */
static inline void plot(int x, int y, int color)
{
	if ((unsigned)x < (unsigned)cols && (unsigned)y < (unsigned)height)
		canvas[y * cols + x] = color;
}

/* Like compose(), but without colors everything around the text becomes dots,
 * because it could not be told from the letters. */
static void compose_scene(void)
{
	if (color_mode != C_NONE) {
		compose();
		return;
	}
	for (int y = 0; y < height; y++)
		for (int x = 0; x < cols; x++) {
			uint8_t *c = &canvas[y * cols + x];
			layer2[y * cols + x] = *c && !on_text(x, y);
			if (!on_text(x, y))
				*c = 0;
		}
	compose();
	for (int y = 0; y < rows; y++)
		for (int x = 0; x < cols; x++)
			if (layer2[y * 2 * cols + x] | layer2[(y * 2 + 1) * cols + x])
				overlay(x, y, '.', INFO_COLOR);
}

/* Stars in the empty cells of the uppermost rows. They twinkle now and then,
 * between two colors. */
static void night_sky(int nrows, int color)
{
	for (int i = 0; i < cols * nrows / 50; i++) {
		uint32_t h = hash(i + 77);
		int bright = (tick + h % 256) / (unsigned)(fps * 4) % 5 == 0;
		overlay(h % cols, (h >> 12) % nrows, '.', color + bright);
	}
}

/* --- drift: bounces around and changes color at every edge --- */

#define HUES  96

static struct { int dx, dy, shift, flash; } drift;

static void drift_init(void)
{
	for (int i = 0; i < HUES; i++) {
		/* six sides of the color wheel: one channel full, one low */
		static const uint8_t order[6][3] = {
			{ 2, 1, 0 }, { 3, 2, 0 }, { 0, 2, 1 },
			{ 0, 3, 2 }, { 1, 0, 2 }, { 2, 0, 3 },
		};
		int h = i * 6 * 256 / HUES, up = 70 + (h & 255) * 185 / 255;
		int v[4] = { 70, up, 255, 325 - up };
		const uint8_t *o = order[h >> 8];
		palette[1 + i] = RGB(v[o[0]], v[o[1]], v[o[2]]);
		if (colors) {
			static const uint8_t around[6] = {
				DK_S1, DK_S2, DK_S5, DK_S6, DK_S4, DK_S3
			};
			int k = i * 6 / HUES;
			palette[1 + i] = blend(dye(around[k], palette[0]),
					       dye(around[(k + 1) % 6], palette[0]),
					       i % (HUES / 6), HUES / 6);
		}
	}
	palette[1 + HUES] = dye(DK_BRIGHT, RGB(255, 255, 255));
	palette[INFO_COLOR] = dye(DK_DIM, RGB(150, 150, 150));
	move_text();
	drift.dx = rnd(2) ? 1 : -1;
	drift.dy = rnd(2) ? 1 : -1;
	drift.shift = rnd(HUES);
	drift.flash = 0;
	/* blocks share the background of the empty cells around the letters,
	 * which saves a third of the data when all edges move */
	full_blocks = utf8;
}

/* Advance along one axis; returns 1 on a bounce. */
static int bounce(int *pos, int *dir, int max, int step)
{
	if (max <= 0)
		return 0;
	*pos += *dir * step;
	if (*pos > 0 && *pos < max)
		return 0;
	*pos = clamp(*pos, 0, max);
	*dir = *pos ? -1 : 1;
	return 1;
}

static void drift_step(void)
{
	/* Plain characters can only move by whole rows, two pixels. The large
	 * letters must do the same then, or the line below them lags behind. */
	int step = small_text || info_shown ? 2 : 1, hits;

	hits = bounce(&box_x, &drift.dx, cols - box_w, 1);
	if (tick % step == 0)
		hits += bounce(&box_y, &drift.dy, height - box_h, step);
	place_text(box_x, box_y);
	if (hits)
		drift.shift = (drift.shift + HUES / 5) % HUES;
	if (hits == 2)
		drift.flash = fps * 2; /* right into the corner */
	else if (drift.flash)
		drift.flash--;

	/* The colors stay put on the screen while the text moves over them, so
	 * only the edges of the letters have to be redrawn. */
	FOR_TEXT(x, y, p) {
		int hue = (text_x + x + text_y + y) * (HUES / 6) /
			  (cols + height) * 2;
		canvas[p] = drift.flash ? 1 + HUES :
					  1 + (hue + drift.shift) % HUES;
	}
	compose();
}

/* --- matrix: falling characters uncover the text --- */

#define RAIN_LEVELS  4
#define GLOW_LEVELS  6
enum { RAIN = 1, RAIN_HEAD = RAIN + RAIN_LEVELS, GLOW };

static struct drop {
	int pos, speed; /* in 1/16 rows */
	int len;
	uint32_t seed;
} drops[MAX_COLS];

static void new_drop(struct drop *d, int wait)
{
	d->pos = -16 * (int)rnd(wait);
	d->speed = 6 + rnd(10);
	d->len = 5 + rnd(rows / 2 + 1);
	d->seed = rnd(UINT32_MAX);
}

static void matrix_init(void)
{
	gradient(RAIN, RAIN_LEVELS, RGB(0, 60, 15), RGB(0, 150, 45));
	palette[RAIN_HEAD] = RGB(190, 255, 200);
	gradient(GLOW, GLOW_LEVELS, RGB(0, 215, 70), RGB(215, 255, 215));
	palette[INFO_COLOR] = RGB(0, 175, 60);
	memset(layer, 0, cols * rows); /* glow of the text, per cell */
	center_text();
	for (int x = 0; x < cols; x++)
		new_drop(&drops[x], rows * 3);
}

static void matrix_step(void)
{
	if (time_to_move())
		move_text();
	if (time_to_move() || !tick)
		/* make sure that the rain reaches all of the text soon */
		for (int x = text_x; x < text_x + text_w; x++)
			if (drops[x].pos < 0 || drops[x].pos >> 4 > text_y / 2)
				new_drop(&drops[x], rows / 2 + 8);

	if (text_changed)
		/* do not wait for the rain */
		for (int y = 0; y < rows; y++)
			for (int x = 0; x < cols; x++)
				if (!layer[y * cols + x] &&
				    (on_text(x, y * 2) || on_text(x, y * 2 + 1)))
					layer[y * cols + x] = GLOW_LEVELS + 1;

	for (int x = 0; x < cols; x++) {
		struct drop *d = &drops[x];
		int old = d->pos >> 4, head;
		d->pos += d->speed;
		head = d->pos >> 4;
		if (head != old && head >= 0 && head < rows &&
		    (on_text(x, head * 2) || on_text(x, head * 2 + 1)))
			layer[head * cols + x] = GLOW_LEVELS + 1;
		if (head - d->len > rows)
			new_drop(d, rows * 3);
	}

	for (int y = 0; y < rows; y++) {
		for (int x = 0; x < cols; x++) {
			uint8_t *glow = &layer[y * cols + x];
			int u, l;
			if (!*glow)
				continue;
			u = on_text(x, y * 2);
			l = on_text(x, y * 2 + 1);
			/* fade to the lowest level, or out if the text left */
			if (*glow > 1 || !(u | l))
				--*glow;
			if (u && *glow)
				canvas[y * 2 * cols + x] = GLOW + *glow - 1;
			if (l && *glow)
				canvas[(y * 2 + 1) * cols + x] = GLOW + *glow - 1;
		}
	}
	compose();

	for (int x = 0; x < cols; x++) {
		static const char set[] =
			"0123456789ABCDEFGHJKLMNPRSTUVXYZ:=*+<>|-";
		const struct drop *d = &drops[x];
		int head = d->pos >> 4;
		for (int i = 0, y = head; i < d->len && y >= 0; i++, y--)
			if (y < rows)
				overlay(x, y, set[hash(d->seed + y) %
						  (sizeof(set) - 1)],
					i ? RAIN + RAIN_LEVELS - 1 -
					    i * RAIN_LEVELS / d->len : RAIN_HEAD);
	}
}

/* --- snow: gathers on the letters, and falls off when the text moves --- */

#define MAX_FLAKES  1200
#define ICE_LEVELS  12
enum { FLAKE = 1, PILE = FLAKE + 3, ICE };

static struct flake { int16_t x; uint8_t kind; int y; } flakes[MAX_FLAKES];
static int nflakes, falling;

static void new_flake(struct flake *f, int y)
{
	f->x = rnd(cols);
	f->y = y * 16;
	f->kind = rnd(3);
}

static void snow_init(void)
{
	palette[FLAKE]     = RGB(70, 80, 105); /* far */
	palette[FLAKE + 1] = RGB(140, 155, 185);
	palette[FLAKE + 2] = RGB(235, 242, 255); /* near */
	palette[PILE]      = RGB(235, 242, 255);
	text_gradient(ICE, ICE_LEVELS, RGB(135, 215, 255), RGB(0, 95, 215));
	palette[INFO_COLOR] = RGB(135, 175, 215);
	memset(layer, 0, cols * height); /* snow that has settled */
	center_text();
	falling = 0;
	nflakes = clamp(cols * height / 70, 4, MAX_FLAKES);
	for (int i = 0; i < nflakes; i++)
		new_flake(&flakes[i], rnd(height));
}

static int snow_solid(int x, int y)
{
	return y >= height || layer[y * cols + x] || on_text(x, y);
}

/* A flake reached (x,y), right above something solid. It stays there unless
 * the snow is deep already. Returns 1 if it rolls to a side and falls on. */
static int settle(int *x, int y)
{
	int depth = 0, side = *x + (rnd(2) ? 1 : -1);

	while (y + 1 + depth < height && layer[(y + 1 + depth) * cols + *x])
		depth++;
	if (depth < clamp(text_scale, 2, 4)) {
		layer[y * cols + *x] = 1;
		return 0;
	}
	if (side < 0 || side >= cols || snow_solid(side, y) ||
	    snow_solid(side, y + 1))
		return 0; /* melts */
	*x = side;
	return 1;
}

static void snow_step(void)
{
	static const uint8_t speed[3] = { 5, 8, 13 }; /* 1/16 pixels */

	if (time_to_move())
		move_text();
	if (time_to_move() || text_changed) {
		FOR_TEXT(x, y, p)
			layer[p] = 0;
		falling = height;
	}

	/* The snow that lay on the old text comes down. */
	if (falling) {
		falling--;
		for (int y = height - 2; y >= 0; y--)
			for (int x = 0; x < cols; x++)
				if (layer[y * cols + x] && !snow_solid(x, y + 1)) {
					layer[y * cols + x] = 0;
					layer[(y + 1) * cols + x] = 1;
				}
	}

	/* The ground thaws slowly. */
	if (tick % 2 == 0) {
		int x = rnd(cols), y = height - 1;
		while (y > 0 && layer[(y - 1) * cols + x])
			y--;
		layer[y * cols + x] = 0;
	}

	for (int i = 0; i < nflakes; i++) {
		struct flake *f = &flakes[i];
		int y = f->y >> 4, ny, nx = f->x;

		f->y += speed[f->kind];
		ny = f->y >> 4;
		if (ny != y && !rnd(4))
			nx = clamp(nx + (rnd(2) ? 1 : -1), 0, cols - 1);
		if (f->kind == 0) { /* far away, passes behind everything */
			f->x = nx;
			if (ny >= height)
				new_flake(f, 0);
			else
				canvas[ny * cols + nx] = FLAKE;
			continue;
		}
		if (snow_solid(nx, ny))
			nx = f->x;
		if (ny != y && snow_solid(nx, ny)) {
			if (snow_solid(nx, y) || !settle(&nx, y)) {
				new_flake(f, 0);
				continue;
			}
			ny = y;
			f->y = y * 16 + 15;
		}
		f->x = nx;
		canvas[ny * cols + nx] = FLAKE + f->kind;
	}

	for (int i = 0; i < cols * height; i++) {
		if (layer[i])
			canvas[i] = PILE;
		else if (i + 8 < cols * height && empty8(layer + i + 1))
			i += 8;
	}
	FOR_TEXT(x, y, p)
		canvas[p] = ICE + y * ICE_LEVELS / text_h;
	compose();
}

/* --- fire: the letters burn --- */

#define HEAT_MAX    30
#define FIRE_LEVELS 7
#define COAL_LEVELS 8
enum { FLAME = 1, COAL = FLAME + FIRE_LEVELS };

static int ignite; /* frames until the text catches fire at its new place */

static void fire_init(void)
{
	gradient(FLAME, 4, RGB(70, 10, 0), RGB(205, 50, 0));
	gradient(FLAME + 3, 4, RGB(205, 50, 0), RGB(255, 160, 20));
	/* tmux and screen may have to do with 8 colors without telling so. They
	 * would turn a darker gold than this into red, as the flames are. */
	text_gradient(COAL, COAL_LEVELS, RGB(255, 250, 200), RGB(255, 238, 80));
	palette[INFO_COLOR] = RGB(215, 135, 60);
	memset(layer, 0, cols * height); /* heat */
	center_text();
	ignite = 0;
}

static void fire_step(void)
{
	/* Large letters get coarser flames, q*q pixels, which take much less
	 * data. Flames cool down over about `reach` of them. */
	int q = text_scale < 3 ? 1 : 2, w = (cols + q - 1) / q, h = height / q;
	int reach = clamp(text_scale * 5, 8, 20) / q, cool = HEAT_MAX * 32 / reach;
	int x0 = 0, x1 = w, y0 = 0, y1 = h;

	if (time_to_move()) {
		move_text();
		ignite = fps * 2;
	}
	if (ignite) {
		ignite--; /* the old fire can be anywhere, so update it all */
	} else {
		x0 = clamp(text_x / q - reach, 0, w);
		x1 = clamp((text_x + text_w) / q + reach, 0, w);
		y0 = clamp(text_y / q - reach * 2, 0, h);
		y1 = (text_y + text_h) / q;
		FOR_TEXT(x, y, p)
			layer[(text_y + y) / q * w + (text_x + x) / q] = HEAT_MAX;
	}

	for (int y = y0; y < y1; y++) {
		for (int x = x0; x < x1; x++) {
			uint32_t r = rnd(1u << 16);
			int sx = x + (int)(r % 3) - 1, heat = 0;
			if (y + 1 < h && sx >= 0 && sx < w)
				heat = layer[(y + 1) * w + sx];
			/* cool by 0 to 2 times the average, at random */
			heat -= (cool * (int)(r >> 8) / 128 +
				 (int)(r >> 3 & 31)) / 32;
			layer[y * w + x] = heat < 0 ? 0 : heat;
			if (heat <= 2)
				continue;
			heat = heat * FIRE_LEVELS / (HEAT_MAX + 1);
			/* only smolder between the letters, to keep them legible */
			if (heat > 1 && y * q >= text_y && !ignite)
				heat = 1;
			for (int i = y * q; i < (y + 1) * q; i++)
				for (int k = x * q; k < (x + 1) * q && k < cols; k++)
					canvas[i * cols + k] = FLAME + heat;
		}
	}
	if (!ignite)
		FOR_TEXT(x, y, p)
			canvas[p] = COAL + y * COAL_LEVELS / text_h;
	compose();
}

/* --- stars: a flight through space --- */

#define STAR_LEVELS  6
#define MAX_STARS    200
#define DEPTH        1024
#define GLINT        5
#define HULL_LEVELS  8
enum { STAR = 1, HULL = STAR + STAR_LEVELS, SHINE = HULL + HULL_LEVELS };

static struct star { int x, y, z; } stars[MAX_STARS];
static int nstars;

static void new_star(struct star *s, int z)
{
	s->x = ((int)rnd(2 * DEPTH) - DEPTH) * cols;
	s->y = ((int)rnd(2 * DEPTH) - DEPTH) * rows;
	s->z = z;
}

static void stars_init(void)
{
	gradient(STAR, STAR_LEVELS, dye(DK_LINE, RGB(80, 80, 105)),
		 dye(DK_BRIGHT, RGB(255, 255, 255)));
	text_gradient(HULL, HULL_LEVELS, dye(DK_ACCENT2, RGB(175, 140, 255)),
		      dye(DK_ACCENT, RGB(60, 120, 255)));
	gradient(SHINE, GLINT, dye(DK_ACCENT, RGB(150, 170, 255)),
		 dye(DK_BRIGHT, RGB(255, 255, 255)));
	palette[INFO_COLOR] = dye(DK_DIM, RGB(135, 135, 215));
	center_text();
	nstars = clamp(cols * rows / 32, 8, MAX_STARS);
	for (int i = 0; i < nstars; i++)
		new_star(&stars[i], 1 + rnd(DEPTH));
}

/* A diagonal highlight glides over the text every few seconds. Returns its
 * strength at a pixel of the text, 0..GLINT. */
static int glint(int x, int y)
{
	int pos = (int)(tick % (unsigned)(fps * 9)) * 2 * text_scale - text_h;
	int d = abs(x - y - pos) / (text_scale + 1);
	return d < GLINT ? GLINT - d : 0;
}

static void stars_step(void)
{
	if (time_to_move())
		move_text();
	FOR_TEXT(x, y, p) {
		int g = glint(x, y);
		canvas[p] = g ? SHINE + g - 1 : HULL + y * HULL_LEVELS / text_h;
	}
	compose();
	for (int i = 0; i < nstars; i++) {
		struct star *s = &stars[i];
		int x, y, level;
		s->z -= 10;
		if (s->z <= 0)
			new_star(s, DEPTH);
		x = cols / 2 + s->x / s->z / 2;
		y = rows / 2 + s->y / s->z / 2;
		if (x < 0 || x >= cols || y < 0 || y >= rows) {
			new_star(s, DEPTH);
			continue;
		}
		level = clamp((DEPTH - s->z) * 9 / DEPTH, 0, STAR_LEVELS - 1);
		overlay(x, y, level < 3 ? '.' : level < 5 ? '+' : '*',
			STAR + level);
	}
}

/* --- life: Conway's game of life grows out of the text --- */

#define AGES  7
enum { CELLS = 1, GHOST = CELLS + AGES, SEED };

static int life_frame;

static void life_init(void)
{
	struct rgb young = dye(DK_BRIGHT, RGB(190, 255, 235));
	struct rgb grown = dye(DK_ACCENT, RGB(0, 200, 190)), old = RGB(85, 45, 150);

	if (colors)
		old = blend(dye(DK_ACCENT2, old), RGB(0, 0, 0), 1, 2);
	gradient(CELLS, 3, young, grown);
	gradient(CELLS + 2, AGES - 2, grown, old);
	/* a clock has to be legible all the time */
	palette[GHOST] = only_clock ? dye(DK_DIM, RGB(95, 95, 115)) :
				      dye(DK_LINE, RGB(50, 50, 62));
	palette[SEED] = young;
	palette[INFO_COLOR] = dye(DK_DIM, RGB(120, 140, 140));
	center_text();
	life_frame = 0;
}

/* Compute one generation in layer[], where a cell holds its age. The world
 * wraps around at the edges. Returns the number of births and deaths. */
static int life_next(void)
{
	int changed = 0;

	for (int y = 0; y < height; y++) {
		const uint8_t *a = layer + (y ? y - 1 : height - 1) * cols;
		const uint8_t *b = layer + y * cols;
		const uint8_t *c = layer + (y + 1 < height ? y + 1 : 0) * cols;
		/* the living in the columns to the left, here and to the right */
		int left, here = !!a[cols - 1] + !!b[cols - 1] + !!c[cols - 1];
		int right = !!a[0] + !!b[0] + !!c[0];
		for (int x = 0; x < cols; x++) {
			int r = x + 1 < cols ? x + 1 : 0, age = b[x], n;
			left = here;
			here = right;
			right = !!a[r] + !!b[r] + !!c[r];
			if (!(left | here | right) && x + 8 < cols &&
			    empty8(a + x + 1) && empty8(b + x + 1) &&
			    empty8(c + x + 1)) {
				memset(layer2 + y * cols + x, 0, 8);
				x += 7;
				continue;
			}
			n = left + here + right - !!age;
			if (n == 3 || (n == 2 && age))
				age = age < AGES ? age + 1 : AGES;
			else
				age = 0;
			changed += !age != !b[x];
			layer2[y * cols + x] = age;
		}
	}
	memcpy(layer, layer2, cols * height);
	return changed;
}

static void life_step(void)
{
	int show = fps * 5, run = fps * 35;

	if (life_frame == 0 && tick)
		move_text();
	if (life_frame == show) {
		memset(layer, 0, cols * height);
		FOR_TEXT(x, y, p)
			layer[p] = 1;
	}
	if (life_frame++ < show) {
		FOR_TEXT(x, y, p)
			canvas[p] = SEED;
	} else {
		int changed = life_next();
		FOR_TEXT(x, y, p)
			canvas[p] = GHOST;
		for (int i = 0; i < cols * height; i++)
			if (layer[i])
				canvas[i] = CELLS + layer[i] - 1;
		if (!changed || life_frame >= show + run)
			life_frame = 0;
	}
	compose();
}

/* --- storm: rain and lightning --- */

#define MAX_RAIN      150
#define STEEL_LEVELS  6
#define FLASH         10 /* frames from the lightning until it is dark again */
enum { DRIZZLE = 1, SHOWER, SPLASH, STEEL, LIT = STEEL + STEEL_LEVELS,
       BOLT = LIT + FLASH };

static struct { int x, y, speed; } raindrops[MAX_RAIN]; /* y in 1/16 rows */
static int nraindrops, flash, next_flash;
static struct { int from, to; int16_t x[MAX_ROWS * 2]; } bolts[2];

static void new_raindrop(int i, int above)
{
	raindrops[i].x = rnd(cols);
	raindrops[i].y = -16 * (int)rnd(above);
	raindrops[i].speed = 12 + rnd(18);
}

static void storm_init(void)
{
	palette[DRIZZLE] = RGB(60, 75, 105); /* far */
	palette[SHOWER]  = RGB(110, 140, 185); /* near */
	palette[SPLASH]  = RGB(150, 180, 215);
	text_gradient(STEEL, STEEL_LEVELS, RGB(150, 170, 205), RGB(65, 90, 145));
	gradient(LIT, FLASH, RGB(115, 135, 180), RGB(255, 255, 245));
	gradient(BOLT, 4, RGB(90, 85, 150), RGB(250, 245, 255));
	palette[INFO_COLOR] = RGB(125, 145, 180);
	center_text();
	nraindrops = clamp(cols * rows / 26, 4, MAX_RAIN);
	for (int i = 0; i < nraindrops; i++)
		new_raindrop(i, rows * 2);
	flash = 0;
	next_flash = fps * 3;
}

/* A jagged path from the sky to the text or the ground, and a branch of it. */
static void new_bolt(void)
{
	int x = rnd(cols), dir = rnd(2) ? 1 : -1, y;

	for (y = 0; y < height && !on_text(x, y); y++) {
		bolts[0].x[y] = x;
		if (!rnd(4))
			dir = -dir;
		x = clamp(x + dir * (int)rnd(3), 0, cols - 1);
	}
	bolts[0].from = 0;
	bolts[0].to = y;

	bolts[1].from = y / 4 + rnd(y / 3 + 1);
	bolts[1].to = clamp(bolts[1].from + height / 4, 0, y);
	x = y ? bolts[0].x[clamp(bolts[1].from, 0, y - 1)] : 0;
	dir = rnd(2) ? 1 : -1;
	for (y = bolts[1].from; y < bolts[1].to; y++) {
		bolts[1].x[y] = x;
		x = clamp(x + dir * (int)rnd(4), 0, cols - 1);
	}
}

static void draw_bolt(int i, int color)
{
	for (int y = bolts[i].from; y < bolts[i].to; y++) {
		int x = bolts[i].x[y];
		int old = y > bolts[i].from ? bolts[i].x[y - 1] : x;
		int step = x < old ? 1 : -1;
		canvas[y * cols + x] = color;
		while (abs(x - old) > 1) {
			x += step;
			canvas[y * cols + x] = color;
		}
	}
}

static void storm_step(void)
{
	if (time_to_move())
		move_text();
	if (flash) {
		flash--;
	} else if (!next_flash--) {
		/* far apart, and it fades slowly: nothing here flickers */
		flash = FLASH;
		next_flash = fps * (6 + (int)rnd(14));
		new_bolt();
	}
	if (flash > FLASH - 4) {
		draw_bolt(0, BOLT + flash - (FLASH - 3));
		if (flash > FLASH - 2)
			draw_bolt(1, BOLT + 1);
	}
	FOR_TEXT(x, y, p)
		canvas[p] = flash ? LIT + flash - 1 :
				    STEEL + y * STEEL_LEVELS / text_h;
	compose();

	for (int i = 0; i < nraindrops; i++) {
		int x = raindrops[i].x, y = raindrops[i].y >> 4, end;
		int near = raindrops[i].speed >= 20;

		raindrops[i].y += raindrops[i].speed;
		end = raindrops[i].y >> 4;
		/* near drops hit the letters, the others pass behind them */
		while (y < end && y + 1 < rows &&
		       !(near && y + 1 >= 0 && (on_text(x, y * 2 + 2) ||
						on_text(x, y * 2 + 3))))
			y++;
		if (y < end) {
			if (near && y >= 0)
				overlay(x, y, '.', SPLASH);
			new_raindrop(i, rows / 2 + 1);
		} else if (y >= 0) {
			overlay(x, y, near ? '|' : '\'', near ? SHOWER : DRIZZLE);
		}
	}
}

/* --- aquarium: fish swim behind the letters --- */

#define MAX_FISH      40
#define MAX_BUBBLES   40
#define WATER_LEVELS  8
#define FISH_COLORS   5
enum { WATER = 1, SCALES = WATER + WATER_LEVELS, BUBBLE = SCALES + FISH_COLORS,
       WEED, WEED_TIP };

static const char *const fish_shapes[][2] = { /* to the right, to the left */
	{ "><>", "<><" }, { "><('>", "<')><" }, { "><(((o>", "<o)))><" },
};
static struct { int x, y, speed, shape, color; } fish[MAX_FISH]; /* x: 1/16 */
static struct { int x, y, speed; } bubbles[MAX_BUBBLES]; /* y in 1/16 rows */
static int nfish, nbubbles;

static void new_fish(int i)
{
	int len;

	fish[i].shape = rnd(ARRAY_LEN(fish_shapes));
	fish[i].color = SCALES + rnd(FISH_COLORS);
	fish[i].speed = 2 + rnd(6);
	fish[i].y = rnd(rows > 4 ? rows - 2 : rows);
	len = (int)strlen(fish_shapes[fish[i].shape][0]);
	fish[i].x = -len * 16;
	if (rnd(2)) {
		fish[i].speed = -fish[i].speed;
		fish[i].x = cols * 16;
	}
}

/* Bubbles come from the mouths of the fish, or from the ground. */
static void new_bubble(int i)
{
	int f = rnd(nfish * 2);

	bubbles[i].x = rnd(cols);
	bubbles[i].y = rows * 16 + rnd(rows * 16);
	bubbles[i].speed = 5 + rnd(6);
	if (f < nfish && fish[f].x >= 0 && fish[f].x >> 4 < cols) {
		bubbles[i].x = fish[f].x >> 4;
		bubbles[i].y = fish[f].y * 16;
	}
}

static void aquarium_init(void)
{
	text_gradient(WATER, WATER_LEVELS, RGB(150, 240, 255), RGB(0, 110, 200));
	palette[SCALES]     = RGB(255, 140, 40);
	palette[SCALES + 1] = RGB(255, 215, 70);
	palette[SCALES + 2] = RGB(255, 95, 115);
	palette[SCALES + 3] = RGB(195, 130, 255);
	palette[SCALES + 4] = RGB(205, 215, 225);
	palette[BUBBLE]     = RGB(95, 170, 205);
	palette[WEED]       = RGB(0, 110, 60);
	palette[WEED_TIP]   = RGB(60, 175, 80);
	palette[INFO_COLOR] = RGB(90, 175, 205);
	center_text();
	nfish = clamp(cols * rows / 160, 2, MAX_FISH);
	nbubbles = clamp(cols * rows / 200, 2, MAX_BUBBLES);
	for (int i = 0; i < nfish; i++) {
		new_fish(i);
		fish[i].x = rnd(cols) * 16;
	}
	for (int i = 0; i < nbubbles; i++)
		new_bubble(i);
}

static void aquarium_step(void)
{
	if (time_to_move())
		move_text();
	FOR_TEXT(x, y, p)
		canvas[p] = WATER + y * WATER_LEVELS / text_h;
	compose();

	/* Each plant sways in its own time. */
	for (int x = 0; x < cols; x++) {
		uint32_t h = hash(x + 1);
		int len = 2 + (int)(h >> 8) % (rows / 4 + 1);
		int sway = (tick + (h >> 16) % 64) / (unsigned)(fps * 2);
		if (h % 7 || len >= rows)
			continue;
		for (int i = 0; i < len; i++)
			overlay(x, rows - 1 - i, (i + sway) & 1 ? '(' : ')',
				i < len - 1 ? WEED : WEED_TIP);
	}
	for (int i = 0; i < nfish; i++) {
		const char *c = fish_shapes[fish[i].shape][fish[i].speed < 0];
		int x, len = (int)strlen(c);

		fish[i].x += fish[i].speed;
		x = fish[i].x >> 4;
		if (fish[i].speed < 0 ? x < -len : x >= cols) {
			new_fish(i);
			continue;
		}
		for (int k = 0; k < len; k++)
			if (x + k >= 0 && x + k < cols)
				overlay(x + k, fish[i].y, c[k], fish[i].color);
	}
	for (int i = 0; i < nbubbles; i++) {
		int old = bubbles[i].y >> 4, y;

		bubbles[i].y -= bubbles[i].speed;
		y = bubbles[i].y >> 4;
		if (y < 0) {
			new_bubble(i);
			continue;
		}
		if (y != old && !rnd(3))
			bubbles[i].x = clamp(bubbles[i].x + (rnd(2) ? 1 : -1), 0,
					     cols - 1);
		if (y < rows) /* they grow on the way up */
			overlay(bubbles[i].x, y, y > rows * 2 / 3 ? '.' :
				y > rows / 4 ? 'o' : 'O', BUBBLE);
	}
}

/* --- aurora: northern lights --- */

#define CURTAIN_STEPS  6 /* colors from the lower edge to the top */
#define CURTAIN_GLOW   5 /* degrees of brightness */
#define FROST_LEVELS   6
enum { NIGHT_STAR = 1, CURTAIN = NIGHT_STAR + 2,
       FROST = CURTAIN + CURTAIN_STEPS * CURTAIN_GLOW };

static uint8_t curtain[CURTAIN_GLOW][CURTAIN_STEPS]; /* palette indexes */
static int aurora_start; /* so that it is not the same every time */

static void aurora_init(void)
{
	static const struct rgb tints[CURTAIN_STEPS] = {
		{ 95, 215, 135 }, { 35, 185, 110 }, { 20, 145, 115 },
		{ 35, 105, 130 }, { 70, 65, 130 },  { 60, 35, 90 },
	};

	/* Dark blends would all turn into gray with fewer colors, so these are
	 * colors that exist there, for dim, medium and bright light. */
	static const struct rgb few[2][3][CURTAIN_STEPS] = { {
		{ { 0, 95, 0 }, { 0, 95, 0 }, { 0, 95, 95 },
		  { 0, 0, 95 }, { 0, 0, 95 }, { 0, 0, 95 } },
		{ { 0, 135, 95 }, { 0, 95, 0 }, { 0, 95, 95 },
		  { 0, 95, 95 }, { 0, 0, 95 }, { 95, 0, 95 } },
		{ { 0, 175, 95 }, { 0, 135, 95 }, { 0, 135, 95 },
		  { 0, 95, 135 }, { 95, 0, 135 }, { 95, 0, 95 } },
	}, {
		{ { 0, 0, 170 }, { 0, 0, 170 }, { 0, 0, 0 },
		  { 0, 0, 0 }, { 0, 0, 0 }, { 0, 0, 0 } },
		{ { 0, 170, 0 }, { 0, 170, 0 }, { 0, 0, 170 },
		  { 0, 0, 170 }, { 0, 0, 170 }, { 0, 0, 0 } },
		{ { 0, 170, 0 }, { 0, 170, 0 }, { 0, 170, 170 },
		  { 0, 0, 170 }, { 0, 0, 170 }, { 170, 0, 170 } },
	} };

	palette[NIGHT_STAR]     = RGB(75, 80, 100);
	palette[NIGHT_STAR + 1] = RGB(170, 175, 195);
	for (int g = 0; g < CURTAIN_GLOW; g++)
		for (int i = 0; i < CURTAIN_STEPS; i++) {
			struct rgb c = tints[i];
			int f = g + 1, of = CURTAIN_GLOW + 1;
			int n = CURTAIN + g * CURTAIN_STEPS + i;
			c = RGB(c.r * f / of, c.g * f / of, c.b * f / of);
			if (color_mode == C_256 || color_mode == C_16)
				c = few[color_mode == C_16][(g + 1) / 2][i];
			palette[n] = c;
			curtain[g][i] = c.r | c.g | c.b ? n : 0;
		}
	/* nearly white, so that it stays white if tmux has only 8 colors */
	gradient(FROST, FROST_LEVELS, RGB(255, 255, 255),
		 color_mode == C_16 ? RGB(255, 255, 255) : RGB(200, 228, 232));
	palette[INFO_COLOR] = RGB(150, 190, 185);
	center_text();
	aurora_start = rnd(1 << 14);
}

static void aurora_step(void)
{
	int t = tick + aurora_start;

	if (time_to_move())
		move_text();
	for (int x = 0; x < cols; x++) {
		int a = x * 1024 / cols, b = x * 1024 / (cols + 40);
		/* the lower edge, the height and the brightness of the light */
		int edge = height * 46 / 100 +
			   wave(a + t * 2) * height / 10 / 256 +
			   wave(b * 3 - t * 3) * height / 24 / 256;
		int len = height * 34 / 100 +
			  wave(b * 2 + t * 2 + 300) * height / 10 / 256 +
			  (int)(hash(x / 2) % (height / 10 + 1));
		int glow = 300 + wave(a * 2 - t * 3) + wave(b * 5 + t * 4) / 2;

		glow = glow < 0 ? -1 : glow * CURTAIN_GLOW / 685;
		if (glow < 0 || len < 1)
			continue;
		for (int i = 0; i < len && i <= edge; i++) {
			canvas[(edge - i) * cols + x] =
				curtain[glow][i * CURTAIN_STEPS / len];
		}
	}
	if (color_mode == C_NONE) /* could not be told from the letters */
		memset(canvas, 0, cols * height);
	FOR_TEXT(x, y, p)
		canvas[p] = FROST + y * FROST_LEVELS / text_h;
	compose();
	night_sky(rows, NIGHT_STAR);
}

/* --- pond: koi and water lilies, seen from above --- */

#define MAX_KOI      12
#define KOI_LENGTH   8
#define MAX_PADS     14
#define MAX_RINGS    6
#define RING_LEVELS  4
#define JADE_LEVELS  6
enum { JADE = 1, RING = JADE + JADE_LEVELS, KOI_ORANGE = RING + RING_LEVELS,
       KOI_WHITE, KOI_GOLD, KOI_TAIL, PAD, PAD_RIM, PETAL };

/* The body of a koi is the path that its head took, so it bends by itself. */
static struct koi {
	int x, y, speed; /* in 1/256 pixels */
	int angle, turn; /* 1024 is the whole circle */
	const char *coat;
	int16_t path[KOI_LENGTH][2];
} koi[MAX_KOI];
static struct { int x, y, r, notch, flower, phase; } pads[MAX_PADS];
static struct { int x, y, age, end; } rings[MAX_RINGS];
static int nkoi, npads, next_ring;

static void pond_init(void)
{
	static const char *const coats[] = { "OWOOWOTT", "WOWWOWTT", "GGGGGGTT",
					     "OOOWOOTT", "WWOOWWTT" };

	text_gradient(JADE, JADE_LEVELS, RGB(225, 250, 235), RGB(90, 185, 165));
	palette[RING]       = RGB(0, 60, 80);
	palette[RING + 1]   = RGB(0, 90, 115);
	palette[RING + 2]   = RGB(0, 130, 160);
	palette[RING + 3]   = RGB(90, 175, 200);
	palette[KOI_ORANGE] = RGB(255, 110, 35);
	palette[KOI_WHITE]  = RGB(245, 235, 225);
	palette[KOI_GOLD]   = RGB(255, 200, 70);
	palette[KOI_TAIL]   = RGB(175, 95, 60);
	palette[PAD]        = RGB(15, 105, 40);
	palette[PAD_RIM]    = RGB(45, 150, 45);
	palette[PETAL]      = RGB(255, 165, 200);
	palette[INFO_COLOR] = RGB(105, 170, 160);
	center_text();

	nkoi = clamp(cols * rows / 380, 2, MAX_KOI);
	for (int i = 0; i < nkoi; i++) {
		struct koi *k = &koi[i];
		k->x = rnd(cols) * 256;
		k->y = rnd(height) * 256;
		k->speed = 45 + rnd(50);
		k->angle = rnd(1024);
		k->turn = 0;
		k->coat = coats[rnd(ARRAY_LEN(coats))];
		for (int s = 0; s < KOI_LENGTH; s++) {
			k->path[s][0] = k->x >> 8;
			k->path[s][1] = k->y >> 8;
		}
	}
	npads = clamp(cols * rows / 420, 1, MAX_PADS);
	for (int i = 0; i < npads; i++) {
		pads[i].r = 2 + rnd(clamp(height / 14, 1, 4));
		for (int try = 0, free = 0; try < 20 && !free; try++) {
			pads[i].x = rnd(cols);
			pads[i].y = rnd(height);
			free = 1;
			for (int k = 0; k < i; k++) {
				int dx = pads[i].x - pads[k].x;
				int dy = pads[i].y - pads[k].y;
				int d = pads[i].r + pads[k].r + 4;
				free &= dx * dx + dy * dy > d * d;
			}
		}
		pads[i].notch = rnd(4);
		pads[i].flower = !rnd(3);
		pads[i].phase = rnd(1024);
	}
	memset(rings, 0, sizeof(rings));
	next_ring = fps;
}

static void swim(struct koi *k)
{
	int x = k->x >> 8, y = k->y >> 8, margin = 5;

	if (x < margin || x >= cols - margin || y < margin ||
	    y >= height - margin) {
		/* turn to the side on which the middle of the pond is */
		int side = wave(k->angle + 256) * (height / 2 - y) -
			   wave(k->angle) * (cols / 2 - x);
		k->turn = side > 0 ? 14 : -14;
	} else if (!rnd(fps * 2)) {
		k->turn = (int)rnd(15) - 7;
	}
	k->angle = (k->angle + k->turn) & 1023;
	k->x += wave(k->angle + 256) * k->speed / 256;
	k->y += wave(k->angle) * k->speed / 256;
	x = k->x >> 8;
	y = k->y >> 8;
	if (x == k->path[0][0] && y == k->path[0][1])
		return;
	memmove(k->path[1], k->path[0], sizeof(k->path) - sizeof(k->path[0]));
	k->path[0][0] = x;
	k->path[0][1] = y;
}

static void draw_koi(const struct koi *k)
{
	for (int s = KOI_LENGTH - 1; s >= 0; s--) {
		int x = k->path[s][0], y = k->path[s][1];
		int next = s ? s - 1 : 1;
		int color = k->coat[s] == 'O' ? KOI_ORANGE :
			    k->coat[s] == 'W' ? KOI_WHITE :
			    k->coat[s] == 'G' ? KOI_GOLD : KOI_TAIL;
		plot(x, y, color);
		if (s < 1 || s > 4)
			continue;
		/* the middle of the body is two pixels wide */
		if (k->path[next][0] != x)
			plot(x, y + 1, color);
		else
			plot(x + 1, y, color);
	}
}

static void draw_ring(int cx, int cy, int r, int color)
{
	for (int x = r, y = 0, e = 1 - r; x >= y; y++) {
		for (int i = 0; i < 4; i++) {
			int sx = i & 1 ? 1 : -1, sy = i & 2 ? 1 : -1;
			plot(cx + sx * x, cy + sy * y, color);
			plot(cx + sx * y, cy + sy * x, color);
		}
		e += e < 0 ? 2 * y + 3 : 2 * (y - x--) + 5;
	}
}

static void draw_pad(int i)
{
	/* they rock a little, and a slow current takes all of them along */
	int r = pads[i].r, current = tick / (unsigned)(fps * 12);
	int cx = (pads[i].x + r + current) % (cols + 2 * r) - r +
		 wave(pads[i].phase + tick / 3) * 2 / 256;
	int cy = pads[i].y + wave(pads[i].phase * 3 + tick / 4) * 2 / 256;

	for (int y = -r; y <= r; y++) {
		for (int x = -r; x <= r; x++) {
			int d = x * x + y * y, a = x, b = y;
			if (d > r * r + r / 2)
				continue;
			/* the notch that every lily pad has */
			if (pads[i].notch & 1) {
				a = y;
				b = x;
			}
			if (pads[i].notch & 2)
				a = -a;
			if (a > 0 && abs(b) * 2 < a)
				continue;
			plot(cx + x, cy + y, d > (r - 1) * (r - 1) ? PAD_RIM : PAD);
		}
	}
	if (pads[i].flower) {
		plot(cx, cy, KOI_WHITE);
		plot(cx - 1, cy, PETAL);
		plot(cx + 1, cy, PETAL);
		plot(cx, cy - 1, PETAL);
	}
}

static void pond_step(void)
{
	if (time_to_move())
		move_text();
	if (!next_ring--) {
		next_ring = fps / 2 + rnd(fps * 2);
		for (int i = 0; i < MAX_RINGS; i++) {
			if (rings[i].end)
				continue;
			rings[i].x = rnd(cols);
			rings[i].y = rnd(height);
			rings[i].age = 0;
			rings[i].end = 18 + rnd(18);
			break;
		}
	}
	for (int i = 0; i < MAX_RINGS; i++) {
		int r = rings[i].age / 2, left = rings[i].end - rings[i].age;
		if (!rings[i].end)
			continue;
		draw_ring(rings[i].x, rings[i].y, r, RING +
			  clamp(left * RING_LEVELS / rings[i].end, 0,
				RING_LEVELS - 1));
		if (r > 4)
			draw_ring(rings[i].x, rings[i].y, r - 4, RING);
		if (++rings[i].age >= rings[i].end)
			rings[i].end = 0;
	}
	for (int i = 0; i < nkoi; i++) {
		swim(&koi[i]);
		draw_koi(&koi[i]);
	}
	for (int i = 0; i < npads; i++)
		draw_pad(i);
	FOR_TEXT(x, y, p)
		canvas[p] = JADE + y * JADE_LEVELS / text_h;
	compose_scene();
}

/* --- fireflies: a meadow in a summer night --- */

#define MAX_FLIES    50
#define LIGHT_LEVELS 4
#define DUSK_LEVELS  6
enum { DUSK = 1, LIGHT = DUSK + DUSK_LEVELS, HALO = LIGHT + LIGHT_LEVELS,
       GRASS, GRASS_TIP, MOON, MEADOW_STAR };

static struct { int x, y, phase, pace; } flies[MAX_FLIES]; /* 1/256 pixels */
static int nflies, moon_start;

static void fireflies_init(void)
{
	text_gradient(DUSK, DUSK_LEVELS, RGB(215, 225, 245), RGB(95, 120, 185));
	palette[LIGHT]       = RGB(90, 95, 10);
	palette[LIGHT + 1]   = RGB(150, 160, 25);
	palette[LIGHT + 2]   = RGB(215, 220, 60);
	palette[LIGHT + 3]   = RGB(255, 255, 160);
	palette[HALO]        = RGB(70, 75, 5);
	palette[GRASS]       = RGB(10, 75, 40);
	palette[GRASS_TIP]   = RGB(45, 125, 60);
	palette[MOON]        = RGB(235, 228, 195);
	palette[MEADOW_STAR]     = RGB(75, 80, 100);
	palette[MEADOW_STAR + 1] = RGB(170, 175, 195);
	palette[INFO_COLOR]  = RGB(125, 145, 190);
	center_text();
	moon_start = cols * 2 / 3 + rnd(cols / 4 + 1);
	nflies = clamp(cols * rows / 110, 3, MAX_FLIES);
	for (int i = 0; i < nflies; i++) {
		flies[i].x = rnd(cols) * 256;
		/* most of them stay low, near the grass */
		flies[i].y = (height - 1 - rnd(height * 3 / 4 + 1) *
			      (rnd(3) + 1) / 3) * 256;
		flies[i].phase = rnd(1024);
		flies[i].pace = 7 + rnd(7);
	}
}

/* The crescent wanders over the sky in about half an hour. */
static void draw_moon(void)
{
	int r = clamp(height / 11, 2, 7), way = cols + 4 * r;
	int cx = (moon_start + (int)(tick / (unsigned)(fps * 15))) % way - 2 * r;
	int cy = height / 7 + r / 2;

	for (int y = -r; y <= r; y++)
		for (int x = -r; x <= r; x++) {
			int u = x - r / 2 - 1, v = y + r / 4;
			if (x * x + y * y <= r * r + r / 2 &&
			    u * u + v * v > r * r)
				plot(cx + x, cy + y, MOON);
		}
}

static void fireflies_step(void)
{
	if (time_to_move())
		move_text();
	draw_moon();
	for (int i = 0; i < nflies; i++) {
		int t = tick + flies[i].phase, x, y, light;

		flies[i].x += wave(t * 5 + flies[i].phase) / 6 + wave(t * 2) / 8;
		flies[i].y += wave(t * 4 + flies[i].phase * 3) / 12;
		flies[i].x = clamp(flies[i].x, 0, cols * 256 - 1);
		flies[i].y = clamp(flies[i].y, 0, height * 256 - 1);
		/* each one breathes: a slow glow, and then a dark pause */
		light = wave(t * flies[i].pace) * (LIGHT_LEVELS + 1) / 256;
		if (light <= 0)
			continue;
		light = clamp(light, 1, LIGHT_LEVELS);
		x = flies[i].x >> 8;
		y = flies[i].y >> 8;
		if (light >= 3) {
			plot(x - 1, y, HALO);
			plot(x + 1, y, HALO);
			plot(x, y - 1, HALO);
			plot(x, y + 1, HALO);
		}
		plot(x, y, LIGHT + light - 1);
	}
	FOR_TEXT(x, y, p)
		canvas[p] = DUSK + y * DUSK_LEVELS / text_h;
	compose_scene();

	/* A breeze runs through the grass. */
	for (int x = 0; x < cols; x++) {
		uint32_t h = hash(x + 5);
		int len = 1 + (int)(h % (rows / 7 + 1));
		int lean = wave(x * 14 - (int)tick * 5) +
			   wave(x * 5 + (int)tick * 2 + (int)(h >> 8) % 90);
		if (!(h >> 16 & 3) || len >= rows)
			continue;
		for (int i = 0; i < len; i++)
			overlay(x, rows - 1 - i, lean > 170 ? '/' :
				lean < -170 ? '\\' : '|',
				i < len - 1 || len == 1 ? GRASS : GRASS_TIP);
	}
	night_sky(rows / 2, MEADOW_STAR);
}

/* --- lanterns: paper lanterns rise over a lake --- */

#define MAX_LANTERNS  36
#define VIOLET_LEVELS  6
enum { VIOLET = 1, PAPER = VIOLET + VIOLET_LEVELS, CANDLE = PAPER + 3, GLEAM,
       GLEAM_FAR, LAKE, LAKE_STAR };

/* x and y are in 1/16 pixels; the larger ones are closer */
static struct { int x, y, size, phase; } lanterns[MAX_LANTERNS];
static int nlanterns;

static int lake_top(void)
{
	return height < 4 ? 2 : height * 4 / 5 & ~1; /* never 0 */
}

static void new_lantern(int i)
{
	lanterns[i].x = rnd(cols) * 16;
	lanterns[i].y = lake_top() * 16 + rnd(height * 3);
	lanterns[i].size = 1 + rnd(3);
	lanterns[i].phase = rnd(1024);
}

static void lanterns_init(void)
{
	text_gradient(VIOLET, VIOLET_LEVELS, RGB(235, 225, 255),
		      RGB(125, 115, 210));
	palette[PAPER]     = RGB(165, 70, 25); /* far */
	palette[PAPER + 1] = RGB(220, 105, 35);
	palette[PAPER + 2] = RGB(250, 145, 45); /* near */
	palette[CANDLE]    = RGB(255, 225, 140);
	palette[GLEAM]     = RGB(140, 65, 20);
	palette[GLEAM_FAR] = RGB(95, 45, 15);
	palette[LAKE]      = RGB(25, 75, 125);
	palette[LAKE_STAR]     = RGB(75, 80, 100);
	palette[LAKE_STAR + 1] = RGB(170, 175, 195);
	palette[INFO_COLOR] = RGB(160, 150, 215);
	center_text();
	nlanterns = clamp(cols * rows / 130, 3, MAX_LANTERNS);
	for (int i = 0; i < nlanterns; i++) {
		new_lantern(i);
		lanterns[i].y = rnd(lake_top() + 1) * 16;
	}
}

static void lanterns_step(void)
{
	int top = lake_top(), ripples = cols * (rows - top / 2) / 14;

	if (time_to_move())
		move_text();
	for (int i = 0; i < nlanterns; i++) {
		int size = lanterns[i].size, sway, x, y, depth;

		lanterns[i].y -= 1 + size;
		sway = wave((int)tick * 3 + lanterns[i].phase) * size / 256;
		lanterns[i].x += 1;
		x = (lanterns[i].x >> 4) + sway;
		y = lanterns[i].y >> 4;
		if (y < -size - 1) {
			new_lantern(i);
			continue;
		}
		if (y >= top)
			continue; /* not lit yet */
		for (int v = 0; v <= size; v++)
			for (int u = 0; u < size; u++)
				if (y - size + v < top)
					plot(x + u, y - size + v, v == size ?
					     CANDLE : PAPER + size - 1);

		/* the water mirrors it, broken by the waves */
		depth = (top - y) * (height - top) / top;
		x += wave((int)tick * 9 + depth * 200) > 90;
		for (int u = 0; u < size; u++)
			plot(x + u, top + depth, size > 1 ? GLEAM : GLEAM_FAR);
	}
	FOR_TEXT(x, y, p)
		canvas[p] = VIOLET + y * VIOLET_LEVELS / text_h;
	compose_scene();

	for (int i = 0; i < ripples; i++) {
		uint32_t h = hash(i * 64 + (tick + i * 11) / (unsigned)(fps * 5));
		overlay(h % cols, top / 2 + (h >> 12) % (rows - top / 2),
			h >> 28 & 1 ? '~' : '-', LAKE);
	}
	night_sky(top / 2, LAKE_STAR);
}

/* --- glitch: a bad signal tears the letters --- */

#define MAX_SCRAPS 14
enum { CORE = 1, LEFT, RIGHT, DUST };

/* Bars of color and bits of text around the letters. */
static struct { int x, y, w, color; } scraps[MAX_SCRAPS];
static int nscraps, burst, quiet; /* frames until it is over or begins */
static int spread;                /* how far the colors are apart, more */
static int16_t tear[MAX_ROWS * 2]; /* how far each row of the text has slipped */
static uint32_t scrap_seed;

static void glitch_init(void)
{
	int thin = text_scale == 1; /* strong edges would hide thin letters */

	palette[CORE]  = RGB(238, 238, 238);
	palette[LEFT]  = thin ? RGB(0, 115, 125) : RGB(0, 215, 215);
	palette[RIGHT] = thin ? RGB(145, 0, 40) : RGB(255, 0, 95);
	palette[DUST]  = RGB(95, 95, 110);
	palette[INFO_COLOR] = RGB(135, 150, 160);
	center_text();
	burst = fps;
	quiet = fps * 2;
}

/* Another way for the picture to be broken; `force` is 1 to 4. */
static void break_picture(int force)
{
	int far = text_w * force / 24 + 1, y = 0;

	while (y < height) {
		int slip = rnd(5) < 2 ? (int)rnd(far * 2 + 1) - far : 0;
		int end = y + 2 * (1 + (int)rnd(text_scale + 1));
		for (; y < end && y < height; y++)
			tear[y] = slip;
	}
	spread = rnd(force * text_scale / 2 + 1);
	nscraps = small_text ? 0 : clamp(rows * force / 8, 1, MAX_SCRAPS);
	for (int i = 0; i < nscraps; i++) {
		scraps[i].x = rnd(cols);
		scraps[i].y = clamp(text_y - text_h / 4 + (int)rnd(text_h * 3 / 2),
				    0, height - 1) & ~1;
		scraps[i].w = 1 + rnd(cols / 8 + 1);
		scraps[i].color = LEFT + rnd(3);
	}
	scrap_seed = rnd(1u << 31);
}

/* The letters in one color, `by` pixels to the side of where they are. */
static void draw_torn(int by, int color)
{
	FOR_TEXT(x, y, p) {
		int to = text_x + x + tear[y] + by;
		(void)p;
		if (to >= 0 && to < cols)
			canvas[(text_y + y) * cols + to] = color;
	}
}

static void glitch_step(void)
{
	static const char junk[] = "#%&/\\<>=+*!?01";
	int apart = clamp((text_scale + 1) / 3, 1, 4);

	if (time_to_move()) {
		move_text();
		burst = fps;
	} else if (burst) {
		burst--;
	} else if (!quiet--) {
		burst = 2 + rnd(fps);
		quiet = fps + rnd(fps * 5);
	}
	/* Each picture stays for two frames, and between the bursts nothing
	 * changes. Only small parts of the screen do: nothing here flashes. */
	if (!burst) {
		memset(tear, 0, sizeof(tear));
		nscraps = spread = 0;
	} else if (burst & 1) {
		break_picture(clamp(burst * 4 / fps, 1, 4));
	}

	if (small_text) {
		FOR_TEXT(x, y, p)
			canvas[p] = tear[(x * 2) % height] ? LEFT + (x & 1) : CORE;
		compose();
		return;
	}
	if (color_mode != C_NONE) { /* could not be told from the letters */
		for (int i = 0; i < nscraps; i += 2)
			for (int k = 0; k < 2; k++)
				memset(canvas + (scraps[i].y + k) * cols + scraps[i].x,
				       scraps[i].color,
				       clamp(scraps[i].w, 0, cols - scraps[i].x));
		draw_torn(-apart - spread, LEFT);
		draw_torn(apart + spread, RIGHT);
	}
	draw_torn(0, CORE);
	compose();
	for (int i = 1; i < nscraps; i += 2)
		for (int k = 0; k < scraps[i].w && scraps[i].x + k < cols; k++)
			overlay(scraps[i].x + k, scraps[i].y / 2,
				junk[hash(scrap_seed + i * 512 + k) %
				     (sizeof(junk) - 1)], scraps[i].color);
}

static const struct theme {
	const char *name, *about;
	int fps, percent; /* how much of the screen the text may fill */
	void (*init)(void), (*step)(void);
} themes[] = {
	{ "drift",  "bounces around and changes color at every edge",
	  7, 75, drift_init, drift_step },
	{ "matrix", "falling characters uncover the text",
	  10, 90, matrix_init, matrix_step },
	{ "snow",   "snow gathers on the letters",
	  8, 90, snow_init, snow_step },
	{ "fire",   "the letters burn",
	  8, 90, fire_init, fire_step },
	{ "stars",  "a flight through space",
	  10, 90, stars_init, stars_step },
	{ "life",   "Conway's game of life grows out of the text",
	  6, 90, life_init, life_step },
	{ "storm",  "rain and lightning",
	  10, 90, storm_init, storm_step },
	{ "aquarium", "fish swim behind the letters",
	  8, 90, aquarium_init, aquarium_step },
	{ "aurora", "northern lights",
	  5, 90, aurora_init, aurora_step },
	{ "pond", "koi, water lilies and slow ripples",
	  8, 90, pond_init, pond_step },
	{ "fireflies", "a meadow in a summer night",
	  8, 90, fireflies_init, fireflies_step },
	{ "lanterns", "paper lanterns rise over a lake",
	  6, 90, lanterns_init, lanterns_step },
	{ "glitch", "a bad signal tears the letters",
	  10, 90, glitch_init, glitch_step },
};
#define NTHEMES  ARRAY_LEN(themes)

static int theme, fps_option;

static void start_theme(void)
{
	const struct theme *t = &themes[theme];

	fps = fps_option ? fps_option : t->fps;
	tick = 0;
	full_blocks = 0;
	memset(palette, 0, sizeof(palette));
	update_clock();
	update_system();
	fit_info();
	if (only_clock)
		text_len = add_text(text, 0, MAX_TEXT, digits);
	text_changed = 0;
	layout(t->percent);
	measure_box();
	t->init();
	build_palette();

	/* The same numbers are other colors from now on, so everything has to
	 * be sent again, but empty cells are black in all themes. */
	for (int i = 0; i < cols * rows; i++)
		if (front[i] != BLANK)
			front[i] = UNKNOWN;
	pen_fg = pen_bg = -1;
}

/* Keep the time and the other values current. When that changes the width, the
 * text stays where it is as far as possible. */
static void update_values(void)
{
	int clock = update_clock(), others = update_cpu() | update_system();
	int old_len = info_len, old_x = text_x, old_y = text_y, old_w = text_w;

	text_changed = clock && only_clock;
	if (text_changed)
		text_len = add_text(text, 0, MAX_TEXT, digits);
	if (clock || others)
		fit_info();
	if (!text_changed && info_len == old_len)
		return;
	layout(themes[theme].percent);
	measure_box();
	place_text(clamp(old_x + (old_w - text_w) / 2 - (box_w - text_w) / 2,
			 0, cols - box_w), clamp(box_y, 0, height - box_h));
	if (text_x != old_x || text_y != old_y)
		text_changed = 1;
}

static void draw_frame(void)
{
	update_values();
	memset(canvas, 0, cols * height);
	themes[theme].step();
	draw_info();
	draw_prompt();
	tick++;
}

/* --------------------------------------------------------------- terminal */

static void on_signal(int sig)
{
	if (sig == SIGWINCH)
		resized = 1;
	else
		quit = 1;
}

static void get_size(void)
{
	struct winsize ws;

	cols = 80;
	rows = 24;
	if (!ioctl(tty, TIOCGWINSZ, &ws) && ws.ws_col && ws.ws_row) {
		cols = clamp(ws.ws_col, 1, MAX_COLS);
		rows = clamp(ws.ws_row, 1, MAX_ROWS);
	}
	height = rows * 2;
}

/* Start over, assuming nothing about what the terminal shows. */
static void reset_screen(void)
{
	get_size();
	for (int i = 0; i < cols * rows; i++)
		front[i] = UNKNOWN;
	start_theme();
}

static void queue(const char *s)
{
	out_len = out_pos = 0;
	put_str(s);
}

static int enter_terminal(void)
{
	struct termios t;

	/* A file description of our own: O_NONBLOCK must not leak to the shell
	 * that shares stdin and stdout with us. */
	tty = open("/dev/tty", O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (tty < 0 || tcgetattr(tty, &saved_tio) < 0)
		return -1;
	t = saved_tio;
	cfmakeraw(&t);
	tcsetattr(tty, TCSANOW, &t);
	queue("\033[?1049h\033[?25l\033[?7l\033[0m\033[2J");
	return 0;
}

/* Wait until queued output is gone, but not forever. */
static void drain(void)
{
	struct pollfd p = { .fd = tty, .events = POLLOUT };

	send_output();
	while (out_len && poll(&p, 1, 1000) > 0 &&
	       !(p.revents & (POLLHUP | POLLERR)))
		send_output();
}

static void leave_terminal(void)
{
	drain(); /* do not cut an escape sequence in half */
	queue("\033[0m\033[2J\033[?7h\033[?25h\033[?1049l");
	drain();
	tcflush(tty, TCIFLUSH);
	tcsetattr(tty, TCSANOW, &saved_tio);
	close(tty);
}

/* Any key ends the program, except left and right, which switch themes, and L,
 * which locks it. Then the other keys are for the password. */
static void read_keys(void)
{
	char b[64];
	ssize_t n = read(tty, b, sizeof(b));

	if (n < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (n == 3 && b[0] == '\033' && (b[1] == '[' || b[1] == 'O') &&
	    (b[2] == 'C' || b[2] == 'D') && !secret_len) {
		theme = (theme + (b[2] == 'C' ? 1 : NTHEMES - 1)) % NTHEMES;
		start_theme();
		return;
	}
	if (locked && n > 0) {
		type_secret(b, n);
		explicit_bzero(b, sizeof(b));
		return;
	}
	if (n > 0 && (b[0] == 'l' || b[0] == 'L')) {
		lock_now(); /* and ignore what came with it */
		return;
	}
	quit = 1;
}

/* ------------------------------------------------------------ main program */

static void run(int64_t duration, int64_t cycle)
{
	static const int sigs[] = { SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGWINCH };
	struct sigaction sa = { .sa_handler = on_signal };
	struct pollfd p = { .fd = tty };
	sigset_t block, unblocked;
	int64_t now = mono_us(), next = now, next_theme = now + cycle;
	int64_t end = duration ? now + duration : INT64_MAX;

	/* Signals are delivered only inside ppoll(), so none can be missed. */
	sigemptyset(&block);
	for (int i = 0; i < ARRAY_LEN(sigs); i++) {
		sigaction(sigs[i], &sa, NULL);
		sigaddset(&block, sigs[i]);
	}
	signal(SIGTSTP, SIG_IGN);
	sigprocmask(SIG_BLOCK, &block, &unblocked);
	for (int i = 0; i < ARRAY_LEN(sigs); i++)
		sigdelset(&unblocked, sigs[i]);
	prctl(PR_SET_TIMERSLACK, TIMER_SLACK, 0, 0, 0);

	reset_screen();
	while (!quit && now < end) {
		struct timespec ts, *wait = NULL;
		int64_t until;

		if (!out_len && now >= next) {
			if (resized) {
				resized = 0;
				reset_screen();
			}
			if (cycle && now >= next_theme) {
				theme = (theme + 1) % NTHEMES;
				start_theme();
				next_theme = now + cycle;
			}
			draw_frame();
			flush_frame();
			send_output();
			next += 1000000 / fps;
			now = mono_us();
			if (next <= now) /* late: skip frames, do not hurry */
				next = now + 1000000 / fps;
		}

		/* With output pending, no frame is drawn until the terminal has
		 * taken it, however long that is. */
		until = out_len || next > end ? end : next;
		if (until != INT64_MAX) {
			int64_t us = until > now ? until - now : 0;
			ts.tv_sec = us / 1000000;
			ts.tv_nsec = us % 1000000 * 1000;
			wait = &ts;
		}
		p.events = POLLIN | (out_len ? POLLOUT : 0);
		p.revents = 0;
		if (ppoll(&p, 1, wait, &unblocked) > 0) {
			if (p.revents & POLLIN) {
				read_keys();
				if (locked) /* time must not open it */
					end = INT64_MAX;
			}
			else if (p.revents & (POLLHUP | POLLERR | POLLNVAL))
				quit = 1;
			if (p.revents & POLLOUT)
				send_output();
		}
		total_wakeups++;
		now = mono_us();
	}
}

/* Peak memory in KB. getrusage() would include the parent before exec(). */
static long peak_memory(void)
{
	char line[128];
	long kb = 0;
	FILE *f = fopen("/proc/self/status", "r");

	while (f && fgets(line, sizeof(line), f))
		if (sscanf(line, "VmHWM: %ld", &kb) == 1)
			break;
	if (f)
		fclose(f);
	return kb;
}

static void print_stats(double time)
{
	struct rusage u;
	double cpu;

	getrusage(RUSAGE_SELF, &u);
	cpu = (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) +
	      (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e6;
	printf("%s %dx%d: %.1f s, %.1f ms CPU (%.3f%%), %.1f wakeups/s, "
	       "%.1f frames/s, %.2f KB/s, %ld KB memory\n",
	       themes[theme].name, cols, rows, time, cpu * 1e3,
	       cpu * 100 / time, (double)total_wakeups / time,
	       (double)total_frames / time,
	       (double)total_bytes / time / 1000, peak_memory());
}

static void usage(void)
{
	int n = dk_theme_count(), col = 0;

	printf("Usage: dcsaver [options] [text...]\n"
	       "Show the host name, or the given text, as a terminal screensaver, with the\n"
	       "user name, the date and the time below it.\n"
	       "Any key ends it; left and right switch themes, and L locks it.\n\n"
	       "  -t, --theme NAME     theme, or \"random\" (the default)\n"
	       "  -c, --cycle MIN      switch to the next theme every MIN minutes\n"
	       "  -f, --fps N          frames per second, 1-30 (default: 6-10 by theme);\n"
	       "                       lower is slower and uses less power\n"
	       "  -d, --duration SEC   end after SEC seconds\n"
	       "  -l, --lock           end only with the password of the user\n"
	       "  -s, --stats          print the resources used at the end\n"
	       "      --only-clock     show only the time, with the date below it\n"
	       "      --no-clock       do not show the time below the text\n"
	       "      --no-date        do not show the date below the text\n"
	       "      --no-user        do not show the user name below the text\n"
	       "      --seconds        show the seconds as well\n"
	       "      --12h            show the time with AM and PM\n"
	       "      --load           show the load of the machine below the text\n"
	       "      --uptime         show how long the machine has been running\n"
	       "      --cpu            show the CPU use of dcsaver below the text\n"
	       "      --color MODE     auto, true, 256, 16 or none (also: NO_COLOR)\n"
	       "      --palette NAME   the colors of drift, stars and life; see the end\n"
	       "      --ascii          do not use block characters\n"
	       "      --unicode        use block characters whatever the locale is\n"
	       "  -h, --help           show this help\n"
	       "  -V, --version        show the version\n\n"
	       "The variable DCSAVER_OPTS can hold options that are always used.\n\n"
	       "Themes:\n");
	for (int i = 0; i < NTHEMES; i++)
		printf("  %-10s %s\n", themes[i].name, themes[i].about);
	printf("\nPalettes:\n");
	for (int i = 0; i < n; i++) {
		const char *s = dk_theme_get(i)->name;
		int k = (int)strlen(s) + 2;

		if (col + k > 76)
			col = 0;
		printf("%s%s%s", col ? " " : i ? "\n  " : "  ", s,
		       i + 1 < n ? "," : "\n");
		col += k;
	}
	printf("or shared, the theme of all dc programs, which is used if none is given.\n");
}

static int fail(const char *what, const char *arg)
{
	fprintf(stderr, "dcsaver: %s: %s\nTry 'dcsaver --help'.\n", what, arg);
	return 2;
}

/* Parse a whole number in lo..hi; returns -1 if it is not one. */
static int number(const char *s, int lo, int hi)
{
	char *e;
	long v;

	errno = 0;
	v = strtol(s, &e, 10);
	return errno || e == s || *e || v < lo || v > hi ? -1 : (int)v;
}

static void detect_terminal(void)
{
	const char *nc = getenv("NO_COLOR"), *ct = getenv("COLORTERM");
	const char *term = getenv("TERM"), *loc = getenv("LC_ALL");

	if (!term)
		term = "";
	if (color_mode == C_AUTO) {
		if (nc && *nc)
			color_mode = C_NONE;
		else if (shared.color >= 0)
			color_mode = shared.color == 24 ? C_TRUE :
				     shared.color == 8 ? C_256 :
				     shared.color ? C_16 : C_NONE;
		else if (ct && (!strcmp(ct, "truecolor") || !strcmp(ct, "24bit")))
			color_mode = C_TRUE;
		else if (strstr(term, "256color") || strstr(term, "direct") ||
			 strstr(term, "kitty") || strstr(term, "alacritty") ||
			 strstr(term, "ghostty"))
			color_mode = C_256;
		else
			color_mode = C_16;
	}
	if (utf8 < 0 && shared.ascii > 0)
		utf8 = 0;
	if (utf8 < 0) {
		/* setlocale() would load locale files just to tell us this */
		if (!loc || !*loc)
			loc = getenv("LC_CTYPE");
		if (!loc || !*loc)
			loc = getenv("LANG");
		utf8 = loc && (strcasestr(loc, "utf-8") || strcasestr(loc, "utf8"));
	}
}

static struct { int duration, cycle, stats; } opt;

static void choose_colors(int i)
{
	const struct dk_theme *t = dk_theme_get(i);

	colors = t && t->kind != DK_DEFAULT && t->kind != DK_TERMINAL ? t : NULL;
}

/* Returns the exit status if the program should end, or -1. The options can
 * come from DCSAVER_OPTS first and then from the command line, which wins. */
static int parse_options(int argc, char **argv)
{
	enum { O_COLOR = 256, O_ASCII, O_UNICODE, O_NO_CLOCK, O_NO_DATE,
	       O_NO_USER, O_CPU, O_ONLY_CLOCK, O_SECONDS, O_12H, O_LOAD,
	       O_UPTIME, O_PALETTE };
	static const struct option opts[] = {
		{ "theme",    required_argument, NULL, 't' },
		{ "cycle",    required_argument, NULL, 'c' },
		{ "fps",      required_argument, NULL, 'f' },
		{ "duration", required_argument, NULL, 'd' },
		{ "lock",     no_argument,       NULL, 'l' },
		{ "stats",    no_argument,       NULL, 's' },
		{ "only-clock", no_argument,     NULL, O_ONLY_CLOCK },
		{ "no-clock", no_argument,       NULL, O_NO_CLOCK },
		{ "no-date",  no_argument,       NULL, O_NO_DATE },
		{ "no-user",  no_argument,       NULL, O_NO_USER },
		{ "seconds",  no_argument,       NULL, O_SECONDS },
		{ "12h",      no_argument,       NULL, O_12H },
		{ "load",     no_argument,       NULL, O_LOAD },
		{ "uptime",   no_argument,       NULL, O_UPTIME },
		{ "cpu",      no_argument,       NULL, O_CPU },
		{ "color",    required_argument, NULL, O_COLOR },
		{ "palette",  required_argument, NULL, O_PALETTE },
		{ "ascii",    no_argument,       NULL, O_ASCII },
		{ "unicode",  no_argument,       NULL, O_UNICODE },
		{ "help",     no_argument,       NULL, 'h' },
		{ "version",  no_argument,       NULL, 'V' },
		{ NULL, 0, NULL, 0 }
	};
	/* in the order of color_mode */
	static const char *const modes[] = { "auto", "none", "16", "256", "true" };
	int clock_here = 0, c, i;

	optind = 0; /* start over */
	while ((c = getopt_long(argc, argv, "t:c:f:d:lshV", opts, NULL)) != -1) {
		switch (c) {
		case 't':
			theme = -1;
			if (!strcmp(optarg, "random"))
				break;
			for (i = 0; i < NTHEMES; i++)
				if (!strcmp(optarg, themes[i].name))
					theme = i;
			if (theme < 0)
				return fail("unknown theme", optarg);
			break;
		case 'c':
			if ((opt.cycle = number(optarg, 1, 1440)) < 0)
				return fail("--cycle takes 1-1440 minutes", optarg);
			break;
		case 'f':
			if ((fps_option = number(optarg, 1, 30)) < 0)
				return fail("--fps takes 1-30", optarg);
			break;
		case 'd':
			if ((opt.duration = number(optarg, 1, 1000000000)) < 0)
				return fail("--duration takes seconds", optarg);
			break;
		case 'l':
			locked = 1;
			break;
		case 's':
			opt.stats = 1;
			break;
		case O_ONLY_CLOCK:
			only_clock = clock_here = 1;
			break;
		case O_NO_CLOCK:
			info_wanted &= ~I_CLOCK;
			break;
		case O_NO_DATE:
			info_wanted &= ~I_DATE;
			break;
		case O_NO_USER:
			info_wanted &= ~I_USER;
			break;
		case O_SECONDS:
			seconds = 1;
			break;
		case O_12H:
			twelve_hours = 1;
			break;
		case O_LOAD:
			info_wanted |= I_LOAD;
			break;
		case O_UPTIME:
			info_wanted |= I_UPTIME;
			break;
		case O_CPU:
			info_wanted |= I_CPU;
			break;
		case O_COLOR:
			for (i = 0; i < ARRAY_LEN(modes); i++)
				if (!strcmp(optarg, modes[i]))
					break;
			if (i == ARRAY_LEN(modes))
				return fail("unknown color mode", optarg);
			color_mode = i;
			break;
		case O_PALETTE:
			if ((i = dk_choice_find(optarg)) == DK_NO_THEME)
				return fail("unknown palette", optarg);
			choose_colors(dk_choice_theme(i));
			break;
		case O_ASCII:
		case O_UNICODE:
			utf8 = c == O_UNICODE;
			break;
		case 'h':
			usage();
			return 0;
		case 'V':
			puts("dcsaver " VERSION);
			return 0;
		default:
			fputs("Try 'dcsaver --help'.\n", stderr);
			return 2;
		}
	}
	if (optind < argc) {
		if (clock_here)
			return fail("--only-clock takes no text", argv[optind]);
		only_clock = text_len = 0;
	}
	for (i = optind; i < argc; i++) {
		if (i > optind)
			text_len = add_text(text, text_len, MAX_TEXT, " ");
		text_len = add_text(text, text_len, MAX_TEXT, argv[i]);
	}
	return -1;
}

/* Split a line into words like a shell, with quotes but nothing else. Returns
 * the number of words, or -1 if it is too long or a quote is not closed. */
static int split_words(const char *s, char *buf, size_t size, char **words,
		       int max)
{
	char quote = 0, *end = buf + size;
	int n = 0, inside = 0;

	for (;; s++) {
		if (!*s && quote)
			return -1;
		if (!quote && (!*s || *s == ' ' || *s == '\t' || *s == '\n')) {
			if (inside)
				*buf++ = '\0';
			inside = 0;
			if (!*s)
				return n;
			continue;
		}
		if (buf + 2 > end || (!inside && n == max))
			return -1;
		if (!inside)
			words[n++] = buf;
		inside = 1;
		if (quote ? *s == quote : *s == '"' || *s == '\'')
			quote = quote ? 0 : *s;
		else
			*buf++ = *s;
	}
}

int main(int argc, char **argv)
{
	const char *env = getenv("DCSAVER_OPTS");
	int64_t start = mono_us();
	int i;

	rng ^= (uint32_t)start * 2654435761u ^ (uint32_t)getpid() << 8;
	if (!rng)
		rng = 1;
	theme = -1;
	dk_load(&shared);
	choose_colors(shared.theme);
	if (env && *env) {
		static char buf[1024], name[] = "DCSAVER_OPTS";
		char *words[66] = { name };
		int n = split_words(env, buf, sizeof(buf), words + 1, 64);
		if (n < 0)
			return fail("cannot read DCSAVER_OPTS", env);
		i = parse_options(n + 1, words);
		if (i > 0)
			fputs("The error is in DCSAVER_OPTS.\n", stderr);
		if (i >= 0)
			return i;
	}
	i = parse_options(argc, argv);
	if (i >= 0)
		return i;

	if (locked && opt.duration)
		return fail("--lock cannot be used with", "--duration");
	if (only_clock) {
		info_wanted &= ~(I_USER | I_CLOCK);
		if (twelve_hours)
			info_wanted |= I_HALF;
	}
	for (i = 0; i < text_len && (text[i] == ' ' || text[i] == '\n' ||
				     text[i] == 0xa0); i++)
		;
	if (i == text_len) { /* nothing to see */
		char host[HOST_NAME_MAX + 1] = "";
		gethostname(host, sizeof(host) - 1);
		text_len = add_text(text, 0, MAX_TEXT, *host ? host : "localhost");
	}
	if (theme < 0)
		theme = rnd(NTHEMES);

	if (locked || info_wanted & I_USER)
		find_user();
	if (locked) {
		const char *reason = init_lock();
		if (reason) {
			fprintf(stderr, "dcsaver: cannot lock: %s\n"
				"See \"Locking\" in the README.\n", reason);
			return 1;
		}
	}
	tzset();
	detect_terminal();
	if (enter_terminal() < 0) {
		fputs("dcsaver: needs a terminal; over SSH use: "
		      "ssh -t host dcsaver\n", stderr);
		return 1;
	}
	run((int64_t)opt.duration * 1000000, (int64_t)opt.cycle * 60000000);
	leave_terminal();
	if (locked)
		report_failed();
	if (opt.stats)
		print_stats((double)(mono_us() - start) / 1e6);
	return 0;
}
